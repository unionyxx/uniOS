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

unsigned long strtoul(const char *nptr, char **endptr, int base)
{
    const char *s = nptr ? nptr : "";
    while (*s == ' ' || *s == '\t')
        s++;
    int sign = 1;
    if (*s == '-') {
        sign = -1;
        s++;
    } else if (*s == '+') {
        s++;
    }
    if (base == 0) {
        if (*s == '0') {
            if (s[1] == 'x' || s[1] == 'X') {
                base = 16;
                s += 2;
            } else {
                base = 8;
                s++;
            }
        } else {
            base = 10;
        }
    } else if (base == 16 && *s == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    if (base < 2 || base > 36)
        base = 10;

    const unsigned long ul_max = (unsigned long)-1;
    const unsigned long cutoff = ul_max / (unsigned long)base;
    unsigned long acc = 0;
    int any = 0;
    for (; *s; s++) {
        int d;
        if (*s >= '0' && *s <= '9')
            d = *s - '0';
        else if (*s >= 'a' && *s <= 'z')
            d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'Z')
            d = *s - 'A' + 10;
        else
            break;
        if (d >= base)
            break;
        // Saturate instead of wrapping on overflow.
        if (acc > cutoff || acc * (unsigned long)base > ul_max - (unsigned long)d)
            acc = ul_max;
        else
            acc = acc * (unsigned long)base + (unsigned long)d;
        any = 1;
    }
    if (endptr)
        *endptr = (char *)(any ? s : (nptr ? nptr : ""));
    return sign < 0 ? (unsigned long)(-(long)acc) : acc;
}

int atoi(const char *str)
{
    const char *s = str ? str : "";
    while (*s == ' ' || *s == '\t')
        s++;
    int sign = 1;
    if (*s == '-') {
        sign = -1;
        s++;
    } else if (*s == '+') {
        s++;
    }
    long res = 0;
    for (; *s >= '0' && *s <= '9'; s++) {
        res = res * 10 + (*s - '0');
        // Clamp to the int range; res stays within long because it is clamped
        // every iteration (the multiply cannot overflow a 64-bit long).
        if (res > 2147483647L) {
            res = 2147483647L;
            break;
        }
    }
    return sign < 0 ? (int)-res : (int)res;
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
