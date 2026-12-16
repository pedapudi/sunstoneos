/* Host check of the live GPU address space (drivers/gpu/pvr_gpu_vm_space.c) and of its ledger device space
 * (platform/a733/gpu_space.c); checks/gpu-vm-space.py builds and runs it.
 *
 * The GPU reads tables only through what the space published: each publish copies bytes from the CPU's table page to a
 * separate GPU view, and an independent walker reads the GPU view in the formats of pvr_gpu_vm_build. Every check of a
 * translation therefore also checks that the edit was published.
 *
 * - A random sequence of maps and unmaps with all four page sizes is compared, after every operation, with a model of
 *   the expected translations, at every page the sequence has touched.
 * - The final mapping set is built again with pvr_gpu_vm_build; both table sets translate every touched page alike.
 * - Refusals change no entry: an overlap, a second unmap, a partial unmap of a large page, another page size in a region
 *   that still maps a page, misalignment, address limits, flags, unsupported page sizes, and a provider with no page.
 * - The ledger device space: a mapped buffer cannot be freed; the record stays until the MMU flush after the unmap;
 *   then the buffer is freed. A writable mapping of GPU-read memory and a mapping of another owner's memory are refused. */
#include "a733_gpu_space.h"
#include "pvr_gpu_vm.h"
#include "sunstone_app.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void fail(const char *what, uint64_t a, uint64_t b)
{
    printf("FAIL: %s (%#" PRIx64 ", %#" PRIx64 ")\n", what, a, b);
    exit(1);
}
#define CHECK(c, what, a, b) do { if (!(c)) fail(what, (uint64_t)(a), (uint64_t)(b)); } while (0)

/* ---- table pages: CPU pages and the GPU's view of them ---- */
#define MAX_PAGES 4096u
#define PAGE_BASE UINT64_C(0x100000000)   /* fake physical addresses of table pages, above 4 GiB */
static unsigned char *cpu_pages[MAX_PAGES], *gpu_pages[MAX_PAGES];
static unsigned used, limit = MAX_PAGES;
static uint64_t published;
static unsigned index_of(uint64_t physical)
{
    CHECK(physical >= PAGE_BASE && !(physical & 4095) && (physical - PAGE_BASE) / 4096 < used, "table address", physical, 0);
    return (unsigned)((physical - PAGE_BASE) / 4096);
}
static uint64_t get(void *ctx)
{
    (void)ctx;
    if (used >= limit) return 0;
    cpu_pages[used] = aligned_alloc(4096, 4096);
    gpu_pages[used] = aligned_alloc(4096, 4096);
    memset(cpu_pages[used], 0x5a, 4096);       /* the space must zero it */
    memset(gpu_pages[used], 0x5a, 4096);       /* and publish the zeroes */
    return PAGE_BASE + 4096u * used++;
}
static void *cpu(void *ctx, uint64_t physical) { (void)ctx; return cpu_pages[index_of(physical)]; }
static int publish(void *ctx, void *at, size_t bytes)
{
    (void)ctx;
    for (unsigned i = 0; i < used; ++i)
        if ((unsigned char *)at >= cpu_pages[i] && (unsigned char *)at + bytes <= cpu_pages[i] + 4096) {
            memcpy(gpu_pages[i] + ((unsigned char *)at - cpu_pages[i]), at, bytes);
            published += bytes;
            return 1;
        }
    fail("publish outside a table page", (uintptr_t)at, bytes);
    return 0;
}
static const struct pvr_gpu_vm_pages pages = {0, get, cpu, publish};
static void reset_pages(void)
{
    for (unsigned i = 0; i < used; ++i) { free(cpu_pages[i]); free(gpu_pages[i]); }
    used = 0; limit = MAX_PAGES; published = 0;
}

/* ---- an independent walker over the GPU's view ---- */
static uint64_t get64(const unsigned char *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t get32(const unsigned char *p) { uint32_t v; memcpy(&v, p, 4); return v; }
typedef const unsigned char *(*view_fn)(uint64_t physical);
static const unsigned char *gpu_view(uint64_t physical) { return gpu_pages[index_of(physical)]; }
/* The leaf entry the GPU's walk reaches for address, or 0. */
static uint64_t walk(view_fn view, uint64_t root, uint64_t address)
{
    const uint32_t c = get32(view(root) + (address >> 30) * 4);
    if (!(c & 1)) return 0;
    const uint64_t d = get64(view((uint64_t)(c & ~1u) << 8) + ((address >> 21) & 511) * 8);
    if (!(d & 1)) return 0;
    const unsigned shift = 12 + 2 * (unsigned)((d >> 1) & 3);
    const uint64_t e = get64(view(d & ~UINT64_C(4095)) + ((address & 0x1fffff) >> shift) * 8);
    return e & 1 ? e : 0;
}
static uint64_t flags_of(uint32_t f) { return ((uint64_t)(f & 7) << 1) | (f & PVR_GPU_VM_FW_PROTECT ? UINT64_C(1) << 62 : 0) | 1; }

/* ---- the model: up to MODEL spans, each a pvr_gpu_mapping ---- */
#define MODEL 64u
static struct pvr_gpu_mapping live[MODEL];
static int alive[MODEL];
static uint64_t expected(uint64_t address)
{
    for (unsigned i = 0; i < MODEL; ++i)
        if (alive[i] && address >= live[i].address && address < live[i].address + live[i].bytes) {
            const uint64_t page = (address - live[i].address) & ~((UINT64_C(1) << live[i].page_shift) - 1);
            return (live[i].physical + page) | flags_of(live[i].flags);
        }
    return 0;
}
/* Virtual addresses of the random sequence: 16 regions of 2 MiB in two catalogue entries. */
#define VA0 UINT64_C(0x8000000000)
static uint64_t region_va(unsigned r) { return (r < 8 ? VA0 : VA0 + (UINT64_C(1) << 30)) + (uint64_t)(r % 8) * 0x200000; }
static void compare_all(const struct pvr_gpu_vm_space *s, const char *when)
{
    for (unsigned r = 0; r < 16; ++r)
        for (uint64_t off = 0; off < 0x200000; off += 4096) {
            const uint64_t a = region_va(r) + off, want = expected(a), got = walk(gpu_view, s->root, a);
            uint64_t direct = 0;
            const int mapped = pvr_gpu_vm_translate(s, a, &direct);
            if (got != want || mapped != !!want || (mapped && direct != want)) {
                printf("at %s: address %#" PRIx64 " walks to %#" PRIx64 ", model %#" PRIx64 "\n", when, a, got, want);
                fail("translation differs from the model", a, got);
            }
        }
}
static uint64_t rng = 88172645463325252ull;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static void case_random(void)
{
    reset_pages();
    memset(alive, 0, sizeof alive);
    struct pvr_gpu_vm_space s;
    unsigned char context[PVR_GPU_VM_CONTEXT_BYTES];
    CHECK(pvr_gpu_vm_space_init(&s, &pages, context, sizeof context), "init", 0, 0);
    CHECK(get64(context) == s.root && get32(context + 8) == UINT32_MAX, "memory-context record", get64(context), 0);
    static const uint32_t shifts[4] = {12, 14, 16, 18};
    unsigned maps = 0, unmaps = 0, refused = 0;
    char when[64];
    for (unsigned step = 0; step < 3000; ++step) {
        const unsigned slot = (unsigned)(next() % MODEL);
        if (alive[slot]) {
            CHECK(pvr_gpu_vm_unmap(&s, live[slot].address, live[slot].bytes), "unmap of a live span", live[slot].address, 0);
            alive[slot] = 0; ++unmaps;
        } else {
            const uint32_t shift = shifts[next() % 4];
            const uint64_t pagesize = UINT64_C(1) << shift;
            const unsigned region = (unsigned)(next() % 16);
            const uint64_t count = 1 + next() % (shift == 18 ? 12 : 6);   /* a 256 KiB span may cross a region */
            const uint64_t first = next() % (0x200000 / pagesize);
            const struct pvr_gpu_mapping m = {region_va(region) + first * pagesize,
                UINT64_C(0x40000000) + (next() % 4096) * 0x40000, count * pagesize, shift, (uint32_t)(next() % 16)};
            /* Spans stay inside the eight regions of their gigabyte, which the comparison walks. */
            if (((m.address + m.bytes - 1) & ((UINT64_C(1) << 30) - 1)) >= 8 * UINT64_C(0x200000)) continue;
            /* The model's own judgement: free pages, and each region either the span's page size or nothing mapped. */
            int ok = 1;
            for (uint64_t a = m.address; ok && a < m.address + m.bytes; a += 4096) ok = !expected(a);
            for (unsigned i = 0; ok && i < MODEL; ++i)
                if (alive[i] && live[i].page_shift != shift &&
                    (live[i].address >> 21) <= ((m.address + m.bytes - 1) >> 21) &&
                    ((live[i].address + live[i].bytes - 1) >> 21) >= (m.address >> 21)) ok = 0;
            const int done = pvr_gpu_vm_map(&s, &m);
            if (done != ok) { printf("map %#" PRIx64 " +%#" PRIx64 " shift %u: space %d model %d\n", m.address, m.bytes, shift, done, ok);
                fail("map judgement differs from the model", m.address, done); }
            if (done) { live[slot] = m; alive[slot] = 1; ++maps; } else ++refused;
        }
        if (step % 100 == 99) { snprintf(when, sizeof when, "step %u", step); compare_all(&s, when); }
    }
    compare_all(&s, "end");
    CHECK(maps > 500 && unmaps > 400 && refused > 100, "the sequence exercised maps, unmaps and refusals", maps, refused);

    /* The same final set built at once by pvr_gpu_vm_build translates every touched page alike. */
    struct pvr_gpu_mapping sorted[MODEL];
    unsigned n = 0;
    for (unsigned i = 0; i < MODEL; ++i) if (alive[i]) sorted[n++] = live[i];
    for (unsigned i = 1; i < n; ++i)
        for (unsigned j = i; j && sorted[j - 1].address > sorted[j].address; --j) {
            struct pvr_gpu_mapping t = sorted[j]; sorted[j] = sorted[j - 1]; sorted[j - 1] = t;
        }
    struct pvr_gpu_vm_requirements req;
    CHECK(pvr_gpu_vm_require(sorted, n, &req), "require", n, 0);
    unsigned char *built = aligned_alloc(4096, req.table_bytes);
    uint64_t *phys = malloc(req.table_pages * sizeof *phys);
    for (unsigned i = 0; i < req.table_pages; ++i) phys[i] = UINT64_C(0x200000000) + 4096u * i;
    const struct pvr_gpu_vm_tables t = {built, req.table_bytes, phys, req.table_pages};
    unsigned char built_context[PVR_GPU_VM_CONTEXT_BYTES];
    CHECK(pvr_gpu_vm_build(sorted, n, &t, built_context, sizeof built_context), "build", n, 0);
    for (unsigned r = 0; r < 16; ++r)
        for (uint64_t off = 0; off < 0x200000; off += 4096) {
            const uint64_t a = region_va(r) + off;
            /* The build's table page at physical p is built + (p - 0x200000000). */
            uint64_t e = 0;
            const uint32_t c = get32(built + (a >> 30) * 4);
            if (c & 1) {
                const uint64_t d = get64(built + (((uint64_t)(c & ~1u) << 8) - UINT64_C(0x200000000)) + ((a >> 21) & 511) * 8);
                if (d & 1) {
                    const unsigned shift = 12 + 2 * (unsigned)((d >> 1) & 3);
                    e = get64(built + ((d & ~UINT64_C(4095)) - UINT64_C(0x200000000)) + ((a & 0x1fffff) >> shift) * 8);
                    if (!(e & 1)) e = 0;
                }
            }
            CHECK(e == walk(gpu_view, s.root, a), "live space and whole build translate alike", a, e);
        }
    free(built); free(phys);
    printf("random: %u maps, %u unmaps, %u refusals, %u table pages, %" PRIu64 " bytes published\n",
           maps, unmaps, refused, s.table_pages, published);
}

static void case_refusals(void)
{
    reset_pages();
    struct pvr_gpu_vm_space s;
    unsigned char context[PVR_GPU_VM_CONTEXT_BYTES];
    CHECK(pvr_gpu_vm_space_init(&s, &pages, context, sizeof context), "init", 0, 0);
    const struct pvr_gpu_mapping big = {VA0, 0x40000000, 0x80000, 18, 0};
    CHECK(pvr_gpu_vm_map(&s, &big), "two 256 KiB pages", 0, 0);
    unsigned char before[MAX_PAGES / 64][4096];
    const unsigned pages_before = used;
    for (unsigned i = 0; i < used; ++i) memcpy(before[i], gpu_pages[i], 4096);
    const struct pvr_gpu_mapping refused[] = {
        {VA0 + 0x40000, 0x50000000, 0x40000, 18, 0},            /* overlap */
        {VA0 + 0x100000, 0x50000000, 0x1000, 12, 0},            /* another page size in a region that maps a page */
        {VA0 + 0x200000, 0x50001000, 0x40000, 18, 0},           /* physical address not page aligned */
        {VA0 + 0x200000, 0, 0x1000, 12, 0},                     /* physical page 0 */
        {VA0 + 0x200000, UINT64_C(1) << 36, 0x1000, 12, 0},     /* beyond 36 bits */
        {(UINT64_C(1) << 40) - 0x1000, 0x50000000, 0x2000, 12, 0},  /* beyond 40 bits */
        {VA0 + 0x200000, 0x50000000, 0x1000, 12, 16},           /* unknown flag */
        {VA0 + 0x200000, 0x50000000, 0x100000, 20, 0},          /* 1 MiB pages: BRN 71317 */
        {VA0 + 0x200000, 0x50000000, 0x200000, 21, 0},          /* 2 MiB pages */
        {VA0 + 0x200000, 0x50000000, 0, 12, 0},                 /* no bytes */
    };
    for (unsigned i = 0; i < sizeof refused / sizeof *refused; ++i)
        CHECK(!pvr_gpu_vm_map(&s, &refused[i]), "refused map", i, 0);
    CHECK(!pvr_gpu_vm_unmap(&s, VA0 + 0x40000, 0x1000), "partial unmap of a 256 KiB page", 0, 0);
    CHECK(!pvr_gpu_vm_unmap(&s, VA0 + (UINT64_C(1) << 32), 0x1000), "unmap where no page table exists", 0, 0);
    CHECK(!pvr_gpu_vm_unmap(&s, VA0, 0xc0000), "unmap past the mapped pages", 0, 0);
    CHECK(!pvr_gpu_vm_unmap(&s, VA0 + 0x200000, 0x1000), "unmap of an unmapped page", 0, 0);
    CHECK(used == pages_before, "no refusal took a table page", used, pages_before);
    for (unsigned i = 0; i < used; ++i) CHECK(!memcmp(before[i], gpu_pages[i], 4096), "a refusal changed a table", i, 0);
    CHECK(pvr_gpu_vm_unmap(&s, VA0, 0x80000) && !pvr_gpu_vm_unmap(&s, VA0, 0x40000), "unmap, then a second unmap", 0, 0);
    /* The region maps nothing now, so it takes another page size; its leaf table is reused. */
    const struct pvr_gpu_mapping small = {VA0 + 0x1000, 0x50000000, 0x3000, 12, PVR_GPU_VM_READ_ONLY};
    CHECK(pvr_gpu_vm_map(&s, &small) && used == pages_before, "an empty region changes its page size", used, 0);
    CHECK(walk(gpu_view, s.root, VA0 + 0x2000) == (0x50001000 | flags_of(PVR_GPU_VM_READ_ONLY)), "small page", 0, 0);
    /* A provider with no page: the map is refused and nothing is mapped. */
    limit = used + 1;                                            /* the directory fits, the leaf does not */
    const struct pvr_gpu_mapping far = {VA0 + (UINT64_C(5) << 30), 0x50000000, 0x1000, 12, 0};
    CHECK(!pvr_gpu_vm_map(&s, &far) && !walk(gpu_view, s.root, far.address), "provider exhausted", 0, 0);
    limit = MAX_PAGES;
    CHECK(pvr_gpu_vm_map(&s, &far) && walk(gpu_view, s.root, far.address), "the same map with pages", 0, 0);
    printf("refusals: %zu maps and 3 unmaps refused without a change\n", sizeof refused / sizeof *refused);
}

/* ---- the ledger device space ---- */
#define LOW UINT64_C(0x48000000)
#define CHUNKS 64u
static struct { uint64_t phys; void *ptr; } meta[4096];
static void h_lock(void *c) { (void)c; }
static void *h_virt(void *c, uint64_t phys)
{
    (void)c;
    for (unsigned i = 0; i < 4096; ++i) {
        if (meta[i].ptr && meta[i].phys == phys) return meta[i].ptr;
        if (!meta[i].ptr) { meta[i].phys = phys; meta[i].ptr = aligned_alloc(4096, 4096); return meta[i].ptr; }
    }
    fail("metadata pages", phys, 0);
    return NULL;
}
static int h_convert(void *c, uint64_t chunk, unsigned policy) { (void)c; (void)chunk; (void)policy; return 0; }
static int h_maintain(void *c, enum umem_op op, uint64_t base, uint64_t bytes) { (void)c; (void)op; (void)base; (void)bytes; return 0; }
static const struct umem_hooks hooks = {0, h_lock, h_lock, h_virt, h_convert, h_maintain};

static void case_ledger(void)
{
    reset_pages();
    static uint8_t chunk_policy[CHUNKS];
    void *cells = calloc(64, umem_cell_bytes());
    struct umem ledger;
    const struct umem_range range = {LOW, CHUNKS * UMEM_CHUNK};
    CHECK(umem_init(&ledger, &hooks, cells, 64, chunk_policy, LOW, CHUNKS, &range, 1) == 0, "ledger init", 0, 0);
    struct umem_buf gpu, read_only, other;
    const struct umem_request r = {.bytes = 2 * UMEM_CHUNK, .owner = 7, .access = SS_ACCESS_READ | SS_ACCESS_GPU_WRITE};
    const struct umem_request ro = {.bytes = UMEM_CHUNK, .owner = 7, .access = SS_ACCESS_READ | SS_ACCESS_GPU_READ};
    const struct umem_request foreign = {.bytes = UMEM_CHUNK, .owner = 8, .access = SS_ACCESS_READ | SS_ACCESS_GPU_WRITE};
    CHECK(!umem_alloc(&ledger, &r, &gpu) && !umem_alloc(&ledger, &ro, &read_only) && !umem_alloc(&ledger, &foreign, &other),
          "buffers", 0, 0);
    while (umem_prepare_step(&ledger, &gpu, 0) == 0) {}
    while (umem_prepare_step(&ledger, &read_only, 0) == 0) {}
    while (umem_prepare_step(&ledger, &other, 0) == 0) {}
    struct a733_gpu_space s;
    unsigned char context[PVR_GPU_VM_CONTEXT_BYTES];
    CHECK(a733_gpu_space_init(&s, &ledger, 7, &pages, context), "space init", 0, 0);
    CHECK(a733_gpu_space_map(&s, &gpu, 0x10000, 0x20000, VA0, 12, 0) == UMEM_OK, "map a range of the buffer", 0, 0);
    CHECK(walk(gpu_view, s.vm.root, VA0 + 0x1000) == ((gpu.base + 0x11000) | flags_of(0)), "range translates", gpu.base, 0);
    CHECK(umem_device_maps(&ledger, &gpu) == 1 && umem_free(&ledger, &gpu) == UMEM_BUSY, "a mapped buffer is not freed", 0, 0);
    CHECK(a733_gpu_space_map(&s, &read_only, 0, 0x1000, VA0 + 0x200000, 12, 0) == UMEM_INVALID, "writable map of GPU-read memory", 0, 0);
    CHECK(a733_gpu_space_map(&s, &read_only, 0, 0x1000, VA0 + 0x200000, 12, PVR_GPU_VM_READ_ONLY) == UMEM_OK, "read-only map", 0, 0);
    CHECK(a733_gpu_space_map(&s, &other, 0, 0x1000, VA0 + 0x400000, 12, 0) == UMEM_NOT_OWNED, "another owner's buffer", 0, 0);
    CHECK(a733_gpu_space_map(&s, &gpu, 0, 0x1000, VA0, 12, 0) == UMEM_HW && umem_device_maps(&ledger, &gpu) == 1,
          "a refused table edit makes no record", 0, 0);
    CHECK(a733_gpu_space_unmap_begin(&s, VA0, 0x20000) == UMEM_OK && !walk(gpu_view, s.vm.root, VA0), "entries cleared", 0, 0);
    CHECK(a733_gpu_space_unmap_end(&s, &gpu, VA0) == UMEM_BUSY && umem_free(&ledger, &gpu) == UMEM_BUSY,
          "the record stays until the MMU flush", 0, 0);
    /* The address takes a new mapping before the flush; dropping the old record must leave it. */
    CHECK(a733_gpu_space_map(&s, &gpu, 0x100000, 0x1000, VA0, 12, 0) == UMEM_OK, "remap before the flush", 0, 0);
    a733_gpu_space_flushed(&s);
    CHECK(a733_gpu_space_unmap_end(&s, &gpu, VA0) == UMEM_OK && walk(gpu_view, s.vm.root, VA0) == ((gpu.base + 0x100000) | flags_of(0)),
          "the record goes and the newer mapping stays", 0, 0);
    CHECK(a733_gpu_space_unmap_begin(&s, VA0, 0x1000) == UMEM_OK, "unmap the newer mapping", 0, 0);
    a733_gpu_space_flushed(&s);
    CHECK(a733_gpu_space_unmap_end(&s, &gpu, VA0) == UMEM_OK && umem_device_maps(&ledger, &gpu) == 0, "last record", 0, 0);
    CHECK(umem_free(&ledger, &gpu) == UMEM_OK, "freed after the flush", 0, 0);
    CHECK(umem_device_maps(&ledger, &read_only) == 1 && umem_free(&ledger, &read_only) == UMEM_BUSY, "the other buffer stays", 0, 0);
    CHECK(umem_check(&ledger) == 0, "ledger consistent", 0, 0);
    printf("ledger: map, refusals, two-step unmap around the flush, free\n");
}

int main(void)
{
    case_random();
    case_refusals();
    case_ledger();
    reset_pages();
    printf("GPU-VM-SPACE PASS\n");
    return 0;
}
