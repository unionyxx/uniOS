#pragma once
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The kernel answers a failed call with the negated errno; the libc API
// answers -1 and leaves the code in errno. Pointer-returning calls map the
// same range onto their failure sentinel.

static inline int ret_int(int64_t r)
{
    if (r < 0) {
        errno = (int)-r;
        return -1;
    }
    return (int)r;
}

static inline int64_t ret_i64(int64_t r)
{
    if (r < 0) {
        errno = (int)-r;
        return -1;
    }
    return r;
}

// True when a raw syscall result is the kernel's -errno.
static inline bool is_err(uint64_t r)
{
    return (int64_t)r < 0 && (int64_t)r >= -4095;
}

#ifdef __cplusplus
}
#endif
