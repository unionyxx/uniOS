#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define TERM_INPUT_CAPACITY 8192u

typedef struct
{
    uint8_t bytes[TERM_INPUT_CAPACITY];
    size_t head;
    size_t tail;
} TermInputQueue;

static inline size_t term_input_count(const TermInputQueue *queue)
{
    return queue->tail >= queue->head ? queue->tail - queue->head : TERM_INPUT_CAPACITY - queue->head + queue->tail;
}

// The readable bytes before the array ends. A write larger than this would
// continue into unrelated memory instead of wrapping to bytes[0].
static inline size_t term_input_contiguous(const TermInputQueue *queue)
{
    const size_t count = term_input_count(queue);
    const size_t until_end = TERM_INPUT_CAPACITY - queue->head;
    return count < until_end ? count : until_end;
}

static inline void term_input_advance(TermInputQueue *queue, size_t size)
{
    queue->head = (queue->head + size) % TERM_INPUT_CAPACITY;
    if (queue->head == queue->tail)
        queue->head = queue->tail = 0;
}

static inline bool term_input_write(TermInputQueue *queue, const void *data, size_t size)
{
    if (size > TERM_INPUT_CAPACITY - term_input_count(queue))
        return false;
    const uint8_t *bytes = (const uint8_t *)data;
    while (size != 0) {
        size_t chunk = TERM_INPUT_CAPACITY - queue->tail;
        if (chunk > size)
            chunk = size;
        memcpy(queue->bytes + queue->tail, bytes, chunk);
        queue->tail = (queue->tail + chunk) % TERM_INPUT_CAPACITY;
        bytes += chunk;
        size -= chunk;
    }
    return true;
}
