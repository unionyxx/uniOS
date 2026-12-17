#pragma once
#include <stdint.h>

/* Types for resource-limit users. No getrlimit/setrlimit implementation is
 * advertised; configure probes therefore leave those interfaces disabled. */
typedef uint64_t rlim_t;
struct rlimit
{
    rlim_t rlim_cur;
    rlim_t rlim_max;
};
