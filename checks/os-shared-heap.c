#include "FreeRTOS.h"
#include "application.h"
#include "umem.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The first host page holds the model's lease record. The heap only sees
 * the following, page-aligned span, as it would with the board ledger. */
struct lease {
    struct lease *next;
    size_t pages;
};
static struct lease *leases;
static size_t page_budget = SIZE_MAX, pages_held;
static unsigned critical, acquires, releases;

void shared_heap_check_enter(void)
{
    assert(!critical);
    critical = 1;
}

void shared_heap_check_exit(void)
{
    assert(critical);
    critical = 0;
}

void *os_memory_shared_acquire(size_t bytes)
{
    assert(!critical && bytes && bytes % UMEM_PAGE == 0);
    ++acquires;
    const size_t pages = bytes / UMEM_PAGE;
    if (pages > page_budget - pages_held || bytes > SIZE_MAX - UMEM_PAGE) return NULL;
    struct lease *lease = aligned_alloc(UMEM_PAGE, bytes + UMEM_PAGE);
    assert(lease);
    *lease = (struct lease){leases, pages};
    leases = lease;
    pages_held += pages;
    return (unsigned char *)lease + UMEM_PAGE;
}

void os_memory_shared_release(void *base)
{
    assert(!critical && base && (uintptr_t)base % UMEM_PAGE == 0);
    struct lease **link = &leases;
    while (*link && (unsigned char *)*link + UMEM_PAGE != base) link = &(*link)->next;
    assert(*link);
    struct lease *lease = *link;
    *link = lease->next;
    pages_held -= lease->pages;
    ++releases;
    free(lease);
}

size_t os_heap_in_use(void);
/* The heap's in-use count (apps/os/pools.c reads it for the leak check) is the allocated blocks' bytes: at least what was
 * asked for, rounded to the alignment, and none once every block is free. */
static size_t asked;
static void counted(void)
{
    assert(os_heap_in_use() >= asked && (asked || !os_heap_in_use()));
}

static unsigned char *allocate(size_t bytes, unsigned char value)
{
    unsigned char *p = pvPortMalloc(bytes);
    assert(p && (uintptr_t)p % _Alignof(max_align_t) == 0);
    asked += (bytes + _Alignof(max_align_t) - 1) & ~(_Alignof(max_align_t) - 1);
    counted();
    return memset(p, value, bytes);
}

static void release(void *p, size_t bytes)
{
    vPortFree(p);
    asked -= (bytes + _Alignof(max_align_t) - 1) & ~(_Alignof(max_align_t) - 1);
    counted();
}

static void verify(const unsigned char *p, size_t bytes, unsigned char value)
{
    for (size_t i = 0; i < bytes; ++i) assert(p[i] == value);
}

static void reuse(void)
{
    /* The remaining tail is too short for the replacement. Only the two
     * adjacent freed blocks can supply it without another lease. */
    const size_t head_bytes = UMEM_PAGE / 16 + 1, tail_bytes = UMEM_PAGE / 2 + 1;
    unsigned char *head = allocate(head_bytes, 0x11);
    unsigned char *left = allocate(UMEM_PAGE / 8 - 1, 0x22);
    unsigned char *right = allocate(3 * UMEM_PAGE / 16 - 1, 0x33);
    unsigned char *tail = allocate(tail_bytes, 0x44);
    assert(pages_held == 1 && acquires == 1);
    release(left, UMEM_PAGE / 8 - 1);
    release(right, 3 * UMEM_PAGE / 16 - 1);
    const size_t joined_bytes = UMEM_PAGE / 4 + 17;
    unsigned char *joined = allocate(joined_bytes, 0x55);
    assert(acquires == 1);
    verify(head, head_bytes, 0x11);
    verify(tail, tail_bytes, 0x44);
    release(tail, tail_bytes);
    verify(joined, joined_bytes, 0x55);
    release(joined, joined_bytes);
    assert(pages_held == 1 && releases == 0);
    release(head, head_bytes);
    assert(!leases && !pages_held && releases == 1);
}

static void grow_and_return(void)
{
    unsigned char *small = allocate(17, 0x66);
    const size_t big_bytes = 2 * UMEM_PAGE + 33;
    unsigned char *big = allocate(big_bytes, 0x77);
    assert(leases && leases->next && pages_held > 3);
    page_budget = pages_held;
    const unsigned attempted = acquires;
    assert(pvPortMalloc(4 * UMEM_PAGE + 1) == NULL);
    assert(acquires == attempted + 1 && pages_held == page_budget);
    verify(small, 17, 0x66);
    verify(big, big_bytes, 0x77);
    release(big, big_bytes);
    assert(pages_held == 1 && leases && !leases->next);
    big = allocate(big_bytes, 0x88);
    release(small, 17);
    verify(big, big_bytes, 0x88);
    release(big, big_bytes);
    assert(!leases && !pages_held && !critical && acquires == releases + 1);
}

int main(void)
{
    vPortFree(NULL);
    assert(pvPortMalloc(0) == NULL);
    assert(pvPortMalloc(SIZE_MAX) == NULL);
    assert(!acquires && !releases);
    reuse();
    grow_and_return();
    assert(!os_heap_in_use());
    puts("PASS shared heap alignment, coalescing, growth, exhaustion, page return and in-use count");
    return 0;
}
