#include "stdlib.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <uapi/syscalls.h>
#include <unistd.h>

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

void *malloc(size_t size)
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

void free(void *ptr)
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
    if (nmemb > (SIZE_MAX / size))
        return NULL;

    size_t total = nmemb * size;
    void *ptr = malloc(total);
    if (!ptr)
        return NULL;
    memset(ptr, 0, total);
    return ptr;
}

void *realloc(void *ptr, size_t size)
{
    if (!ptr)
        return malloc(size);
    if (size == 0) {
        free(ptr);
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
            void *moved = malloc(size);
            if (!moved)
                return NULL;
            memcpy(moved, ptr, size);
            free(ptr);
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

    void *new_ptr = malloc(size);
    if (!new_ptr)
        return NULL;
    memcpy(new_ptr, ptr, block->size);
    free(ptr);
    return new_ptr;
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

// environ starts out pointing into the initial stack, where the kernel
// placed it, which cannot grow or shrink. The first modifying call copies
// the pointer array onto the heap and appends there.
static size_t g_env_count;
static size_t g_env_capacity; // entries the owned array holds, terminator included

static bool env_names(const char *entry, const char *name, size_t name_len)
{
    return strncmp(entry, name, name_len) == 0 && entry[name_len] == '=';
}

char *getenv(const char *name)
{
    if (!environ || !name || !*name)
        return NULL;
    const size_t name_len = strlen(name);
    for (char **entry = environ; *entry; entry++) {
        if (env_names(*entry, name, name_len))
            return *entry + name_len + 1;
    }
    return NULL;
}

static int env_own(void)
{
    if (g_env_capacity != 0)
        return 0;
    size_t count = 0;
    while (environ && environ[count])
        count++;
    char **owned = malloc((count + 16) * sizeof(char *));
    if (!owned)
        return -1;
    for (size_t i = 0; i < count; i++)
        owned[i] = environ[i];
    owned[count] = NULL;
    g_env_count = count;
    g_env_capacity = count + 16;
    environ = owned;
    return 0;
}

static bool env_valid_name(const char *name)
{
    return name && *name && !strchr(name, '=');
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
    if (!env_valid_name(name)) {
        errno = EINVAL;
        return -1;
    }

    // An existing entry is replaced in place, in whichever array holds it.
    const size_t name_len = strlen(name);
    for (size_t i = 0; environ && environ[i]; i++) {
        if (!env_names(environ[i], name, name_len))
            continue;
        if (!overwrite)
            return 0;
        char *entry = env_join(name, value);
        if (!entry) {
            errno = ENOMEM;
            return -1;
        }
        environ[i] = entry;
        return 0;
    }

    // A new entry needs room in the owned array.
    if (env_own() != 0) {
        errno = ENOMEM;
        return -1;
    }
    if (g_env_count + 1 >= g_env_capacity) {
        char **grown = realloc(environ, g_env_capacity * 2 * sizeof(char *));
        if (!grown) {
            errno = ENOMEM;
            return -1;
        }
        environ = grown;
        g_env_capacity *= 2;
    }
    char *entry = env_join(name, value);
    if (!entry) {
        errno = ENOMEM;
        return -1;
    }
    environ[g_env_count++] = entry;
    environ[g_env_count] = NULL;
    return 0;
}

int unsetenv(const char *name)
{
    if (!env_valid_name(name)) {
        errno = EINVAL;
        return -1;
    }
    const size_t name_len = strlen(name);
    for (size_t i = 0; environ && environ[i]; i++) {
        if (!env_names(environ[i], name, name_len))
            continue;
        if (env_own() != 0) {
            errno = ENOMEM;
            return -1;
        }
        // The entries after it, terminator included, move down one slot.
        for (size_t j = i; j < g_env_count; j++)
            environ[j] = environ[j + 1];
        g_env_count--;
        return 0;
    }
    return 0; // an unknown name is not an error
}
