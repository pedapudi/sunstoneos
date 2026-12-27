/* Host test of the OS-image IOMMU owner (drivers/iommu/a733_iommu_owner.c) against a register and page-walk model.
 * The model keeps every register word of both banks and walks a master's IOVA from its own bank's TTB through table
 * memory, as the hardware does. One session grants G2D (master 10) and the decoder (masters 6 and 7); all three sit
 * on bank 1, so they must share the one directory. Cases:
 *  1 G2D attaches first: the register sequence is the vendor hw_init order, touching only the micro sets of master
 *    10 (translated) and USB master 0 (bypassed); both banks' TTB name the one directory and both banks are enabled;
 *  2 the decoder attaches later: no TTB, enable or global flush write; the TLB and page-walk caches are invalidated
 *    over each new span; masters 6 and 7 stop bypassing; one directory allocation in total;
 *  3 every page of every span walks to its physical address from bank 1's TTB, with its access bits; G2D's pages
 *    still walk after the decoder's attach;
 *  4 an overlapping span, an absent master and an attached master are refused with no register access;
 *  5 a bank already enabled at entry is refused with no write, and the clock lease is returned;
 *  6 a clean master's scan records and acknowledges the faults of other masters in its bank without reporting
 *    them as its own. A fault remains visible to its owner after the hardware status has cleared;
 *  7 unmap removes the walk; map across a 4 MiB boundary adds one table per window;
 *  8 detaching G2D keeps the banks enabled; detaching the decoder last disables both, releases every table and the
 *    clock lease;
 *  9 a register that reads back a different value faults the owner with the readback step, the offset and the value
 *    read; the detach then disables both banks and releases every table and the clock lease;
 * 10 the last detach flushes the masters it detaches and USB, and touches no register of one detached earlier, whose
 *    power domain may be off (case 8);
 * 11 a detach scans the master's fault words before it bypasses the master (case 8);
 * 12 a later attach that fails among its masters' micro writes leaves them attached, so one detach of every master
 *    bypasses them all, flushes them, disables both banks and releases every table and the clock lease;
 * 13 G2D attaches first, then CSI (master 1, bank 0): both attach, and the first attach wrote bank 0's prefetch word
 *    0x30079 (the CSI and ISP bits clear) and bank 1's 0x3007f; the later attach writes neither word, and each
 *    master's pages walk from its own bank;
 * 14 CSI and ISP (masters 1 and 2) attach first, then G2D: the same two words, written once by the first attach, and
 *    the same walks, so attach order does not change what either bank prefetches;
 * 15 a model in which both banks' prefetch offsets name one register: the first attach faults at the readback of
 *    bank 0's word after bank 1's write, recording 0x3007f read, and the detach still releases everything.
 * Built with -DMUTANT_SECOND_DIRECTORY (checks/a733-iommu-owner.py), the decoder's attach installs a second
 * directory; case 2 or 3 must fail. */
#include "a733_iommu_owner.h"
#include "../apps/os/iommu-space.h"
#include "dma_address_width.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ARENA_PHYSICAL UINT64_C(0x48000000)
#define ARENA_BYTES (A733_IOMMU_IOVA_LIMIT / A733_IOMMU_WINDOW_BYTES * A733_IOMMU_LEAF_BYTES + 49152u)
#define REGS 0x20000u
static _Alignas(16384) uint8_t arena[ARENA_BYTES];
static size_t arena_used;
static unsigned allocations, releases, directories;
static uint32_t regs[REGS / 4];
static uint64_t now;
static int clock_held, clock_takes;
static uint32_t stuck_offset = UINT32_MAX, stuck_value; /* case 9: this register keeps stuck_value */
static int prefetch_shared;                           /* case 15: 0x2c and 0x1002c name one register */
static int late_decoder_fault;
struct access { char op; uint32_t offset, value; };
static struct access trace[4096];
static unsigned traced;
static int failures;
/* The churn model conservatively keeps micro-TLB entries through bank-only range invalidations. */
static int cache_micros;
/* The hardware's master layout, from the vendor driver's table: IDs 0 to 3 are masters 0 to 3 of bank 0 and IDs 6 to 11
 * masters 0 to 5 of bank 1, each with a 0x200-byte micro set from 0x400 in its bank. IDs 4 and 5 are absent. The owner
 * computes these offsets; this table is the independent statement they are checked against. */
struct master_layout { uint8_t id, bank; uint32_t micro_offset; };
static const struct master_layout master_layouts[] = {
    {0,0,0x400}, {1,0,0x600}, {2,0,0x800}, {3,0,0xa00},
    {6,1,0x10400}, {7,1,0x10600}, {8,1,0x10800}, {9,1,0x10a00}, {10,1,0x10c00}, {11,1,0x10e00}
};
static const struct master_layout *master_of(unsigned id)
{
    for(unsigned i=0;i<sizeof(master_layouts)/sizeof(master_layouts[0]);++i)
        if(master_layouts[i].id==id)return &master_layouts[i];
    return NULL;
}
struct micro_entry {
    uint64_t iova, physical, flush_at;
    unsigned access;
};
static struct micro_entry micro_entries[A733_IOMMU_OWNER_MASTERS];

#define CHECK(c) do { if(!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while(0)

static int now_us(void *c, uint64_t *t) { (void)c; *t = now; now += 3; return 1; }
static int rd(void *c, uint32_t off, uint32_t *v)
{
    (void)c;
    if(off >= REGS || (off & 3)) return -1;
    *v = regs[off / 4];
    if(late_decoder_fault && off == 0x10438) {
        /* Master 6 looked clean. Master 7 will see its bank's L2 fault for 6. */
        late_decoder_fault = 0;
        regs[0x10088 / 4] = 1u << 17;
        regs[0x100b4 / 4] = 1;
    }
    if(traced < 4096) trace[traced++] = (struct access){'R', off, *v};
    return 1;
}
static int wr(void *c, uint32_t off, uint32_t v)
{
    (void)c;
    if(off >= REGS || (off & 3)) return -1;
    regs[off / 4] = off == stuck_offset ? stuck_value : v;
    const uint32_t base = off & 0x10000u, local = off - base;
    if(local == 0x84) {
        if(v & 1) { regs[(base + 0xb0) / 4] = 0; regs[(base + 0x88) / 4] &= ~(1u << 16); }
        if(v & 2) { regs[(base + 0xb4) / 4] = 0; regs[(base + 0x88) / 4] &= ~(1u << 17); }
    }
    if(local >= 0x400 && (local - 0x400) % 0x200 == 0x34 && v == 1) regs[(off + 4) / 4] = 0;
    if(local == 0x10) regs[(base + 0x88) / 4] &= v | ~0xffffu;
    if(prefetch_shared && (off == 0x2c || off == 0x1002c)) regs[0x2c / 4] = regs[0x1002c / 4] = v;
    if(traced < 4096) trace[traced++] = (struct access){'W', off, v};
    if(cache_micros && v == 1)
        for(unsigned id = 0; id < A733_IOMMU_OWNER_MASTERS; ++id) {
            const struct master_layout *m = master_of(id);
            if(m && off == m->micro_offset + 0x18) micro_entries[id].flush_at = now + 10;
        }
    return 1;
}
static int table(void *c, size_t bytes, size_t align, uint32_t **cpu, uint64_t *pa)
{
    (void)c;
    size_t at = (arena_used + align - 1) & ~(align - 1);
    if(at + bytes > ARENA_BYTES) return -1;
    arena_used = at + bytes;
    memset(arena + at, 0xa5, bytes); /* the owner must zero what it uses */
    *cpu = (uint32_t *)(void *)(arena + at); *pa = ARENA_PHYSICAL + at;
    ++allocations;
    if(bytes > A733_IOMMU_OWNER_L2_BYTES) ++directories;
    return 1;
}
static void release(void *c, uint32_t *cpu, uint64_t pa, size_t bytes)
{
    (void)c; (void)bytes;
    if((uint8_t *)cpu - arena != (ptrdiff_t)(pa - ARENA_PHYSICAL)) { printf("FAIL release alias\n"); ++failures; }
    ++releases;
}
static int publish(void *c) { (void)c; return 1; }
static int clock_op(void *c, int take)
{
    (void)c;
    if(take) { if(clock_held) return -1; clock_held = 1; ++clock_takes; }
    else { if(!clock_held) return -1; clock_held = 0; }
    return 1;
}
static const struct a733_iommu_owner_ops ops = {now_us, rd, wr, table, release, publish, clock_op};

/* The hardware's walk for master id: its bank's ENABLE and TTB, the master's bypass, the directory entry, the leaf. */
static uint32_t word_at(uint64_t pa) { return *(uint32_t *)(void *)(arena + (pa - ARENA_PHYSICAL)); }
static uint64_t entry_pa(uint32_t e) { return (uint64_t)(e & 0xfffff000u) | (uint64_t)(e & 0x300u) << 24; }
static int walk(unsigned id, uint64_t iova, unsigned access, uint64_t *pa)
{
    const struct master_layout *m = master_of(id);
    const uint32_t bank = m->bank * 0x10000u;
    if(regs[(bank + 0x14) / 4] != 1 || regs[(m->micro_offset + 4) / 4] != 0) return -1;
    struct micro_entry *cached = &micro_entries[id];
    const uint64_t page = iova & ~UINT64_C(4095);
    if(cache_micros) {
        if(cached->flush_at && now >= cached->flush_at) *cached = (struct micro_entry){0};
        if(cached->access && cached->iova == page) {
            if((cached->access & access) != access) return -1;
            *pa = cached->physical | (iova & 4095);
            return 1;
        }
    }
    const uint64_t dir = (uint64_t)regs[(bank + 0x20) / 4] << 14;
    if(dir < ARENA_PHYSICAL || dir >= ARENA_PHYSICAL + ARENA_BYTES) return -1;
    const uint32_t d = word_at(dir + (iova >> 22) * 4);
    if((d & 3) != 1) return -1;
    const uint32_t e = word_at(entry_pa(d) + ((iova >> 12) & 1023) * 4);
    if((e & 3) != 2) return -1;
    const unsigned granted = ((e & 4) ? A733_IOMMU_READ : 0) | ((e & 8) ? A733_IOMMU_WRITE : 0);
    if((granted & access) != access) return -1;
    *pa = entry_pa(e) | (iova & 4095);
    if(cache_micros) *cached = (struct micro_entry){.iova = page, .physical = entry_pa(e), .access = granted};
    return 1;
}
static int walks(unsigned id, const struct a733_iommu_span *s, unsigned n)
{
    for(unsigned i = 0; i < n; ++i)
        for(uint64_t off = 0; off < s[i].bytes; off += 4096) {
            uint64_t pa;
            if(walk(id, s[i].iova + off, s[i].access, &pa) != 1 || pa != s[i].physical + off) return 0;
        }
    return 1;
}
static int wrote(uint32_t off, unsigned from)
{
    for(unsigned i = from; i < traced; ++i) if(trace[i].op == 'W' && trace[i].offset == off) return 1;
    return 0;
}
static int wrote_value(uint32_t off, uint32_t value, unsigned from)
{
    for(unsigned i = from; i < traced; ++i)
        if(trace[i].op == 'W' && trace[i].offset == off && trace[i].value == value) return 1;
    return 0;
}
static unsigned writes_since(unsigned from)
{
    unsigned n = 0;
    for(unsigned i = from; i < traced; ++i) n += trace[i].op == 'W';
    return n;
}

/* Alternate large G2D regions with the decoder still attached, as the OS services do. */
static void space_churn(void)
{
    const uint16_t g2d_master = 1u << 10, decoder_masters = (1u << 6) | (1u << 7);
    const uint64_t page = 4096, alignment = 2u << 20, region_bytes = 64u << 20;
    struct os_iommu_space space = {0};
    struct os_iommu_iova region = {0}, command = {0}, decoder = {0}, pending = {0};
    struct a733_iommu_span g2d[] = {{0, 0x80000000, region_bytes, 3}, {0, 0x84000000, page, 1}};
    struct a733_iommu_span decode = {0, 0x88000000, page, 2};
    arena_used = traced = 0;
    memset(regs, 0, sizeof(regs));
    cache_micros = 1;
    CHECK(a733_iommu_owner_init(&space.owner, &ops, NULL) == 1);
    CHECK(os_iommu_space_reserve(&space, region_bytes, alignment, &g2d[0].iova, &region, g2d_master, 0) == 1);
    CHECK(os_iommu_space_reserve(&space, page, page, &g2d[1].iova, &command, g2d_master, 0) == 1);
    CHECK(os_iommu_space_attach(&space, g2d_master, g2d, 2) == 1);
    CHECK(os_iommu_space_reserve(&space, 2 * page, page, &decode.iova, &decoder, decoder_masters, page) == 1);
    unsigned mark = traced;
    CHECK(os_iommu_space_attach(&space, 1u << 6, &decode, 1) == -1 && traced == mark);
    CHECK(os_iommu_space_attach(&space, decoder_masters, &decode, 1) == 1);
    CHECK(os_iommu_space_map(&space, g2d_master, &decode, 1) == -1);
    CHECK(os_iommu_space_detach(&space, 1u << 6, 0) == -1);

    const uint64_t first = g2d[0].iova;
    uint64_t high = decoder.end, pa;
    unsigned completed = 0;
    for(; completed < 1000; ++completed) {
        if(completed) {
            CHECK(walk(10, g2d[0].iova, 1, &pa) == 1 && pa == g2d[0].physical);
            if(os_iommu_space_release(&space, &region) != 1) break;
            if(walk(10, g2d[0].iova, 1, &pa) != -1) {
                CHECK(!"G2D micro-TLB kept an unmapped translation");
                break;
            }
            g2d[0].physical = completed % 2 ? 0x90000000 : 0x80000000;
            if(os_iommu_space_reserve(&space, region_bytes, alignment, &g2d[0].iova, &region, g2d_master, 0) != 1 ||
               os_iommu_space_map(&space, g2d_master, g2d, 1) != 1) break;
        }
        if(region.end > high) high = region.end;
        CHECK(walks(10, g2d, 2) && walks(6, &decode, 1) && walks(7, &decode, 1));
        CHECK(walk(6, decode.iova - page, 1, &pa) == -1 && walk(6, decode.iova + page, 1, &pa) == -1);
    }
    printf("IOVA churn: %u operations, highest reserved end 0x%" PRIx64 "\n", completed, high);
    CHECK(completed == 1000 && high == decoder.end && g2d[0].iova == first);
    if(completed != 1000) return;

    /* Resize the decoder's mapped prefix while G2D keeps its translations. */
    const uint64_t aperture = decode.iova;
    CHECK(os_iommu_space_unmap(&space, &decoder) == 1 && decoder.iova == aperture && !decoder.mapped.bytes);
    CHECK(walk(6, aperture, A733_IOMMU_WRITE, &pa) == -1 && walks(10, g2d, 2));
    uint64_t unused;
    CHECK(os_iommu_space_reserve(&space, page, page, &unused, &pending, g2d_master, 0) == 1);
    CHECK(unused < decoder.first || unused >= decoder.end);
    CHECK(os_iommu_space_release(&space, &pending) == 1);
    decode.physical = 0x88010000;
    decode.bytes = 3 * page;
    mark = traced;
    CHECK(os_iommu_space_map(&space, decoder_masters, &decode, 1) == -1 && traced == mark);
    decode.bytes = 2 * page;
    CHECK(os_iommu_space_map(&space, decoder_masters, &decode, 1) == 1);
    CHECK(walks(6, &decode, 1) && walks(7, &decode, 1) && walks(10, g2d, 2));
    CHECK(walk(6, aperture - page, A733_IOMMU_WRITE, &pa) == -1 &&
          walk(6, aperture + decode.bytes, A733_IOMMU_WRITE, &pa) == -1);

    /* A partial detach returns both its published and pending addresses. The decoder keeps its table and mapping. */
    CHECK(os_iommu_space_reserve(&space, page, page, &unused, &pending, g2d_master, 0) == 1);
    CHECK(os_iommu_space_detach(&space, g2d_master, 0) == 1);
    CHECK(!region.masters && !command.masters && !pending.masters && space.ranges == &decoder);
    CHECK(walks(6, &decode, 1) && walk(6, first, 1, &pa) == -1);
    CHECK(os_iommu_space_reserve(&space, region_bytes, alignment, &g2d[0].iova, &region, g2d_master, 0) == 1 &&
          g2d[0].iova == first);
    CHECK(os_iommu_space_attach(&space, g2d_master, g2d, 1) == 1);
    CHECK(walks(10, g2d, 1));

    /* Model an old translation prefetched by the recipient before its neighbor changes owners. */
    CHECK(walk(6, first, 1, &pa) == 1 && pa == g2d[0].physical);
    CHECK(os_iommu_space_release(&space, &region) == 1);
    struct a733_iommu_span incoming = {0, 0x98000000, page, 1};
    CHECK(os_iommu_space_reserve(&space, page, page, &incoming.iova, &pending, decoder_masters, 0) == 1 &&
          incoming.iova == first);
    CHECK(os_iommu_space_map(&space, decoder_masters, &incoming, 1) == 1);
    CHECK(walk(6, first, 1, &pa) == 1 && pa == incoming.physical);
    CHECK(os_iommu_space_release(&space, &pending) == 1);
    CHECK(os_iommu_space_reserve(&space, region_bytes, alignment, &g2d[0].iova, &region, g2d_master, 0) == 1);
    CHECK(os_iommu_space_map(&space, g2d_master, g2d, 1) == 1);

    /* Fail readback of the cache invalidation's final clear. No address can be handed out after that failure. */
    stuck_offset = 0x1006c; stuck_value = 1;
    CHECK(os_iommu_space_release(&space, &region) == -1 && space.owner.state == A733_IOMMU_OWNER_FAULT);
    CHECK(region.masters == g2d_master && space.ranges == &region);
    CHECK(os_iommu_space_reserve(&space, page, page, &unused, &pending, g2d_master, 0) == -1);
    stuck_offset = UINT32_MAX;
    CHECK(os_iommu_space_detach(&space, g2d_master, 1) == -1 && (space.owner.attached & g2d_master));
    CHECK(os_iommu_space_detach(&space, g2d_master, 0) == -1 && region.masters == g2d_master);
    CHECK(walks(6, &decode, 1));
    CHECK(os_iommu_space_detach(&space, decoder_masters, 0) == 1 && !clock_held && releases == allocations);
}

/* G2D can walk the new leaf before either camera master leaves bypass. */
static void partial_camera_attach(void)
{
    struct os_iommu_space space = {0};
    const uint16_t cameras = (1u << 1) | (1u << 2), g2d = 1u << 10;
    struct os_iommu_iova peer = {0}, frames = {0};
    struct a733_iommu_span command = {0, 0x54000000, 4096, A733_IOMMU_READ};
    struct a733_iommu_span output = {0, 0x53000000, 4096, A733_IOMMU_WRITE};
    arena_used = traced = 0;
    memset(regs, 0, sizeof(regs));
    regs[0x604 / 4] = regs[0x804 / 4] = 1;
    CHECK(a733_iommu_owner_init(&space.owner, &ops, NULL) == 1);
    CHECK(os_iommu_space_reserve(&space, 4096, 4096, &command.iova, &peer, g2d, 0) == 1);
    CHECK(os_iommu_space_attach(&space, g2d, &command, 1) == 1);
    CHECK(os_iommu_space_reserve(&space, 4096, 4096, &output.iova, &frames, cameras, 4096) == 1);
    stuck_offset = 0x1006c; stuck_value = 1; /* Page-walk cache invalidation fails to clear. */
    CHECK(os_iommu_space_attach(&space, cameras, &output, 1) == OS_IOMMU_ATTACH_RETAINED);
    stuck_offset = UINT32_MAX;
    CHECK(space.owner.attached == g2d && !wrote(0x604, 0) && !wrote(0x804, 0) && walks(10, &output, 1));
    CHECK(os_iommu_space_release(&space, &frames) == -1);
    CHECK(os_iommu_space_detach(&space, cameras, 0) == -1 && frames.masters == cameras);
    CHECK(os_iommu_space_detach(&space, g2d, 0) == 1 && !clock_held && releases == allocations);
    CHECK(os_iommu_space_detach(&space, cameras, 0) == 1 && !space.ranges);
}

/* A fault can arrive after a clean scan. The detach scan or another master scanning the shared bank
 * can observe it first. Both must keep the camera translated and its range reserved. */
static void camera_detach(int shared)
{
    struct os_iommu_space space = {0};
    const uint16_t csi = 1u << 1;
    struct os_iommu_iova frames = {0}, peer = {0};
    struct a733_iommu_span camera = {0, 0x53000000, 4096, A733_IOMMU_WRITE};
    struct a733_iommu_span g2d = {0, 0x54000000, 4096, A733_IOMMU_READ};
    arena_used = traced = 0;
    memset(regs, 0, sizeof(regs));
    CHECK(a733_iommu_owner_init(&space.owner, &ops, NULL) == 1);
    CHECK(os_iommu_space_reserve(&space, 4096, 4096, &camera.iova, &frames, csi, 4096) == 1);
    CHECK(os_iommu_space_attach(&space, csi, &camera, 1) == 1);
    CHECK(os_iommu_space_reserve(&space, 4096, 4096, &g2d.iova, &peer, 1u << 10, 0) == 1);
    CHECK(os_iommu_space_attach(&space, 1u << 10, &g2d, 1) == 1);
    CHECK(a733_iommu_owner_scan(&space.owner, 1) == 1);
    regs[0x88 / 4] = 1u << 17;
    regs[0xb4 / 4] = 1u << 1;
    const unsigned mark = traced;
    if(shared) CHECK(a733_iommu_owner_scan(&space.owner, 10) == 1 && !regs[0xb4 / 4]);
    CHECK(os_iommu_space_detach(&space, csi, 1) == 0);
    CHECK(space.owner.faults[1].l2_status[0] == csi && !wrote(0x604, mark));
    CHECK((space.owner.translated & csi) && frames.masters == csi && walks(1, &camera, 1) && clock_held);
    CHECK(os_iommu_space_detach(&space, 1u << 10, 1) == 1 && !peer.masters && clock_held);
    CHECK(os_iommu_space_detach(&space, csi, 0) == 1 && !frames.masters && !clock_held && releases == allocations);
}

int main(void)
{
    static struct a733_iommu_owner o;
    CHECK(a733_iommu_owner_init(&o, &ops, NULL) == 1);
    /* The owner's micro offsets against the hardware's layout (master_of): each real master's interrupt enable is
     * the only micro word a first attach of that master alone writes before bypass. */
    for(unsigned id = 0; id < 12; ++id) {
        if(!(A733_IOMMU_REAL_MASTERS >> id & 1)) continue;
        static struct a733_iommu_owner p;
        const struct a733_iommu_span one[] = {{0x1000, 0x50000000, 0x1000, A733_IOMMU_READ}};
        memset(&p, 0, sizeof(p));
        CHECK(a733_iommu_owner_init(&p, &ops, NULL) == 1);
        const unsigned at = traced;
        CHECK(a733_iommu_owner_attach(&p, (uint16_t)(1u << id), one, 1) == 1);
        CHECK(wrote(master_of(id)->micro_offset + 0x30, at) && wrote(master_of(id)->micro_offset + 4, at));
        CHECK(a733_iommu_owner_detach(&p, (uint16_t)(1u << id), 0) == 1);
    }
    traced = 0; arena_used = 0; allocations = releases = directories = 0; clock_takes = 0; memset(regs, 0, sizeof(regs));
    /* G2D's source, output and command spans (drivers/g2d/a733_g2d.c IOVAs), at physical pages the arena does not use. */
    const struct a733_iommu_span g2d[] = {
        {0x10000000, 0x50000000, 0x100000, A733_IOMMU_READ},
        {0x10400000, 0x50200000, 0x100000, A733_IOMMU_WRITE},
        {0x10800000, 0x50400000, 0x2000, A733_IOMMU_READ},
    };
    const struct a733_iommu_span decoder[] = {
        {0x20000000, 0x51000000, 0x80000, A733_IOMMU_READ},
        {0x20400000, 0x51200000, 0x300000, A733_IOMMU_READ | A733_IOMMU_WRITE},
    };

    /* 1 */
    unsigned mark = traced;
    CHECK(a733_iommu_owner_attach(&o, 1u << 10, g2d, 3) == 1);
    CHECK(o.state == A733_IOMMU_OWNER_ACTIVE && clock_held && directories == 1);
    {
        const uint32_t mic = 0x10c00, dirw = (uint32_t)(o.directory_physical >> 14);
        static const struct access want[] = {
            {'R', 0x14, 0}, {'R', 0x88, 0}, {'R', 0xb0, 0}, {'R', 0xb4, 0},
            {'R', 0x10014, 0}, {'R', 0x10088, 0}, {'R', 0x100b0, 0}, {'R', 0x100b4, 0},
            {'R', 0x438, 0}, {'R', 0x404, 0}, {'R', 0x10c38, 0}, {'R', 0x10c04, 0},
        };
        unsigned i = mark, k;
        for(k = 0; k < sizeof(want) / sizeof(want[0]); ++k, ++i)
            CHECK(trace[i].op == want[k].op && trace[i].offset == want[k].offset);
        /* Each write then its readback; the flush requests have none. USB (master 0) is set to bypass. Bank 0's
         * prefetch word is read again after bank 1's is written. */
        const struct { uint32_t off, value; int back; uint32_t again; } seq[] = {
            {0x20, dirw, 1, 0}, {0x10020, dirw, 1, 0}, {0x2c, 0x30079, 1, 0}, {0x1002c, 0x3007f, 1, 0x2c},
            {0x40, 1, 1, 0}, {0x10040, 1, 1, 0}, {0x60, 1, 1, 0}, {0x10060, 1, 1, 0}, {0x80, 0, 1, 0}, {0x10080, 0, 1, 0},
            {0x430, 0, 1, 0}, {mic + 0x30, 0, 1, 0}, {0x404, 1, 1, 0}, {mic + 4, 0, 1, 0},
            {0x30, 3, 0, 0}, {0x418, 1, 0, 0}, {0x10030, 3, 0, 0}, {mic + 0x18, 1, 0, 0},
            {0x30, 0, 1, 0}, {0x10030, 0, 1, 0}, {0x1c, 0x7fff0003, 1, 0}, {0x1001c, 0x7fff0003, 1, 0}, {0x14, 1, 1, 0}, {0x10014, 1, 1, 0},
        };
        for(k = 0; k < sizeof(seq) / sizeof(seq[0]); ++k) {
            CHECK(i < traced && trace[i].op == 'W' && trace[i].offset == seq[k].off && trace[i].value == seq[k].value);
            ++i;
            if(seq[k].back) { CHECK(i < traced && trace[i].op == 'R' && trace[i].offset == seq[k].off); ++i; }
            if(seq[k].again) { CHECK(i < traced && trace[i].op == 'R' && trace[i].offset == seq[k].again); ++i; }
        }
        CHECK(i == traced);
        CHECK(o.entry.recorded == 1 && o.entry.bypass[0] == 0 && o.entry.bypass[10] == 0);
        for(unsigned id = 1; id < 12; ++id)
            if(id != 10 && master_of(id)) {
                const uint32_t m = master_of(id)->micro_offset;
                for(unsigned j = mark; j < traced; ++j) CHECK(trace[j].offset < m || trace[j].offset >= m + 0x200);
            }
        CHECK(regs[0x20 / 4] == dirw && regs[0x10020 / 4] == dirw);
    }
    CHECK(walks(10, g2d, 3));

    /* 2 */
    const uint32_t ttb = regs[0x10020 / 4];
    mark = traced;
    CHECK(a733_iommu_owner_attach(&o, (1u << 6) | (1u << 7), decoder, 2) == 1);
    CHECK(!wrote(0x20, mark) && !wrote(0x10020, mark) && !wrote(0x14, mark) && !wrote(0x10014, mark) &&
          !wrote(0x30, mark) && !wrote(0x10030, mark));
    CHECK(regs[0x10020 / 4] == ttb && regs[0x20 / 4] == ttb);
    CHECK(directories == 1);
    CHECK(regs[(0x10400 + 4) / 4] == 0 && regs[(0x10600 + 4) / 4] == 0);
    {
        /* The second span's invalidation: TLB pages 0x20400..0x20700, page-walk windows 0x81..0x81 (end exclusive 0x81). */
        int tlb = 0, pc = 0;
        for(unsigned j = mark; j + 1 < traced; ++j) {
            if(trace[j].op == 'W' && trace[j].offset == 0x10044 && trace[j].value == 0x20400) tlb = 1;
            if(trace[j].op == 'W' && trace[j].offset == 0x10068 && trace[j].value == 0x81) pc = 1;
        }
        CHECK(tlb && pc);
    }

    /* 3 */
    CHECK(walks(6, decoder, 2) && walks(7, decoder, 2));
    CHECK(walks(10, g2d, 3));
    {
        uint64_t pa;
        CHECK(walk(10, 0x10000000, A733_IOMMU_WRITE, &pa) == -1);
        CHECK(a733_iommu_owner_translate(&o, 0x20400000 + 0x1234, A733_IOMMU_WRITE, &pa) == 1 && pa == 0x51201234);
    }

    /* 4 */
    mark = traced;
    const struct a733_iommu_span overlap[] = {{0x10001000, 0x52000000, 0x1000, A733_IOMMU_READ}};
    const struct a733_iommu_span fresh[] = {{0x30000000, 0x52000000, 0x1000, A733_IOMMU_READ}};
    CHECK(a733_iommu_owner_attach(&o, 1u << 9, overlap, 1) == -1);
    CHECK(a733_iommu_owner_attach(&o, 1u << 4, fresh, 1) == -1);
    CHECK(a733_iommu_owner_attach(&o, 1u << 10, fresh, 1) == -1);
    CHECK(a733_iommu_owner_map(&o, 1u << 10, overlap, 1) == -1);
    CHECK(traced == mark && o.state == A733_IOMMU_OWNER_ACTIVE);

    {
        struct a733_iommu_owner group = o;
        late_decoder_fault = 1;
        CHECK(a733_iommu_owner_scan_group(&group, (1u << 6) | (1u << 7)) == 0);
        CHECK(group.faulted == (1u << 6) && group.faults[6].l2_status[1] == 1 && !regs[0x100b4 / 4]);
    }

    /* 6: a G2D authority fault and a decoder L1 fault are pending in the same bank. */
    regs[0x10088 / 4] = (1u << 16) | (1u << 4);
    regs[0x100b0 / 4] = 1u << 1;
    regs[0x10c38 / 4] = 1; regs[0x10c3c / 4] = 0x10000123;
    regs[0x10638 / 4] = 1; regs[0x1063c / 4] = 0x20000456;
    mark = traced;
    CHECK(a733_iommu_owner_scan(&o, 6) == 1 && o.faulted == ((1u << 7) | (1u << 10)));
    CHECK(regs[0x10088 / 4] == 0 && regs[0x100b0 / 4] == 0 && regs[0x10c38 / 4] == 0 && regs[0x10638 / 4] == 0);
    CHECK(wrote_value(0x10084, 1, mark) && wrote_value(0x10010, ~((1u << 1) | (1u << 4)), mark));
    CHECK(!wrote(0x84, mark) && !wrote(0x10, mark) && !wrote(0x10434, mark));
    CHECK(a733_iommu_owner_scan(&o, 10) == 0 && o.faults[10].micro_low == 0x10000123);
    CHECK(a733_iommu_owner_scan(&o, 7) == 0 && o.faults[7].l1_status[1] == (1u << 1) && o.faults[7].micro_low == 0x20000456);
    CHECK(a733_iommu_owner_scan(&o, 6) == 1 && o.faults[6].bank_status[1] == 0);

    /* 7 */
    {
        const unsigned tables = o.tables;
        const struct a733_iommu_span cross[] = {{0x303fe000, 0x52000000, 0x4000, A733_IOMMU_READ | A733_IOMMU_WRITE}};
        CHECK(a733_iommu_owner_map(&o, 1u << 7, cross, 1) == 1 && o.tables == tables + 2);
        CHECK(walks(7, cross, 1));
        CHECK(a733_iommu_owner_unmap(&o, (1u << 6) | (1u << 7), &decoder[0], 1) == 1);
        uint64_t pa;
        CHECK(walk(6, 0x20000000, A733_IOMMU_READ, &pa) == -1 && walks(6, &decoder[1], 1));
        const struct a733_iommu_span wrong[] = {{0x20400000, 0x51300000, 0x1000, A733_IOMMU_READ}};
        CHECK(a733_iommu_owner_unmap(&o, 1u << 6, wrong, 1) == -1);
    }

    /* 8, with 11: master 10's fault words are read before its bypass. */
    regs[(0x10c00 + 0x38) / 4] = 0x1; regs[(0x10c00 + 0x3c) / 4] = 0x10000456;
    CHECK(a733_iommu_owner_detach(&o, 1u << 10, 0) == 1);
    CHECK(o.faults[10].micro_status == 1 && o.faults[10].micro_low == 0x10000456);
    CHECK(regs[(0x10c00 + 0x38) / 4] == 0);
    CHECK(regs[0x14 / 4] == 1 && regs[0x10014 / 4] == 1 && regs[(0x10c00 + 4) / 4] == 1 && clock_held);
    CHECK(walks(6, &decoder[1], 1));
    CHECK(a733_iommu_owner_detach(&o, 1u << 10, 0) == -1);
    mark = traced;
    CHECK(a733_iommu_owner_detach(&o, (1u << 6) | (1u << 7), 0) == 1);
    /* 10: the last detach's flush names 6, 7 and USB, not master 10, detached earlier. */
    CHECK(!wrote(0x10c00 + 0x18, mark) && wrote(0x10400 + 0x18, mark) && wrote(0x10600 + 0x18, mark) &&
          wrote(0x418, mark));
    CHECK(regs[0x14 / 4] == 0 && regs[0x10014 / 4] == 0 && !clock_held && o.state == A733_IOMMU_OWNER_IDLE);
    CHECK(regs[0x404 / 4] == 1 && regs[(0x10400 + 4) / 4] == 1 && regs[(0x10600 + 4) / 4] == 1);
    CHECK(releases == allocations && o.directory == NULL);

    /* 5: a new session finds bank 0 enabled. */
    mark = traced;
    regs[0x14 / 4] = 1;
    CHECK(a733_iommu_owner_attach(&o, 1u << 10, g2d, 3) == -1);
    CHECK(writes_since(mark) == 0 && !clock_held && o.state == A733_IOMMU_OWNER_IDLE && o.attached == 0);
    CHECK(o.refused_word == 2 && o.fault_step == 0 && o.entry.enable[0] == 1);
    regs[0x14 / 4] = 0;
    CHECK(a733_iommu_owner_attach(&o, 1u << 10, g2d, 3) == 1 && walks(10, g2d, 3) && clock_takes == 3);
    CHECK(a733_iommu_owner_scan(&o, 10) == 1 && !(o.faulted & (1u << 10)) && !o.faults[10].micro_status);
    CHECK(a733_iommu_owner_detach(&o, 1u << 10, 0) == 1 && releases == allocations);

    /* 9: bank 1's prefetch word reads back 0x7f instead of 0x3007f. Step 2 is the owner's readback step. */
    stuck_offset = 0x1002c; stuck_value = 0x7f;
    CHECK(a733_iommu_owner_attach(&o, 1u << 10, g2d, 3) == -1);
    CHECK(o.state == A733_IOMMU_OWNER_FAULT && o.fault_step == 2 && o.fault_word == 0x1002c && o.fault_read == 0x7f);
    stuck_offset = UINT32_MAX;
    CHECK(a733_iommu_owner_detach(&o, 1u << 10, 0) == 1);
    CHECK(regs[0x14 / 4] == 0 && regs[0x10014 / 4] == 0 && !clock_held && releases == allocations);

    /* 12: a fresh lifetime; master 7's bypass word keeps 1, so the decoder's later attach fails among its micro writes. */
    {
        static struct a733_iommu_owner q;
        memset(regs, 0, sizeof(regs));
        CHECK(a733_iommu_owner_init(&q, &ops, NULL) == 1);
        CHECK(a733_iommu_owner_attach(&q, 1u << 10, g2d, 3) == 1);
        stuck_offset = 0x10600 + 4; stuck_value = 1;
        CHECK(a733_iommu_owner_attach(&q, (1u << 6) | (1u << 7), decoder, 2) == -1 && q.state == A733_IOMMU_OWNER_FAULT);
        stuck_offset = UINT32_MAX;
        mark = traced;
        CHECK(a733_iommu_owner_detach(&q, (1u << 10) | (1u << 6) | (1u << 7), 0) == 1);
        CHECK(regs[(0x10400 + 4) / 4] == 1 && regs[(0x10600 + 4) / 4] == 1 && regs[(0x10c00 + 4) / 4] == 1);
        CHECK(wrote(0x10400 + 0x18, mark) && wrote(0x10600 + 0x18, mark) && wrote(0x10c00 + 0x18, mark));
        CHECK(regs[0x14 / 4] == 0 && regs[0x10014 / 4] == 0 && !clock_held && releases == allocations);
    }
    /* 13 and 14: both attach orders of G2D and the camera masters end with the same fixed prefetch words. */
    for(unsigned order = 0; order < 2; ++order) {
        static struct a733_iommu_owner q;
        memset(&q, 0, sizeof(q)); memset(regs, 0, sizeof(regs));
        CHECK(a733_iommu_owner_init(&q, &ops, NULL) == 1);
        const struct a733_iommu_span camera[] = {{0x20000000, 0x53000000, 0x2000, A733_IOMMU_READ | A733_IOMMU_WRITE}};
        const uint16_t cameras = order ? (1u << 1) | (1u << 2) : 1u << 1;
        mark = traced;
        CHECK((order ? a733_iommu_owner_attach(&q, cameras, camera, 1) : a733_iommu_owner_attach(&q, 1u << 10, g2d, 3)) == 1);
        CHECK(wrote(0x2c, mark) && wrote(0x1002c, mark) && regs[0x2c / 4] == 0x30079 && regs[0x1002c / 4] == 0x3007f);
        mark = traced;
        CHECK((order ? a733_iommu_owner_attach(&q, 1u << 10, g2d, 3) : a733_iommu_owner_attach(&q, cameras, camera, 1)) == 1);
        CHECK(!wrote(0x2c, mark) && !wrote(0x1002c, mark) && regs[0x2c / 4] == 0x30079 && regs[0x1002c / 4] == 0x3007f);
        CHECK(!(regs[0x2c / 4] & 6) && (regs[0x1002c / 4] & (1u << 4)));
        CHECK(q.state == A733_IOMMU_OWNER_ACTIVE && q.attached == (cameras | 1u << 10) && q.refused_word == 0);
        CHECK(walks(10, g2d, 3) && walks(1, camera, 1) && (!order || walks(2, camera, 1)));
        regs[0x88 / 4] = 1u << 17;
        regs[0xb4 / 4] = (1u << 31) | (1u << 1);
        mark = traced;
        CHECK(a733_iommu_owner_scan(&q, 10) == 1 && a733_iommu_owner_scan(&q, 1) == 0);
        CHECK(q.faults[1].l2_status[0] == ((1u << 31) | (1u << 1)) && q.faulted == (1u << 1));
        CHECK(wrote_value(0x84, 2, mark) && regs[0x88 / 4] == 0 && regs[0xb4 / 4] == 0 && !wrote(0x10010, mark));
        CHECK(!wrote(0x634, mark));
        CHECK(a733_iommu_owner_detach(&q, cameras | 1u << 10, 0) == 1 && !clock_held && releases == allocations);
    }

    /* 15 */
    {
        static struct a733_iommu_owner q;
        memset(&q, 0, sizeof(q)); memset(regs, 0, sizeof(regs));
        CHECK(a733_iommu_owner_init(&q, &ops, NULL) == 1);
        prefetch_shared = 1;
        CHECK(a733_iommu_owner_attach(&q, 1u << 10, g2d, 3) == -1);
        CHECK(q.state == A733_IOMMU_OWNER_FAULT && q.fault_step == 2 && q.fault_word == 0x2c && q.fault_read == 0x3007f);
        prefetch_shared = 0;
        CHECK(a733_iommu_owner_detach(&q, 1u << 10, 0) == 1 && !clock_held && releases == allocations);
    }

    if(!failures) partial_camera_attach();
    if(!failures) camera_detach(0);
    if(!failures) camera_detach(1);
    if(!failures) space_churn();

    printf("%s: %u register accesses, %u table allocations, %u directories\n", failures ? "FAIL" : "PASS", traced,
           allocations, directories);
    return failures ? 1 : 0;
}
