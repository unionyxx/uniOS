#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct __libc_jmpbuf
{
    uint64_t rbx;
    uint64_t rbp;
    uint64_t r12;
    uint64_t r13;
    uint64_t r14;
    uint64_t r15;
    uint64_t rsp;
    uint64_t rip;
};
typedef struct __libc_jmpbuf jmp_buf[1];

int setjmp(jmp_buf env) __attribute__((returns_twice));
#ifdef __cplusplus
[[noreturn]] void longjmp(jmp_buf env, int value);
#else
_Noreturn void longjmp(jmp_buf env, int value);
#endif

#ifdef __cplusplus
}
#endif
