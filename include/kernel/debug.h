#pragma once
#include <boot/boot_info.h>
#include <stdint.h>

enum class LogLevel
{
    Trace = 0,
    Info,
    Notice,
    Warn,
    Error,
    Fatal
};

enum class LogModule : uint32_t
{
    Kernel = (1 << 0),
    Sched = (1 << 1),
    Mem = (1 << 2),
    Net = (1 << 3),
    Fs = (1 << 4),
    Driver = (1 << 5),
    Usb = (1 << 6),
    Gfx = (1 << 7),
    Boot = (1 << 8),
    Hw = (1 << 9),
    Audio = (1 << 10),
    Storage = (1 << 11),
    Pci = (1 << 12),
    All = 0xFFFF
};

extern LogLevel g_log_min_level;
extern uint32_t g_log_module_mask;
extern bool g_boot_quiet;
extern bool g_boot_framebuffer_logging;
extern bool g_boot_user_stdout_to_framebuffer;

void debug_init(const BootFramebuffer *fb);
void kprintf(const char *fmt, ...);
void kprintf_color(uint32_t color, const char *fmt, ...);
void klog(LogModule mod, LogLevel level, const char *fmt, ...);

#ifdef DEBUG
#define KLOG(mod, lvl, fmt, ...)                                                                                       \
    do {                                                                                                               \
        klog(mod, lvl, fmt __VA_OPT__(, ) __VA_ARGS__);                                                                \
    } while (0)
#else
#define KLOG(mod, lvl, fmt, ...)                                                                                       \
    do {                                                                                                               \
        if (lvl >= LogLevel::Notice)                                                                                   \
            klog(mod, lvl, fmt __VA_OPT__(, ) __VA_ARGS__);                                                            \
    } while (0)
#endif

#define BOOT_LOG(fmt, ...) klog(LogModule::Boot, LogLevel::Info, fmt __VA_OPT__(, ) __VA_ARGS__)
#define BOOT_WARN(fmt, ...) klog(LogModule::Boot, LogLevel::Warn, fmt __VA_OPT__(, ) __VA_ARGS__)
#define BOOT_ERROR(fmt, ...) klog(LogModule::Boot, LogLevel::Error, fmt __VA_OPT__(, ) __VA_ARGS__)

#define ASSERT(condition)                                                                                              \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            extern void panic_with_details(const char *message, const char *file, int line, const char *func);         \
            panic_with_details("assertion failed: " #condition, __FILE__, __LINE__, __func__);                         \
        }                                                                                                              \
    } while (0)

#define STATIC_ASSERT(condition, message) static_assert(condition, message)

#ifdef DEBUG
void debug_hexdump(const void *addr, uint64_t size);
#else
#define debug_hexdump(addr, size) ((void)0)
#endif

void debug_print_stack_trace();

struct Spinlock;
extern Spinlock g_debug_lock;

