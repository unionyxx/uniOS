#pragma once
#include <stdint.h>

/* LP64: Clang's freestanding intmax_t and uintmax_t are long. */
#define PRIdMAX "ld"
#define PRIiMAX "li"
#define PRIoMAX "lo"
#define PRIuMAX "lu"
#define PRIxMAX "lx"
#define PRIXMAX "lX"
