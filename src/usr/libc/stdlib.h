#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void *malloc(size_t size);
void free(void *ptr);
void *calloc(size_t nmemb, size_t size);
void *realloc(void *ptr, size_t size);

int atoi(const char *str);
unsigned long strtoul(const char *nptr, char **endptr, int base);

void srand(unsigned int seed);
int rand(void);

/* The environment: strings of the form name=value, inherited through
 * exec and fork. getenv returns NULL for an unknown name; setenv and
 * unsetenv return 0 or -1 with errno set. */
char *getenv(const char *name);
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);

#ifdef __cplusplus
}
#endif
