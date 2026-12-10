/* Host firmware walker and real unified memory allocator. */
#include "pvr_fw_heap.h"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#define PAGE PVR_MIPS_PAGE_BYTES
#define MIPS_BASE UINT32_C(0xc0000000)
#define PA_BASE UINT64_C(0x50000000)
/* Four intentionally discontiguous page-table pages. */
static const uint64_t table_pages[] = {0x40003000, 0x40001000, 0x40004000, 0x40002000};
static _Alignas(PAGE) uint32_t cpu_table[PVR_MIPS_TABLE_BYTES / 4];
static uint32_t firmware_table[PVR_MIPS_TABLE_BYTES / 4];
static unsigned char backing[4 * UMEM_CHUNK];
static int fail_clean;

static void *mapped(void *ctx, uint64_t pa)
{
    (void)ctx;
    assert(pa >= PA_BASE && pa - PA_BASE < sizeof(backing));
    return backing + (pa - PA_BASE);
}

static int convert(void *ctx, uint64_t chunk, unsigned policy)
{
    (void)ctx;
    assert(chunk >= PA_BASE && chunk - PA_BASE < sizeof(backing) && !(chunk % UMEM_CHUNK));
    assert(policy == UMEM_NC || policy == UMEM_WB);
    return 0;
}

static int maintain(void *ctx, enum umem_op op, uint64_t pa, uint64_t bytes)
{
    (void)ctx;
    if (op == UMEM_OP_ZERO) {
        assert(pa + bytes <= PA_BASE + sizeof(backing));
        memset(mapped(NULL, pa), 0, bytes);
    }
    if (op == UMEM_OP_CLEAN) {
        if (fail_clean) return -1;
        assert(!(pa % 64) && !(bytes % 64));
        for (unsigned i = 0; i < 4; ++i) {
            uint64_t offset = pa - table_pages[i];
            if (offset >= PAGE) continue;
            assert(bytes <= PAGE - offset);
            size_t start = i * PAGE + (size_t)offset;
            memcpy((unsigned char *)firmware_table + start, (unsigned char *)cpu_table + start, bytes);
            return 0;
        }
        assert(0 && "clean outside MIPS table");
    }
    return 0;
}

int main(void)
{
    void *cells = calloc(32, umem_cell_bytes());
    uint8_t policy[sizeof(backing) / UMEM_CHUNK];
    struct umem ledger;
    struct umem_range range = {PA_BASE, sizeof(backing)};
    struct umem_hooks hooks = {.phys_to_virt = mapped, .convert_chunk = convert, .maintain = maintain};
    assert(cells && !umem_init(&ledger, &hooks, cells, 32, policy, PA_BASE, sizeof(policy), &range, 1));
    memset(backing, 0xa5, sizeof(backing));
    /* The boot mappings fill the first firmware table page and two entries
     * into the second. Allocations must skip these and the reserved top. */
    for (unsigned i = 0; i < PAGE / 4 + 2; ++i) cpu_table[i] = firmware_table[i] = 0x17;
    struct pvr_mips_buffer table = {{cpu_table, sizeof(cpu_table)}, table_pages, 4};
    struct pvr_fw_heap heap = {0};
    assert(pvr_fw_heap_init(&heap, &ledger, &table));
    /* Two independent owners and more live objects than a legacy device
     * memory pool has slots. Odd byte lengths test mapping of the tail. */
    struct pvr_fw_object ctx[2] = {0}, lists[40] = {0};
    struct pvr_fw_object other = {0};
    assert(!pvr_fw_heap_alloc(&heap, &other, PVR_FW_OBJECT_CONTEXT, ctx, 0));
    assert(!pvr_fw_heap_alloc(&heap, &other, PVR_FW_OBJECT_CONTEXT, ctx, 16 * 1024 * 1024));
    for (unsigned i = 0; i < 2; ++i)
        assert(pvr_fw_heap_alloc(&heap, &ctx[i], PVR_FW_OBJECT_CONTEXT, &ctx[i], 680));
    for (unsigned i = 0; i < 40; ++i) {
        assert(pvr_fw_heap_alloc(&heap, &lists[i], PVR_FW_OBJECT_FREELIST, &ctx[i % 2], PAGE + i));
        assert(lists[i].bytes == PAGE + i && lists[i].buffer.bytes == (i ? 2 : 1) * PAGE);
        assert(lists[i].cpu == mapped(NULL, lists[i].buffer.base));
        assert(umem_device_maps(&ledger, &lists[i].buffer) == 1);
        assert(umem_free(&ledger, &lists[i].buffer) == UMEM_BUSY);
        assert(((unsigned char *)lists[i].cpu)[PAGE + i - 1] == 0);
        assert(lists[i].id > 1 && lists[i].address >= MIPS_BASE + (PAGE / 4 + 2) * PAGE);
        assert(pvr_fw_heap_find(&heap, PVR_FW_OBJECT_FREELIST, lists[i].id)->owner == &ctx[i % 2]);
        assert(!pvr_fw_heap_find(&heap, PVR_FW_OBJECT_CONTEXT, lists[i].id));
    }
    assert(!pvr_fw_heap_flushed(&heap));
    assert(!pvr_fw_heap_find(&heap, PVR_FW_OBJECT_CONTEXT, 1));
    assert(pvr_fw_heap_find(&heap, PVR_FW_OBJECT_CONTEXT, ctx[1].id)->owner == &ctx[1]);
    unsigned leaf = (lists[39].address - MIPS_BASE) / PAGE;
    assert(!firmware_table[leaf] && pvr_fw_heap_publish(&heap));
    uint32_t expected = (uint32_t)(lists[39].buffer.base >> 6) | 0x17;
    assert(firmware_table[leaf] == expected && firmware_table[leaf + 1] == expected + 64);
    assert(firmware_table[PAGE / 4 + 1] == 0x17);
    assert(!pvr_fw_heap_unmap(&heap, &ctx[0]) && !pvr_fw_heap_alloc(&heap, &other, PVR_FW_OBJECT_DATA, ctx, PAGE));
    assert(pvr_fw_heap_flushed(&heap));
    /* CLEANUP acknowledged. Neither PA nor VA can be reused by another
     * object while the GPU might still have this translation. */
    uint32_t old_va = lists[0].address, old_id = lists[0].id;
    struct umem_buf old_buffer = lists[0].buffer;
    assert(pvr_fw_heap_unmap(&heap, &lists[0]));
    assert(!pvr_fw_heap_find(&heap, PVR_FW_OBJECT_FREELIST, old_id));
    assert(!pvr_fw_heap_unmap(&heap, &lists[0]));
    heap.last_id = INT32_MAX; /* The next ID must skip both live and retiring IDs. */
    assert(pvr_fw_heap_alloc(&heap, &other, PVR_FW_OBJECT_DATA, &ctx[1], 384));
    assert(other.id == lists[39].id + 1);
    assert(other.address != old_va && other.buffer.base != old_buffer.base);
    assert(pvr_fw_heap_publish(&heap));
    assert(!firmware_table[(old_va - MIPS_BASE) / PAGE]);
    assert(umem_free(&ledger, &old_buffer) == UMEM_BUSY);
    assert(pvr_fw_heap_flushed(&heap));
    assert(umem_free(&ledger, &old_buffer) == UMEM_NOT_OWNED && !lists[0].cpu);
    assert(pvr_fw_heap_alloc(&heap, &lists[0], PVR_FW_OBJECT_FREELIST, ctx, 64));
    assert(lists[0].address == old_va && lists[0].id != old_id);
    assert(!pvr_fw_heap_find(&heap, PVR_FW_OBJECT_FREELIST, old_id));
    assert(!pvr_fw_heap_init(&heap, &ledger, &table));
    for (struct pvr_fw_object *o = heap.objects; o; o = o->next) assert(pvr_fw_heap_unmap(&heap, o));
    assert(pvr_fw_heap_publish(&heap) && pvr_fw_heap_flushed(&heap));
    assert(!heap.objects && !umem_check(&ledger));
    /* Only a run of two free entries remains, straddling two different
     * physical table pages. Reservations outside the main heap stay clear. */
    const unsigned main_pages = (16 * 1024 * 1024 - 1024 * 1024 - 3 * 65536) / PAGE;
    for (unsigned i = 0; i < main_pages; ++i) cpu_table[i] = 0x17;
    cpu_table[1023] = cpu_table[1024] = 0;
    uint64_t available = umem_free_bytes(&ledger);
    assert(!pvr_fw_heap_alloc(&heap, &other, PVR_FW_OBJECT_DATA, ctx, 3 * PAGE));
    assert(!other.cpu && available == umem_free_bytes(&ledger));
    assert(pvr_fw_heap_alloc(&heap, &other, PVR_FW_OBJECT_DATA, ctx, 2 * PAGE));
    assert(!pvr_fw_heap_alloc(&heap, &ctx[0], PVR_FW_OBJECT_CONTEXT, ctx, PAGE));
    assert(pvr_fw_heap_publish(&heap) && pvr_fw_heap_flushed(&heap));
    assert(firmware_table[1023] == ((other.buffer.base >> 6) | 0x17));
    assert(firmware_table[1024] == firmware_table[1023] + 64);
    /* A failed page-table clean keeps ownership and forbids further edits. */
    assert(pvr_fw_heap_unmap(&heap, &other));
    fail_clean = 1;
    assert(!pvr_fw_heap_publish(&heap) && !pvr_fw_heap_flushed(&heap));
    assert(umem_free(&ledger, &other.buffer) == UMEM_BUSY);
    assert(!pvr_fw_heap_alloc(&heap, &ctx[0], PVR_FW_OBJECT_CONTEXT, ctx, PAGE));
    assert(!umem_check(&ledger));
    assert(pvr_fw_heap_reset_stopped(&heap));
    assert(!heap.objects && !heap.failed && !other.buffer.cell && !umem_check(&ledger));
    free(cells);
    puts("MIPS heap: request-sized mappings, event owners, cleanup, flush and retained failure");
}
