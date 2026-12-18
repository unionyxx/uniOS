#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void *malloc(size_t size);
void free(void *ptr);
void *calloc(size_t nmemb, size_t size);
void *realloc(void *ptr, size_t size);
#ifdef __cplusplus
[[noreturn]] void abort(void);
#else
_Noreturn void abort(void);
#endif
void qsort(void *base, size_t nmemb, size_t size, int (*compare)(const void *, const void *));

void *bsearch(const void *key, const void *base, size_t nmemb, size_t size, int (*compare)(const void *, const void *));

int atoi(const char *str);
long atol(const char *str);
long long atoll(const char *str);
double atof(const char *str);
long strtol(const char *nptr, char **endptr, int base);
unsigned long strtoul(const char *nptr, char **endptr, int base);
long long strtoll(const char *nptr, char **endptr, int base);
unsigned long long strtoull(const char *nptr, char **endptr, int base);
double strtod(const char *nptr, char **endptr);

void srand(unsigned int seed);
int rand(void);

/* The environment: strings of the form name=value, inherited through
 * exec and fork. getenv returns NULL for an unknown name. putenv adopts
 * its string without copying it; the caller must keep it alive until the
 * entry is replaced or removed. Modifying functions return 0 or -1 with
 * errno set. */
char *getenv(const char *name);
int setenv(const char *name, const char *value, int overwrite);
int putenv(char *string);
int unsetenv(const char *name);
int clearenv(void);

int mkstemp(char *path_template);

#ifdef __cplusplus
}
#endif
