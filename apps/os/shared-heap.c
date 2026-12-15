#include "FreeRTOS.h"
#include "task.h"
#include "application.h"
#include "umem.h"
#include <stddef.h>
#include <stdint.h>

struct span;
struct block {
    _Alignas(max_align_t) struct span *span;
    struct block *previous, *next;
    size_t bytes;
    int free;
};
struct span {
    struct span *next;
    struct block first;
};
static struct span *spans;
/* Bytes in allocated blocks, under the critical section that guards the block lists: a long run's leak check reads it
 * (apps/os/pools.c), because a leaked block inside a span the heap keeps shows in no ledger count. */
static size_t in_use;
size_t os_heap_in_use(void)
{
    taskENTER_CRITICAL();
    const size_t bytes = in_use;
    taskEXIT_CRITICAL();
    return bytes;
}

static void *take(struct block *block, size_t bytes)
{
    const size_t rest = block->bytes - bytes;
    if (rest >= sizeof(*block) + _Alignof(max_align_t)) {
        struct block *next = (void *)((unsigned char *)(block + 1) + bytes);
        *next = (struct block){block->span, block, block->next, rest - sizeof(*block), 1};
        if (next->next) next->next->previous = next;
        block->next = next;
        block->bytes = bytes;
    }
    block->free = 0;
    return block + 1;
}

void *pvPortMalloc(size_t bytes)
{
    const size_t alignment = _Alignof(max_align_t);
    if (!bytes || bytes > SIZE_MAX - sizeof(struct span) - UMEM_PAGE - alignment) return NULL;
    bytes = (bytes + alignment - 1) & ~(alignment - 1);
    taskENTER_CRITICAL();
    for (struct span *s = spans; s; s = s->next)
        for (struct block *b = &s->first; b; b = b->next)
            if (b->free && b->bytes >= bytes) {
                void *result = take(b, bytes);
                in_use += b->bytes;
                taskEXIT_CRITICAL();
                return result;
            }
    taskEXIT_CRITICAL();

    /* A new span is private until linked. Page operations may wait for EL1. */
    const size_t length = (sizeof(struct span) + bytes + UMEM_PAGE - 1) & ~(UMEM_PAGE - 1);
    struct span *s = os_memory_shared_acquire(length);
    if (!s) return NULL;
    s->first = (struct block){.span = s, .bytes = length - sizeof(*s)};
    void *result = take(&s->first, bytes);
    taskENTER_CRITICAL();
    s->next = spans;
    spans = s;
    in_use += s->first.bytes;
    taskEXIT_CRITICAL();
    return result;
}

static void join_next(struct block *block)
{
    struct block *next = block->next;
    block->bytes += sizeof(*block) + next->bytes;
    block->next = next->next;
    if (block->next) block->next->previous = block;
}

void vPortFree(void *pointer)
{
    if (!pointer) return;
    struct block *block = (struct block *)pointer - 1;
    struct span *span = block->span;
    taskENTER_CRITICAL();
    in_use -= block->bytes;
    block->free = 1;
    if (block->next && block->next->free) join_next(block);
    if (block->previous && block->previous->free) join_next(block->previous);
    const int empty = span->first.free && !span->first.next;
    if (empty) {
        struct span **link = &spans;
        while (*link != span) link = &(*link)->next;
        *link = span->next;
    }
    taskEXIT_CRITICAL();
    if (empty) os_memory_shared_release(span);
}
