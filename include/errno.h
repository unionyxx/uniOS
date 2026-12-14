#pragma once
#include <uapi/errno.h>

#ifdef __cplusplus
extern "C" {
#endif

// Address of the calling thread's errno. Functions report failure with a -1
// return and the error code here.
int *__errno_location(void);

#define errno (*__errno_location())

#ifdef __cplusplus
}
#endif
