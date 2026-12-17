#pragma once

/* Clang provides stack allocation without a libc helper or a second stack. */
#define alloca(size) __builtin_alloca(size)
