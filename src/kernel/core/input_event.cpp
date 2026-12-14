#include <drivers/class/hid/input.h>
#include <kernel/event.h>
#include <kernel/scheduler.h>

EventQueue g_event_queue;
static volatile uint64_t s_gui_wm_pid = 0;
static volatile uint64_t s_gui_focus_pid = 0;

static int32_t s_last_mx = -1, s_last_my = -1;
static bool s_prev_left = false;
static bool s_prev_right = false;

void event_init(EventQueue &q)
{
    q.head = 0;
    q.tail = 0;
    spinlock_init(&q.lock);
}

// Enqueue only, no scheduler wake. Safe to call with g_sched_lock held:
// it touches just the queue's own leaf lock. Callers that already hold the
// scheduler lock (find-and-act sequences) must use this and wake through the
// *_locked scheduler helpers instead of event_push(), which would re-enter
// g_sched_lock via scheduler_notify_input_waiters() and self-deadlock.
bool event_enqueue(EventQueue &q, const Event &e)
{
    const uint64_t flags = spinlock_acquire_irqsave(&q.lock);
    int next = (q.tail + 1) % EVENT_QUEUE_SIZE;
    if (next == q.head) {
        spinlock_release_irqrestore(&q.lock, flags);
        return false;
    }
    q.events[q.tail] = e;
    q.tail = next;
    spinlock_release_irqrestore(&q.lock, flags);
    return true;
}

// Producers run in IRQ context (HID handlers) and syscall context; the WM
// consumes from another core once SMP starts. IRQ-safe lock is mandatory.
void event_push(EventQueue &q, const Event &e)
{
    if (!event_enqueue(q, e))
        return;

    scheduler_notify_input_waiters();
}

bool event_poll(EventQueue &q, Event &out)
{
    const uint64_t flags = spinlock_acquire_irqsave(&q.lock);
    if (q.head == q.tail) {
        spinlock_release_irqrestore(&q.lock, flags);
        return false;
    }
    out = q.events[q.head];
    q.head = (q.head + 1) % EVENT_QUEUE_SIZE;
    spinlock_release_irqrestore(&q.lock, flags);
    return true;
}

bool event_empty(const EventQueue &q)
{
    return q.head == q.tail;
}

#include <kernel/process.h>

void gui_set_wm_pid(uint64_t pid)
{
    s_gui_wm_pid = pid;
    if (s_gui_focus_pid == 0) {
        s_gui_focus_pid = pid;
    }
}

uint64_t gui_get_wm_pid()
{
    return s_gui_wm_pid;
}

void gui_set_focus_pid(uint64_t pid)
{
    s_gui_focus_pid = pid;
}

uint64_t gui_get_focus_pid()
{
    return s_gui_focus_pid;
}

static bool name_is_terminal(const Process *p)
{
    static const char k_terminal[] = "terminal.elf";
    if (!p)
        return false;
    for (int i = 0; i < (int)sizeof(k_terminal); i++) {
        char a = p->name[i];
        char b = k_terminal[i];
        if (a != b)
            return false;
        if (a == '\0')
            return true;
    }
    return true;
}

bool input_ctrl_c_to_signal(void)
{
    uint64_t wm_pid = s_gui_wm_pid;
    uint64_t focus_pid = s_gui_focus_pid;
    if (wm_pid == 0)
        return true; // no GUI session: classic signal behavior
    if (focus_pid == 0 || focus_pid == wm_pid)
        return true; // desktop focus: nothing to deliver the char to
    Process *focus = process_find_by_pid(focus_pid);
    if (!focus)
        return true;
    // The terminal hosts the shell; keep job-control semantics there.
    return name_is_terminal(focus);
}

void pump_events()
{
    input_poll();

    const uint64_t wm_pid = s_gui_wm_pid;
    const uint64_t focus_pid = s_gui_focus_pid;

    // One big-lock hold for both lookups: pump_events runs on every
    // SYS_GET_EVENT, and two separate process_find_by_pid() calls doubled
    // the lock acquisitions and process-list walks per poll.
    Process *wm = nullptr;
    bool focus_alive = false;
    const uint64_t flags = scheduler_big_lock_irqsave();
    if (wm_pid)
        wm = process_find_by_pid_locked(wm_pid);
    if (focus_pid)
        focus_alive = process_find_by_pid_locked(focus_pid) != nullptr;
    scheduler_big_unlock_irqrestore(flags);

    if (!wm) {
        if (wm_pid != 0) {
            s_gui_wm_pid = 0;
            if (s_gui_focus_pid == wm_pid) {
                s_gui_focus_pid = 0;
            }
        }
        return;
    }

    // A focus pid whose process died loses focus; keyboard events keep
    // flowing to the WM either way.
    if (!focus_alive && focus_pid != 0) {
        s_gui_focus_pid = 0;
    }

    InputMouseState ms;
    input_mouse_get_state(&ms);

    // Enqueue the whole batch, then notify once. event_push() per event ran
    // the full scheduler walk + RESCHED IPI for every char of a keystroke
    // burst and every mouse edge; one notify after the batch wakes the same
    // waiters a single time.
    bool pushed = false;

    if (ms.x != s_last_mx || ms.y != s_last_my) {
        pushed |= event_enqueue(wm->event_queue, {EVT_MOUSE_MOVE, {.mouse = {ms.x, ms.y, 0, 0, 0, 0}}});
        s_last_mx = ms.x;
        s_last_my = ms.y;
    }

    // LMB
    if (ms.left && !s_prev_left) {
        pushed |= event_enqueue(wm->event_queue, {EVT_MOUSE_DOWN, {.mouse = {ms.x, ms.y, 1, 0, 0, 0}}});
    } else if (!ms.left && s_prev_left) {
        pushed |= event_enqueue(wm->event_queue, {EVT_MOUSE_UP, {.mouse = {ms.x, ms.y, 1, 0, 0, 0}}});
    }

    // RMB
    if (ms.right && !s_prev_right) {
        pushed |= event_enqueue(wm->event_queue, {EVT_MOUSE_DOWN, {.mouse = {ms.x, ms.y, 2, 0, 0, 0}}});
    } else if (!ms.right && s_prev_right) {
        pushed |= event_enqueue(wm->event_queue, {EVT_MOUSE_UP, {.mouse = {ms.x, ms.y, 2, 0, 0, 0}}});
    }

    if (ms.scroll_delta != 0) {
        pushed |= event_enqueue(wm->event_queue, {EVT_MOUSE_SCROLL, {.mouse = {ms.x, ms.y, 0, 0, ms.scroll_delta, 0}}});
    }

    InputKey key;
    while (input_keyboard_get_key(&key)) {
        pushed |= event_enqueue(wm->event_queue, {EVT_KEY_DOWN, {.key = {key.c, key.mods}}});
    }

    s_prev_left = ms.left;
    s_prev_right = ms.right;

    if (pushed)
        scheduler_notify_input_waiters();
}
