#include "stdlib.h"

#include <errno.h>
#include <float.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <uapi/syscalls.h>
#include <unistd.h>

#include "assert.h"
#include "stdio.h"

#define PAGE_SIZE 4096
#define ALLOC_ALIGNMENT 16
#define SMALL_REGION_SIZE (64 * 1024)
#define DEDICATED_THRESHOLD (32 * 1024)
#define MIN_SPLIT_SIZE 32
#define REGION_MAGIC 0x524547494f4e4d4dULL
#define BLOCK_MAGIC 0x424c4f434b4d4d31ULL

typedef struct AllocRegion AllocRegion;
typedef struct AllocBlock AllocBlock;

struct AllocBlock
{
    uint64_t magic;
    size_t size;
    int free;
    int _reserved;
    AllocBlock *prev;
    AllocBlock *next;
    AllocRegion *region;
};

struct AllocRegion
{
    uint64_t magic;
    size_t mapped_size;
    int dedicated;
    int _reserved;
    AllocRegion *prev;
    AllocRegion *next;
    AllocBlock *first;
};

static AllocRegion *g_regions = NULL;
static unsigned int g_rand_seed = 1;
static volatile int g_alloc_lock;
static volatile int g_env_lock;

static void alloc_lock(void)
{
    while (__sync_lock_test_and_set(&g_alloc_lock, 1)) {
    }
}

static void alloc_unlock(void)
{
    __sync_lock_release(&g_alloc_lock);
}

static void env_lock(void)
{
    while (__sync_lock_test_and_set(&g_env_lock, 1)) {
    }
}

static void env_unlock(void)
{
    __sync_lock_release(&g_env_lock);
}

void __libc_malloc_fork_child(void)
{
    g_alloc_lock = 0;
    g_env_lock = 0;
}

static size_t align_up(size_t value, size_t alignment)
{
    size_t mask = alignment - 1;
    if (value > (SIZE_MAX - mask))
        return 0;
    return (value + mask) & ~mask;
}

static size_t block_overhead(void)
{
    return sizeof(AllocRegion) + sizeof(AllocBlock);
}

static size_t region_capacity(size_t mapped_size)
{
    return mapped_size - sizeof(AllocRegion) - sizeof(AllocBlock);
}

static void region_link(AllocRegion *region)
{
    region->prev = NULL;
    region->next = g_regions;
    if (g_regions)
        g_regions->prev = region;
    g_regions = region;
}

static void region_unlink(AllocRegion *region)
{
    if (region->prev)
        region->prev->next = region->next;
    else
        g_regions = region->next;
    if (region->next)
        region->next->prev = region->prev;
}

static AllocRegion *region_create(size_t min_payload, int dedicated)
{
    size_t required = block_overhead();
    if (min_payload > SIZE_MAX - required)
        return NULL;
    required += min_payload;

    size_t mapped_size = dedicated ? required : SMALL_REGION_SIZE;
    if (mapped_size < required)
        mapped_size = required;
    mapped_size = align_up(mapped_size, PAGE_SIZE);
    if (mapped_size == 0 || mapped_size < block_overhead())
        return NULL;

    void *base = mmap(NULL, mapped_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
        return NULL;

    AllocRegion *region = (AllocRegion *)base;
    AllocBlock *block = (AllocBlock *)((uint8_t *)base + sizeof(AllocRegion));

    region->magic = REGION_MAGIC;
    region->mapped_size = mapped_size;
    region->dedicated = dedicated;
    region->first = block;
    region_link(region);

    block->magic = BLOCK_MAGIC;
    block->size = region_capacity(mapped_size);
    block->free = 1;
    block->prev = NULL;
    block->next = NULL;
    block->region = region;
    return region;
}

static AllocBlock *find_block(size_t size)
{
    for (AllocRegion *region = g_regions; region; region = region->next) {
        if (region->dedicated)
            continue;
        for (AllocBlock *block = region->first; block; block = block->next) {
            if (block->magic == BLOCK_MAGIC && block->free && block->size >= size)
                return block;
        }
    }
    return NULL;
}

static void split_block(AllocBlock *block, size_t size)
{
    if (!block || block->size < size)
        return;

    size_t remaining = block->size - size;
    if (remaining < sizeof(AllocBlock) + MIN_SPLIT_SIZE)
        return;

    AllocBlock *next = (AllocBlock *)((uint8_t *)(block + 1) + size);
    next->magic = BLOCK_MAGIC;
    next->size = remaining - sizeof(AllocBlock);
    next->free = 1;
    next->prev = block;
    next->next = block->next;
    next->region = block->region;
    if (next->next)
        next->next->prev = next;

    block->size = size;
    block->next = next;
}

static void try_coalesce_forward(AllocBlock *block)
{
    if (!block)
        return;
    while (block->next && block->next->free) {
        AllocBlock *next = block->next;
        uint8_t *expected = (uint8_t *)(block + 1) + block->size;
        if ((uint8_t *)next != expected)
            break;
        block->size += sizeof(AllocBlock) + next->size;
        block->next = next->next;
        if (block->next)
            block->next->prev = block;
    }
}

static AllocBlock *coalesce_block(AllocBlock *block)
{
    if (!block)
        return NULL;

    try_coalesce_forward(block);
    if (block->prev && block->prev->free) {
        block = block->prev;
        try_coalesce_forward(block);
    }
    return block;
}

static int region_is_completely_free(const AllocRegion *region)
{
    if (!region || !region->first)
        return 0;
    const AllocBlock *block = region->first;
    return block->free && block->prev == NULL && block->next == NULL &&
           block->size == region_capacity(region->mapped_size);
}

static void *malloc_locked(size_t size)
{
    if (size == 0)
        return NULL;

    size = align_up(size, ALLOC_ALIGNMENT);
    if (size == 0)
        return NULL;

    AllocBlock *block = find_block(size);
    if (!block) {
        int dedicated = (size >= DEDICATED_THRESHOLD) ? 1 : 0;
        AllocRegion *region = region_create(size, dedicated);
        if (!region)
            return NULL;
        block = region->first;
        if (dedicated) {
            block->free = 0;
            return (void *)(block + 1);
        }
    }

    split_block(block, size);
    block->free = 0;
    return (void *)(block + 1);
}

static void free_locked(void *ptr)
{
    if (!ptr)
        return;

    AllocBlock *block = ((AllocBlock *)ptr) - 1;
    if (block->magic != BLOCK_MAGIC || block->free)
        return;

    block->free = 1;
    block = coalesce_block(block);
    if (!block || !block->region || block->region->magic != REGION_MAGIC)
        return;

    AllocRegion *region = block->region;
    if (!region_is_completely_free(region))
        return;

    size_t mapped_size = region->mapped_size;
    region_unlink(region);
    munmap(region, mapped_size);
}

void *calloc(size_t nmemb, size_t size)
{
    if (nmemb == 0 || size == 0)
        return NULL;
    if (nmemb > (SIZE_MAX / size)) {
        errno = ENOMEM;
        return NULL;
    }

    size_t total = nmemb * size;
    void *ptr = malloc(total);
    if (!ptr)
        return NULL;
    memset(ptr, 0, total);
    return ptr;
}

static void *realloc_locked(void *ptr, size_t size)
{
    if (!ptr)
        return malloc_locked(size);
    if (size == 0) {
        free_locked(ptr);
        return NULL;
    }

    size = align_up(size, ALLOC_ALIGNMENT);
    if (size == 0)
        return NULL;

    AllocBlock *block = ((AllocBlock *)ptr) - 1;
    if (block->magic != BLOCK_MAGIC)
        return NULL;

    if (block->size >= size) {
        if (block->region && block->region->dedicated && (block->size - size) >= DEDICATED_THRESHOLD) {
            void *moved = malloc_locked(size);
            if (!moved)
                return NULL;
            memcpy(moved, ptr, size);
            free_locked(ptr);
            return moved;
        }
        split_block(block, size);
        return ptr;
    }

    if (block->next && block->next->free) {
        uint8_t *expected = (uint8_t *)(block + 1) + block->size;
        if ((uint8_t *)block->next == expected) {
            size_t combined = block->size + sizeof(AllocBlock) + block->next->size;
            if (combined >= size) {
                try_coalesce_forward(block);
                split_block(block, size);
                block->free = 0;
                return ptr;
            }
        }
    }

    void *new_ptr = malloc_locked(size);
    if (!new_ptr)
        return NULL;
    memcpy(new_ptr, ptr, block->size);
    free_locked(ptr);
    return new_ptr;
}

void *malloc(size_t size)
{
    alloc_lock();
    void *result = malloc_locked(size);
    alloc_unlock();
    if (!result && size != 0)
        errno = ENOMEM;
    return result;
}

void free(void *ptr)
{
    alloc_lock();
    free_locked(ptr);
    alloc_unlock();
}

void *realloc(void *ptr, size_t size)
{
    alloc_lock();
    void *result = realloc_locked(ptr, size);
    alloc_unlock();
    if (!result && size != 0)
        errno = ENOMEM;
    return result;
}

static void qsort_swap(unsigned char *a, unsigned char *b, size_t size)
{
    for (size_t i = 0; i < size; i++) {
        const unsigned char temporary = a[i];
        a[i] = b[i];
        b[i] = temporary;
    }
}

static void qsort_sift_down(unsigned char *base, size_t root, size_t count, size_t size,
                            int (*compare)(const void *, const void *))
{
    while (root < count / 2) {
        size_t child = root * 2 + 1;
        if (child + 1 < count && compare(base + child * size, base + (child + 1) * size) < 0)
            child++;
        if (compare(base + root * size, base + child * size) >= 0)
            return;
        qsort_swap(base + root * size, base + child * size, size);
        root = child;
    }
}

void qsort(void *base, size_t nmemb, size_t size, int (*compare)(const void *, const void *))
{
    if (nmemb < 2 || size == 0)
        return;
    unsigned char *bytes = base;
    for (size_t start = nmemb / 2; start > 0; start--)
        qsort_sift_down(bytes, start - 1, nmemb, size, compare);
    for (size_t end = nmemb; end > 1; end--) {
        qsort_swap(bytes, bytes + (end - 1) * size, size);
        qsort_sift_down(bytes, 0, end - 1, size, compare);
    }
}

void *bsearch(const void *key, const void *base, size_t nmemb, size_t size, int (*compare)(const void *, const void *))
{
    size_t low = 0;
    size_t high = nmemb;
    const unsigned char *bytes = base;
    while (low < high) {
        const size_t middle = low + (high - low) / 2;
        const void *element = bytes + middle * size;
        const int order = compare(key, element);
        if (order < 0)
            high = middle;
        else if (order > 0)
            low = middle + 1;
        else
            return (void *)element;
    }
    return NULL;
}

typedef struct NumScan
{
    const char *end;
    uint64_t value;
    bool negative;
    bool any;
    bool overflow;
} NumScan;

static int num_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static int num_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z')
        return c - 'A' + 10;
    return -1;
}

static NumScan num_scan(const char *nptr, int base, uint64_t limit)
{
    NumScan out = {.end = nptr, .value = 0, .negative = false, .any = false, .overflow = false};
    if (!nptr)
        return out;
    const char *s = nptr;
    while (num_space(*s))
        s++;
    if (*s == '+' || *s == '-') {
        out.negative = *s == '-';
        s++;
    }
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X') && num_digit(s[2]) >= 0 &&
        num_digit(s[2]) < 16) {
        base = 16;
        s += 2;
    } else if (base == 0) {
        base = s[0] == '0' ? 8 : 10;
    }

    uint64_t acc = 0;
    for (;; s++) {
        const int digit = num_digit(*s);
        if (digit < 0 || digit >= base)
            break;
        out.any = true;
        const uint64_t ubase = (uint64_t)base;
        const uint64_t udigit = (uint64_t)digit;
        if (acc > limit / ubase || acc * ubase > limit - udigit)
            out.overflow = true;
        else
            acc = acc * ubase + udigit;
    }
    out.end = out.any ? s : nptr;
    out.value = out.overflow ? limit : acc;
    return out;
}

static bool num_base_valid(int base, const char *nptr, char **endptr)
{
    if (base == 0 || (base >= 2 && base <= 36))
        return true;
    if (endptr)
        *endptr = (char *)nptr;
    errno = EINVAL;
    return false;
}

unsigned long strtoul(const char *nptr, char **endptr, int base)
{
    if (!num_base_valid(base, nptr, endptr))
        return 0;
    const NumScan scan = num_scan(nptr, base, UINT64_MAX);
    if (endptr)
        *endptr = (char *)scan.end;
    if (scan.overflow) {
        errno = ERANGE;
        return (unsigned long)-1;
    }
    return scan.negative ? (unsigned long)(0 - scan.value) : (unsigned long)scan.value;
}

static bool num_is_negative(const char *nptr)
{
    if (!nptr)
        return false;
    while (num_space(*nptr))
        nptr++;
    return *nptr == '-';
}

long strtol(const char *nptr, char **endptr, int base)
{
    if (!num_base_valid(base, nptr, endptr))
        return 0;
    const bool negative = num_is_negative(nptr);
    const uint64_t limit = negative ? (uint64_t)INT64_MAX + 1ULL : (uint64_t)INT64_MAX;
    const NumScan scan = num_scan(nptr, base, limit);
    if (endptr)
        *endptr = (char *)scan.end;
    if (scan.overflow) {
        errno = ERANGE;
        return negative ? INT64_MIN : INT64_MAX;
    }
    if (negative)
        return scan.value == (uint64_t)INT64_MAX + 1ULL ? INT64_MIN : -(int64_t)scan.value;
    return (long)scan.value;
}

long long strtoll(const char *nptr, char **endptr, int base)
{
    return (long long)strtol(nptr, endptr, base);
}

unsigned long long strtoull(const char *nptr, char **endptr, int base)
{
    return (unsigned long long)strtoul(nptr, endptr, base);
}

static int strtod_space(char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

static char strtod_lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
}

static bool strtod_word(const char *text, const char *word)
{
    while (*word) {
        if (strtod_lower(*text++) != *word++)
            return false;
    }
    return true;
}

static long double strtod_power10(unsigned int exponent)
{
    long double result = 1.0L;
    long double factor = 10.0L;
    while (exponent) {
        if (exponent & 1u)
            result *= factor;
        exponent >>= 1;
        if (exponent)
            factor *= factor;
    }
    return result;
}

double strtod(const char *nptr, char **endptr)
{
    if (!nptr)
        return 0.0;
    const char *cursor = nptr;
    while (strtod_space(*cursor))
        cursor++;
    bool negative = false;
    if (*cursor == '+' || *cursor == '-') {
        negative = *cursor == '-';
        cursor++;
    }

    if (strtod_word(cursor, "inf")) {
        cursor += 3;
        if (strtod_word(cursor, "inity"))
            cursor += 5;
        if (endptr)
            *endptr = (char *)cursor;
        const double value = __builtin_inf();
        return negative ? -value : value;
    }
    if (strtod_word(cursor, "nan")) {
        cursor += 3;
        if (*cursor == '(') {
            const char *payload = cursor + 1;
            while ((*payload >= 'a' && *payload <= 'z') || (*payload >= 'A' && *payload <= 'Z') ||
                   (*payload >= '0' && *payload <= '9') || *payload == '_')
                payload++;
            if (*payload == ')')
                cursor = payload + 1;
        }
        if (endptr)
            *endptr = (char *)cursor;
        const double value = __builtin_nan("");
        return negative ? -value : value;
    }

    long double mantissa = 0.0L;
    int decimal_exponent = 0;
    bool any = false;
    while (*cursor >= '0' && *cursor <= '9') {
        any = true;
        if (mantissa < 1000000000000000000.0L)
            mantissa = mantissa * 10.0L + (long double)(*cursor - '0');
        else
            decimal_exponent++;
        cursor++;
    }
    if (*cursor == '.') {
        cursor++;
        while (*cursor >= '0' && *cursor <= '9') {
            any = true;
            if (mantissa < 1000000000000000000.0L) {
                mantissa = mantissa * 10.0L + (long double)(*cursor - '0');
                decimal_exponent--;
            }
            cursor++;
        }
    }
    if (!any) {
        if (endptr)
            *endptr = (char *)nptr;
        return 0.0;
    }

    if (*cursor == 'e' || *cursor == 'E') {
        const char *marker = cursor + 1;
        bool exponent_negative = false;
        if (*marker == '+' || *marker == '-') {
            exponent_negative = *marker == '-';
            marker++;
        }
        if (*marker >= '0' && *marker <= '9') {
            unsigned int explicit_exponent = 0;
            while (*marker >= '0' && *marker <= '9') {
                if (explicit_exponent < 10000)
                    explicit_exponent = explicit_exponent * 10u + (unsigned int)(*marker - '0');
                if (explicit_exponent > 10000)
                    explicit_exponent = 10000;
                marker++;
            }
            decimal_exponent += exponent_negative ? -(int)explicit_exponent : (int)explicit_exponent;
            cursor = marker;
        }
    }
    if (endptr)
        *endptr = (char *)cursor;

    long double value = mantissa;
    if (decimal_exponent > 0)
        value *= strtod_power10((unsigned int)decimal_exponent);
    else if (decimal_exponent < 0)
        value /= strtod_power10((unsigned int)-decimal_exponent);
    if (negative)
        value = -value;
    const double converted = (double)value;
    const double magnitude = converted < 0.0 ? -converted : converted;
    if (mantissa != 0.0L &&
        (magnitude == __builtin_inf() || magnitude == 0.0 || (magnitude < DBL_MIN && magnitude != __builtin_inf())))
        errno = ERANGE;
    return converted;
}

double atof(const char *str)
{
    return strtod(str, NULL);
}

long atol(const char *str)
{
    return strtol(str, NULL, 10);
}

long long atoll(const char *str)
{
    return strtoll(str, NULL, 10);
}

int atoi(const char *str)
{
    const long value = strtol(str, NULL, 10);
    if (value > 2147483647L)
        return 2147483647;
    if (value < (-2147483647L - 1L))
        return (-2147483647 - 1);
    return (int)value;
}

_Noreturn void __assert_fail(const char *assertion, const char *file, unsigned int line, const char *function)
{
    fprintf(stderr, "%s:%u: %s: Assertion `%s' failed.\n", file, line, function, assertion);
    abort();
}

void srand(unsigned int seed)
{
    g_rand_seed = seed;
}

int rand(void)
{
    g_rand_seed = g_rand_seed * 1103515245 + 12345;
    return (int)((g_rand_seed / 65536) % 32768);
}

// ---- Environment ---------------------------------------------------------------

// environ starts out pointing into the initial stack, where the kernel placed
// borrowed strings. The first modifying call deep-copies the array and its
// entries. putenv adds borrowed strings, so each entry has its own ownership
// flag; only strings allocated by setenv or env_own may be freed here.
static size_t g_env_count;
static size_t g_env_capacity; // entries the owned array holds, terminator included
static unsigned char *g_env_owned;

static bool env_names(const char *entry, const char *name, size_t name_len)
{
    return strncmp(entry, name, name_len) == 0 && entry[name_len] == '=';
}

static char *getenv_locked(const char *name)
{
    if (!environ)
        return NULL;
    const size_t name_len = strlen(name);
    for (char **entry = environ; *entry; entry++) {
        if (env_names(*entry, name, name_len))
            return *entry + name_len + 1;
    }
    return NULL;
}

char *getenv(const char *name)
{
    if (!name || !*name)
        return NULL;
    env_lock();
    char *value = getenv_locked(name);
    env_unlock();
    return value;
}

static int env_own(void)
{
    if (g_env_capacity != 0)
        return 0;
    size_t count = 0;
    while (environ && environ[count])
        count++;
    if (count > SIZE_MAX / sizeof(char *) - 16) {
        errno = ENOMEM;
        return -1;
    }
    const size_t capacity = count + 16;
    char **owned = malloc(capacity * sizeof(char *));
    if (!owned)
        return -1;
    unsigned char *owned_flags = malloc(capacity);
    if (!owned_flags) {
        free(owned);
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        const size_t length = strlen(environ[i]) + 1;
        owned[i] = malloc(length);
        if (!owned[i]) {
            for (size_t j = 0; j < i; j++)
                free(owned[j]);
            free(owned_flags);
            free(owned);
            return -1;
        }
        memcpy(owned[i], environ[i], length);
        owned_flags[i] = 1;
    }
    owned[count] = NULL;
    owned_flags[count] = 0;
    g_env_count = count;
    g_env_capacity = capacity;
    g_env_owned = owned_flags;
    environ = owned;
    return 0;
}

static bool env_valid_name(const char *name)
{
    return name && *name && !strchr(name, '=');
}

static void env_release(size_t index)
{
    if (g_env_owned[index])
        free(environ[index]);
}

// Make room for one more entry and the null terminator.
static int env_grow(void)
{
    if (g_env_count + 1 < g_env_capacity)
        return 0;
    if (g_env_capacity > SIZE_MAX / (2 * sizeof(char *))) {
        errno = ENOMEM;
        return -1;
    }
    const size_t capacity = g_env_capacity * 2;
    char **grown = realloc(environ, capacity * sizeof(char *));
    if (!grown)
        return -1;
    environ = grown;
    unsigned char *grown_flags = realloc(g_env_owned, capacity);
    if (!grown_flags)
        return -1;
    g_env_owned = grown_flags;
    g_env_capacity = capacity;
    return 0;
}

// A fresh "name=value" string.
static char *env_join(const char *name, const char *value)
{
    const size_t name_len = strlen(name);
    char *entry = malloc(name_len + 1 + strlen(value) + 1);
    if (!entry)
        return NULL;
    memcpy(entry, name, name_len);
    entry[name_len] = '=';
    strcpy(entry + name_len + 1, value);
    return entry;
}

int setenv(const char *name, const char *value, int overwrite)
{
    if (!env_valid_name(name) || !value) {
        errno = EINVAL;
        return -1;
    }

    env_lock();
    if (!overwrite && getenv_locked(name)) {
        env_unlock();
        return 0;
    }
    if (env_own() != 0) {
        env_unlock();
        errno = ENOMEM;
        return -1;
    }

    const size_t name_len = strlen(name);
    for (size_t i = 0; i < g_env_count; i++) {
        if (!env_names(environ[i], name, name_len))
            continue;
        if (!overwrite) {
            env_unlock();
            return 0;
        }
        char *entry = env_join(name, value);
        if (!entry) {
            env_unlock();
            errno = ENOMEM;
            return -1;
        }
        env_release(i);
        environ[i] = entry;
        g_env_owned[i] = 1;
        env_unlock();
        return 0;
    }

    if (env_grow() != 0) {
        env_unlock();
        errno = ENOMEM;
        return -1;
    }
    char *entry = env_join(name, value);
    if (!entry) {
        env_unlock();
        errno = ENOMEM;
        return -1;
    }
    environ[g_env_count] = entry;
    g_env_owned[g_env_count++] = 1;
    environ[g_env_count] = NULL;
    g_env_owned[g_env_count] = 0;
    env_unlock();
    return 0;
}

int putenv(char *string)
{
    if (!string || !*string) {
        errno = EINVAL;
        return -1;
    }
    const char *equals = strchr(string, '=');
    if (!equals)
        return unsetenv(string);
    if (equals == string) {
        errno = EINVAL;
        return -1;
    }
    const size_t name_len = (size_t)(equals - string);

    env_lock();
    if (env_own() != 0) {
        env_unlock();
        errno = ENOMEM;
        return -1;
    }
    for (size_t i = 0; i < g_env_count; i++) {
        if (!env_names(environ[i], string, name_len))
            continue;
        // The pointer putenv supplies stays owned by the caller.
        if (environ[i] != string) {
            env_release(i);
            environ[i] = string;
            g_env_owned[i] = 0;
        }
        env_unlock();
        return 0;
    }
    if (env_grow() != 0) {
        env_unlock();
        errno = ENOMEM;
        return -1;
    }
    environ[g_env_count] = string;
    g_env_owned[g_env_count++] = 0;
    environ[g_env_count] = NULL;
    g_env_owned[g_env_count] = 0;
    env_unlock();
    return 0;
}

int clearenv(void)
{
    env_lock();
    char **empty = malloc(sizeof(char *));
    if (!empty) {
        env_unlock();
        errno = ENOMEM;
        return -1;
    }
    unsigned char *empty_owned = malloc(1);
    if (!empty_owned) {
        free(empty);
        env_unlock();
        errno = ENOMEM;
        return -1;
    }
    empty[0] = NULL;
    empty_owned[0] = 0;
    if (g_env_capacity) {
        for (size_t i = 0; i < g_env_count; i++)
            env_release(i);
        free(g_env_owned);
        free(environ);
    }
    environ = empty;
    g_env_owned = empty_owned;
    g_env_count = 0;
    g_env_capacity = 1;
    env_unlock();
    return 0;
}

int unsetenv(const char *name)
{
    if (!env_valid_name(name)) {
        errno = EINVAL;
        return -1;
    }
    env_lock();
    const size_t name_len = strlen(name);
    for (size_t i = 0; environ && environ[i]; i++) {
        if (!env_names(environ[i], name, name_len))
            continue;
        if (env_own() != 0) {
            env_unlock();
            errno = ENOMEM;
            return -1;
        }
        env_release(i);
        // The entries after it, terminator included, move down one slot.
        for (size_t j = i; j < g_env_count; j++) {
            environ[j] = environ[j + 1];
            g_env_owned[j] = g_env_owned[j + 1];
        }
        g_env_count--;
        env_unlock();
        return 0;
    }
    env_unlock();
    return 0; // an unknown name is not an error
}
