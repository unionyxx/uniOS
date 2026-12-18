#ifdef __cplusplus
extern "C" {
[[noreturn]] void __assert_fail(const char *assertion, const char *file, unsigned int line, const char *function);
}
#else
_Noreturn void __assert_fail(const char *assertion, const char *file, unsigned int line, const char *function);
#endif

#undef assert
#ifdef NDEBUG
#define assert(expression) ((void)0)
#else
#define assert(expression) ((expression) ? (void)0 : __assert_fail(#expression, __FILE__, __LINE__, __func__))
#endif
