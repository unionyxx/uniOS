#pragma once

#include <stdbool.h>
#include <stddef.h>

// A native byte-oriented regular-expression matcher. The first ten offset
// pairs describe the whole match and capture groups 1 through 9. An unmatched
// group has both offsets set to SIZE_MAX.
typedef struct CuRegex CuRegex;

typedef struct
{
    size_t start;
    size_t end;
    size_t groups;
    size_t offsets[20];
} CuRegexMatch;

// NULL means an invalid expression; error then points at a static description.
CuRegex *cu_regex_compile(const char *pattern, bool extended, bool ignore_case, const char **error);
void cu_regex_free(CuRegex *regex);
bool cu_regex_search(const CuRegex *regex, const void *text, size_t length, size_t from, CuRegexMatch *match);
