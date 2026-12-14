#pragma once
#include <uapi/auxv.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Value of the auxiliary vector entry `type` for the running program, or 0
 * when it has no such entry. */
unsigned long getauxval(unsigned long type);

#ifdef __cplusplus
}
#endif
