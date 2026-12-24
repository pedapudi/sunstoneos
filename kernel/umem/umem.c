#include "umem.h"
#include <string.h>

/* One cell is an extent (free or allocated), a mapping record or a spare. Extents sit in one treap ordered by base,
 * so lookup, insertion and removal take a logarithmic number of steps; free extents are also in a list per policy
 * and size class, so a request visits only extents that can be large enough. */
#define KIND_SPARE 1u
#define KIND_EXTENT 2u
#define KIND_MAP 3u

#define E_FREE 1u
#define E_DIRTY 2u          /* the extent may hold dirty cache lines */
#define E_TOUCHED 4u        /* the CPU may have written the buffer since it became ready */
#define E_NEEDS_ZERO 8u
#define E_NEEDS_CLEAN 16u
#define E_READY 32u
#define E_META 64u
#define E_CPU_ONLY 128u      /* the allocation excludes device access */

struct ent {
    uint8_t kind, policy, state, flags, access;
    uint16_t owner, last_owner;
    uint32_t generation, prio, pending_maps;
    uint64_t base, bytes, prepared;
    union umem_cell *left, *right, *prev, *next;
    union umem_cell *maps;
};
struct map_rec {
    uint8_t kind, unmapped;
    uint16_t prot;
    /* Keep the retired extent generation zero across reuse. A lock-free
     * describe can span the transition from an extent to a mapping. */
    uint32_t reserved[3];
    uint64_t address, bytes;
    void *space;
    const struct umem_space_ops *ops;
    union umem_cell *next;
};
_Static_assert(offsetof(struct ent, generation) == offsetof(struct map_rec, reserved[2]),
               "mappings must leave the extent generation clear");
union umem_cell { uint8_t kind; struct ent e; struct map_rec m; };
typedef union umem_cell C;

size_t umem_cell_bytes(void) { return sizeof(C); }

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
static int pow2(uint64_t v) { return v && !(v & (v - 1)); }
static unsigned size_class(uint64_t pages)
{
    unsigned c = 0;
    while (pages > 1) { pages >>= 1; ++c; }
    return c;
}
static void lock(struct umem *u) { if (u->hooks.lock) u->hooks.lock(u->hooks.ctx); }
static void unlock(struct umem *u)
{
    void (*release)(void *) = u->hooks.unlock;
    if (release) release(u->hooks.ctx);
}
static void totals_changed(const struct umem *u)
{
    if (u->observe_totals) u->observe_totals(u);
}
static uint32_t next_prio(struct umem *u)
{
    uint32_t x = u->rng ? u->rng : 0x9e3779b9u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return u->rng = x;
}

/* ---- spare cells ---- */
static C *cell_get(struct umem *u)
{
    C *c = u->spare;
    if (!c) return 0;
    u->spare = c->e.next;
    --u->spare_count;
    memset(c, 0, sizeof *c);
    return c;
}
static void cell_put(struct umem *u, C *c)
{
    memset(c, 0, sizeof *c);
    c->e.kind = KIND_SPARE;
    c->e.next = u->spare;
    u->spare = c;
    ++u->spare_count;
}

/* ---- the treap of extents ---- */
static void split(struct umem *u, C *t, uint64_t key, C **l, C **r)   /* l: base < key */
{
    while (t) {
        ++u->steps;
        if (t->e.base < key) {
            *l = t;
            l = &t->e.right;
            t = *l;
        } else {
            *r = t;
            r = &t->e.left;
            t = *r;
        }
    }
    *l = *r = 0;
}
static C *merge(struct umem *u, C *a, C *b)
{
    C *root, **link = &root;
    while (a && b) {
        ++u->steps;
        if (a->e.prio > b->e.prio) {
            *link = a;
            link = &a->e.right;
            a = *link;
        } else {
            *link = b;
            link = &b->e.left;
            b = *link;
        }
    }
    *link = a ? a : b;
    return root;
}
static void tree_insert(struct umem *u, C *n)
{
    C *l, *r;
    n->e.left = n->e.right = 0;
    split(u, u->root, n->e.base, &l, &r);
    u->root = merge(u, merge(u, l, n), r);
}
static void tree_erase(struct umem *u, uint64_t base)
{
    C *l, *m, *r, *r2;
    split(u, u->root, base, &l, &r);
    split(u, r, base + 1, &m, &r2);
    u->root = merge(u, l, r2);
}
static C *tree_floor(struct umem *u, uint64_t addr)     /* the extent with the greatest base <= addr */
{
    C *best = 0;
    for (C *t = u->root; t; ++u->steps) {
        if (t->e.base <= addr) { best = t; t = t->e.right; } else t = t->e.left;
    }
    return best;
}
static C *tree_floor_const(const struct umem *u, uint64_t addr)
{
    C *best = 0;
    for (C *t = u->root; t;) {
        if (t->e.base <= addr) { best = t; t = t->e.right; } else t = t->e.left;
    }
    return best;
}

/* ---- the free lists ---- */
static void list_add(struct umem *u, C *f)
{
    C **head = &u->free_head[f->e.policy][size_class(f->e.bytes / UMEM_PAGE)];
    f->e.prev = 0;
    f->e.next = *head;
    if (*head) (*head)->e.prev = f;
    *head = f;
}
static void list_remove(struct umem *u, C *f)
{
    C **head = &u->free_head[f->e.policy][size_class(f->e.bytes / UMEM_PAGE)];
    if (f->e.prev) f->e.prev->e.next = f->e.next; else *head = f->e.next;
    if (f->e.next) f->e.next->e.prev = f->e.prev;
    f->e.prev = f->e.next = 0;
}

/* Make extent a free, merge it with free neighbors of the same policy and file it. a is in the tree. */
static void release_extent(struct umem *u, C *a, uint64_t dirty, uint16_t last_owner)
{
    a->e.flags = E_FREE | (dirty ? E_DIRTY : 0);
    a->e.last_owner = last_owner;
    a->e.owner = 0; a->e.state = 0; a->e.prepared = 0; a->e.maps = 0;
    u->free_bytes += a->e.bytes;
    C *pred = a->e.base ? tree_floor(u, a->e.base - 1) : 0;
    if (pred && (pred->e.flags & E_FREE) && pred->e.policy == a->e.policy &&
        pred->e.base + pred->e.bytes == a->e.base) {
        list_remove(u, pred);
        pred->e.bytes += a->e.bytes;
        if (a->e.flags & E_DIRTY) pred->e.flags |= E_DIRTY;
        if (pred->e.last_owner != a->e.last_owner) pred->e.last_owner = UMEM_OWNER_MIXED;
        tree_erase(u, a->e.base);
        cell_put(u, a);
        a = pred;
    }
    C *succ = tree_floor(u, a->e.base + a->e.bytes);
    if (succ && succ != a && succ->e.base == a->e.base + a->e.bytes && (succ->e.flags & E_FREE) &&
        succ->e.policy == a->e.policy) {
        list_remove(u, succ);
        a->e.bytes += succ->e.bytes;
        if (succ->e.flags & E_DIRTY) a->e.flags |= E_DIRTY;
        if (a->e.last_owner != succ->e.last_owner) a->e.last_owner = UMEM_OWNER_MIXED;
        tree_erase(u, succ->e.base);
        cell_put(u, succ);
    }
    list_add(u, a);
}

/* Split free extent f so that [s, s + bytes) becomes its own cell, removed from the free lists; returns it. f, the
 * remainder before it and the remainder after it keep f's flags. Needs two spare cells. */
static C *carve(struct umem *u, C *f, uint64_t s, uint64_t bytes)
{
    uint64_t end = f->e.base + f->e.bytes;
    list_remove(u, f);
    u->free_bytes -= f->e.bytes;
    const uint8_t policy = f->e.policy, dirty = f->e.flags & E_DIRTY;
    const uint16_t last = f->e.last_owner;
    C *a = f;
    if (s > f->e.base) {
        a = cell_get(u);
        f->e.bytes = s - f->e.base;
        u->free_bytes += f->e.bytes;
        list_add(u, f);
        a->e.base = s;
        a->e.prio = next_prio(u);
        a->e.kind = KIND_EXTENT;
    }
    if (s + bytes < end) {
        C *after = cell_get(u);
        after->e.kind = KIND_EXTENT;
        after->e.base = s + bytes; after->e.bytes = end - (s + bytes);
        after->e.policy = policy; after->e.flags = E_FREE | dirty; after->e.last_owner = last;
        after->e.prio = next_prio(u);
        tree_insert(u, after);
        u->free_bytes += after->e.bytes;
        list_add(u, after);
    }
    a->e.base = s; a->e.bytes = bytes;
    a->e.policy = policy; a->e.flags = dirty; a->e.last_owner = last;
    if (a != f) tree_insert(u, a);
    return a;
}

struct bounds { uint64_t min, max, window; };

/* Find the first admissible start. For policy conversion, use only chunks that are entirely free. */
static int fits(const C *f, uint64_t bytes, uint64_t align, const struct bounds *b, int whole_chunks, uint64_t *start)
{
    uint64_t lo = f->e.base, hi = lo + f->e.bytes;
    if (whole_chunks) {
        lo = align_up(lo, UMEM_CHUNK);
        hi &= ~(UMEM_CHUNK - 1);
    }
    if (lo < b->min) lo = b->min;
    if (b->max && hi > b->max) hi = b->max;
    uint64_t s = align_up(lo, align);
    if (b->window) {
        if (bytes > b->window) return 0;
        /* Crossing a window implies align is smaller than the window, so the next boundary also satisfies align. */
        if (bytes > b->window - (s & (b->window - 1))) s = align_up(s, b->window);
    }
    if (s < lo || s > hi || bytes > hi - s) return 0;
    *start = s;
    return 1;
}

/* Segregated fit: every extent of a class above the request's holds the request, so the scan starts there and a plain
 * request takes the first extent it meets. Extents of the request's own class are scanned last, because some of them
 * are smaller than the request. */
static C *scan_class(struct umem *u, unsigned policy, unsigned c, uint64_t bytes, uint64_t align,
                     const struct bounds *b, int whole_chunks, uint64_t *start)
{
    for (C *f = u->free_head[policy][c]; f; f = f->e.next) {
        ++u->steps;
        if (f->e.bytes >= bytes && fits(f, bytes, align, b, whole_chunks, start)) return f;
    }
    return 0;
}
static C *search(struct umem *u, unsigned policy, uint64_t bytes, uint64_t align, const struct bounds *b,
                 int whole_chunks, uint64_t *start)
{
    const unsigned c0 = size_class((whole_chunks ? align_up(bytes, UMEM_CHUNK) : bytes) / UMEM_PAGE);
    if (u->exact_first) {
        C *f = scan_class(u, policy, c0, bytes, align, b, whole_chunks, start);
        if (f) return f;
    }
    for (unsigned c = c0 + 1; c < UMEM_CELL_CLASSES; ++c) {
        C *f = scan_class(u, policy, c, bytes, align, b, whole_chunks, start);
        if (f) return f;
    }
    return scan_class(u, policy, c0, bytes, align, b, whole_chunks, start);
}

static C *claim(struct umem *u, C *f, uint64_t base, uint64_t bytes, uint16_t owner)
{
    C *a = carve(u, f, base, bytes);
    a->e.kind = KIND_EXTENT;
    a->e.owner = owner;
    a->e.state = UMEM_CPU;
    a->e.generation = ++u->generation ? u->generation : ++u->generation;
    a->e.flags &= (uint8_t)E_DIRTY;
    a->e.prepared = 0;
    a->e.maps = 0;
    return a;
}

/* ---- run-time growth ---- */
static int grow(struct umem *u, uint64_t reserved_end)
{
    /* The metadata page must come from an existing write-back extent. The
     * cache-policy conversion path itself can require more metadata. */
    uint64_t base;
    C *extent = search(u, UMEM_WB, UMEM_PAGE, UMEM_PAGE, &(struct bounds){0}, 0, &base);
    if (!extent) return UMEM_NO_META;
    /* Preserve the aligned start for heap growth and ordinary allocations.
     * An exact request can extend through this run into a different cache policy.
     * Use the high page only when it lies beyond the requested range. */
    uint64_t end = extent->e.base + extent->e.bytes;
    if (end > reserved_end) base = end - UMEM_PAGE;
    C *page = claim(u, extent, base, UMEM_PAGE, UMEM_OWNER_KERNEL);
    page->e.flags |= E_META | E_READY | E_TOUCHED;
    u->meta_bytes += UMEM_PAGE;
    C *cells = u->hooks.phys_to_virt ? u->hooks.phys_to_virt(u->hooks.ctx, page->e.base) : (C *)(uintptr_t)page->e.base;
    for (size_t i = 0; i < UMEM_PAGE / sizeof(C); ++i) cell_put(u, &cells[i]);
    return UMEM_OK;
}
static int ensure(struct umem *u, uint64_t n, uint64_t reserved_end)
{
    while (u->spare_count < n) { int r = grow(u, reserved_end); if (r) return r; }
    return UMEM_OK;
}

/* ---- cache policy conversion ---- */
static int chunk_index(const struct umem *u, uint64_t addr, uint64_t *index)
{
    if (addr < u->chunk_base) return 0;
    uint64_t i = (addr - u->chunk_base) / UMEM_CHUNK;
    if (i >= u->chunk_count) return 0;
    *index = i;
    return 1;
}

/* Make every chunk of [lo, hi) carry `policy`. Each chunk that differs must lie in a free extent.
 *
 * The conversion of a chunk is up to 32,768 cache operations and a broadcast translation invalidate (umem_policy_convert), far
 * longer than the kernel's masking budget, and it needs nothing of the ledger: the chunk is free, so no device and no task
 * uses it, and once it is carved out of the free lists no other request can reach it. So the chunks are claimed under the
 * lock, converted with the lock released, and filed again under the lock. The caller must hold the ledger's lock once and no
 * enclosing critical section, or the release changes nothing. Requests that run meanwhile see only the chunks left free. */
static int convert_range(struct umem *u, uint64_t lo, uint64_t hi, unsigned policy)
{
    C *claimed = 0, **tail = &claimed;      /* the claimed chunks in address order, chained through e.next */
    int r = UMEM_OK;
    for (uint64_t c = lo; c < hi; c += UMEM_CHUNK) {
        uint64_t index;
        if (!chunk_index(u, c, &index)) { r = UMEM_NO_SPACE; break; }
        if (u->chunk_policy[index] == policy) continue;
        r = ensure(u, 4, hi);
        if (r) break;
        C *f = tree_floor(u, c);
        if (!f || !(f->e.flags & E_FREE) || f->e.base + f->e.bytes < c + UMEM_CHUNK || f->e.policy == policy) {
            r = UMEM_NO_SPACE;
            break;
        }
        C *x = claim(u, f, c, UMEM_CHUNK, UMEM_OWNER_KERNEL);   /* an allocated extent until filed; keeps its old policy */
        *tail = x;
        tail = &x->e.next;
    }
    C *failed = 0;
    const int released = claimed && !r;
    if (released) {
        const unsigned exact_first = u->exact_first;   /* the field belongs to the request in progress */
        totals_changed(u);
        unlock(u);
        for (C *x = claimed; x; x = x->e.next)
            if (u->hooks.convert_chunk ?
                u->hooks.convert_chunk(u->hooks.ctx, x->e.base, policy) : UMEM_HW) {
                failed = x;
                break;
            }
        lock(u);
        u->exact_first = exact_first;
    }
    /* File every claimed chunk: those before a refusal carry the new policy, the others keep their old one. */
    int converted = !r;
    for (C *x = claimed, *next; x; x = next) {
        next = x->e.next;
        x->e.next = 0;
        x->e.generation = 0;
        if (x == failed) converted = 0;
        const uint16_t last = x->e.last_owner;
        if (converted) {
            uint64_t index;
            (void)chunk_index(u, x->e.base, &index);
            u->chunk_policy[index] = (uint8_t)policy;
            x->e.policy = (uint8_t)policy;
            release_extent(u, x, 0, last);        /* the conversion invalidated the chunk */
        } else {
            release_extent(u, x, x->e.flags & E_DIRTY, last);
        }
    }
    if (released) totals_changed(u);        /* the totals published before the release no longer hold */
    return failed ? UMEM_HW : r;
}

/* ---- allocation ---- */
static int alloc_locked(struct umem *u, uint64_t bytes, uint64_t align, const struct bounds *b,
                        unsigned policy, uint16_t owner, int at, uint64_t at_base, int convert, C **out)
{
    uint64_t s = 0;
    C *f = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (at) {
            f = tree_floor(u, at_base);
            if (f && (f->e.flags & E_FREE) && f->e.policy == policy && at_base + bytes <= f->e.base + f->e.bytes) { s = at_base; break; }
            f = 0;
        } else {
            if (bytes >= UMEM_GIB && align < UMEM_GIB) f = search(u, policy, bytes, UMEM_GIB, b, 0, &s);
            if (!f) f = search(u, policy, bytes, align, b, 0, &s);
            if (f) break;
        }
        if (attempt || !convert) break;
        /* No extent of this policy: convert chunks of free memory, once. */
        uint64_t lo, hi;
        uint64_t cs = at_base;
        if (!at && !search(u, !policy, bytes, align, b, 1, &cs)) return UMEM_NO_SPACE;
        lo = cs & ~(UMEM_CHUNK - 1);
        hi = align_up(cs + bytes, UMEM_CHUNK);
        int r = convert_range(u, lo, hi, policy);
        /* Other requests ran while the lock was released: they may have used the spare cells that the claim needs. */
        if (!r) r = ensure(u, 2, at ? at_base + bytes : 0);
        if (r) return r;
    }
    if (!f) return UMEM_NO_SPACE;
    *out = claim(u, f, s, bytes, owner);
    return UMEM_OK;
}

static uint64_t device_align(unsigned mask, uint64_t bytes)
{
    uint64_t a = UMEM_PAGE;
    if (mask & UMEM_DEV_NPU) {
        uint64_t n = bytes >= (16u << 20) ? (16u << 20) : bytes >= (1u << 20) ? (1u << 20) : bytes >= (64u << 10) ? (64u << 10) : UMEM_PAGE;
        if (n > a) a = n;
    }
    if ((mask & UMEM_DEV_GPU) && bytes >= (256u << 10) && a < (256u << 10)) a = 256u << 10;
    return a;
}

int umem_alloc(struct umem *u, const struct umem_request *rq, struct umem_buf *out)
{
    if (!u || !rq || !out || !rq->bytes || !rq->owner || rq->policy > UMEM_NC ||
        (rq->flags & ~(unsigned)(UMEM_AT | UMEM_REUSE | UMEM_NO_CONVERT | UMEM_RAW | UMEM_CPU_ONLY)) ||
        ((rq->flags & UMEM_CPU_ONLY) && rq->device_mask) || (rq->align && !pow2(rq->align)) ||
        (rq->window && !pow2(rq->window)) || (rq->device_mask >> UMEM_DEVICES) ||
        rq->bytes > UINT64_MAX - UMEM_PAGE) return UMEM_INVALID;
    uint64_t bytes = align_up(rq->bytes, UMEM_PAGE);
    uint64_t align = rq->align > UMEM_PAGE ? rq->align : UMEM_PAGE;
    uint64_t da = device_align(rq->device_mask, bytes);
    if (da > align) align = da;
    struct bounds b = {rq->phys_min, rq->phys_max, rq->window};
    for (unsigned d = 0; d < UMEM_DEVICES; ++d)
        if ((rq->device_mask >> d) & 1u && (!b.max || u->device_limit[d] < b.max)) b.max = u->device_limit[d];
    int at = (rq->flags & UMEM_AT) != 0;
#ifdef SUNSTONE_UMEM_TEST_WINDOW_END
    /* Test images only (cmake SUNSTONE_UMEM_TEST_WINDOW): every request that is not pinned and may lie above 4 GiB is placed
     * in [BASE, END), so that the memory of every device master in the image has the physical address bits under test. A
     * request bounded to 4 GiB (records the runner reads over FEL, GPU firmware objects, DMA0 descriptors) keeps its place.
     * A request with no device and no limit (CPU memory, or a large region a device reaches only through the IOMMU) that
     * does not fit the window is placed as usual: the 1 GiB region of the SD test does not fit the 1 GiB above 12 GiB. */
    const struct bounds unwindowed = b;
    const int plain = !b.max;
    if (!at && (!b.max || b.max > (UINT64_C(1) << 32))) {
        if (b.min < SUNSTONE_UMEM_TEST_WINDOW_BASE) b.min = SUNSTONE_UMEM_TEST_WINDOW_BASE;
        if (!b.max || b.max > SUNSTONE_UMEM_TEST_WINDOW_END) b.max = SUNSTONE_UMEM_TEST_WINDOW_END;
    }
#endif
    if (at && (rq->base < b.min || (rq->base & (align - 1)) || rq->base + bytes < rq->base ||
               (b.max && rq->base + bytes > b.max) ||
               (b.window && (rq->base & ~(b.window - 1)) != ((rq->base + bytes - 1) & ~(b.window - 1))))) return UMEM_INVALID;
    lock(u);
    uint64_t previous_meta = u->meta_bytes;
    int r = ensure(u, 8, at ? rq->base + bytes : 0);
    C *a = 0;
    u->exact_first = (rq->flags & UMEM_REUSE) != 0;
    if (!r) r = alloc_locked(u, bytes, align, &b, rq->policy, rq->owner, at, rq->base,
                             !(rq->flags & UMEM_NO_CONVERT), &a);
#ifdef SUNSTONE_UMEM_TEST_WINDOW_END
    if (r == UMEM_NO_SPACE && plain && !at)
        r = alloc_locked(u, bytes, align, &unwindowed, rq->policy, rq->owner, at, rq->base, !(rq->flags & UMEM_NO_CONVERT), &a);
#endif
    u->exact_first = 0;
    if (!r) {
        uint8_t was_dirty = a->e.flags & E_DIRTY;
        const int cpu_only = (rq->flags & UMEM_CPU_ONLY) != 0;
        const int raw = (rq->flags & UMEM_RAW) != 0;
        const int zero = !raw && !((rq->flags & UMEM_REUSE) && a->e.last_owner == rq->owner);
        const int clean = !raw && !cpu_only && rq->policy == UMEM_WB && (was_dirty || zero);
        a->e.flags = (uint8_t)(was_dirty | (zero ? E_NEEDS_ZERO : 0) | (clean ? E_NEEDS_CLEAN : 0) |
                               (cpu_only ? E_CPU_ONLY : 0));
        a->e.access = rq->access;
        if (!zero && !clean) a->e.flags |= E_READY;
        *out = (struct umem_buf){a->e.base, a->e.bytes, a->e.generation, a};
    }
    /* A failed request can still have acquired a metadata page. */
    if (!r || previous_meta != u->meta_bytes) totals_changed(u);
    unlock(u);
    return r;
}

static int live(const struct umem_buf *b)
{
    return b && b->cell && b->generation && b->cell->kind == KIND_EXTENT &&
           __atomic_load_n(&b->cell->e.generation, __ATOMIC_ACQUIRE) == b->generation;
}

int umem_ready(const struct umem *u, const struct umem_buf *b)
{
    (void)u;
    return live(b) && (b->cell->e.flags & E_READY) ? 1 : 0;
}

int umem_prepare_step(struct umem *u, const struct umem_buf *b, uint64_t max_bytes)
{
    if (!u || !live(b)) return UMEM_NOT_OWNED;
    C *c = b->cell;
    if (c->e.flags & E_READY) return 1;
    uint64_t remaining = c->e.bytes - c->e.prepared;
    uint64_t slice = max_bytes ? align_up(max_bytes, UMEM_PAGE) : remaining;
    if (slice > remaining) slice = remaining;
    const int op_zero = (c->e.flags & E_NEEDS_ZERO) != 0;
    /* Even a failed zero hook may already have written some of the extent. */
    if (op_zero && c->e.policy == UMEM_WB) c->e.flags |= E_DIRTY;
    int r = u->hooks.maintain ? u->hooks.maintain(u->hooks.ctx, op_zero ? UMEM_OP_ZERO : UMEM_OP_CLEAN,
                                                  c->e.base + c->e.prepared, slice) : UMEM_HW;
    if (r) return UMEM_HW;
    /* Order the zero stores before publication if no cache clean follows. */
    if (op_zero && slice == remaining && !(c->e.flags & E_NEEDS_CLEAN) &&
        u->hooks.maintain(u->hooks.ctx, UMEM_OP_STORE_BARRIER, c->e.base, c->e.bytes)) return UMEM_HW;
    c->e.prepared += slice;
    if (c->e.prepared < c->e.bytes) return 0;
    c->e.prepared = 0;
    c->e.flags &= (uint8_t)~(op_zero ? E_NEEDS_ZERO : E_NEEDS_CLEAN);
    if (c->e.flags & (E_NEEDS_ZERO | E_NEEDS_CLEAN)) return 0;
    if (!op_zero) c->e.flags &= (uint8_t)~E_DIRTY;
    c->e.flags &= (uint8_t)~E_TOUCHED;
    c->e.flags |= E_READY;
    return 1;
}

int umem_describe(const struct umem *u, const struct umem_buf *b, struct umem_extent *out, int *state)
{
    (void)u;
    if (!b || !b->cell || !b->generation || !out) return UMEM_INVALID;
    const C *c = b->cell;
    if (__atomic_load_n(&c->e.generation, __ATOMIC_ACQUIRE) != b->generation) return UMEM_STALE;
    struct umem_extent e = {c->e.base, c->e.bytes, c->e.owner, c->e.policy, c->e.access};
    int st = c->e.state;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&c->e.generation, __ATOMIC_RELAXED) != b->generation) return UMEM_STALE;
    *out = e;
    if (state) *state = st;
    return UMEM_OK;
}

int umem_device_maps(struct umem *u, const struct umem_buf *b)
{
    if (!u || !live(b)) return UMEM_NOT_OWNED;
    lock(u);
    int n = live(b) ? 0 : UMEM_NOT_OWNED;
    if (!n) for (const C *m = b->cell->e.maps; m; m = m->m.next) n += m->m.ops->kind == UMEM_SPACE_DEVICE;
    unlock(u);
    return n;
}

int umem_touch(struct umem *u, const struct umem_buf *b)
{
    if (!u || !live(b)) return UMEM_NOT_OWNED;
    b->cell->e.flags |= E_TOUCHED;
    return UMEM_OK;
}

/* Keep the lease until both steps succeed. A failed flush leaves only the flush to retry. */
static int retire_map(struct umem *u, C **link)
{
    C *cell = *link;
    struct map_rec *m = &cell->m;
    if (m->ops->quiesced && !m->ops->quiesced(m->space)) return UMEM_BUSY;
    if (!m->unmapped && m->ops->unmap && m->ops->unmap(m->space, m->address, m->bytes)) return UMEM_HW;
    m->unmapped = 1;
    if (m->ops->flush && m->ops->flush(m->space, m->address, m->bytes)) return UMEM_HW;
    *link = m->next;
    cell_put(u, cell);
    return UMEM_OK;
}

int umem_free(struct umem *u, const struct umem_buf *b)
{
    if (!u || !live(b)) return UMEM_NOT_OWNED;
    lock(u);
    C *c = b->cell;
    int r = UMEM_OK;
    if (!live(b)) r = UMEM_NOT_OWNED;
    else if (c->e.state != UMEM_CPU || c->e.pending_maps) r = UMEM_BUSY;
    else for (C *m = c->e.maps; m; m = m->m.next)
        if (m->m.ops->kind != UMEM_SPACE_CPU) { r = UMEM_BUSY; break; }
    while (!r && c->e.maps) r = retire_map(u, &c->e.maps);
    if (!r) {
        uint64_t dirty = c->e.policy == UMEM_WB && (c->e.flags & (E_DIRTY | E_TOUCHED));
        uint16_t owner = c->e.owner;
        /* umem_describe reads the fields without the lock: it must see the buffer stale before any of them changes. */
        __atomic_store_n(&c->e.generation, 0, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        release_extent(u, c, dirty, owner);
        totals_changed(u);
    }
    unlock(u);
    return r;
}

int umem_handoff(struct umem *u, const struct umem_buf *b, enum umem_state from, enum umem_state to,
                 const struct umem_range *ranges, unsigned count)
{
    if (!u || !live(b) || from > UMEM_RETAINED || to > UMEM_RETAINED || (count && !ranges)) return UMEM_INVALID;
    C *c = b->cell;
    if (!(c->e.flags & E_READY)) return UMEM_BUSY;
    if (c->e.state != from) return UMEM_BUSY;
    if ((c->e.flags & E_CPU_ONLY) && to == UMEM_DEVICE) return UMEM_INVALID;
    if (from == UMEM_RETAINED) return UMEM_BUSY;
    for (unsigned i = 0; i < count; ++i)
        if (ranges[i].offset > c->e.bytes || ranges[i].bytes > c->e.bytes - ranges[i].offset) return UMEM_INVALID;
    enum umem_op op = UMEM_OP_STORE_BARRIER;
    int run = 0;
    if (to != UMEM_RETAINED && from != to) {
        if (from == UMEM_CPU) { op = c->e.policy == UMEM_WB ? UMEM_OP_CLEAN : UMEM_OP_STORE_BARRIER; run = 1; }
        else { op = c->e.policy == UMEM_WB ? UMEM_OP_CLEAN_INVALIDATE : UMEM_OP_LOAD_BARRIER; run = 1; }
    }
    if (run && u->hooks.maintain) {
        unsigned n = count ? count : 1;
        for (unsigned i = 0; i < n; ++i) {
            uint64_t off = count ? ranges[i].offset : 0, len = count ? ranges[i].bytes : c->e.bytes;
            if (u->hooks.maintain(u->hooks.ctx, op, c->e.base + off, len)) return UMEM_HW;
        }
    }
    if (to == UMEM_CPU) { c->e.flags |= E_TOUCHED; if (from == UMEM_DEVICE && c->e.policy == UMEM_WB) c->e.flags &= (uint8_t)~E_DIRTY; }
    c->e.state = (uint8_t)to;
    return UMEM_OK;
}

int umem_map(struct umem *u, const struct umem_buf *b, const struct umem_space_ops *ops, void *space,
             uint64_t offset, uint64_t bytes, unsigned prot, uint64_t *address)
{
    if (!u || !b || !b->cell || !ops || !ops->map || !address || !bytes ||
        (prot & ~(unsigned)(UMEM_PROT_READ | UMEM_PROT_WRITE)) || !(prot & UMEM_PROT_READ) ||
        (ops->kind != UMEM_SPACE_CPU && ops->kind != UMEM_SPACE_DEVICE && ops->kind != UMEM_SPACE_CPU_HOLD)) return UMEM_INVALID;
    lock(u);
    C *c = b->cell;
    uint64_t previous_meta = u->meta_bytes;
    int r;
    if (!live(b) || offset > c->e.bytes || bytes > c->e.bytes - offset ||
        ((c->e.flags & E_CPU_ONLY) && ops->kind == UMEM_SPACE_DEVICE)) r = UMEM_INVALID;
    else if (!(c->e.flags & E_READY) || c->e.pending_maps == UINT32_MAX) r = UMEM_BUSY;
    else r = ensure(u, 4, 0);
    if (previous_meta != u->meta_bytes) totals_changed(u);
    if (r) {
        unlock(u);
        return r;
    }
    /* A page table edit may allocate from this ledger. Pin the extent across
     * each unlocked callback until we can publish its mapping or release the cell. */
    C *m = cell_get(u);
    ++c->e.pending_maps;
    unlock(u);
    uint64_t a = 0;
    r = ops->map(space, b, offset, bytes, prot, &a);
    lock(u);
    --c->e.pending_maps;
    if (r) {
        cell_put(u, m);
        unlock(u);
        return r;
    }
    m->m.kind = KIND_MAP; m->m.prot = (uint16_t)prot; m->m.address = a; m->m.bytes = bytes;
    m->m.space = space; m->m.ops = ops;
    m->m.next = c->e.maps;
    c->e.maps = m;
    if (ops->kind != UMEM_SPACE_DEVICE && (prot & UMEM_PROT_WRITE)) c->e.flags |= E_TOUCHED;
    unlock(u);
    *address = a;
    return UMEM_OK;
}

int umem_unmap(struct umem *u, const struct umem_buf *b, const struct umem_space_ops *ops, void *space, uint64_t address)
{
    if (!u || !live(b) || !ops) return UMEM_INVALID;
    lock(u);
    C **link = &b->cell->e.maps, *m = live(b) ? *link : 0;
    while (m && !(m->m.space == space && m->m.ops == ops && m->m.address == address)) { link = &m->m.next; m = *link; }
    int r = m ? retire_map(u, link) : UMEM_NOT_OWNED;
    unlock(u);
    return r;
}

int umem_trim(struct umem *u, const struct umem_buf *b, uint64_t new_bytes)
{
    if (!u || !live(b) || !new_bytes || (new_bytes & (UMEM_PAGE - 1))) return UMEM_INVALID;
    lock(u);
    C *c = b->cell;
    uint64_t previous_meta = u->meta_bytes, previous_free = u->free_bytes;
    int r = UMEM_OK;
    if (!live(b)) r = UMEM_NOT_OWNED;
    else if (new_bytes > c->e.bytes) r = UMEM_INVALID;
    else if (new_bytes == c->e.bytes) r = UMEM_OK;
    else if (c->e.state != UMEM_CPU || c->e.pending_maps || c->e.maps || !(c->e.flags & E_READY)) r = UMEM_BUSY;
    else if ((r = ensure(u, 4, 0)) == UMEM_OK) {
        C *tail = cell_get(u);
        tail->e.kind = KIND_EXTENT;
        tail->e.base = c->e.base + new_bytes;
        tail->e.bytes = c->e.bytes - new_bytes;
        tail->e.policy = c->e.policy;
        tail->e.prio = next_prio(u);
        uint64_t dirty = c->e.policy == UMEM_WB && (c->e.flags & (E_DIRTY | E_TOUCHED));
        uint16_t owner = c->e.owner;
        c->e.bytes = new_bytes;
        tree_insert(u, tail);
        release_extent(u, tail, dirty, owner);
    }
    if (previous_free != u->free_bytes || previous_meta != u->meta_bytes) totals_changed(u);
    unlock(u);
    return r;
}

int umem_largest(struct umem *u, const struct umem_request *rq, uint64_t *base, uint64_t *bytes)
{
    if (!u || !rq || !base || !bytes || rq->policy > UMEM_NC || (rq->align && !pow2(rq->align)) || (rq->window && !pow2(rq->window)) ||
        (rq->device_mask >> UMEM_DEVICES)) return UMEM_INVALID;
    uint64_t align = rq->align > UMEM_PAGE ? rq->align : UMEM_PAGE, phys_max = rq->phys_max;
    for (unsigned d = 0; d < UMEM_DEVICES; ++d)
        if ((rq->device_mask >> d) & 1u && (!phys_max || u->device_limit[d] < phys_max)) phys_max = u->device_limit[d];
    if ((rq->device_mask & UMEM_DEV_NPU) && align < (16u << 20)) align = 16u << 20;   /* the alignment of a large NPU buffer */
    uint64_t best = 0, best_base = 0;
    lock(u);
    for (unsigned c = 0; c < UMEM_CELL_CLASSES; ++c)
        for (C *f = u->free_head[rq->policy][c]; f; f = f->e.next) {
            uint64_t lo = f->e.base > rq->phys_min ? f->e.base : rq->phys_min;
            uint64_t s = align_up(lo, align), end = f->e.base + f->e.bytes;
            if (phys_max && end > phys_max) end = phys_max;
            if (s < lo || s >= end) continue;
            if (rq->window) {
                uint64_t w_end = (s & ~(rq->window - 1)) + rq->window;
                if (end > w_end) end = w_end;
            }
            if (end - s > best) { best = end - s; best_base = s; }
        }
    unlock(u);
    best &= ~(UMEM_PAGE - 1);
    if (!best) return UMEM_NO_SPACE;
    *base = best_base; *bytes = best;
    return UMEM_OK;
}

int umem_lookup(struct umem *u, uint64_t base, struct umem_buf *out)
{
    lock(u);
    C *c = tree_floor(u, base);
    int r = c && c->e.base == base && !(c->e.flags & E_FREE) ? UMEM_OK : UMEM_NOT_OWNED;
    if (!r) *out = (struct umem_buf){c->e.base, c->e.bytes, c->e.generation, c};
    unlock(u);
    return r;
}

uint16_t umem_owner_of(struct umem *u, uint64_t pa)
{
    lock(u);
    C *c = tree_floor(u, pa);
    uint16_t owner = c && pa - c->e.base < c->e.bytes && !(c->e.flags & E_FREE) ? c->e.owner : 0;
    unlock(u);
    return owner;
}

/* The allocated extent that holds pa: one descent of the tree, under one lock. 0 when pa is free or outside the ledger. */
int umem_extent_lookup(struct umem *u, uint64_t pa, struct umem_extent *out, struct umem_buf *buf)
{
    lock(u);
    C *c = tree_floor(u, pa);
    int found = c && pa - c->e.base < c->e.bytes && !(c->e.flags & E_FREE);
    if (found) {
        *out = (struct umem_extent){c->e.base, c->e.bytes, c->e.owner, c->e.policy, c->e.access};
        if (buf) *buf = (struct umem_buf){c->e.base, c->e.bytes, c->e.generation, c};
    }
    unlock(u);
    return found;
}

int umem_extent_at(struct umem *u, uint64_t pa, struct umem_extent *out)
{
    return umem_extent_lookup(u, pa, out, 0);
}

static const C *tree_first(const C *t)
{
    while (t && t->e.left) t = t->e.left;
    return t;
}

/* Owner exports run at admission. Recover the next ancestor from the root
 * when there is no right subtree, without per-cell links or a traversal stack. */
static const C *tree_next(const C *root, const C *t)
{
    if (t->e.right) return tree_first(t->e.right);
    const C *next = 0;
    for (const C *p = root; p && p != t;) {
        if (t->e.base < p->e.base) {
            next = p;
            p = p->e.left;
        } else {
            p = p->e.right;
        }
    }
    return next;
}

unsigned umem_extents_of(struct umem *u, uint16_t owner, struct umem_extent *out, unsigned capacity)
{
    lock(u);
    unsigned n = 0;
    for (const C *t = tree_first(u->root); t; t = tree_next(u->root, t)) {
        if ((t->e.flags & E_FREE) || t->e.owner != owner) continue;
        if (n < capacity) out[n] = (struct umem_extent){t->e.base, t->e.bytes, t->e.owner, t->e.policy, t->e.access};
        ++n;
    }
    unlock(u);
    return n;
}
unsigned umem_for_each(struct umem *u, uint16_t owner, int (*fn)(void *, const struct umem_extent *), void *ctx)
{
    lock(u);
    unsigned n = 0;
    for (const C *t = tree_first(u->root); t; t = tree_next(u->root, t)) {
        if ((t->e.flags & E_FREE) || t->e.owner != owner) continue;
        struct umem_extent e = {t->e.base, t->e.bytes, t->e.owner, t->e.policy, t->e.access};
        ++n;
        if (fn(ctx, &e)) break;
    }
    unlock(u);
    return n;
}
uint64_t umem_free_bytes(const struct umem *u) { return u->free_bytes; }

/* Each device's physical address width, from the device's own hardware source (docs/designs/unified-memory.md, "Each device
 * has one measured width", which gives the board run behind each row). DRAM ends at 0x3_4000_0000, below 2^34, so every row
 * of 2^34 or more leaves the device unrestricted by width. */
static const uint64_t device_width[UMEM_DEVICES] = {
    /* NPU MMU leaf entries carry physical bits 39:32 (vendor vip_drv_mmu.c). Its page tables share one 4 GiB window, which
     * the NPU's requests state as their window, not as a limit. */
    [0] = UINT64_C(1) << 40,
    /* GPU MMU: 36-bit physical (the firmware feature record). Firmware objects state their own limit (pvr_fw_heap.c). */
    [1] = UINT64_C(1) << 36,
    /* DMA0 data: descriptor parameter bits 11-13 and 15-17 carry address bits 34:32 (A733 manual; vendor sunxi-dma.c).
     * Its descriptors state 0xffff_f800, the link word's end-of-chain value. */
    [2] = UINT64_C(1) << 35,
    /* Display, camera and codecs are system IOMMU masters: leaf and directory bits 9:8 hold physical bits 33:32 (vendor
     * sunxi-iommu-pgtable.c). The camera route's parameter word holds a device address, an IOVA below 4 GiB
     * (A733_IOMMU_IOVA_LIMIT, vendor vin source), which bounds the IOVA and not the physical page behind it. */
    [3] = UINT64_C(1) << 34, [4] = UINT64_C(1) << 34, [5] = UINT64_C(1) << 34,
    /* xHCI: 64-bit if HCCPARAMS1.AC64 is set (xHCI 1.2, 5.3.6), which is unread on this part: the driver starts the
     * controller, and reads AC64, only once a device attaches (a733_usb2_native_poll), and neither board has one. */
    [6] = UINT64_C(1) << 32,
    /* PCIe endpoint DMA: the root port's inbound width is unpublished and needs an endpoint's read to measure; the board
     * has none attached. */
    [7] = UINT64_C(1) << 32,
    /* Crypto engine: task descriptor addresses below 2^40 (vendor sunxi-ce, drivers/crypto/a733_ce.c). */
    [8] = UINT64_C(1) << 40,
    /* SD IDMAC: the descriptor holds the buffer address shifted right by 2 in 32 bits. */
    [9] = UINT64_C(1) << 34,
};

int umem_device_limit_set(struct umem *u, unsigned bit, uint64_t limit)
{
    if (!u || bit >= UMEM_DEVICES || limit < UMEM_GIB) return UMEM_INVALID;
    u->device_limit[bit] = limit;
    return UMEM_OK;
}

int umem_init(struct umem *u, const struct umem_hooks *h, void *cells, size_t cell_count,
              uint8_t *chunk_policy, uint64_t chunk_base, uint64_t chunk_count,
              const struct umem_range *ranges, unsigned range_count)
{
    if (!u || !h || !cells || cell_count < UMEM_MIN_CELLS || !chunk_policy || !ranges || !range_count ||
        (chunk_base & (UMEM_CHUNK - 1))) return UMEM_INVALID;
    uint64_t prev_end = 0;
    for (unsigned i = 0; i < range_count; ++i) {
        const struct umem_range *r = &ranges[i];
        if (!r->bytes || (r->offset & (UMEM_CHUNK - 1)) || (r->bytes & (UMEM_CHUNK - 1)) || r->offset < prev_end ||
            r->offset < chunk_base || r->offset + r->bytes > chunk_base + chunk_count * UMEM_CHUNK) return UMEM_INVALID;
        prev_end = r->offset + r->bytes;
    }
    memset(u, 0, sizeof *u);
    u->hooks = *h;
    u->chunk_policy = chunk_policy; u->chunk_base = chunk_base; u->chunk_count = chunk_count;
    memset(chunk_policy, 0, (size_t)chunk_count);
    for (unsigned d = 0; d < UMEM_DEVICES; ++d) u->device_limit[d] = device_width[d];
    C *pool = cells;
    for (size_t i = cell_count; i-- > 0;) cell_put(u, &pool[i]);
    for (unsigned i = 0; i < range_count; ++i) {
        C *f = cell_get(u);
        f->e.kind = KIND_EXTENT; f->e.base = ranges[i].offset; f->e.bytes = ranges[i].bytes;
        f->e.policy = UMEM_WB; f->e.flags = E_FREE; f->e.prio = next_prio(u);
        tree_insert(u, f);
        list_add(u, f);
        u->free_bytes += f->e.bytes;
        u->usable_bytes += f->e.bytes;
    }
    return UMEM_OK;
}

/* ---- the consistency walk ---- */
struct check_state { const struct umem *u; const C *prev; uint64_t free_bytes, total, free_cells; };

static int check_extent(struct check_state *s, const C *t)
{
    if (t->e.kind != KIND_EXTENT) return 1;
    if ((t->e.left && t->e.left->e.prio > t->e.prio) ||
        (t->e.right && t->e.right->e.prio > t->e.prio)) return 2;
    const C *p = s->prev;
    if ((t->e.base & (UMEM_PAGE - 1)) || (t->e.bytes & (UMEM_PAGE - 1)) || !t->e.bytes) return 3;
    if ((t->e.left && t->e.left->e.base >= t->e.base) ||
        (t->e.right && t->e.right->e.base <= t->e.base)) return 4;
    if (p) {
        if (p->e.base + p->e.bytes > t->e.base) return 4;
        if (p->e.base + p->e.bytes == t->e.base && (p->e.flags & E_FREE) && (t->e.flags & E_FREE) &&
            p->e.policy == t->e.policy) return 5;
    }
    for (uint64_t a = t->e.base & ~(UMEM_CHUNK - 1); a < t->e.base + t->e.bytes; a += UMEM_CHUNK) {
        uint64_t i;
        if (!chunk_index(s->u, a, &i)) return 6;
        if (s->u->chunk_policy[i] != t->e.policy) return 7;
    }
    s->total += t->e.bytes;
    if (t->e.flags & E_FREE) {
        s->free_bytes += t->e.bytes;
        ++s->free_cells;
        if (t->e.owner || t->e.generation) return 8;
    } else if (!t->e.owner || !t->e.generation) return 9;
    s->prev = t;
    return 0;
}

int umem_check(struct umem *u)
{
    struct check_state s = {.u = u};
    for (const C *t = tree_first(u->root); t; t = tree_next(u->root, t)) {
        const int code = check_extent(&s, t);
        if (code) return code;
    }
    if (s.free_bytes != u->free_bytes) return 10;
    if (s.total != u->usable_bytes) return 11;
    uint64_t listed = 0, spares = 0;
    for (unsigned p = 0; p < 2; ++p)
        for (unsigned c = 0; c < UMEM_CELL_CLASSES; ++c) {
            const C *prev = 0;
            for (const C *f = u->free_head[p][c]; f; prev = f, f = f->e.next) {
                if (!(f->e.flags & E_FREE) || f->e.policy != p || size_class(f->e.bytes / UMEM_PAGE) != c || f->e.prev != prev) return 12;
                if (tree_floor_const(u, f->e.base) != f) return 13;
                ++listed;
            }
        }
    if (listed != s.free_cells) return 14;
    for (const C *c = u->spare; c; c = c->e.next) ++spares;
    if (spares != u->spare_count) return 15;
    return 0;
}
