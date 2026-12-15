#include <kernel/ktest.h>

extern "C" KTestCase __ktests_start[];
extern "C" KTestCase __ktests_end[];

static const char *g_current_test_name = nullptr;
static bool g_current_test_failed = false;

bool ktest_verbose_enabled()
{
#ifdef DEBUG
    return false;
#else
    return false;
#endif
}

void ktest_record_failure(const char *condition, const char *file, int line)
{
    g_current_test_failed = true;
    KLOG(LogModule::Kernel, LogLevel::Error, "ktest failure: %s failed: %s (%s:%d)",
         g_current_test_name ? g_current_test_name : "<unknown>", condition, file, line);
}

void ktest_run_all()
{
    int passed = 0;
    int total = 0;

    KLOG(LogModule::Kernel, LogLevel::Info, "ktest suite started");

    const uintptr_t start_addr = reinterpret_cast<uintptr_t>(__ktests_start);
    const uintptr_t end_addr = reinterpret_cast<uintptr_t>(__ktests_end);
    for (KTestCase *test = reinterpret_cast<KTestCase *>(start_addr); reinterpret_cast<uintptr_t>(test) < end_addr;
         test++) {
        if (!test->name || !test->func)
            continue;
        total++;
        g_current_test_name = test->name;
        g_current_test_failed = false;
        if (ktest_verbose_enabled())
            KLOG(LogModule::Kernel, LogLevel::Trace, "ktest %s started", test->name);
        test->func();
        if (g_current_test_failed)
            continue;

        passed++;
        if (ktest_verbose_enabled())
            KLOG(LogModule::Kernel, LogLevel::Trace, "ktest %s passed", test->name);
    }

    g_current_test_name = nullptr;
    g_current_test_failed = false;

    if (total == 0) {
        KLOG(LogModule::Kernel, LogLevel::Warn, "ktest suite empty");
        return;
    }

    if (passed == total)
        KLOG(LogModule::Kernel, LogLevel::Info, "ktest suite passed (%d/%d)", passed, total);
    else
        KLOG(LogModule::Kernel, LogLevel::Error, "ktest suite failed (%d/%d passed, %d failed)", passed, total,
             total - passed);
}
