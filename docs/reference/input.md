# Input

Input comes from PS/2 controllers and USB HID devices, is merged in the kernel input layer (`src/drivers/class/hid/input.cpp`), and reaches userspace through per-process event queues — there are no input device files.

## PS/2 Keyboard

`src/drivers/class/hid/ps2_keyboard.cpp` uses ports `0x60`/`0x64` with scan code set 1:

- `0xE0` extended prefix decodes arrows, Home/End, Delete, Insert, Page Up/Down into the virtual `KEY_*` codes (`include/uapi/event.h`). Shift and Ctrl variants are distinct codes so selection and word movement survive the char-only pipe to the shell: Shift+arrows/Home/End (`0x90-0x95`), Ctrl+arrows (`0x96-0x97`), Ctrl+Shift+arrows (`0x98-0x99`), Ctrl+Home/End (`0x9A-0x9B`), Ctrl+Backspace/Delete (`0x9C-0x9D`), Ctrl/Shift+Insert (`0x9F`/`0x9E`) and Shift+Delete (`0xA0`) as the CUA clipboard alternatives.
- Modifier tracking (shift/ctrl/alt/capslock) is per left/right key, so releasing one side keeps the other active. Every decoded key carries its `KEY_MOD_*` state in `EventKeyData.mods`; Ctrl+letter still collapses to the control codes 1..26 (Ctrl+[ is ESC). Alt+Space triggers the desktop launcher; Alt+Tab is detected by the WM from `mods`.
- Ctrl+C is delivered as the `0x03` control character like every other key; the terminal turns it into SIGINT for its shell's foreground job (see [Apps — terminal](apps.md)). GUI apps bind it themselves (Edit > Copy).
- A 256-entry lock-free ring buffer holds decoded `{char, mods}` pairs; IRQ1 (vector 33).

Both keyboard drivers normalize their navigation scancodes to `InputNavKey` and map modifiers through the shared `input_nav_char()` / `input_ctrl_char()` helpers in `input.cpp`, so PS/2 and USB emit identical codes. ktests pin the mapping (`input_tests.cpp`).

## PS/2 Mouse

`src/drivers/class/hid/ps2_mouse.cpp` enables the auxiliary device, then runs the IntelliMouse magic sequence (sample rates 200, 100, 80) and reads the device ID:

- ID 3 or 4: 4-byte packets with scroll wheel; otherwise 3-byte packets.
- Packet validation (bit 3), sign extension, Y inversion, scroll accumulation, linear pointer sensitivity, and cursor clamping to the framebuffer; position starts at screen center. IRQ12 (vector 44).
- The wheel is vertical-only: the 4th byte is a single signed Z axis (typically -1/0/+1). PS/2 IntelliMouse and USB HID report protocol do not currently produce a horizontal/pan axis, so `EventMouseData.scroll_x` is never generated and horizontal wheel scroll is inert.

## USB HID Keyboard

`src/drivers/class/hid/usb_hid.cpp` decodes boot-protocol and report-descriptor keyboards through the same shared mapping as PS/2, so Shift/Ctrl navigation, Alt+Space and Ctrl+[ behave identically on both. Report protocol is preferred when its descriptor is usable, with boot protocol as the fallback. The shared parser supports independent keyboard report IDs, six-key arrays, and NKRO bitmaps; unrelated consumer-report IDs are ignored without discarding the keyboard layout. Software key repeat (`handle_key_repeat`, delay/rate from `SYS_INPUT_SET_REPEAT_RATE`) re-decodes the held key with its stored modifiers, so arrows, Backspace and Ctrl combos repeat exactly as first pressed.

## USB HID Mouse

USB mice also prefer report protocol and fall back to the three-byte boot protocol (plus its common wheel byte) only when the report path is unavailable. `hid_report_parser.cpp` locates buttons, relative X/Y, and the vertical wheel from the descriptor instead of inferring a layout from packet length. It handles report IDs, separate or grouped fields, signed values up to 32 bits, and trailing padding; unrelated report IDs and unsupported absolute/vendor fields are ignored. Wheel deltas accumulate with saturation until userspace drains them.

## Pointer Precision

PS/2 and USB use the same `InputPointerAxis` fixed-point accumulator. Each raw delta receives exactly one linear sensitivity multiplication; there is no speed-dependent acceleration or timing curve. Fractional motion survives individual reports and coordinates use nearest-pixel, ties-to-even rounding, so slow movement is not lost to repeated integer truncation. The fixed-point position is clamped to `0 .. framebuffer_dimension - 1` on every report before conversion to an integer coordinate.

## Merging

`input_mouse_get_state()` merges PS/2 and USB mouse state (USB overrides when connected); `input_keyboard_get_key()` prefers USB, then PS/2, returning the `{char, mods}` pair (`input_keyboard_get_char()` is the mods-discarding variant for raw byte consumers). `input_poll()` pumps HID polling and key repeat; it runs from the kernel idle loop and from event consumers.

## Event Delivery

Two paths, both syscall-based:

**Graphical (window manager).** Kernel event pumping converts polled input into `Event` records — mouse move/down/up/scroll, key down (with `mods`), window resize/close (`include/uapi/event.h`) — and pushes them into the window manager's per-process `EventQueue` (128-slot ring, IRQ-safe spinlock). The WM drains it with `SYS_GET_EVENT` (blocking or non-blocking, interruptible by signals) and retargets events to client windows with `SYS_POST_EVENT`, translating screen coordinates to window-local space and preserving `mods`. The WM registers itself with `SYS_GUI_REGISTER_WM`; focus is tracked with `SYS_GUI_SET_FOCUS`. Alt+Tab / Alt+Shift+Tab cycle user windows forward/backward, detected from `KEY_MOD_ALT` on the Tab key.

Blocking I/O (`pipe_read`/`pipe_write`, raw stdin, `waitpid`) returns `-EINTR` when any deliverable signal is pending (`scheduler_signal_pending`, ignoring `SIG_IGN`), so an installed handler runs on the return-to-user path instead of being slept through; callers retry. This is what lets the shell's SIGINT handler interrupt a blocked read or a foreground `waitpid`.

**Client delivery rules (WM → app).** Mouse moves are forwarded only to the focused user window while the pointer is inside its client area — except while a client holds a pointer grab. A mouse-down delivered to a client grabs the pointer for that window: until the matching button is released, moves and the release are forwarded to the grabbed window even outside its client area, so in-window drags (sliders, scrollbars, selections) keep working past the frame. The release is likewise delivered outside the client area when a grab is active. Keys go to the focused window; the wheel is forwarded to the client under the pointer as `EVT_MOUSE_SCROLL` and the client owns its scroll offset. Mouse coordinates are translated into client canvas space (frame inset subtracted), so they match the coordinates the app drew its controls in.

**Headerbar hit-testing.** A mouse-down in the top `gui_headerbar_h()` band of a window is resolved in order: the WM traffic-light buttons, then resize grips, then the client's published header input rects (`gui_window_set_header_input`), then the drag zone. A click in a header input rect focuses the window and is forwarded to the client like any client click (and grabs the pointer); anything else in the band starts a window move (double-click toggles maximize). See [Window manager — Window Chrome and Unified Headerbar](wm.md#window-chrome-and-unified-headerbar).

## Client Lifecycle Events

The WM posts synthetic lifecycle events so clients never have to poll the registry for interaction state:

| Event | Posted when |
| --- | --- |
| `EVT_FOCUS` / `EVT_UNFOCUS` | the window's owner gains/loses keyboard focus |
| `EVT_MOUSE_LEAVE` | the pointer exits the client area, a shell overlay takes over, the WM starts a window drag, or the window is minimized |

Clients use these to clear hover state, stop drags, and redraw sticky overlays; unknown events are ignored by older apps.

**Text.** `SYS_READ` on stdin polls the keyboard (and serial) directly, sleeping briefly between polls.

Producers wake blocked consumers through the scheduler's input wait queues.

## Device Management

`SYS_INPUT_ENUM_DEVICES` (`src/drivers/class/hid/input.cpp`) returns a snapshot of input sources in `InputDeviceInfo` (`uapi/input.h`):

| Kind | id | vendor/product |
| --- | --- | --- |
| `INPUT_DEVICE_PS2_MOUSE` | `0xFE` | 0/0 |
| `INPUT_DEVICE_PS2_KEYBOARD` | `0xFF` | 0/0 |
| `INPUT_DEVICE_USB_MOUSE` | xHCI slot | from the USB device descriptor |
| `INPUT_DEVICE_USB_KEYBOARD` | xHCI slot | from the USB device descriptor |

USB combo devices yield one entry per stream (mouse + keyboard). Names are synthesized (`"PS/2 Mouse"`, `"USB Mouse"`, ...) since USB string descriptors are not fetched; the Settings app shows `vendor:product` as a secondary line. The call always lists the two PS/2 devices and one entry per connected USB HID stream.

- `SYS_INPUT_SET_POINTER_SPEED` (Q8 multiplier, 256 = 1.0x, clamped 16-1024) is a constant linear sensitivity multiplier for both PS/2 and USB. The shared fixed-point axis preserves fractional deltas and always enforces framebuffer bounds; neither driver applies acceleration.
- `SYS_INPUT_SET_REPEAT_RATE` (delay_ms, rate_ms) drives the USB HID software key-repeat path in `usb_hid.cpp` (`handle_key_repeat`); PS/2 keyboard repeat is hardware-typematic and not tuned here.
- `SYS_INPUT_SET_DEVICE_ENABLED` freezes a source **at the driver** (`ps2_mouse_handler`/`ps2_keyboard_handler` drop packets; `usb_hid` interrupt callbacks return early) so its accumulated state is preserved rather than zeroed — disabling the only active mouse does not snap the cursor to the origin.

Settings are volatile in the kernel; `SYSTEM.CFG` is the source of truth across boots. The WM restores pointer speed and repeat rate once at boot (`wm_apply_input_settings` in `wm_settings.cpp`); the Settings app re-applies live when the user drags a slider or toggles a device, except pointer speed, which is committed on slider release so changing it does not scale the pointer that is dragging the slider. USB device enables are session-only (slot ids are transient across replug), so they are not persisted.
