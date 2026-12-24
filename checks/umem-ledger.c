/* Host check of the unified memory ledger (kernel/umem/umem.c, docs/designs/unified-memory.md).
 *
 * A model of the board's memory stands behind the hooks: a page owner map, the policy of each chunk, the metadata
 * pages the ledger carves from itself and a log of the maintenance it asks for. The cases check the ledger's own
 * walk (umem_check) after every group of operations, and the model's view of each result: extents never overlap,
 * every extent meets its alignment, window and physical limit, the policy of every chunk matches the buffers in it,
 * free bytes plus allocated bytes equal the usable bytes, and generations are never reused. */
#include "umem.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIB UINT64_C(0x100000)
#define GIB UINT64_C(0x40000000)
#define DRAM_BASE UINT64_C(0x40000000)
#define DRAM_END UINT64_C(0x340000000)
#define LOW UINT64_C(0x42200000)
#define HOLE_LO UINT64_C(0x79000000)
#define HOLE_HI UINT64_C(0x80000000)
#define PAGES ((DRAM_END - DRAM_BASE) / UMEM_PAGE)
#define CHUNKS ((DRAM_END - LOW) / UMEM_CHUNK)

static void fail(const char *what, uint64_t a, uint64_t b)
{
    printf("FAIL: %s (%#" PRIx64 ", %#" PRIx64 ")\n", what, a, b);
    exit(1);
}
#define CHECK(c, what, a, b) do { if (!(c)) fail(what, (uint64_t)(a), (uint64_t)(b)); } while (0)

/* ---- the model ---- */
static uint8_t page_owner[PAGES];                 /* 0 free, else the low byte of the owner (kernel is 0xff) */
static uint8_t model_policy[CHUNKS];
static uint8_t chunk_storage[CHUNKS];
static struct { uint64_t phys; void *ptr; } meta_map[1 << 16];
static unsigned locks, max_lock_depth;
static struct umem ledger;
static uint64_t observed_free, observed_meta;

static void observe(const struct umem *u)
{
    CHECK(locks == 1, "totals published outside the lock", locks, 0);
    CHECK(observed_free != u->free_bytes || observed_meta != u->meta_bytes, "unchanged totals published", 0, 0);
    observed_free = u->free_bytes;
    observed_meta = u->meta_bytes;
}
static int convert_fail, zero_fail;
static unsigned converts;
struct op_log { enum umem_op op; uint64_t base, bytes; };
static struct op_log log_ops[64];
static unsigned log_count;
static uint64_t zeroed_bytes, cleaned_bytes;

static void (*other_core)(void);   /* runs once, just before the next lock is taken */
static void h_lock(void *c) { (void)c; if (other_core) { void (*f)(void) = other_core; other_core = 0; f(); } ++locks; if (locks > max_lock_depth) max_lock_depth = locks; CHECK(locks == 1, "lock nesting", locks, 0); }
static void h_unlock(void *c)
{
    (void)c;
    CHECK(locks == 1, "unlock without lock", locks, 0);
    CHECK(observed_free == ledger.free_bytes, "committed free bytes missing", observed_free, ledger.free_bytes);
    CHECK(observed_meta == ledger.meta_bytes, "committed metadata bytes missing", observed_meta, ledger.meta_bytes);
    --locks;
}
static void *h_virt(void *c, uint64_t phys)
{
    (void)c;
    uint64_t h = (phys >> 12) * 0x9e3779b97f4a7c15ull >> 48;
    for (;; h = (h + 1) & 0xffff) {
        if (meta_map[h].ptr && meta_map[h].phys == phys) return meta_map[h].ptr;
        if (!meta_map[h].ptr) {
            meta_map[h].phys = phys;
            meta_map[h].ptr = aligned_alloc(4096, 4096);
            memset(meta_map[h].ptr, 0xa5, 4096);
            return meta_map[h].ptr;
        }
    }
}
/* The conversion runs with the lock released, as another core's request would find the ledger: the chunk being converted is
 * claimed, so a request for it is refused, a request elsewhere is served, and the ledger is consistent. */
static unsigned converting_requests;
static void convert_hook_extra(uint64_t chunk)
{
    static int inside;
    if (inside) return;
    inside = 1;
    ++converting_requests;
    struct umem_buf b;
    struct umem_request pin = {.bytes = UMEM_PAGE, .owner = 9, .policy = UMEM_NC, .flags = UMEM_AT | UMEM_NO_CONVERT | UMEM_RAW, .base = chunk};
    CHECK(umem_alloc(&ledger, &pin, &b) != UMEM_OK, "a chunk under conversion is not allocatable", chunk, 0);
    CHECK(umem_check(&ledger) == 0, "consistent during a conversion", umem_check(&ledger), 0);
    struct umem_request other = {.bytes = UMEM_PAGE, .owner = 9, .policy = UMEM_WB, .flags = UMEM_RAW};
    const int served = umem_alloc(&ledger, &other, &b);      /* a case may have left no spare cells: then it is refused whole */
    CHECK(umem_check(&ledger) == 0, "consistent after a request during a conversion", umem_check(&ledger), served);
    if (served == UMEM_OK) {
        CHECK(b.base < chunk || b.base >= chunk + UMEM_CHUNK, "the claimed chunk was handed out", b.base, chunk);
        CHECK(umem_free(&ledger, &b) == UMEM_OK, "free during a conversion", chunk, 0);
    }
    inside = 0;
}
static int h_convert(void *c, uint64_t chunk, unsigned policy)
{
    (void)c;
    ++converts;
    CHECK(locks == 0, "convert under the lock", locks, 0);
    convert_hook_extra(chunk);
    CHECK(!(chunk & (UMEM_CHUNK - 1)) && chunk >= LOW && chunk < DRAM_END, "convert chunk", chunk, 0);
    for (uint64_t p = (chunk - DRAM_BASE) / UMEM_PAGE; p < (chunk - DRAM_BASE + UMEM_CHUNK) / UMEM_PAGE; ++p)
        CHECK(!page_owner[p], "converted chunk holds an allocated page", chunk, p);
    if (convert_fail) return -1;
    CHECK(model_policy[(chunk - LOW) / UMEM_CHUNK] != policy, "converted to the same policy", chunk, policy);
    model_policy[(chunk - LOW) / UMEM_CHUNK] = (uint8_t)policy;
    return 0;
}
static int h_maintain(void *c, enum umem_op op, uint64_t base, uint64_t bytes)
{
    (void)c;
    if (log_count < 64) log_ops[log_count++] = (struct op_log){op, base, bytes};
    if (op == UMEM_OP_ZERO) zeroed_bytes += bytes;
    if (op == UMEM_OP_CLEAN) cleaned_bytes += bytes;
    return op == UMEM_OP_ZERO && zero_fail ? -1 : 0;
}
static const struct umem_hooks hooks = {0, h_lock, h_unlock, h_virt, h_convert, h_maintain};

static void *cells0;
static void observe_initial_totals(void)
{
    observed_free = ledger.free_bytes;
    observed_meta = ledger.meta_bytes;
    ledger.observe_totals = observe;
}
static void model_reset(size_t cells)
{
    memset(page_owner, 0, sizeof page_owner);
    memset(model_policy, 0, sizeof model_policy);
    memset(meta_map, 0, sizeof meta_map);
    converts = 0; convert_fail = zero_fail = 0; log_count = 0; zeroed_bytes = cleaned_bytes = 0;
    free(cells0);
    cells0 = calloc(cells, umem_cell_bytes());
    struct umem_range ranges[2] = {{LOW, HOLE_LO - LOW}, {HOLE_HI, DRAM_END - HOLE_HI}};
    CHECK(umem_init(&ledger, &hooks, cells0, cells, chunk_storage, LOW, CHUNKS, ranges, 2) == 0, "init", 0, 0);
    observe_initial_totals();
    CHECK(umem_check(&ledger) == 0, "init check", umem_check(&ledger), 0);
}

static void mark(uint64_t base, uint64_t bytes, uint8_t owner)
{
    for (uint64_t p = (base - DRAM_BASE) / UMEM_PAGE; p < (base - DRAM_BASE + bytes) / UMEM_PAGE; ++p) {
        CHECK(owner ? !page_owner[p] : page_owner[p], owner ? "extents overlap" : "free of a free page", base, p);
        page_owner[p] = owner;
    }
}
static void expect_policy(uint64_t base, uint64_t bytes, unsigned policy)
{
    for (uint64_t a = base & ~(UMEM_CHUNK - 1); a < base + bytes; a += UMEM_CHUNK)
        CHECK(model_policy[(a - LOW) / UMEM_CHUNK] == policy, "chunk policy of a buffer", a, policy);
}

static struct umem_request req(uint64_t bytes, uint16_t owner)
{
    return (struct umem_request){.bytes = bytes, .owner = owner};
}
static int alloc_ready(struct umem_request r, struct umem_buf *b)
{
    int s = umem_alloc(&ledger, &r, b);
    if (s) return s;
    int d;
    while ((d = umem_prepare_step(&ledger, b, 0)) == 0) {}
    CHECK(d == 1, "prepare", d, 0);
    CHECK(umem_ready(&ledger, b) == 1, "ready", 0, 0);
    return 0;
}
/* Take a buffer and record it in the model, with every constraint checked. */
static void model_take(const struct umem_buf *b, const struct umem_request *r)
{
    uint64_t align = r->align > UMEM_PAGE ? r->align : UMEM_PAGE;
    CHECK(!(b->base & (align - 1)), "alignment", b->base, align);
    CHECK(b->bytes >= r->bytes && b->bytes - r->bytes < UMEM_PAGE, "rounding", b->bytes, r->bytes);
    CHECK(b->base >= r->phys_min, "phys_min", b->base, r->phys_min);
    if (r->phys_max) CHECK(b->base + b->bytes <= r->phys_max, "phys_max", b->base + b->bytes, r->phys_max);
    if (r->window) CHECK((b->base & ~(r->window - 1)) == ((b->base + b->bytes - 1) & ~(r->window - 1)), "window", b->base, r->window);
    CHECK(!(b->base >= HOLE_LO && b->base < HOLE_HI) && b->base >= LOW && b->base + b->bytes <= DRAM_END, "range", b->base, b->bytes);
    mark(b->base, b->bytes, (uint8_t)r->owner);
    expect_policy(b->base, b->bytes, r->policy);
}
static void model_give(const struct umem_buf *b) { mark(b->base, b->bytes, 0); }

/* ---- cases ---- */
static void case_basic(void)
{
    model_reset(UMEM_MIN_CELLS);
    uint64_t total = ledger.usable_bytes;
    CHECK(total == (HOLE_LO - LOW) + (DRAM_END - HOLE_HI), "usable bytes", total, 0);
    struct umem_buf a, b, c, d;
    struct umem_request ra = req(5000, 1), rb = req(3 * MIB, 2);
    CHECK(alloc_ready(ra, &a) == 0, "alloc", 0, 0);
    CHECK(alloc_ready(rb, &b) == 0, "alloc", 0, 0);
    model_take(&a, &ra); model_take(&b, &rb);
    CHECK(a.bytes == 8192, "page rounding", a.bytes, 0);
    CHECK(umem_owner_of(&ledger, a.base) == 1 && umem_owner_of(&ledger, a.base + 8191) == 1 &&
          umem_owner_of(&ledger, a.base + 8192) != 1, "owner_of", a.base, 0);
    CHECK(umem_owner_of(&ledger, HOLE_LO + 0x1000) == 0, "owner of the hole", 0, 0);
    struct umem_extent at;
    uint64_t steps0 = ledger.steps;
    CHECK(umem_extent_at(&ledger, a.base + 8191, &at) == 1 && at.base == a.base && at.bytes == a.bytes && at.owner == 1 &&
          !locks && ledger.steps - steps0 <= 64, "extent_at inside an extent: one descent, lock released", at.base, ledger.steps - steps0);
    CHECK(!umem_extent_at(&ledger, a.base + 8192, &at) || at.base != a.base, "extent_at past the end", 0, 0);
    CHECK(!umem_extent_at(&ledger, HOLE_LO + 0x1000, &at), "extent_at in the hole", 0, 0);
    CHECK(umem_check(&ledger) == 0, "check", umem_check(&ledger), 0);
    /* A request of 1 GiB or more is placed on a 1 GiB boundary when one is free. */
    struct umem_request rg = req(GIB + 2 * MIB, 3);
    CHECK(alloc_ready(rg, &c) == 0, "gib alloc", 0, 0);
    model_take(&c, &rg);
    CHECK(!(c.base & (GIB - 1)), "gib boundary", c.base, 0);
    /* Constraints: physical limit, window, device alignment, pinned address. */
    struct umem_request rl = req(4 * MIB, 4); rl.phys_max = LOW + 16 * MIB;
    CHECK(alloc_ready(rl, &d) == 0, "limited alloc", 0, 0);
    model_take(&d, &rl);
    struct umem_request rw = req(UMEM_PAGE * 3, 4); rw.window = UMEM_PAGE * 4;
    struct umem_buf w;
    CHECK(alloc_ready(rw, &w) == 0, "window alloc", 0, 0);
    model_take(&w, &rw);
    struct umem_request rn = req(20 * MIB, 5); rn.device_mask = UMEM_DEV_NPU;
    struct umem_buf n;
    CHECK(alloc_ready(rn, &n) == 0, "npu alloc", 0, 0);
    rn.align = 16 * MIB; model_take(&n, &rn);
    struct umem_request rn1 = req(2 * MIB, 5); rn1.device_mask = UMEM_DEV_NPU;
    struct umem_buf n1;
    CHECK(alloc_ready(rn1, &n1) == 0, "npu 2 MiB alloc", 0, 0);
    rn1.align = MIB; model_take(&n1, &rn1);
    struct umem_request rg1 = req(300 * 1024, 5); rg1.device_mask = UMEM_DEV_GPU;
    struct umem_buf g;
    CHECK(alloc_ready(rg1, &g) == 0, "gpu alloc", 0, 0);
    rg1.align = 256 * 1024; model_take(&g, &rg1);
    struct umem_request ra1 = req(8 * MIB, 6); ra1.flags = UMEM_AT; ra1.base = 0x180000000ull;
    struct umem_buf p;
    CHECK(alloc_ready(ra1, &p) == 0 && p.base == 0x180000000ull, "pinned alloc", p.base, 0);
    model_take(&p, &ra1);
    struct umem_buf p2;
    CHECK(umem_alloc(&ledger, &ra1, &p2) == UMEM_NO_SPACE, "pinned twice", 0, 0);
    /* A device is refused above its width: PCIe's is 4 GiB until a measurement raises it; the NPU's 40 bits cover all DRAM. */
    struct umem_request rhi = req(MIB, 7); rhi.device_mask = UMEM_DEV_PCIE | UMEM_DEV_NPU; rhi.flags = UMEM_AT; rhi.base = 0x100000000ull;
    CHECK(umem_alloc(&ledger, &rhi, &p2) == UMEM_INVALID, "pcie above its width", 0, 0);
    CHECK(umem_device_limit_set(&ledger, 7, UINT64_C(1) << 36) == 0, "limit set", 0, 0);
    CHECK(alloc_ready(rhi, &p2) == 0, "pcie and npu above 4 GiB once the limit rises", 0, 0);
    rhi.align = MIB; model_take(&p2, &rhi);
    /* Refusals change nothing. */
    uint64_t before = umem_free_bytes(&ledger);
    struct umem_request big = req(13 * GIB, 8);
    CHECK(umem_alloc(&ledger, &big, &p2) == UMEM_NO_SPACE, "too big", 0, 0);
    struct umem_request bad = req(0, 8);
    CHECK(umem_alloc(&ledger, &bad, &p2) == UMEM_INVALID, "zero bytes", 0, 0);
    bad = req(4096, 0);
    CHECK(umem_alloc(&ledger, &bad, &p2) == UMEM_INVALID, "no owner", 0, 0);
    CHECK(umem_free_bytes(&ledger) == before && umem_check(&ledger) == 0, "refusals change nothing", 0, 0);
    /* Free everything: the free space merges back to the usable ranges. */
    struct umem_buf all[] = {a, b, c, d, w, n, n1, g, p};
    for (unsigned i = 0; i < sizeof all / sizeof all[0]; ++i) { CHECK(umem_free(&ledger, &all[i]) == 0, "free", i, 0); model_give(&all[i]); }
    CHECK(umem_free(&ledger, &(struct umem_buf){0}) != 0, "free of a null handle", 0, 0);
    struct umem_buf last = {0};
    (void)last;
    CHECK(umem_check(&ledger) == 0, "final check", umem_check(&ledger), 0);
    /* The ledger's own pages are the only allocated memory left (plus the freed NPU buffer above 4 GiB, still held). */
    struct umem_extent e[64];
    unsigned kernel = umem_extents_of(&ledger, UMEM_OWNER_KERNEL, e, 64);
    CHECK(kernel == 0 || ledger.meta_bytes == kernel * UMEM_PAGE, "metadata pages are kernel-owned", kernel, ledger.meta_bytes);
}

static void case_lower_bound(void)
{
    model_reset(UMEM_MIN_CELLS);
    struct umem_buf b;
    struct umem_request r = {
        .bytes = 2 * UMEM_PAGE, .owner = 1, .phys_min = HOLE_HI + 3 * UMEM_PAGE - 1,
        .phys_max = HOLE_HI + 6 * UMEM_PAGE, .window = 4 * UMEM_PAGE
    };
    CHECK(alloc_ready(r, &b) == UMEM_OK && b.base == HOLE_HI + 4 * UMEM_PAGE, "lower bound with a window", b.base, 0);
    model_take(&b, &r);
    r.flags = UMEM_AT;
    r.base = HOLE_HI;
    CHECK(umem_alloc(&ledger, &r, &b) == UMEM_INVALID, "pinned below the lower bound", 0, 0);
    r.flags = 0;
    r.phys_min = UINT64_MAX;
    CHECK(umem_alloc(&ledger, &r, &b) == UMEM_NO_SPACE, "lower bound rounding cannot wrap", 0, 0);

    r = (struct umem_request){
        .bytes = UMEM_PAGE, .owner = 2, .policy = UMEM_NC,
        .phys_min = LOW + UMEM_PAGE + 1, .phys_max = LOW + 3 * UMEM_PAGE
    };
    CHECK(alloc_ready(r, &b) == UMEM_OK && b.base == LOW + 2 * UMEM_PAGE && converts == 1,
          "conversion of the free chunk containing the lower bound", b.base, converts);
    model_take(&b, &r);

    r = (struct umem_request){.phys_min = DRAM_END - 2 * UMEM_PAGE + 1};
    uint64_t base, bytes;
    CHECK(umem_largest(&ledger, &r, &base, &bytes) == UMEM_OK && base == DRAM_END - UMEM_PAGE && bytes == UMEM_PAGE,
          "largest extent above the lower bound", base, bytes);
    CHECK(umem_check(&ledger) == UMEM_OK, "lower bound preserves the ledger", umem_check(&ledger), 0);
}

static void case_handles(void)
{
    model_reset(UMEM_MIN_CELLS);
    struct umem_buf a, b;
    struct umem_request r = req(MIB, 1);
    CHECK(alloc_ready(r, &a) == 0, "alloc", 0, 0);
    struct umem_extent e;
    int state = -1;
    CHECK(umem_describe(&ledger, &a, &e, &state) == 0 && e.base == a.base && e.bytes == MIB && e.owner == 1 && state == UMEM_CPU,
          "describe", 0, 0);
    CHECK(umem_free(&ledger, &a) == 0, "free", 0, 0);
    CHECK(umem_describe(&ledger, &a, &e, &state) == UMEM_STALE, "describe of a freed buffer", 0, 0);
    CHECK(umem_free(&ledger, &a) == UMEM_NOT_OWNED, "double free", 0, 0);
    CHECK(alloc_ready(r, &b) == 0 && b.base == a.base, "reuse of the extent", b.base, a.base);
    CHECK(b.generation != a.generation, "generation reuse", b.generation, a.generation);
    CHECK(umem_describe(&ledger, &a, &e, &state) == UMEM_STALE, "old handle after reuse", 0, 0);
    CHECK(umem_free(&ledger, &a) == UMEM_NOT_OWNED, "free through an old handle", 0, 0);
    CHECK(umem_free(&ledger, &b) == 0, "free", 0, 0);
    CHECK(umem_check(&ledger) == 0, "check", 0, 0);
}

static void case_prepare(void)
{
    model_reset(UMEM_MIN_CELLS);
    struct umem_buf a, guard;
    struct umem_request r = req(10 * UMEM_PAGE, 1), rg = req(UMEM_PAGE, 9);
    CHECK(umem_alloc(&ledger, &r, &a) == 0 && umem_ready(&ledger, &a) == 0, "alloc is not ready until prepared", 0, 0);
    CHECK(alloc_ready(rg, &guard) == 0 && guard.base == a.base + a.bytes, "a neighbor that keeps the extent from merging", 0, 0);
    uint64_t z0 = zeroed_bytes, c0 = cleaned_bytes;
    unsigned steps = 0;
    int d;
    while ((d = umem_prepare_step(&ledger, &a, 3 * UMEM_PAGE)) == 0) ++steps;
    CHECK(d == 1 && steps >= 5, "sliced preparation", steps, 0);
    CHECK(zeroed_bytes - z0 == a.bytes && cleaned_bytes - c0 == a.bytes, "zero then clean of the whole buffer", zeroed_bytes, cleaned_bytes);
    CHECK(umem_handoff(&ledger, &a, UMEM_DEVICE, UMEM_CPU, 0, 0) == UMEM_BUSY, "wrong source state", 0, 0);
    /* A never-touched buffer frees clean: a REUSE by the same owner needs no zero and no clean. */
    CHECK(umem_free(&ledger, &a) == 0, "free", 0, 0);
    r.flags = UMEM_REUSE;
    z0 = zeroed_bytes; c0 = cleaned_bytes;
    CHECK(alloc_ready(r, &a) == 0 && zeroed_bytes == z0 && cleaned_bytes == c0, "reuse of a clean extent by its owner", 0, 0);
    /* A buffer the CPU touched frees dirty: the same owner's REUSE still cleans, without zeroing. */
    CHECK(umem_touch(&ledger, &a) == 0 && umem_free(&ledger, &a) == 0, "touch and free", 0, 0);
    z0 = zeroed_bytes; c0 = cleaned_bytes;
    CHECK(alloc_ready(r, &a) == 0 && zeroed_bytes == z0 && cleaned_bytes - c0 == a.bytes, "reuse of a dirty extent cleans", 0, 0);
    /* Another owner gets zeros whatever the flag says. */
    CHECK(umem_free(&ledger, &a) == 0, "free", 0, 0);
    struct umem_request other = req(10 * UMEM_PAGE, 2);
    other.flags = UMEM_REUSE;
    z0 = zeroed_bytes;
    CHECK(alloc_ready(other, &a) == 0 && zeroed_bytes - z0 == a.bytes, "another owner is zeroed", 0, 0);
    /* The dirty flag survives a merge: free two neighbors, one dirty, and allocate across them. */
    struct umem_buf x, y;
    struct umem_request rx = req(UMEM_PAGE * 4, 3);
    CHECK(alloc_ready(rx, &x) == 0 && alloc_ready(rx, &y) == 0, "two buffers", 0, 0);
    CHECK(umem_touch(&ledger, &y) == 0, "touch", 0, 0);
    CHECK(umem_free(&ledger, &x) == 0 && umem_free(&ledger, &y) == 0, "free both", 0, 0);
    struct umem_request rxy = req(UMEM_PAGE * 8, 3);
    rxy.flags = UMEM_REUSE;
    c0 = cleaned_bytes; z0 = zeroed_bytes;
    CHECK(alloc_ready(rxy, &a) == 0, "alloc across the merge", 0, 0);
    CHECK(cleaned_bytes - c0 == a.bytes, "merged extent is dirty", cleaned_bytes - c0, a.bytes);
    CHECK(umem_check(&ledger) == 0, "check", umem_check(&ledger), 0);
}

static void case_handoff(void)
{
    model_reset(UMEM_MIN_CELLS);
    struct umem_buf wb, nc;
    struct umem_request rw = req(MIB, 1), rn = req(MIB, 1);
    rn.policy = UMEM_NC;
    CHECK(alloc_ready(rw, &wb) == 0 && alloc_ready(rn, &nc) == 0, "alloc", 0, 0);
    CHECK(converts > 0, "an NC request converts a chunk", converts, 0);
    expect_policy(nc.base, nc.bytes, UMEM_NC);
    log_count = 0;
    struct umem_range set[2] = {{0, UMEM_PAGE}, {MIB / 2, 2 * UMEM_PAGE}};
    CHECK(umem_handoff(&ledger, &wb, UMEM_CPU, UMEM_DEVICE, set, 2) == 0, "cpu to device", 0, 0);
    CHECK(log_count == 2 && log_ops[0].op == UMEM_OP_CLEAN && log_ops[0].base == wb.base && log_ops[0].bytes == UMEM_PAGE &&
          log_ops[1].op == UMEM_OP_CLEAN && log_ops[1].base == wb.base + MIB / 2 && log_ops[1].bytes == 2 * UMEM_PAGE,
          "clean of the write set", log_count, 0);
    log_count = 0;
    CHECK(umem_handoff(&ledger, &wb, UMEM_DEVICE, UMEM_DEVICE, 0, 0) == 0 && log_count == 0, "device to device needs no maintenance", log_count, 0);
    CHECK(umem_handoff(&ledger, &wb, UMEM_DEVICE, UMEM_CPU, set, 2) == 0 && log_count == 2 && log_ops[0].op == UMEM_OP_CLEAN_INVALIDATE,
          "device to cpu cleans and invalidates", log_count, 0);
    log_count = 0;
    CHECK(umem_handoff(&ledger, &nc, UMEM_CPU, UMEM_DEVICE, 0, 0) == 0 && log_count == 1 && log_ops[0].op == UMEM_OP_STORE_BARRIER,
          "NC to device is a store barrier", log_count, 0);
    log_count = 0;
    CHECK(umem_handoff(&ledger, &nc, UMEM_DEVICE, UMEM_CPU, 0, 0) == 0 && log_count == 1 && log_ops[0].op == UMEM_OP_LOAD_BARRIER,
          "NC to cpu is a load barrier", log_count, 0);
    CHECK(umem_handoff(&ledger, &wb, UMEM_CPU, UMEM_DEVICE, &(struct umem_range){MIB, 1}, 1) == UMEM_INVALID, "range outside the buffer", 0, 0);
    CHECK(umem_handoff(&ledger, &wb, UMEM_CPU, UMEM_DEVICE, 0, 0) == 0 && umem_free(&ledger, &wb) == UMEM_BUSY,
          "a device-owned buffer is not freed", 0, 0);
    CHECK(umem_handoff(&ledger, &wb, UMEM_DEVICE, UMEM_RETAINED, 0, 0) == 0 &&
          umem_handoff(&ledger, &wb, UMEM_RETAINED, UMEM_CPU, 0, 0) == UMEM_BUSY, "retained stays retained", 0, 0);
}

/* A model address space: records its mappings. */
struct fake_space { unsigned maps, unmaps, flushes; int busy; uint64_t next; int fail_unmap, fail_flush; };
static int fs_map(void *s, const struct umem_buf *b, uint64_t o, uint64_t n, unsigned prot, uint64_t *a)
{
    (void)prot; (void)n;
    struct fake_space *f = s; ++f->maps;
    *a = f->next + o; f->next += b->bytes + UMEM_PAGE;
    return 0;
}
static int fs_unmap(void *s, uint64_t a, uint64_t n)
{
    (void)a; (void)n;
    struct fake_space *f = s;
    ++f->unmaps;
    return f->fail_unmap;
}
static int fs_flush(void *s, uint64_t a, uint64_t n)
{
    (void)a; (void)n;
    struct fake_space *f = s;
    ++f->flushes;
    return f->fail_flush;
}
static int fs_quiesced(void *s) { return !((struct fake_space *)s)->busy; }
static const struct umem_space_ops cpu_ops = {UMEM_SPACE_CPU, fs_map, fs_unmap, fs_flush, 0};
static const struct umem_space_ops dev_ops = {UMEM_SPACE_DEVICE, fs_map, fs_unmap, fs_flush, fs_quiesced};

static void case_maps(void)
{
    model_reset(UMEM_MIN_CELLS);
    struct umem_buf a;
    struct umem_request r = req(4 * MIB, 1);
    struct fake_space cpu = {.next = 0x4000}, npu = {.next = 0x100000};
    CHECK(umem_alloc(&ledger, &r, &a) == 0, "alloc", 0, 0);
    uint64_t va;
    CHECK(umem_map(&ledger, &a, &cpu_ops, &cpu, 0, a.bytes, UMEM_PROT_READ, &va) == UMEM_BUSY, "mapping before ready", 0, 0);
    while (umem_prepare_step(&ledger, &a, 0) == 0) {}
    CHECK(umem_map(&ledger, &a, &cpu_ops, &cpu, 0, a.bytes, UMEM_PROT_READ | UMEM_PROT_WRITE, &va) == 0, "cpu map", 0, 0);
    uint64_t dva;
    CHECK(umem_map(&ledger, &a, &dev_ops, &npu, MIB, MIB, UMEM_PROT_READ, &dva) == 0 && dva == 0x100000 + MIB, "device map", dva, 0);
    CHECK(umem_map(&ledger, &a, &dev_ops, &npu, a.bytes, 1, UMEM_PROT_READ, &dva) == UMEM_INVALID, "map outside the buffer", 0, 0);
    CHECK(umem_map(&ledger, &a, &dev_ops, &npu, 0, MIB, UMEM_PROT_WRITE, &dva) == UMEM_INVALID, "write-only map", 0, 0);
    CHECK(umem_device_maps(&ledger, &a) == 1, "one device mapping beside the cpu mapping", 0, 0);
    CHECK(umem_free(&ledger, &a) == UMEM_BUSY && cpu.unmaps == 0, "free is refused while a device mapping lives", 0, 0);
    npu.busy = 1;
    CHECK(umem_unmap(&ledger, &a, &dev_ops, &npu, 0x100000 + MIB) == UMEM_BUSY && npu.unmaps == 0, "unmap waits for quiesce", 0, 0);
    npu.busy = 0;
    npu.fail_flush = 1;
    CHECK(umem_unmap(&ledger, &a, &dev_ops, &npu, dva) == UMEM_HW && umem_free(&ledger, &a) == UMEM_BUSY,
          "failed flush still pins the buffer", 0, 0);
    npu.fail_flush = 0;
    CHECK(umem_unmap(&ledger, &a, &dev_ops, &npu, dva) == 0 && npu.unmaps == 1 && npu.flushes == 2, "retry only the flush", 0, 0);
    CHECK(umem_unmap(&ledger, &a, &dev_ops, &npu, 0x100000 + MIB) == UMEM_NOT_OWNED, "second unmap", 0, 0);
    CHECK(umem_device_maps(&ledger, &a) == 0, "no device mapping after the unmap", 0, 0);
    cpu.fail_unmap = 1;
    CHECK(umem_free(&ledger, &a) == UMEM_HW && !cpu.flushes && umem_ready(&ledger, &a),
          "failed CPU unmap keeps the allocation", 0, 0);
    cpu.fail_unmap = 0;
    CHECK(umem_free(&ledger, &a) == 0 && cpu.unmaps == 2 && cpu.flushes == 1, "free unmaps the cpu mapping", cpu.unmaps, 0);
    CHECK(umem_device_maps(&ledger, &a) == UMEM_NOT_OWNED, "device mappings of a freed buffer", 0, 0);
    /* The CPU wrote it through the mapping, so the extent frees dirty and the next owner's buffer is cleaned. */
    struct umem_buf b;
    uint64_t c0 = cleaned_bytes;
    CHECK(alloc_ready(r, &b) == 0 && b.base == a.base && cleaned_bytes - c0 == b.bytes, "dirty after a writable cpu mapping", 0, 0);
    CHECK(umem_check(&ledger) == 0, "check", 0, 0);
}

/* Another core frees the buffer, and may get its memory again, while a mapping is added or removed. */
static struct umem_buf raced, reused;
static struct fake_space raced_cpu = {.next = 0x4000};
static void reuse_raced(void)
{
    uint64_t va;
    CHECK(umem_free(&ledger, &raced) == 0, "the other core frees", 0, 0);
    raced_cpu = (struct fake_space){.next = 0x4000};   /* an identity map gives the same memory the same address */
    CHECK(alloc_ready(req(4 * MIB, 1), &reused) == 0 && reused.cell == raced.cell && reused.base == raced.base, "same memory", 0, 0);
    CHECK(umem_map(&ledger, &reused, &cpu_ops, &raced_cpu, 0, reused.bytes, UMEM_PROT_READ, &va) == 0, "its new mapping", 0, 0);
}
static int map_with_pin(void *space, const struct umem_buf *b, uint64_t offset, uint64_t bytes,
                        unsigned prot, uint64_t *address)
{
    struct fake_space cpu = {0};
    uint64_t va;
    CHECK(umem_map(&ledger, b, &cpu_ops, &cpu, offset, bytes, prot, &va) == 0 &&
          umem_unmap(&ledger, b, &cpu_ops, &cpu, va) == 0, "nested CPU mapping", 0, 0);
    CHECK(umem_free(&ledger, b) == UMEM_BUSY && umem_trim(&ledger, b, MIB) == UMEM_BUSY,
          "the outer mapping still pins the extent", 0, 0);
    return space ? fs_map(space, b, offset, bytes, prot, address) : UMEM_HW;
}
static const struct umem_space_ops pin_ops = {UMEM_SPACE_DEVICE, map_with_pin, fs_unmap, 0, 0};
static void case_map_races(void)
{
    uint64_t va;
    model_reset(UMEM_MIN_CELLS);
    CHECK(alloc_ready(req(4 * MIB, 1), &raced) == 0, "alloc", 0, 0);
    struct fake_space device = {0};
    CHECK(umem_map(&ledger, &raced, &pin_ops, &device, 0, raced.bytes, UMEM_PROT_READ, &va) == 0 &&
          umem_device_maps(&ledger, &raced) == 1 && !device.unmaps &&
          umem_unmap(&ledger, &raced, &pin_ops, &device, va) == 0 && device.unmaps == 1,
          "the device mapping survives until explicit unmap", 0, 0);
    uint64_t spares = ledger.spare_count;
    CHECK(umem_map(&ledger, &raced, &pin_ops, 0, 0, raced.bytes, UMEM_PROT_READ, &va) == UMEM_HW &&
          ledger.spare_count == spares && umem_trim(&ledger, &raced, MIB) == 0 && umem_free(&ledger, &raced) == 0,
          "a failed map releases its cell and pin", 0, 0);
    CHECK(alloc_ready(req(4 * MIB, 1), &raced) == 0 &&
          umem_map(&ledger, &raced, &cpu_ops, &raced_cpu, 0, raced.bytes, UMEM_PROT_READ, &va) == 0, "map", 0, 0);
    other_core = reuse_raced;
    CHECK(umem_unmap(&ledger, &raced, &cpu_ops, &raced_cpu, va) == UMEM_NOT_OWNED, "an old handle removes no new mapping", 0, 0);
    CHECK(umem_unmap(&ledger, &reused, &cpu_ops, &raced_cpu, va) == 0, "the new mapping is there", 0, 0);
    CHECK(umem_free(&ledger, &reused) == 0 && umem_check(&ledger) == 0, "check", 0, 0);
}

static void case_extent_holds(void)
{
    model_reset(UMEM_MIN_CELLS);
    const struct umem_request r = req(4 * MIB, 1);
    struct umem_buf first, current, hold;
    struct umem_extent extent;
    struct fake_space scanout = {.next = 0x4000}, pending = {.next = 0x8000};
    uint64_t active_address, pending_address;
    CHECK(alloc_ready(r, &first) == 0, "allocate surface", 0, 0);
    CHECK(umem_extent_lookup(&ledger, first.base + UMEM_PAGE, &extent, &hold) &&
          hold.generation == first.generation && extent.base == first.base && extent.bytes == first.bytes,
          "interior lookup returns the extent and the same generation", 0, 0);
    CHECK(umem_free(&ledger, &first) == 0 && alloc_ready(r, &current) == 0 && current.base == first.base,
          "reuse the address before publishing a mapping", 0, 0);
    CHECK(umem_map(&ledger, &hold, &dev_ops, &scanout, 0, hold.bytes, UMEM_PROT_READ, &active_address) == UMEM_INVALID,
          "an old lookup cannot protect a replacement generation", 0, 0);
    /* Free the last page of a bank into its free predecessor. Its cell is
     * now available for a device mapping with matching high address bits. */
    struct umem_request tail = req(UMEM_PAGE, 1);
    tail.flags = UMEM_AT;
    tail.base = DRAM_END - UMEM_PAGE;
    struct umem_buf old;
    CHECK(alloc_ready(tail, &old) == 0 && umem_free(&ledger, &old) == 0, "retire tail page", 0, 0);
    scanout.next = (uint64_t)old.generation << 32;
    CHECK(umem_map(&ledger, &current, &dev_ops, &scanout, 0, current.bytes, UMEM_PROT_READ, &active_address) == 0 &&
          umem_map(&ledger, &current, &dev_ops, &pending, 0, current.bytes, UMEM_PROT_READ, &pending_address) == 0,
          "two uses of the same allocation hold it independently", 0, 0);
    CHECK(umem_describe(&ledger, &old, &extent, NULL) == UMEM_STALE,
          "device addresses cannot revive retired handles", active_address, old.generation);
    CHECK(umem_unmap(&ledger, &hold, &dev_ops, &scanout, active_address) != 0 &&
          umem_device_maps(&ledger, &current) == 2, "an old drop preserves the new mappings", 0, 0);
    CHECK(umem_free(&ledger, &current) == UMEM_BUSY &&
          umem_unmap(&ledger, &current, &dev_ops, &scanout, active_address) == 0 &&
          umem_free(&ledger, &current) == UMEM_BUSY &&
          umem_unmap(&ledger, &current, &dev_ops, &pending, pending_address) == 0 &&
          umem_free(&ledger, &current) == 0, "free waits for both holds to retire", 0, 0);
}

static void case_cpu_only(void)
{
    model_reset(UMEM_MIN_CELLS);
    struct umem_buf b, guard;
    struct umem_request r = req(2 * UMEM_PAGE, 1), neighbor = req(UMEM_PAGE, 2);
    neighbor.flags = UMEM_AT | UMEM_RAW;
    neighbor.base = LOW + r.bytes;
    CHECK(umem_alloc(&ledger, &neighbor, &guard) == UMEM_OK, "preserve free extent owner on release", 0, 0);
    r.flags = UMEM_AT | UMEM_CPU_ONLY;
    r.base = LOW;
    r.device_mask = UMEM_DEV_GPU;
    CHECK(umem_alloc(&ledger, &r, &b) == UMEM_INVALID, "CPU-only request names a GPU", 0, 0);
    r.device_mask = 0;
    CHECK(alloc_ready(r, &b) == 0 && log_count == 2 && log_ops[0].op == UMEM_OP_ZERO &&
          log_ops[1].op == UMEM_OP_STORE_BARRIER && cleaned_bytes == 0, "CPU-only zero and publish", log_count, 0);

    struct fake_space cpu = {.next = 0x4000}, device = {.next = 0x100000};
    uint64_t va;
    CHECK(umem_map(&ledger, &b, &cpu_ops, &cpu, 0, b.bytes, UMEM_PROT_READ, &va) == UMEM_OK,
          "CPU-only read mapping", 0, 0);
    CHECK(umem_map(&ledger, &b, &dev_ops, &device, 0, b.bytes, UMEM_PROT_READ, &va) == UMEM_INVALID &&
          device.maps == 0, "CPU-only device map refused", device.maps, 0);
    CHECK(umem_handoff(&ledger, &b, UMEM_CPU, UMEM_DEVICE, 0, 0) == UMEM_INVALID && log_count == 2,
          "CPU-only device handoff refused", log_count, 0);
    CHECK(umem_free(&ledger, &b) == UMEM_OK, "release CPU-only read mapping", 0, 0);

    struct umem_request dev = r;
    dev.flags = UMEM_AT | UMEM_REUSE;
    dev.device_mask = UMEM_DEV_GPU;
    log_count = 0;
    CHECK(alloc_ready(dev, &b) == UMEM_OK && log_count == 1 && log_ops[0].op == UMEM_OP_CLEAN &&
          log_ops[0].bytes == b.bytes, "clean the previous CPU-only zeros before device reuse", log_count, 0);
    CHECK(umem_free(&ledger, &b) == UMEM_OK, "release device allocation", 0, 0);

    CHECK(umem_alloc(&ledger, &r, &b) == UMEM_OK, "allocate before zero failure", 0, 0);
    zero_fail = 1;
    CHECK(umem_prepare_step(&ledger, &b, UMEM_PAGE) == UMEM_HW && umem_ready(&ledger, &b) == 0,
          "failed zero leaves CPU-only extent unprepared", 0, 0);
    zero_fail = 0;
    CHECK(umem_free(&ledger, &b) == UMEM_OK, "release unprepared extent", 0, 0);
    log_count = 0;
    CHECK(alloc_ready(dev, &b) == UMEM_OK && log_count == 1 && log_ops[0].op == UMEM_OP_CLEAN,
          "clean after partial zero failure", log_count, 0);
}

static void case_raw_lookup(void)
{
    model_reset(UMEM_MIN_CELLS);
    struct umem_buf a, again;
    struct umem_request r = req(3 * MIB, 4);
    r.flags = UMEM_RAW | UMEM_AT; r.base = 0x80000000ull; r.access = UMEM_PROT_READ | UMEM_PROT_WRITE;
    uint64_t z0 = zeroed_bytes, c0 = cleaned_bytes;
    CHECK(umem_alloc(&ledger, &r, &a) == 0 && umem_ready(&ledger, &a) == 1, "a raw buffer is ready at once", 0, 0);
    CHECK(zeroed_bytes == z0 && cleaned_bytes == c0, "no maintenance for a raw buffer", 0, 0);
    struct umem_extent e[2];
    CHECK(umem_extents_of(&ledger, 4, e, 2) == 1 && e[0].base == a.base && e[0].access == (UMEM_PROT_READ | UMEM_PROT_WRITE), "extents of an owner", 0, 0);
    CHECK(umem_lookup(&ledger, a.base, &again) == 0 && again.cell == a.cell && again.generation == a.generation, "lookup by address", 0, 0);
    CHECK(umem_lookup(&ledger, a.base + UMEM_PAGE, &again) == UMEM_NOT_OWNED && umem_lookup(&ledger, 0x90000000ull, &again) == UMEM_NOT_OWNED,
          "lookup of a non-start or a free address", 0, 0);
    CHECK(umem_free(&ledger, &again) == 0 && umem_describe(&ledger, &a, &e[0], 0) == UMEM_STALE, "free through the looked-up handle", 0, 0);
}

static void case_trim_largest(void)
{
    model_reset(UMEM_MIN_CELLS);
    struct umem_request c = req(1, 1);
    c.device_mask = UMEM_DEV_NPU;
    c.window = 4 * GIB;
    uint64_t base, bytes;
    CHECK(umem_largest(&ledger, &c, &base, &bytes) == 0, "largest", 0, 0);
    CHECK(!(base & (16 * MIB - 1)) && bytes <= 4 * GIB && base + bytes <= 4 * GIB + 0, "largest under the NPU limit", base, bytes);
    /* Take it, then trim it to what a user needed: the tail is free again and merges. */
    struct umem_request take = req(bytes, 1);
    take.device_mask = UMEM_DEV_NPU; take.flags = UMEM_AT | UMEM_RAW; take.base = base; take.window = 4 * GIB;
    struct umem_buf b;
    CHECK(umem_alloc(&ledger, &take, &b) == 0 && b.base == base && b.bytes == bytes, "take the largest", 0, 0);
    model_take(&b, &take);
    uint64_t free_before = umem_free_bytes(&ledger);
    CHECK(umem_trim(&ledger, &b, 6 * MIB) == 0, "trim", 0, 0);
    struct umem_extent e;
    CHECK(umem_describe(&ledger, &b, &e, 0) == 0 && e.bytes == 6 * MIB, "trimmed size", e.bytes, 0);
    CHECK(umem_free_bytes(&ledger) == free_before + bytes - 6 * MIB, "tail is free", 0, 0);
    mark(base + 6 * MIB, bytes - 6 * MIB, 0);
    CHECK(umem_check(&ledger) == 0, "check", umem_check(&ledger), 0);
    CHECK(umem_trim(&ledger, &b, 8 * MIB) == UMEM_INVALID && umem_trim(&ledger, &b, 4097) == UMEM_INVALID, "trim cannot grow or misalign", 0, 0);
    struct fake_space sp = {.next = 0x4000};
    uint64_t va;
    CHECK(umem_map(&ledger, &b, &cpu_ops, &sp, 0, 4096, UMEM_PROT_READ, &va) == 0, "map", 0, 0);
    CHECK(umem_trim(&ledger, &b, 4 * MIB) == UMEM_BUSY, "no trim of a mapped buffer", 0, 0);
    CHECK(umem_unmap(&ledger, &b, &cpu_ops, &sp, va) == 0 && umem_trim(&ledger, &b, 4 * MIB) == 0, "trim after unmap", 0, 0);
    mark(base + 4 * MIB, 2 * MIB, 0);
    /* The freed tail is allocatable again. */
    struct umem_buf again;
    struct umem_request t2 = req(2 * MIB, 2);
    t2.flags = UMEM_AT; t2.base = base + 4 * MIB;
    CHECK(alloc_ready(t2, &again) == 0, "reuse of the tail", 0, 0);
    CHECK(umem_largest(&ledger, &(struct umem_request){.policy = UMEM_NC}, &base, &bytes) == UMEM_NO_SPACE, "no NC memory yet", 0, 0);
}

static void case_policy(void)
{
    model_reset(UMEM_MIN_CELLS);
    struct umem_buf nc[3], wb;
    struct umem_request rn = req(UMEM_PAGE, 1);
    rn.policy = UMEM_NC;
    for (unsigned i = 0; i < 3; ++i) CHECK(alloc_ready(rn, &nc[i]) == 0, "nc alloc", i, 0);
    CHECK(converts == 1, "three small NC buffers share one converted chunk", converts, 0);
    CHECK((nc[0].base & ~(UMEM_CHUNK - 1)) == (nc[2].base & ~(UMEM_CHUNK - 1)), "same chunk", nc[0].base, nc[2].base);
    expect_policy(nc[0].base, UMEM_PAGE, UMEM_NC);
    /* No WB buffer ever lands in an NC chunk. */
    struct umem_request rw = req(UMEM_PAGE, 2);
    for (unsigned i = 0; i < 512; ++i) {
        CHECK(alloc_ready(rw, &wb) == 0, "wb alloc", i, 0);
        CHECK(model_policy[(wb.base - LOW) / UMEM_CHUNK] == UMEM_WB, "wb in a wb chunk", wb.base, 0);
    }
    CHECK(umem_check(&ledger) == 0, "check", umem_check(&ledger), 0);
    /* A larger NC buffer converts several aligned chunks. */
    struct umem_buf big;
    struct umem_request rb = req(5 * MIB, 3);
    rb.policy = UMEM_NC;
    unsigned before = converts;
    CHECK(alloc_ready(rb, &big) == 0 && converts - before == 3, "a 5 MiB NC buffer needs three chunks", converts - before, 0);
    expect_policy(big.base, big.bytes, UMEM_NC);
    /* A failing hook leaves the ledger consistent and the request refused. */
    convert_fail = 1;
    struct umem_buf f;
    struct umem_request rf = req(4 * MIB, 4);
    rf.policy = UMEM_NC;
    uint64_t free_before = umem_free_bytes(&ledger);
    CHECK(umem_alloc(&ledger, &rf, &f) == UMEM_HW, "failed conversion", 0, 0);
    CHECK(umem_free_bytes(&ledger) == free_before && umem_check(&ledger) == 0, "consistent after a failed conversion", umem_check(&ledger), 0);
    convert_fail = 0;
    /* NO_CONVERT refuses instead of converting. */
    rf.flags = UMEM_NO_CONVERT;
    rf.bytes = 64 * MIB;
    CHECK(umem_alloc(&ledger, &rf, &f) == UMEM_NO_SPACE, "no conversion allowed", 0, 0);
    /* Free the NC buffers: the chunks stay NC and a new NC request reuses them with no conversion. */
    CHECK(umem_free(&ledger, &big) == 0, "free", 0, 0);
    before = converts;
    CHECK(alloc_ready(rb, &big) == 0 && converts == before, "freed NC chunks are reused", converts - before, 0);
    /* A pinned NC buffer in an unconverted chunk converts it. */
    struct umem_buf pin;
    struct umem_request rp = req(UMEM_PAGE, 5);
    rp.policy = UMEM_NC; rp.flags = UMEM_AT; rp.base = 0x140000000ull;
    CHECK(alloc_ready(rp, &pin) == 0 && pin.base == rp.base, "pinned NC", 0, 0);
    expect_policy(pin.base, pin.bytes, UMEM_NC);
    CHECK(umem_check(&ledger) == 0, "check", umem_check(&ledger), 0);
}

/* WB memory runs out while NC chunks are free: the free NC chunks convert back. */
static void case_convert_back(void)
{
    model_reset(UMEM_MIN_CELLS);
    struct umem_range tiny[1] = {{LOW, 8 * UMEM_CHUNK}};
    static uint8_t chunks[16];
    free(cells0);
    cells0 = calloc(UMEM_MIN_CELLS, umem_cell_bytes());
    memset(meta_map, 0, sizeof meta_map);
    memset(model_policy, 0, sizeof model_policy);
    CHECK(umem_init(&ledger, &hooks, cells0, UMEM_MIN_CELLS, chunks, LOW, 16, tiny, 1) == 0, "tiny init", 0, 0);
    observe_initial_totals();
    struct umem_buf nc, wb;
    struct umem_request rn = req(2 * UMEM_CHUNK, 1);
    rn.policy = UMEM_NC;
    CHECK(alloc_ready(rn, &nc) == 0, "nc", 0, 0);
    CHECK(umem_free(&ledger, &nc) == 0, "free nc", 0, 0);
    struct umem_request rw = req(6 * UMEM_CHUNK, 2);
    CHECK(alloc_ready(rw, &wb) == 0, "wb that needs the converted chunks back", 0, 0);
    expect_policy(wb.base, wb.bytes, UMEM_WB);
    CHECK(umem_check(&ledger) == 0, "check", umem_check(&ledger), 0);
}

static int stop_at_first(void *ctx, const struct umem_extent *extent)
{
    uint64_t *base = ctx;
    CHECK(locks == 1 && !*base, "one callback under the ledger lock", locks, *base);
    *base = extent->base;
    return 1;
}

/* A growing heap claims the next low page. Stack backing comes from the high end.
 * The ledger needs its own page before either caller has filled this run. */
static void case_growth_placement(void)
{
    const struct umem_range range = {LOW, UMEM_CHUNK};
    for (unsigned high = 0; high < 2; ++high) {
        model_reset(UMEM_MIN_CELLS);
        CHECK(!umem_init(&ledger, &hooks, cells0, UMEM_MIN_CELLS, chunk_storage, LOW, CHUNKS, &range, 1),
              "one free run", high, 0);
        observe_initial_totals();
        struct umem_request r = {.bytes = UMEM_PAGE, .owner = 1, .flags = UMEM_AT | UMEM_RAW};
        for (unsigned i = 0; i < UMEM_MIN_CELLS && !ledger.meta_bytes; ++i) {
            struct umem_buf b;
            r.base = high ? LOW + UMEM_CHUNK - (i + 1) * UMEM_PAGE : LOW + i * UMEM_PAGE;
            CHECK(!umem_alloc(&ledger, &r, &b) && b.base == r.base, "metadata displaced request", high, i);
        }
        CHECK(ledger.meta_bytes == UMEM_PAGE && !umem_check(&ledger), "growth placement", high, ledger.meta_bytes);
    }
}

static void case_growth_refused(void)
{
    model_reset(UMEM_MIN_CELLS);
    const struct umem_range range = {LOW, UMEM_CHUNK};
    CHECK(umem_init(&ledger, &hooks, cells0, UMEM_MIN_CELLS, chunk_storage, LOW, CHUNKS, &range, 1) == 0,
          "one-chunk init", 0, 0);
    observe_initial_totals();
    struct umem_request r = {.bytes = UMEM_CHUNK, .policy = UMEM_NC, .owner = 1, .flags = UMEM_RAW};
    struct umem_buf buf, allocations[UMEM_MIN_CELLS];
    CHECK(umem_alloc(&ledger, &r, &buf) == 0 && umem_free(&ledger, &buf) == 0, "convert the only chunk", 0, 0);
    r.bytes = UMEM_PAGE;
    unsigned count = 0;
    while (count < UMEM_MIN_CELLS && umem_alloc(&ledger, &r, &allocations[count]) == 0) ++count;
    CHECK(count >= 2 && count < UMEM_MIN_CELLS, "exhausted initial cells", count, ledger.spare_count);
    uint64_t free = umem_free_bytes(&ledger), spare = ledger.spare_count, generation = ledger.generation;
    unsigned before = converts;
    CHECK(free >= r.bytes && umem_alloc(&ledger, &r, &buf) == UMEM_NO_META,
          "growth requires existing write-back memory", free, r.bytes);
    CHECK(!locks && !ledger.meta_bytes && umem_free_bytes(&ledger) == free && ledger.spare_count == spare &&
          ledger.generation == generation && converts == before && !umem_check(&ledger),
          "growth refusal preserves the ledger and releases its lock", ledger.spare_count, spare);

    struct umem_extent first[2];
    CHECK(umem_extents_of(&ledger, r.owner, first, 2) == count &&
          first[0].base == allocations[0].base && first[1].base == allocations[1].base,
          "ordered extent count with a short output", count, 0);
    uint64_t visited = 0;
    CHECK(umem_for_each(&ledger, r.owner, stop_at_first, &visited) == 1 && visited == first[0].base && !locks,
          "early visitor stop preserves order and unlocks", visited, first[0].base);

    CHECK(!umem_free(&ledger, &allocations[count - 1]) && !umem_alloc(&ledger, &r, &buf) &&
          buf.base == allocations[count - 1].base && !umem_check(&ledger),
          "allocation resumes after a cell is released", buf.base, allocations[count - 1].base);
}

/* ---- randomized sequence against the model ---- */
static uint64_t rng_state = 88172645463325252ull;
static uint64_t rnd(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17; return rng_state; }

struct live { struct umem_buf b; struct umem_request r; };
static struct live *held;
static unsigned held_count, held_capacity;

static int cmp_u32(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }
static void random_ops(unsigned ops, unsigned target_live, uint64_t max_bytes, unsigned check_every, int measure)
{
    uint64_t worst_alloc = 0, worst_free = 0, sum_free = 0, frees = 0;
    uint64_t plain_count = 0, worst_constrained = 0;
    uint32_t *alloc_steps = measure ? malloc(sizeof(uint32_t) * ops) : 0;
    uint32_t last_generation = 0;
    for (unsigned i = 0; i < ops; ++i) {
        int do_free = held_count && (held_count >= target_live || (rnd() % 100) < 45);
        if (do_free) {
            unsigned k = (unsigned)(rnd() % held_count);
            struct live l = held[k];
            held[k] = held[--held_count];
            uint64_t s0 = ledger.steps;
            CHECK(umem_free(&ledger, &l.b) == 0, "free", k, 0);
            uint64_t d = ledger.steps - s0;
            if (d > worst_free) worst_free = d;
            sum_free += d; ++frees;
            model_give(&l.b);
        } else {
            struct umem_request r = req(UMEM_PAGE * (1 + rnd() % (max_bytes / UMEM_PAGE)), (uint16_t)(1 + rnd() % 5));
            uint64_t pick = rnd() % 100;
            if (pick < 12) r.policy = UMEM_NC;
            if (pick >= 12 && pick < 20) r.device_mask = UMEM_DEV_NPU;
            if (pick >= 20 && pick < 26) r.device_mask = UMEM_DEV_GPU;
            if (pick >= 26 && pick < 32) r.phys_max = 0x100000000ull;
            if (pick >= 32 && pick < 36) r.window = UMEM_PAGE << (rnd() % 6 + 4);
            if (pick >= 36 && pick < 44) r.align = UMEM_PAGE << (rnd() % 9);
            if (r.window && r.bytes > r.window) r.bytes = r.window;
            uint64_t eff_align = r.align > UMEM_PAGE ? r.align : UMEM_PAGE;
            if ((r.device_mask & UMEM_DEV_NPU)) { uint64_t n = r.bytes >= 16 * MIB ? 16 * MIB : r.bytes >= MIB ? MIB : r.bytes >= 64 * 1024 ? 64 * 1024 : UMEM_PAGE; if (n > eff_align) eff_align = n; }
            if ((r.device_mask & UMEM_DEV_GPU) && r.bytes >= 256 * 1024 && eff_align < 256 * 1024) eff_align = 256 * 1024;
            uint64_t limit = r.device_mask ? 0x100000000ull : 0;
            if (limit && (!r.phys_max || limit < r.phys_max)) r.phys_max = limit;
            struct umem_buf b;
            uint64_t s0 = ledger.steps;
            int s = umem_alloc(&ledger, &r, &b);
            uint64_t d = ledger.steps - s0;
            if (s == UMEM_NO_SPACE) continue;
            CHECK(s == 0, "alloc", s, i);
            if (d > worst_alloc) worst_alloc = d;
            int plain = !r.policy && !r.device_mask && !r.phys_max && !r.window && !r.align;
            if (plain) { if (alloc_steps) alloc_steps[plain_count] = (uint32_t)d; ++plain_count; }
            else if (d > worst_constrained) worst_constrained = d;
            if (d > worst_alloc) worst_alloc = d;

            CHECK(b.generation > last_generation || b.generation < last_generation / 2 || last_generation == 0, "generation order", b.generation, last_generation);
            last_generation = b.generation;
            struct umem_request chk = r; chk.align = eff_align;
            model_take(&b, &chk);
            while (umem_prepare_step(&ledger, &b, 0) == 0) {}
            if (held_count == held_capacity) { held_capacity = held_capacity ? held_capacity * 2 : 1024; held = realloc(held, held_capacity * sizeof *held); }
            held[held_count++] = (struct live){b, r};
        }
        if (check_every && i % check_every == 0) CHECK(umem_check(&ledger) == 0, "check", umem_check(&ledger), i);
    }
    CHECK(umem_check(&ledger) == 0, "check after the sequence", umem_check(&ledger), 0);
    if (measure) {
        qsort(alloc_steps, (size_t)plain_count, sizeof(uint32_t), cmp_u32);
        uint64_t p99 = alloc_steps[plain_count * 99 / 100], worst_plain = alloc_steps[plain_count - 1];
        printf("  %u live: unconstrained acquire %" PRIu64 " steps at the 99th percentile, %" PRIu64 " worst; constrained acquire %"
               PRIu64 " worst (a request with an alignment, window, limit or non-default policy visits every free extent of the\n"
               "  classes it can fit); release %" PRIu64 " mean, %" PRIu64 " worst\n", held_count, p99, worst_plain, worst_constrained,
               sum_free / frees, worst_free);
        CHECK(p99 <= 400 && worst_plain <= 800 && worst_free <= 400, "step budget", p99, worst_plain);
        free(alloc_steps);
    }
}

static void drain(void)
{
    while (held_count) {
        struct live l = held[--held_count];
        CHECK(umem_free(&ledger, &l.b) == 0, "drain free", 0, 0);
        model_give(&l.b);
    }
    CHECK(umem_check(&ledger) == 0, "drained check", umem_check(&ledger), 0);
    /* Everything is free except the ledger's own pages. */
    struct umem_extent e[1];
    CHECK(ledger.free_bytes == ledger.usable_bytes - ledger.meta_bytes, "free bytes after a drain", ledger.free_bytes, ledger.meta_bytes);
    (void)e;
}

static void case_random(void)
{
    model_reset(UMEM_MIN_CELLS);
    random_ops(60000, 300, 64 * MIB, 500, 0);
    drain();
    model_reset(UMEM_MIN_CELLS);
    random_ops(80000, 2000, 2 * MIB, 2000, 0);
    drain();
}

static void case_scale(void)
{
    model_reset(UMEM_MIN_CELLS);
    random_ops(400000, 100000, 128 * 1024, 100000, 1);
    CHECK(held_count > 30000, "live buffers at scale", held_count, 0);
    printf("  metadata %" PRIu64 " KiB for %u buffers, %" PRIu64 " pages grown at run time\n", ledger.meta_bytes / 1024, held_count,
           ledger.meta_bytes / UMEM_PAGE);
    drain();
}

int main(void)
{
    static const struct { const char *name; void (*run)(void); } cases[] = {
        {"basic", case_basic}, {"lower-bound", case_lower_bound}, {"handles", case_handles}, {"prepare", case_prepare}, {"handoff", case_handoff},
        {"maps", case_maps}, {"map-races", case_map_races}, {"extent-holds", case_extent_holds}, {"cpu-only", case_cpu_only}, {"raw-lookup", case_raw_lookup}, {"trim-largest", case_trim_largest}, {"policy", case_policy}, {"convert-back", case_convert_back},
        {"growth-placement", case_growth_placement}, {"growth-refused", case_growth_refused},
        {"random", case_random}, {"scale", case_scale},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        printf("%s\n", cases[i].name);
        cases[i].run();
    }
    printf("UMEM-LEDGER PASS\n");
    return 0;
}
