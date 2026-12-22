/* SPDX-License-Identifier: MIT */
#include "a733_gpu_vulkan_space.h"
#include "a733_gpu_vulkan_target.h"
#include "pvr_gpu_service.h"
#include "pvr_replay.h"
#include "pvr_internal.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BASE UINT64_C(0x50000000)
#define GENERAL UINT64_C(0x8000000000)
#define PM (GENERAL+0x200000)
#define PDS UINT64_C(0xda00000000)
static _Alignas(4096) unsigned char ram[8*UMEM_CHUNK];
static _Alignas(4096) uint32_t mips[PVR_MIPS_TABLE_BYTES/4];
static const uint64_t mips_pages[] = {0x40000000,0x40001000,0x40002000,0x40003000};
struct mapping { uint64_t va; size_t size; unsigned char *cpu; unsigned flags,pins; };
static struct mapping *maps;
static size_t map_count;
static uint64_t clock_us = 1;
static unsigned queue_full, cleanup_busy, flush_calls, cleanup_type, cleanups;
static uint32_t grow_delta, grow_fw, cleanup_fw;

static void *kernel_cpu(void *c, uint64_t pa)
{
    (void)c; assert(pa >= BASE && pa-BASE < sizeof(ram)); return ram+(pa-BASE);
}
static int maintain(void *c, enum umem_op op, uint64_t pa, uint64_t bytes)
{
    (void)c;
    if (op == UMEM_OP_ZERO) { assert(pa+bytes <= BASE+sizeof(ram)); memset(kernel_cpu(NULL,pa),0,bytes); }
    return 0;
}
static int convert(void *c, uint64_t pa, unsigned policy)
{ (void)c; (void)pa; return policy != UMEM_NC && policy != UMEM_WB; }
static struct mapping *mapping(uint64_t va, size_t n)
{
    for (size_t i = 0; i < map_count; ++i)
        if (va >= maps[i].va && n <= maps[i].size && va-maps[i].va <= maps[i].size-n) return &maps[i];
    return NULL;
}
void *a733_vk_vm_cpu(struct a733_vk_vm *vm, uint64_t va, size_t n, unsigned flags)
{
    (void)vm;
    struct mapping *m = mapping(va,n);
    if (!m || (flags & ~m->flags)) return NULL;
    return m->cpu+(va-m->va);
}
int a733_vk_vm_pin(struct a733_vk_vm *vm, uint64_t va, size_t n)
{ (void)vm; struct mapping *m = mapping(va,n); assert(m); ++m->pins; return SS_GPU_VK_OK; }
int a733_vk_vm_unpin(struct a733_vk_vm *vm, uint64_t va, size_t n)
{ (void)vm; struct mapping *m = mapping(va,n); assert(m && m->pins); --m->pins; return SS_GPU_VK_OK; }
int pvr_gpu_service_now(struct pvr_gpu_service *s, uint64_t *now) { (void)s; *now = clock_us; return 1; }
int pvr_gpu_service_mmu_flush(struct pvr_gpu_service *s, int begin, uint64_t d)
{
    (void)s;
    assert(d > clock_us);
    if (begin) { assert(!flush_calls); flush_calls = 2; return 0; }
    assert(flush_calls); return --flush_calls == 0;
}
enum pvr_ccb_result __wrap_pvr_ccb_submit(struct pvr_ccb *q, const void *p, uint64_t n,
                                          uint64_t d, struct pvr_ccb_token *token)
{
    (void)q; (void)token; assert(n < d && pvr_get32(p) == (PVR_CCB_MAGIC|106u));
    if (queue_full) { queue_full = 0; return PVR_CCB_AGAIN; }
    cleanup_type = pvr_get32((const char *)p+8); cleanup_fw = pvr_get32((const char *)p+12);
    ++cleanups;
    return PVR_CCB_OK;
}
enum pvr_ccb_result __wrap_pvr_ccb_collect(struct pvr_ccb *q, struct pvr_ccb_token t, uint32_t *status)
{ (void)q; (void)t; *status = cleanup_busy ? 3 : 1; cleanup_busy = 0; return PVR_CCB_OK; }
enum pvr_ccb_result __wrap_pvr_ccb_submit_noreply(struct pvr_ccb *q, const void *p, uint64_t n, uint64_t d)
{
    (void)q; assert(n < d && pvr_get32(p) == (PVR_CCB_MAGIC|110u));
    if (queue_full) { queue_full = 0; return PVR_CCB_AGAIN; }
    grow_delta = pvr_get32((const char *)p+12);
    grow_fw = pvr_get32((const char *)p+8);
    return PVR_CCB_OK;
}
static int run(struct a733_vk_targets *o, struct ss_gpu_vk_request *r, struct ss_gpu_vk_reply *out)
{
    int rc = a733_vk_objects_begin(o,r,out,clock_us,UINT64_MAX);
    while (rc == SS_GPU_VK_PENDING) rc = a733_vk_objects_step(o,++clock_us,UINT64_MAX);
    return rc;
}
static void fill_args(struct ss_gpu_vk_target *t, struct ss_gpu_vk_list l[2])
{
    l[0] = (struct ss_gpu_vk_list){PM,4,4,0,0};
    l[1] = (struct ss_gpu_vk_list){PM+4096,8,16,4,50};
    map_count = 3; maps = calloc(map_count,sizeof(*maps)); assert(maps);
    maps[0] = (struct mapping){GENERAL,16*4096,calloc(16,4096),0,0};
    maps[1] = (struct mapping){PDS,4096,calloc(1,4096),0,0};
    maps[2] = (struct mapping){PM,16*4096,calloc(16,4096),3,0};
    assert(maps[0].cpu && maps[1].cpu && maps[2].cpu);
    pvr_put64(t->hwrt,GENERAL+2*4096); pvr_put32(t->hwrt+8,128);
    pvr_put64(t->hwrt+16,GENERAL+3*4096);
    pvr_put64(t->hwrt+32,PM+4*4096); pvr_put64(t->hwrt+56,PM+5*4096);
    pvr_put64(t->hwrt+48,GENERAL+6*4096); pvr_put64(t->hwrt+72,GENERAL+6*4096+128);
    pvr_put32(t->hwrt+88,64); pvr_put32(t->hwrt+92,64);
    pvr_put32(t->hwrt+96,1); pvr_put32(t->hwrt+100,1); pvr_put32(t->hwrt+128,16);
    t->callstack = GENERAL+7*4096; t->switch_regs[0] = GENERAL+8*4096; t->switch_regs[2] = GENERAL+9*4096;
    for (unsigned i = 3; i < 23; i += 5) {
        t->switch_regs[i] = UINT64_C(0x105)<<32 | 4; t->switch_regs[i+1] = 0x140;
        t->switch_regs[i+2] = UINT64_C(0x180)<<32 | 0x420;
    }
}
static void from_capture(const char *path, struct ss_gpu_vk_target *t, struct ss_gpu_vk_list lists[2])
{
    FILE *f = fopen(path,"rb"); assert(f && !fseek(f,0,SEEK_END));
    long bytes = ftell(f); assert(bytes > 0 && !fseek(f,0,SEEK_SET));
    void *p = malloc((size_t)bytes); assert(p && fread(p,1,(size_t)bytes,f) == (size_t)bytes); fclose(f);
    struct pvr_replay_package r; assert(pvr_replay_parse(p,(size_t)bytes,&r));
    map_count = r.buffers; maps = calloc(map_count,sizeof(*maps)); assert(maps);
    for (unsigned i = 0; i < r.buffers; ++i) {
        struct pvr_replay_buffer b = pvr_replay_buffer_at(p,i);
        maps[i] = (struct mapping){b.address,b.bytes,calloc(1,b.bytes),b.flags & 3,0};
        assert(maps[i].cpu);
    }
    t->callstack = r.callstack;
    memcpy(t->switch_regs,r.switch_registers,sizeof(t->switch_regs)); memcpy(t->hwrt,r.hwrt,sizeof(t->hwrt));
    const struct pvr_replay_free_list *a[] = {&r.local,&r.global};
    for (unsigned i = 0; i < 2; ++i)
        lists[i] = (struct ss_gpu_vk_list){a[i]->address,a[i]->initial,a[i]->maximum,a[i]->grow,a[i]->threshold};
    free(p);
}
int main(int argc, char **argv)
{
    void *cells = calloc(128,umem_cell_bytes()); assert(cells);
    uint8_t policies[sizeof(ram)/UMEM_CHUNK];
    struct umem ledger;
    struct umem_range range = {BASE,sizeof(ram)};
    struct umem_hooks hooks = {.phys_to_virt = kernel_cpu, .maintain = maintain, .convert_chunk = convert};
    assert(umem_init(&ledger,&hooks,cells,128,policies,BASE,sizeof(policies),&range,1) == UMEM_OK);
    struct pvr_mips_buffer table = {{mips,sizeof(mips)},mips_pages,4};
    struct pvr_fw_heap heap = {0};
    struct pvr_fw_object vm_record = {0};
    struct a733_vk_vm vm = {0};
    struct pvr_gpu_service service = {.queue = {.epoch=1,.phase=PVR_CCB_ACTIVE}};
    struct a733_vk_targets objs = {.heap=&heap,.service=&service,.vm=&vm,.vm_record=&vm_record,.owner=5};
    assert(pvr_fw_heap_init(&heap,&ledger,&table));
    assert(pvr_fw_heap_alloc(&heap,&vm_record,PVR_FW_OBJECT_DATA,&vm,32));
    vm.space.vm.root = 0x50004000;
    pvr_put64(vm_record.cpu,vm.space.vm.root); pvr_put32((char *)vm_record.cpu+8,UINT32_MAX);
    assert(pvr_fw_heap_publish(&heap) && pvr_fw_heap_flushed(&heap));
    uint64_t baseline = umem_free_bytes(&ledger);
    struct ss_gpu_vk_request req = {0};
    struct ss_gpu_vk_reply reply = {0};
    struct ss_gpu_vk_target target = {.priority=1};
    struct ss_gpu_vk_list lists[2];
    if (argc == 2) from_capture(argv[1],&target,lists); else fill_args(&target,lists);
    req.op = SS_GPU_VK_LIST_CREATE;
    /* A valid entries mapping need not imply enough PM pages in the ledger. */
    req.list = (struct ss_gpu_vk_list){lists[1].va,sizeof(ram)/4096+4,sizeof(ram)/4096+4,0,0};
    assert(run(&objs,&req,&reply) == SS_GPU_VK_NO_MEMORY && umem_free_bytes(&ledger) == baseline);
    for (unsigned i = 0; i < 2; ++i) {
        req.list = lists[i]; assert(run(&objs,&req,&reply) == SS_GPU_VK_OK); target.lists[i] = reply.id;
        assert(run(&objs,&req,&reply) == SS_GPU_VK_REFUSED);
    }
    req.op = SS_GPU_VK_TARGET_CREATE; req.target=target;
    req.target.switch_regs[20] = UINT64_C(0xfffffff000000000); /* Fails after pinning most inputs. */
    uint64_t free_before = umem_free_bytes(&ledger);
    assert(run(&objs,&req,&reply) == SS_GPU_VK_REFUSED && umem_free_bytes(&ledger) == free_before);
    req.target = target;
    pvr_put64(req.target.hwrt+32,lists[0].va); /* MLIST must not overlap list entries. */
    assert(run(&objs,&req,&reply) == SS_GPU_VK_REFUSED);
    req.target = target;
    assert(run(&objs,&req,&reply) == SS_GPU_VK_OK);
    uint64_t t0 = reply.id; struct a733_vk_target *t = a733_vk_target_lookup(&objs,t0);
    assert(t && t->geom.phase == PVR_CCCB_IDLE && t->frag.phase == PVR_CCCB_IDLE);
    assert(t->data_fw[1] == t->data_fw[0]+384 && t->timeline_fw[0] != t->timeline_fw[1]);
    /* Firmware assigned catalogue register zero on the first kick. The next
     * target shares this VM and must leave its assigned register intact. */
    pvr_put32((char *)vm_record.cpu+8,0);
    assert(run(&objs,&req,&reply) == SS_GPU_VK_OK); uint64_t t1 = reply.id; assert(t1 != t0);
    assert(pvr_get32((char *)vm_record.cpu+8)==0);
    struct a733_vk_target *other = a733_vk_target_lookup(&objs,t1);
    assert(!a733_vk_target_hwrt_accept(t,2,1));
    assert(a733_vk_target_hwrt_accept(t,1,1));
    assert(!a733_vk_target_hwrt_accept(other,1,1));
    assert(a733_vk_target_hwrt_accept(other,0,1));
    assert(a733_vk_target_hwrt_accept(t,1,0));
    assert(!a733_vk_target_hwrt_accept(t,0,1));
    assert(!a733_vk_target_hwrt_accept(other,1,1));
    assert(a733_vk_target_hwrt_accept(t,1,0));
    assert(a733_vk_target_hwrt_accept(t,1,1));
    assert(a733_vk_target_hwrt_accept(t,0,0));
    req.op=SS_GPU_VK_LIST_DROP; req.id=target.lists[1]; assert(run(&objs,&req,&reply) == SS_GPU_VK_REFUSED);
    struct pvr_gpu_event event = {.kind=PVR_GPU_EVENT_RESET,.data.reset={.context=(uint32_t)t1}};
    assert(a733_vk_objects_event(&objs,&event,UINT64_MAX) && !t->resets && a733_vk_target_lookup(&objs,t1)->resets == 1);
    struct pvr_fw_object *fl = pvr_fw_heap_find(&heap,PVR_FW_OBJECT_FREELIST,target.lists[1]); assert(fl);
    event.kind = PVR_GPU_EVENT_GROW; event.data.id = target.lists[1];
    assert(a733_vk_objects_event(&objs,&event,clock_us+10000) && a733_vk_objects_wake(&objs) == clock_us+10000);
    int rc;
    queue_full = 1;
    do rc = a733_vk_objects_grow(&objs,++clock_us); while (rc == SS_GPU_VK_PENDING);
    assert(rc == SS_GPU_VK_OK && grow_delta == lists[1].grow && grow_fw == fl->address);
    assert(a733_vk_objects_wake(&objs) == UINT64_MAX);
    uint32_t *entries = a733_vk_vm_cpu(&vm,lists[1].va,4*lists[1].maximum,2);
    assert(entries[lists[1].maximum-lists[1].initial-lists[1].grow] >= BASE/4096);
    req.op=SS_GPU_VK_TARGET_DROP; req.id=t0; queue_full=1; cleanup_busy=1;
    unsigned n=cleanups; uint32_t data0 = t->data_fw[0];
    assert(run(&objs,&req,&reply) == SS_GPU_VK_OK && !a733_vk_target_lookup(&objs,t0));
    assert(cleanups == n+5 && cleanup_type == 1 && cleanup_fw == data0);
    /* Dropping the incomplete target after CLEANUP releases its ownership;
     * the dataset is still on the same bank (there was no final fragment). */
    assert(!a733_vk_target_hwrt_accept(other,1,1));
    assert(a733_vk_target_hwrt_accept(other,0,1));
    assert(run(&objs,&req,&reply) == SS_GPU_VK_REFUSED);
    req.id=t1; assert(run(&objs,&req,&reply) == SS_GPU_VK_OK);
    req.op=SS_GPU_VK_LIST_DROP;
    for (unsigned i=0; i<2; ++i) {
        req.id=target.lists[i];
        unsigned pins_before = mapping(lists[i].va,4)->pins;
        rc = a733_vk_objects_begin(&objs,&req,&reply,clock_us,UINT64_MAX);
        while (rc == SS_GPU_VK_PENDING && !heap.publishing)
            rc = a733_vk_objects_step(&objs,++clock_us,UINT64_MAX);
        assert(rc == SS_GPU_VK_PENDING && mapping(lists[i].va,4)->pins == pins_before);
        while (rc == SS_GPU_VK_PENDING) rc = a733_vk_objects_step(&objs,++clock_us,UINT64_MAX);
        assert(rc == SS_GPU_VK_OK);
    }
    assert(a733_vk_objects_empty(&objs) && umem_free_bytes(&ledger) == baseline);
    req.op=SS_GPU_VK_LIST_CREATE; req.list=lists[1];
    assert(run(&objs,&req,&reply) == SS_GPU_VK_OK);
    event.data.id=reply.id;
    assert(a733_vk_objects_event(&objs,&event,UINT64_MAX) == 1);
    assert(a733_vk_objects_event(&objs,&event,UINT64_MAX) < 0);
    assert(a733_vk_objects_grow(&objs,clock_us) == SS_GPU_VK_LOST);
    assert(pvr_fw_heap_reset_stopped(&heap) && a733_vk_objects_reset_stopped(&objs));
    assert(a733_vk_objects_empty(&objs));
    for (size_t i=0; i<map_count; ++i) { assert(!maps[i].pins); free(maps[i].cpu); }
    free(maps); free(cells);
    puts("Mesa target and shared PM lists: create, rollback, grow, busy cleanup and release passed");
}
