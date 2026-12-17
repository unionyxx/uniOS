#pragma once
#include <sys/types.h>
#include <uapi/time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Process and waited-child CPU time in CLK_TCK units. The return value is
 * elapsed monotonic time in the same units, or (clock_t)-1 with errno set. */
clock_t times(struct tms *buffer);

#ifdef __cplusplus
}
#endif
