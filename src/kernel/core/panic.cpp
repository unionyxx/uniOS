#include <drivers/video/framebuffer.h>
#include <kernel/debug.h>
#include <kernel/irq.h>
#include <kernel/mm/vmm.h>
#include <kernel/panic.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/theme.h>
#include <uapi/signal.h>

void hcf()
{
    apic_stop_other_cpus();
    // Force the backbuffer to the screen so we can actually see the panic!
    extern void gfx_swap_buffers(bool force);
    gfx_swap_buffers(true);

    asm("cli");
    for (;;)
        asm("hlt");
}

void panic_with_details(const char *message, const char *file, int line, const char *func);

void panic(const char *message)
{
    panic_with_details(message, nullptr, 0, nullptr);
}

void panic_with_details(const char *message, const char *file, int line, const char *func)
{
    apic_stop_other_cpus();
    uint32_t bg = g_theme ? g_theme->window_bg : 0x011116; // Default to mocha-like dark
    uint32_t text = g_theme ? g_theme->text_primary : 0xcdd6f4;
    uint32_t alert = g_theme ? g_theme->btn_close : 0xf38ba8;
    uint32_t dim = g_theme ? g_theme->text_dim : 0x7f849c;
    uint32_t accent = g_theme ? g_theme->accent : 0x89b4fa;

    if (gfx_get_width() > 0)
        gfx_clear(bg);

    kprintf("\n\n");
    kprintf_color(alert, "!!! KERNEL PANIC !!!\n");
    kprintf_color(dim, "--------------------------------------------------\n");
    kprintf_color(text, "MSG: %s\n", message);
    if (file) {
        kprintf_color(dim, "LOC: ");
        kprintf_color(accent, "%s:%d", file, line);
        if (func) {
            kprintf_color(dim, " in ");
            kprintf_color(accent, "%s()", func);
        }
        kprintf("\n");
    }
    kprintf_color(dim, "--------------------------------------------------\n");

    debug_print_stack_trace();
    kprintf_color(text, "\nSystem halted.");
    hcf();
}

struct ExceptionColors
{
    uint32_t text;
    uint32_t alert;
    uint32_t dim;
    uint32_t accent;
};

static ExceptionColors exception_colors()
{
    if (!g_theme)
        return {0xcdd6f4, 0xf38ba8, 0x7f849c, 0x89b4fa};
    return {g_theme->text_primary, g_theme->btn_close, g_theme->text_dim, g_theme->accent};
}

static bool exception_from_user_mode(const InterruptFrame *frame)
{
    return frame && ((frame->cs & 0x3) == 0x3);
}

static bool queue_user_exception(InterruptFrame *frame, uint64_t cr2, bool has_cr2)
{
    if (!exception_from_user_mode(frame))
        return false;
    Process *proc = process_get_current();
    if (!proc)
        return false;

    int sig = SIGSEGV;
    int code = SI_KERNEL;
    uint64_t addr = frame->rip;
    switch (frame->int_no) {
        case 0:
            sig = SIGFPE;
            code = FPE_INTDIV;
            break;
        case 1:
            sig = SIGTRAP;
            code = TRAP_TRACE;
            break;
        case 3:
            sig = SIGTRAP;
            code = TRAP_BRKPT;
            break;
        case 4:
            sig = SIGFPE;
            code = FPE_INTOVF;
            break;
        case 5:
            sig = SIGFPE;
            code = FPE_FLTSUB;
            break;
        case 6:
            sig = SIGILL;
            code = ILL_ILLOPC;
            break;
        case 8:
        case 18:
            return false; // double fault and machine check are not recoverable
        case 14:
            if (!has_cr2)
                return false;
            sig = SIGSEGV;
            code = (frame->err_code & 1) ? SEGV_ACCERR : SEGV_MAPERR;
            addr = cr2;
            break;
        case 16:
        case 19:
            sig = SIGFPE;
            code = FPE_FLTINV;
            break;
        case 17:
            sig = SIGBUS;
            code = BUS_ADRALN;
            break;
        default:
            break; // the other synchronous faults map to SIGSEGV/SI_KERNEL
    }

    // The ISR's normal return-to-user path takes it from here. With no
    // handler, the default action still terminates the process there.
    signal_raise_fault(proc, sig, code, addr);
    return true;
}

extern "C" {
    extern char __user_copy_start[];
    extern char __user_copy_end[];
    extern char __user_copy_fixup[];

    extern char __user_copy_to_start[];
    extern char __user_copy_to_end[];
    extern char __user_copy_to_fixup[];
}

extern "C" void exception_handler(InterruptFrame *frame)
{
    uint64_t int_no = frame->int_no;
    uint64_t err_code = frame->err_code;
    uint64_t rip = frame->rip;
    ExceptionColors colors = exception_colors();

    if (int_no == 14) {
        uint64_t cr2;
        asm volatile("mov %%cr2, %0" : "=r"(cr2));
        if (vmm_handle_page_fault(cr2, err_code))
            return;

        // Exception recovery check
        if (rip >= reinterpret_cast<uint64_t>(__user_copy_start) && rip < reinterpret_cast<uint64_t>(__user_copy_end)) {
            frame->rip = reinterpret_cast<uint64_t>(__user_copy_fixup);
            return;
        }
        if (rip >= reinterpret_cast<uint64_t>(__user_copy_to_start) && rip < reinterpret_cast<uint64_t>(__user_copy_to_end)) {
            frame->rip = reinterpret_cast<uint64_t>(__user_copy_to_fixup);
            return;
        }

        if (queue_user_exception(frame, cr2, true))
            return;

        kprintf_color(colors.alert, "\nEXCEPTION CAUGHT! (Page Fault)\n");
        kprintf_color(colors.dim, "--------------------------------------------------\n");
        kprintf_color(colors.text, "CR2: ");
        kprintf_color(colors.accent, "0x%016lx  ", cr2);
        kprintf_color(colors.text, "ERR: ");
        kprintf_color(colors.accent, "0x%04lx  ", err_code);
        kprintf_color(colors.text, "RIP: ");
        kprintf_color(colors.accent, "0x%016lx\n", rip);
    } else {
        if (queue_user_exception(frame, 0, false))
            return;

        kprintf_color(colors.alert, "\nEXCEPTION CAUGHT!\n");
        kprintf_color(colors.dim, "--------------------------------------------------\n");
        kprintf_color(colors.text, "INT: ");
        kprintf_color(colors.accent, "0x%02lx  ", int_no);
        kprintf_color(colors.text, "ERR: ");
        kprintf_color(colors.accent, "0x%04lx  ", err_code);
        kprintf_color(colors.text, "RIP: ");
        kprintf_color(colors.accent, "0x%016lx\n", rip);
    }

    kprintf_color(colors.dim, "RAX: ");
    kprintf_color(colors.text, "0x%016lx  ", frame->rax);
    kprintf_color(colors.dim, "RBX: ");
    kprintf_color(colors.text, "0x%016lx\n", frame->rbx);
    kprintf_color(colors.dim, "RCX: ");
    kprintf_color(colors.text, "0x%016lx  ", frame->rcx);
    kprintf_color(colors.dim, "RDX: ");
    kprintf_color(colors.text, "0x%016lx\n", frame->rdx);
    kprintf_color(colors.dim, "RSI: ");
    kprintf_color(colors.text, "0x%016lx  ", frame->rsi);
    kprintf_color(colors.dim, "RDI: ");
    kprintf_color(colors.text, "0x%016lx\n", frame->rdi);
    kprintf_color(colors.dim, "RBP: ");
    kprintf_color(colors.text, "0x%016lx  ", frame->rbp);
    kprintf_color(colors.dim, "RSP: ");
    kprintf_color(colors.text, "0x%016lx\n", frame->rsp);
    kprintf_color(colors.dim, "R8:  ");
    kprintf_color(colors.text, "0x%016lx  ", frame->r8);
    kprintf_color(colors.dim, "R9:  ");
    kprintf_color(colors.text, "0x%016lx\n", frame->r9);
    kprintf_color(colors.dim, "R10: ");
    kprintf_color(colors.text, "0x%016lx  ", frame->r10);
    kprintf_color(colors.dim, "R11: ");
    kprintf_color(colors.text, "0x%016lx\n", frame->r11);
    kprintf_color(colors.dim, "R12: ");
    kprintf_color(colors.text, "0x%016lx  ", frame->r12);
    kprintf_color(colors.dim, "R13: ");
    kprintf_color(colors.text, "0x%016lx\n", frame->r13);
    kprintf_color(colors.dim, "R14: ");
    kprintf_color(colors.text, "0x%016lx  ", frame->r14);
    kprintf_color(colors.dim, "R15: ");
    kprintf_color(colors.text, "0x%016lx\n", frame->r15);
    kprintf_color(colors.dim, "CS:  ");
    kprintf_color(colors.text, "0x%04lx              ", frame->cs);
    kprintf_color(colors.dim, "FLG: ");
    kprintf_color(colors.text, "0x%08lx\n", frame->rflags);
    kprintf_color(colors.dim, "--------------------------------------------------\n");

    debug_print_stack_trace();
    hcf();
}
