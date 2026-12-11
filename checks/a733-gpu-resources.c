#include "a733_gpu_resources.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

struct reg { uintptr_t address; uint32_t value; };
struct model {
    struct reg regs[16];
    struct a733_gpu_resource_rail rail;
    uint64_t now;
    uintptr_t fail_address, late_address;
    unsigned calls, fail_at, late_at, updates, partial, corrupt;
    atomic_uint pause, entered;
};
static struct model model;
static struct a733_gpu_resource_manager manager;
static struct a733_gpu_resource_client default_clients[3];
static int callback(struct model *m)
{
    ++m->calls; ++m->now;
    if (m->calls == m->late_at) m->now = 100000;
    return m->calls != m->fail_at;
}
static int now(void *context, uint64_t *out)
{ struct model *m = context; if (!callback(m)) return 0; *out = m->now; return 1; }
static uint32_t *reg(struct model *m, uintptr_t address)
{
    for (unsigned i = 0; i < 16; ++i) if (m->regs[i].address == address) return &m->regs[i].value;
    assert(0); return 0;
}
static int read32(void *context, uintptr_t address, uint32_t *out)
{
    struct model *m = context;
    if (atomic_load(&m->pause)) {
        atomic_store(&m->entered, 1);
        while (atomic_load(&m->pause)) { }
    }
    if (!callback(m)) return 0;
    *out = *reg(m, address);
    if(address==m->late_address)m->now=100000;
    return address!=m->fail_address;
}
static int update32(void *context, uintptr_t address, uint32_t required,
                     uint32_t set, uint64_t deadline)
{
    struct model *m = context;
    assert(m->now < deadline);
    if (!callback(m)) return 0;
    uint32_t *value = reg(m, address);
    assert((*value & required) == required);
    ++m->updates;
    if (!m->corrupt) *value |= set;
    return !m->partial;
}
static int rail(void *context, struct a733_gpu_resource_rail *out, uint64_t deadline)
{
    struct model *m = context;
    assert(m->now < deadline);
    if (!callback(m)) return 0;
    *out = m->rail; return 1;
}
static const struct a733_gpu_resource_ops ops = {now, read32, update32, rail};
static void fresh(void)
{
    memset(&model, 0, sizeof(model)); memset(&manager, 0, sizeof(manager));
    atomic_init(&model.pause, 0); atomic_init(&model.entered, 0);
    const struct reg regs[] = {
        {0x07090160, 0x10000002}, {0x02002000, 0xf8000000u | (99u << 16) | (99u << 8)},
        {0x020020a0, 0xfe000000u | (1u << 20) | (99u << 8)},
        {0x02003908, 0x8fff0fff}, {0x02003988, 0x0fff0000},
        {0x020020a8, 0}, {0x020020ac, 0}, {0x070101ac, 0x40},
        {0x020025c0, 0x1100007f}, {0x020025e0, 0x61045802},
        {0x02002b20, 0x10200100}, {0x02002b24, 0x24680000}, {0x07065008, 0}, {0x07066000, 0}, {0x07066008, 0},
        {0x020020e0, 0x01105300},
    };
    memcpy(model.regs, regs, sizeof(regs));
    /* DCDC4 at the GPU operating point's 960 mV, boot0's bit 7 kept. */
    model.rail = (struct a733_gpu_resource_rail){0, 3, 0, 0xff, 0x80 | A733_GPU_DCDC4_SELECTOR, 0};
    model.now = 100;
    memset(default_clients,0,sizeof(default_clients));
    for(unsigned i=0;i<sizeof(default_clients)/sizeof(*default_clients);++i)default_clients[i].id=i;
    assert(a733_gpu_resources_init_clients(&manager,&ops,&model,default_clients,
        sizeof(default_clients)/sizeof(*default_clients)));
}
static void terminal(void)
{
    uint64_t token = 0; struct a733_gpu_power_resources ready = {0};
    unsigned calls = model.calls;
    assert(a733_gpu_resources_acquire(&manager, 2, 1, 10000, &token, &ready) == A733_GPU_RESOURCE_FAULT);
    assert(a733_gpu_resources_change(&manager, 2, 1, &token) == A733_GPU_RESOURCE_FAULT);
    const uint64_t slot_zero=manager.client_index_mask+1;
    assert(a733_gpu_resources_release(&manager, 0, slot_zero, 10000) == A733_GPU_RESOURCE_FAULT);
    assert(a733_gpu_resources_change_end(&manager, 0, slot_zero, 1) == A733_GPU_RESOURCE_FAULT);
    assert(calls == model.calls);
}
static enum a733_gpu_resource_result acquire(unsigned client, uint32_t mask, uint64_t *token)
{
    struct a733_gpu_power_resources ready = {7, 9};
    enum a733_gpu_resource_result r = a733_gpu_resources_acquire(&manager, client, mask, 10000, token, &ready);
    if (r == A733_GPU_RESOURCE_OK) {
        assert(ready.parent_hz == ((mask & A733_GPU_RESOURCE_PARENT) ? 400000000 : 0));
        assert(ready.supply_uv == ((mask & A733_GPU_RESOURCE_RAIL) ? A733_GPU_SUPPLY_UV : 0));
    } else assert(ready.parent_hz == 7 && ready.supply_uv == 9);
    return r;
}
static void *worker(void *unused)
{
    (void)unused; uint64_t token;
    assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_OK);
    return 0;
}
static void declared_clients(void)
{
    struct a733_gpu_resource_client clients[20]={0};
    uint64_t tokens[20];
    memset(&manager,0,sizeof(manager));
    assert(!a733_gpu_resources_init_clients(&manager,&ops,&model,clients,20));
    assert(!manager.initialized);
    assert(a733_gpu_resources_init(&manager,&ops,&model));
    uint64_t empty_token=0;
    assert(acquire(0,A733_GPU_RESOURCE_PCK,&empty_token)==A733_GPU_RESOURCE_INVALID && !empty_token);
    assert(a733_gpu_resources_empty(&manager));
    memset(&manager,0,sizeof(manager));
    assert(a733_gpu_resources_init_clients(&manager,&ops,&model,&clients[1],0));
    assert(a733_gpu_resources_storage_disjoint(&manager,clients,sizeof(clients)));
    assert(a733_gpu_resources_empty(&manager));
    memset(&manager,0,sizeof(manager));
    for(unsigned i=0;i<20;++i)clients[i].id=16+15*i;
    clients[19].id=UINT32_MAX;
    assert(a733_gpu_resources_init_clients(&manager,&ops,&model,clients,20));
    unsigned calls=model.calls;
    uint64_t token=0;
    assert(acquire(1,A733_GPU_RESOURCE_PCK,&token)==A733_GPU_RESOURCE_INVALID);
    assert(acquire(16,A733_GPU_RESOURCE_PCK,&clients[0].lease.token)==A733_GPU_RESOURCE_INVALID);
    assert(!token && model.calls==calls);
    for(unsigned i=0;i<20;++i) {
        assert(acquire(clients[i].id,A733_GPU_RESOURCE_PCK,&tokens[i])==A733_GPU_RESOURCE_OK);
        struct a733_gpu_resource_lease observed=clients[i].lease;
        assert(a733_gpu_resources_status(&manager,clients[i].id,&observed)==A733_GPU_RESOURCE_OK);
        assert(a733_gpu_resources_status(&manager,clients[(i+1)%20].id,&observed)==A733_GPU_RESOURCE_INVALID);
    }
    assert(a733_gpu_resources_change(&manager,16,A733_GPU_RESOURCE_PCK,&token)==A733_GPU_RESOURCE_BUSY);
    for(unsigned i=0;i<20;++i)
        assert(a733_gpu_resources_release(&manager,clients[i].id,tokens[i],10000)==A733_GPU_RESOURCE_OK);
    assert(a733_gpu_resources_empty(&manager));
    assert(acquire(16,A733_GPU_RESOURCE_PCK,&token)==A733_GPU_RESOURCE_OK);
    assert(a733_gpu_resources_release(&manager,16,tokens[0],10000)==A733_GPU_RESOURCE_INVALID);
    assert(a733_gpu_resources_release(&manager,16,token,10000)==A733_GPU_RESOURCE_OK);
    manager.next_token=UINT64_MAX;
    calls=model.calls;
    assert(acquire(16,A733_GPU_RESOURCE_PCK,&token)==A733_GPU_RESOURCE_BUSY);
    assert(model.calls==calls && a733_gpu_resources_empty(&manager));
    puts("PASS PCK declared sparse IDs, twenty live clients, exact token lookup, generation overflow refusal");
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    fresh(); uint64_t token = 0, shared = 0, change = 0;
    if (!strcmp(argv[1], "--core-release")) {
        assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_OK);
        unsigned writes = model.updates;
        assert(a733_gpu_resources_release(&manager, 0, token, 10000) == A733_GPU_RESOURCE_OK);
        assert(model.updates == writes && default_clients[0].lease.mode == A733_GPU_RESOURCE_FREE);
        for (unsigned word = 0; word < 2; ++word) {
            for (unsigned kind = 0; kind < 4; ++kind) {
                fresh(); assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_OK);
                uintptr_t address = 0x07066000 + word * 8;
                if (kind < 2) *reg(&model, address) = kind ? 0x100 : 8;
                if (kind == 2) model.fail_address = address;
                if (kind == 3) model.late_address = address;
                writes = model.updates;
                assert(a733_gpu_resources_release(&manager, 0, token, 10000) == A733_GPU_RESOURCE_FAULT);
                assert(model.updates == writes && default_clients[0].lease.mode == A733_GPU_RESOURCE_RETAINED);
                assert(default_clients[0].lease.token == token && default_clients[0].lease.mask == A733_GPU_RESOURCE_ALL);
                terminal();
            }
        }
        /* PLL_GPU0 left enabled refuses the release as well. */
        fresh(); assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_OK);
        *reg(&model, 0x020020e0) |= 0x80000000;
        assert(a733_gpu_resources_release(&manager, 0, token, 10000) == A733_GPU_RESOURCE_FAULT);
        assert(manager.error == A733_GPU_RESOURCE_LIVE && default_clients[0].lease.mode == A733_GPU_RESOURCE_RETAINED);
        terminal();
        puts("PASS CORE release: exact policy/status OFF and PLL_GPU0 disabled, nine live/dynamic/failed/late refusals, full lease retained and no release writes");
        return 0;
    }
    if (!strcmp(argv[1], "--parent-gates-only")) {
        const uint32_t low=0x806,high=low<<16;
        *reg(&model,0x02003908)=low|high;*reg(&model,0x02003988)=high;
        assert(acquire(0,A733_GPU_RESOURCE_PARENT,&token)==A733_GPU_RESOURCE_OK && !model.updates);
        for(unsigned bit=0;bit<12;++bit) if(low&(1u<<bit)) {
            for(unsigned kind=0;kind<3;++kind) {
                fresh();*reg(&model,0x02003908)=low|high;*reg(&model,0x02003988)=high;
                *reg(&model,kind==2?0x02003988:0x02003908)&=~(1u<<(bit+(kind?16:0)));
                assert(acquire(0,A733_GPU_RESOURCE_PARENT,&token)==A733_GPU_RESOURCE_FAULT);
                assert(manager.error==A733_GPU_RESOURCE_PLL && !model.updates);
                assert(default_clients[0].lease.mode==A733_GPU_RESOURCE_RETAINED);terminal();
            }
        }
        for(unsigned i=0;i<2;++i) for(unsigned late=0;late<2;++late) {
            fresh();uintptr_t address=i?0x02003988:0x02003908;
            if(late)model.late_address=address;else model.fail_address=address;
            assert(acquire(0,A733_GPU_RESOURCE_PARENT,&token)==A733_GPU_RESOURCE_FAULT && !model.updates);
            assert(default_clients[0].lease.mode==A733_GPU_RESOURCE_RETAINED);terminal();
        }
        fresh();model.fail_address=0x02003908;
        assert(acquire(0,A733_GPU_RESOURCE_OSC,&token)==A733_GPU_RESOURCE_OK && !model.updates);
        puts("PASS GPU PERI0 400MHz branch: No-Auto/software/effective gates, unselected branches, failed/late reads and retained ownership");
        return 0;
    }
    if (!strcmp(argv[1], "--pll-input-only")) {
        assert(acquire(0, A733_GPU_RESOURCE_PARENT, &token) == A733_GPU_RESOURCE_OK);
        assert(!model.updates);
        fresh(); *reg(&model, 0x020020a0) |= 2;
        assert(acquire(0, A733_GPU_RESOURCE_PARENT, &token) == A733_GPU_RESOURCE_FAULT);
        assert(manager.error == A733_GPU_RESOURCE_PLL && !model.updates);
        assert(default_clients[0].lease.mode == A733_GPU_RESOURCE_RETAINED);
        terminal();
        puts("GPU inherited PERI0 input divisor: unchanged profile admitted, divided input retained without writes");
        return 0;
    }
    if(!strcmp(argv[1],"--declared-clients")){declared_clients();return 0;}
    assert(!a733_gpu_resources_init(&manager, &ops, &model));
    /* With TOP5 ON the GPU owner opens closed master gates. */
    *reg(&model, 0x07065008) = 8;
    assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_OK);
    assert(token && model.updates == 3);
    assert(*reg(&model, 0x070101ac) == 0x41);
    assert(*reg(&model, 0x020025c0) == 0x110000ff);
    assert(*reg(&model, 0x020025e0) == 0x61055802);
    unsigned acquire_calls = model.calls;
    *reg(&model, 0x07065008) = 0;
    assert(a733_gpu_resources_release(&manager, 0, token, 10000) == A733_GPU_RESOURCE_OK);
    unsigned total_calls = model.calls;
    FILE *f = fopen(argv[1], "w"); assert(f);
    for (unsigned i = 0; i < 15; ++i) fprintf(f, "%lx %08x\n", (unsigned long)model.regs[i].address, model.regs[i].value);
    assert(!fclose(f));
    assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_OK && token);
    assert(model.updates == 3); /* Adopt already enabled gates without a write. */
    assert(acquire(1, A733_GPU_RESOURCE_PARENT | A733_GPU_RESOURCE_RAIL, &shared) == A733_GPU_RESOURCE_OK);
    unsigned calls = model.calls;
    assert(acquire(2, A733_GPU_RESOURCE_ALL, &change) == A733_GPU_RESOURCE_BUSY && !change);
    assert(a733_gpu_resources_change(&manager, 2, A733_GPU_RESOURCE_PARENT, &change) == A733_GPU_RESOURCE_BUSY);
    assert(a733_gpu_resources_change(&manager, 2, A733_GPU_RESOURCE_OSC, &change) == A733_GPU_RESOURCE_BUSY);
    assert(a733_gpu_resources_release(&manager, 0, token - 1, 10000) == A733_GPU_RESOURCE_INVALID);
    assert(calls == model.calls);
    assert(a733_gpu_resources_release(&manager, 0, token, 10000) == A733_GPU_RESOURCE_OK);
    assert(a733_gpu_resources_change(&manager, 2, A733_GPU_RESOURCE_PARENT, &change) == A733_GPU_RESOURCE_BUSY);
    assert(a733_gpu_resources_release(&manager, 1, shared, 10000) == A733_GPU_RESOURCE_OK);
    assert(a733_gpu_resources_change(&manager, 2, A733_GPU_RESOURCE_RAIL, &change) == A733_GPU_RESOURCE_OK);
    assert(acquire(1, A733_GPU_RESOURCE_OSC, &shared) == A733_GPU_RESOURCE_OK);
    assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_BUSY);
    assert(a733_gpu_resources_change_end(&manager, 2, change, 1) == A733_GPU_RESOURCE_OK);
    assert(a733_gpu_resources_release(&manager, 1, shared, 10000) == A733_GPU_RESOURCE_OK);
    unsigned faults = 0;
    for (unsigned i = 1; i <= total_calls; ++i) {
        fresh(); model.fail_at = i; *reg(&model, 0x07065008) = 8;
        enum a733_gpu_resource_result r = acquire(0, A733_GPU_RESOURCE_ALL, &token);
        *reg(&model, 0x07065008) = 0;
        if (r == A733_GPU_RESOURCE_OK) r = a733_gpu_resources_release(&manager, 0, token, 10000);
        assert(r == A733_GPU_RESOURCE_FAULT && manager.error == A733_GPU_RESOURCE_IO);
        assert(default_clients[0].lease.mode == A733_GPU_RESOURCE_RETAINED);
        terminal(); ++faults;
    }
    const struct { uintptr_t address; uint32_t xor; enum a733_gpu_resource_error error; } bad[] = {
        {0x07090160, 2, A733_GPU_RESOURCE_OSCILLATOR},
        {0x02002000, 0x10000000, A733_GPU_RESOURCE_PLL},
        {0x02002000, 0x00010000, A733_GPU_RESOURCE_PLL},
        {0x020020a0, 0x10000000, A733_GPU_RESOURCE_PLL},
        {0x020020a0, 0x00000100, A733_GPU_RESOURCE_PLL},
        {0x020020a8, 0x80000000, A733_GPU_RESOURCE_PLL},
        {0x020020ac, 0x08000000, A733_GPU_RESOURCE_PLL},
        {0x020025c0, 1, A733_GPU_RESOURCE_GATE},
        {0x020025e0, 0x1000000, A733_GPU_RESOURCE_GATE},
        {0x02002b20, 0x80000000, A733_GPU_RESOURCE_LIVE},
        {0x02002b24, 0x10000, A733_GPU_RESOURCE_LIVE},
    };
    for (unsigned i = 0; i < sizeof(bad)/sizeof(*bad); ++i) {
        fresh(); *reg(&model, bad[i].address) ^= bad[i].xor;
        if (bad[i].error == A733_GPU_RESOURCE_GATE) *reg(&model, 0x07065008) = 8;
        assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_FAULT);
        assert(manager.error == bad[i].error);
        if (bad[i].error == A733_GPU_RESOURCE_LIVE) assert(!model.updates);
        terminal(); ++faults;
    }
    for (unsigned i = 0; i < 6; ++i) {
        fresh(); ((uint8_t *)&model.rail)[i] ^= i == 3 ? 8 : 1;
        assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_FAULT);
        assert(manager.error == A733_GPU_RESOURCE_SUPPLY && !model.updates); terminal(); ++faults;
    }
    /* DCDC4 still at its power-on 800 mV: the GPU platform has not raised it. */
    fresh(); model.rail.voltage = 0x9e;
    assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_FAULT);
    assert(manager.error == A733_GPU_RESOURCE_SUPPLY && !model.updates); terminal(); ++faults;
    fresh();
    assert(acquire(0, A733_GPU_RESOURCE_AHB, &token) == A733_GPU_RESOURCE_FAULT);
    assert(manager.error == A733_GPU_RESOURCE_GATE && !model.updates); terminal(); ++faults;
    fresh(); struct a733_gpu_power_resources alias_ready = {0};
    assert(a733_gpu_resources_acquire(&manager, 0, 1, 10000, &manager.next_token, &alias_ready) == A733_GPU_RESOURCE_INVALID);
    assert(a733_gpu_resources_change(&manager, 0, 1, &manager.next_token) == A733_GPU_RESOURCE_INVALID);
    assert(a733_gpu_resources_acquire(&manager, 0, 1, 10000, &token,
        (struct a733_gpu_power_resources *)&token) == A733_GPU_RESOURCE_INVALID);
    assert(!model.calls);
    fresh(); model.partial = 1;
    assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_FAULT);
    assert(*reg(&model, 0x070101ac) == 0x41 && default_clients[0].lease.mask == A733_GPU_RESOURCE_ALL);
    terminal(); ++faults;
    fresh(); model.corrupt = 1; *reg(&model, 0x07065008) = 8;
    assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_FAULT);
    assert(manager.error == A733_GPU_RESOURCE_GATE); terminal(); ++faults;
    fresh(); model.late_at = 3;
    assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_FAULT);
    assert(manager.error == A733_GPU_RESOURCE_TIMEOUT); terminal(); ++faults;
    /* With TOP5 OFF, as after a GPU OFF, the master gates read closed and
     * take no write (board-session-20261025-7, s11-gpo-run): the GPU owner
     * neither checks nor writes them, and the controller requires them
     * after TOP5 ON. A TOP5 status other than OFF or ON is LIVE. */
    fresh(); assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_OK && model.updates == 1);
    assert(*reg(&model, 0x020025c0) == 0x1100007f && *reg(&model, 0x020025e0) == 0x61045802);
    assert(a733_gpu_resources_release(&manager, 0, token, 10000) == A733_GPU_RESOURCE_OK);
    fresh(); *reg(&model, 0x07065008) = 4;
    assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_FAULT);
    assert(manager.error == A733_GPU_RESOURCE_LIVE && model.updates == 1); terminal(); ++faults;
    fresh(); manager.last_now = 200;
    assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_FAULT);
    assert(manager.error == A733_GPU_RESOURCE_CLOCK); terminal(); ++faults;
    fresh(); assert(acquire(0, A733_GPU_RESOURCE_ALL, &token) == A733_GPU_RESOURCE_OK);
    *reg(&model, 0x07065008) = 8;
    assert(a733_gpu_resources_release(&manager, 0, token, 10000) == A733_GPU_RESOURCE_FAULT);
    assert(default_clients[0].lease.mode == A733_GPU_RESOURCE_RETAINED); terminal(); ++faults;
    fresh(); assert(a733_gpu_resources_change(&manager, 0, A733_GPU_RESOURCE_RAIL, &token) == A733_GPU_RESOURCE_OK);
    assert(a733_gpu_resources_change_end(&manager, 0, token, 0) == A733_GPU_RESOURCE_FAULT);
    terminal(); ++faults;
    fresh(); atomic_store(&model.pause, 1);
    pthread_t thread; assert(!pthread_create(&thread, 0, worker, 0));
    while (!atomic_load(&model.entered)) { }
    assert(acquire(1, A733_GPU_RESOURCE_ALL, &shared) == A733_GPU_RESOURCE_BUSY);
    assert(a733_gpu_resources_change(&manager, 2, A733_GPU_RESOURCE_RAIL, &change) == A733_GPU_RESOURCE_BUSY);
    atomic_store(&model.pause, 0); assert(!pthread_join(thread, 0));
    assert(acquire(1, A733_GPU_RESOURCE_PARENT, &shared) == A733_GPU_RESOURCE_OK);
    printf("PASS GPU resource sharing, change guards, concurrent admission, inherited state and %u retained faults (%u acquisition callbacks)\n",
           faults, acquire_calls);
    return 0;
}
