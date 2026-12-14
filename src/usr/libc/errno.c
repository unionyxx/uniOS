#include <errno.h>

// Per-thread errno: the static TLS block the kernel gives every thread keeps
// this private, so a thread never sees another thread's error code.
static __thread int tls_errno;

int *__errno_location(void)
{
    return &tls_errno;
}
