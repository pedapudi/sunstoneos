#include "sunstone_stack_callbacks.h"
#include "a733_gpu_platform.h"
#include "a733_power_domains.h"
#include "a733_range.h"
#include "a733_gpu_resources_native.h"
#include <stddef.h>

static int fail(struct a733_gpu_platform *p)
{
    if (p->power.phase == A733_GPU_POWER_STARTING || p->power.phase == A733_GPU_POWER_STOPPING)
        (void)a733_gpu_power_cancel(&p->power);
    p->phase = A733_GPU_PLATFORM_FAILED;
    return -1;
}
static int clock_ok(struct a733_gpu_platform *p)
{
    uint64_t now;
    if (!SS_STACK_CALL(a733_gpu_platform_ops.now, p->ops.now)(p->context, &now) || now < p->last_now || now < p->power.last_now || now >= p->deadline)
        return fail(p), 0;
    p->last_now = now;
    return 1;
}
static int clock_read(void *context, uint64_t *out)
{ struct a733_gpu_platform *p = context; return SS_STACK_CALL(a733_gpu_platform_ops.now, p->ops.now)(p->context, out); }
static int acquire(void *context, struct a733_gpu_power_resources *out)
{
    struct a733_gpu_platform *p = context;
    if (!p->token || p->delegated || p->phase != A733_GPU_PLATFORM_STARTING) return 0;
    *out = p->ready; p->delegated = 1;
    return 1;
}
static int release(void *context)
{
    struct a733_gpu_platform *p = context;
    if (!p->token || !p->delegated || p->phase != A733_GPU_PLATFORM_STOPPING) return 0;
    /* The parent platform retains the actual lease while the controller returns
     * its delegated handle. Actual manager release is a separate polling step. */
    p->delegated = 0;
    return 1;
}
static int read_reg(void *context, enum a733_gpu_power_bank bank, uint32_t off, uint32_t *out)
{
    struct a733_gpu_platform *p = context;
    return p->token && p->delegated && SS_STACK_CALL(a733_gpu_platform_ops.read, p->ops.read)(p->context, bank, off, out);
}
static int update_reg(void *context, enum a733_gpu_power_bank bank, uint32_t off,
                       uint32_t clear, uint32_t set)
{
    struct a733_gpu_platform *p = context;
    return p->token && p->delegated &&
        SS_STACK_CALL(a733_gpu_platform_ops.update, p->ops.update)(p->context, bank, off, clear, set, p->deadline);
}
int a733_gpu_platform_init(struct a733_gpu_platform *p, struct a733_gpu_resource_manager *m,
    unsigned client, const struct a733_gpu_platform_ops *ops, void *context)
{
    if (!p || !m || !ops || p->initialized || !a733_gpu_resources_client(m,client) ||
        !ops->now || !ops->read || !ops->update ||
        !a733_extents_disjoint_checked((uintptr_t)p, sizeof(*p), (uintptr_t)m, sizeof(*m)) ||
        !a733_extents_disjoint_checked((uintptr_t)p, sizeof(*p), (uintptr_t)ops, sizeof(*ops))) return 0;
    *p = (struct a733_gpu_platform){.manager = m, .ops = *ops, .context = context,
                                   .client = client, .initialized = 1};
    const struct a733_gpu_power_ops power_ops = {
        SS_STACK_BIND(a733_gpu_power_ops.now, clock_read),
        SS_STACK_BIND(a733_gpu_power_ops.acquire, acquire),
        SS_STACK_BIND(a733_gpu_power_ops.release, release),
        SS_STACK_BIND(a733_gpu_power_ops.read, read_reg),
        SS_STACK_BIND(a733_gpu_power_ops.update, update_reg)};
    return a733_gpu_power_init(&p->power, &power_ops, p);
}
int a733_gpu_platform_begin(void *context, uint64_t deadline)
{
    struct a733_gpu_platform *p = context;
    if (!p || !p->initialized || (p->phase != A733_GPU_PLATFORM_NEW && p->phase != A733_GPU_PLATFORM_OFF))
        return 0;
    p->deadline = deadline;
    if (!clock_ok(p)) return 0;
    if(p->perf.enabled) {
        p->supply_stage=0;p->supply_written=0;p->pmic_observed=0;
        p->perf.startup=0;p->perf.off_normalized=0;
    }
    p->phase = A733_GPU_PLATFORM_ADMIT;
    return 1;
}
int a733_gpu_platform_bind_pmic(struct a733_gpu_platform *p,struct a733_gpu_resource_native *n,
    struct a733_pmic *provider,const struct a733_pmic_lifetime *life,uint64_t owner)
{
    if(!p || !p->initialized || p->phase!=A733_GPU_PLATFORM_NEW || p->pmic_native ||
        !n || !life || !provider || provider->self!=provider || provider->rails->binding.gpu!=p->manager ||
        !a733_extents_disjoint_checked((uintptr_t)p,sizeof(*p),(uintptr_t)n,sizeof(*n)) ||
        !a733_pmic_consumer_storage(provider,p,sizeof(*p)) ||
        !a733_gpu_resources_native_use_pmic(n,p->manager,provider))return 0;
    const struct a733_pmic_consumer_config config={provider,*life,owner,A733_RAIL_DCDC4};
    if(!a733_pmic_consumer_init(&p->pmic,&config) || !a733_gpu_resources_native_bind_view(n,&p->pmic,p->client))return 0;
    /* GPU_TOP: the row on the provider's power-domain owner, under the same
     * owner and the consumer's DCDC4 token. */
    if(provider->domains && !a733_power_domain_row_init(&p->power.row,provider->domains,5,owner,&p->pmic.rail))return 0;
    p->pmic_native=n;return 1;
}
/* DCDC4 to the GPU operating point, once, before the supply consumer's first
 * sample: 1 done, 0 pending, -1 failed. A failed write retains its lease and
 * request, since the programmed voltage is then uncertain; a snapshot that
 * completed with an unexpected value made no write, so the platform reaps
 * it and releases the lease before failing. */
enum { RAISE_LEASE, RAISE_LEASED, RAISE_SNAPSHOT, RAISE_READ, RAISE_SUBMIT, RAISE_WRITE, RAISE_RELEASE,
       RAISE_SETTLE, RAISE_DONE, RAISE_ABANDON };
/* 0 pending, -1 uncertain, -2 complete with an unexpected value, 1 DCDC4 at
 * the operating point, 2 at its power-on voltage; 1 and 2 reap the request. */
static int raise_result(struct a733_gpu_platform *p, unsigned written)
{
    struct a733_pmic *provider = p->pmic.config.provider;
    struct a733_pmic_snapshot snap = {0};
    enum a733_pmic_status r = a733_pmic_result(provider, &p->supply_request, &snap);
    if (r == A733_PMIC_BUSY || r == A733_PMIC_PENDING) return 0;
    if (r != A733_PMIC_COMPLETE) return -1;
    const unsigned code = snap.selector & 127;
    if (snap.rail != A733_RAIL_DCDC4 || snap.page_before || snap.page_after ||
        snap.chip != 3 || snap.revision || !snap.enabled || !snap.decoded || !(snap.enable & 8) ||
        (written ? code != A733_GPU_DCDC4_SELECTOR || snap.programmed_uv != A733_GPU_SUPPLY_UV :
                   code != A733_GPU_DCDC4_SELECTOR && code != A733_GPU_DCDC4_BOOT)) return written ? -1 : -2;
    r = a733_pmic_reap(provider, &p->supply_request);
    if (r == A733_PMIC_BUSY) return 0;
    if (r != A733_PMIC_COMPLETE) return -1;
    p->supply_request = (struct a733_pmic_request){0};
    return code == A733_GPU_DCDC4_SELECTOR ? 1 : 2;
}
static int supply_raise(struct a733_gpu_platform *p)
{
    struct a733_pmic *provider = p->pmic.config.provider;
    struct a733_rail_leases *rails = provider->rails;
    const uint64_t owner = p->pmic.config.owner;
    enum a733_rail_result lease;
    enum a733_pmic_status status;
    int r;
    switch (p->supply_stage) {
    case RAISE_LEASE: {
        /* Wait for the power-domain owner's boot verification (which needs a
         * shared DCDC2/DCDC4 lease and verifies DCDC4 before domain 5 admits)
         * before taking an exclusive DCDC4 lease. */
        const unsigned w = a733_power_authority_load(&rails->authority);
        if (provider->domains) {
            if (!(w & A733_POWER_SUPPLY_DONE)) return 0;
            if (!(w & A733_POWER_DCDC4_VERIFIED)) return -1;
        }
        if(p->perf.enabled) {
            if(!(w&A733_POWER_SUPPLY_DONE))return 0;
            int ready=a733_pmic_consumer_gpu_begin(&p->pmic,p->deadline,A733_GPU_SUPPLY_UV);
            if(ready!=1)return ready;
            p->supply_token=p->pmic.rail;p->supply_stage=RAISE_LEASED;return 0;
        }
        lease = a733_rail_acquire(rails, owner, 0, A733_RAIL_BIT(A733_RAIL_DCDC4), p->deadline, &p->supply_token);
        if (lease == A733_RAIL_BUSY) return 0;
        if ((lease != A733_RAIL_PENDING && lease != A733_RAIL_READY) || !p->supply_token.id) return -1;
        p->supply_stage = RAISE_LEASED;
        return 0;
    }
    case RAISE_LEASED:
        lease = a733_rail_poll(rails, &p->supply_token);
        if (lease == A733_RAIL_BUSY || lease == A733_RAIL_PENDING) return 0;
        if (lease != A733_RAIL_READY) return -1;
        p->supply_stage = RAISE_SNAPSHOT;
        return 0;
    case RAISE_SNAPSHOT:
        status = a733_pmic_submit(provider, owner, &p->supply_token, A733_RAIL_DCDC4, p->deadline,
                                  &p->supply_request);
        if (status == A733_PMIC_BUSY || (status == A733_PMIC_PENDING && !p->supply_request.id)) return 0;
        if (status != A733_PMIC_PENDING) return -1;
        p->supply_stage = RAISE_READ;
        return 0;
    case RAISE_READ:
        r = raise_result(p, 0);
        if (r == -2) { p->supply_stage = RAISE_ABANDON; return 0; }
        if (r <= 0) return r;
        p->supply_stage = r == 1 ? RAISE_RELEASE : RAISE_SUBMIT;
        return 0;
    case RAISE_SUBMIT:
        status = a733_pmic_submit_write(provider, owner, &p->supply_token, A733_RAIL_DCDC4,
            A733_GPU_DCDC4_BOOT, A733_GPU_DCDC4_SELECTOR, p->deadline, &p->supply_request);
        if (status == A733_PMIC_BUSY || (status == A733_PMIC_PENDING && !p->supply_request.id)) return 0;
        if (status != A733_PMIC_PENDING) return -1;
        p->supply_stage = RAISE_WRITE;
        return 0;
    case RAISE_WRITE:
        r = raise_result(p, 1);
        if (r <= 0) return r;
        /* Completion may arrive while the task is preempted after its entry
         * sample. Start settling only after result collection and reap. */
        if (!clock_ok(p)) return -1;
        if (!a733_deadline_after(p->last_now, A733_GPU_SUPPLY_SETTLE_US, &p->supply_settled)) return -1;
        p->supply_written = 1;
        p->supply_stage = RAISE_RELEASE;
        return 0;
    case RAISE_RELEASE:
        lease = p->perf.enabled ? A733_RAIL_READY : a733_rail_release(rails, &p->supply_token, p->deadline);
        if (lease == A733_RAIL_BUSY) return 0;
        if (lease != A733_RAIL_READY) return -1;
        p->supply_token = (struct a733_rail_token){0};
        p->supply_stage = p->supply_written ? RAISE_SETTLE : RAISE_DONE;
        return p->supply_written ? 0 : 1;
    case RAISE_SETTLE:
        /* The clock may round down; passing the time by more than the
         * settling interval guarantees it. */
        if (p->last_now <= p->supply_settled) return 0;
        p->supply_stage = RAISE_DONE;
        return 1;
    case RAISE_DONE:
        return 1;
    case RAISE_ABANDON:
        /* No write was made: end the snapshot and the lease, then fail. */
        if (p->supply_request.id) {
            status = a733_pmic_reap(provider, &p->supply_request);
            if (status == A733_PMIC_BUSY) return 0;
            if (status != A733_PMIC_COMPLETE) return -1;
            p->supply_request = (struct a733_pmic_request){0};
        }
        /* In performance mode the lease is the PMIC consumer's, which keeps it, as at RAISE_RELEASE. */
        lease = p->perf.enabled ? A733_RAIL_READY : a733_rail_release(rails, &p->supply_token, p->deadline);
        if (lease == A733_RAIL_BUSY) return 0;
        if (lease == A733_RAIL_READY) p->supply_token = (struct a733_rail_token){0};
        return -1;
    }
    return -1;
}
static int pmic_health(struct a733_gpu_platform *p)
{
    if(!p->pmic_native)return 1;
    if(p->pmic_native->pmic_view!=&p->pmic || p->pmic_native->pmic_manager!=p->manager ||
        p->pmic_native->pmic_client!=p->client ||
        p->pmic_native->pmic!=p->pmic.config.provider ||
        !a733_gpu_resources_native_use_pmic(p->pmic_native,p->manager,p->pmic.config.provider))return fail(p);
    int r=a733_pmic_consumer_health(&p->pmic);return r<0 ? fail(p) : r;
}
/* The supply's health before a step of the power sequence. 0 is another task inside the PMIC provider or the rail ledger
 * (a try-lock), and the step is not looked at. It is then looked at after an observation interval in two cases. A wait
 * for the power domain's answer may just have had its one wake. A wait whose time is over would return at once, and
 * this task would keep the core from the PMIC's task, which has a lower priority and must run to leave the ledger. A
 * hold that still runs keeps its time; one that has not begun (0) must stay 0, or the step would pass without it. */
static int power_health(struct a733_gpu_platform *p)
{
    const int r=pmic_health(p);
#ifdef SUNSTONE_A733_OS
    const struct a733_gpu_wait *w=&p->power.wait;
    if(!r && w->next_wait_us && (w->kind==A733_GPU_WAIT_EVENT || w->next_wait_us<=p->last_now))
        a733_gpu_wait_set(&p->power.wait,p->last_now,A733_GPU_OBSERVE_US,p->power.deadline,A733_GPU_WAIT_RETRY);
#endif
    return r;
}
int a733_gpu_platform_poll(void *context)
{
    struct a733_gpu_platform *p = context;
    if (!p || !p->initialized || p->phase == A733_GPU_PLATFORM_FAILED) return -1;
    if (p->phase == A733_GPU_PLATFORM_ON) {
#ifdef PVR_GPU_PERFORMANCE
        if(p->perf.startup) {
            if(!clock_ok(p))return -1;
            if(p->perf.startup==1 || p->perf.startup==3) {
                const enum a733_perf_action a=p->perf.startup==1 ? A733_PERF_RATE : A733_PERF_VOLTAGE;
                if(!a733_gpu_platform_performance_begin(p,a,a==A733_PERF_RATE ? 600 : 800,p->deadline))return fail(p);
                ++p->perf.startup;
            }
            int r=a733_gpu_platform_performance_poll(p);
            if(r!=1)return r;
            if(p->perf.startup==2){p->perf.startup=3;return 0;}
            p->perf.startup=0;
        }
#endif
        return pmic_health(p);
    }
    if (p->phase != A733_GPU_PLATFORM_ADMIT && p->phase != A733_GPU_PLATFORM_STARTING) return -1;
    if (!clock_ok(p)) return -1;
    if (p->phase == A733_GPU_PLATFORM_ADMIT) {
#ifdef PVR_GPU_PERFORMANCE
        if(p->perf.enabled) {
            int r=a733_gpu_platform_performance_parent(p,p->deadline);
            if(r!=1)return r;
        }
#endif
        if(p->pmic_native) {
            int r=p->pmic_observed ? 1 : supply_raise(p);
            if(r<0)return fail(p);
            if(!r)return 0;
            if(!clock_ok(p))return -1;
            r=p->pmic_observed ? pmic_health(p) : a733_pmic_consumer_sample(&p->pmic,p->deadline);
            if(r<0)return fail(p);
            if(!r)return 0;
            p->pmic_observed=1;
            r=a733_pmic_consumer_arm(&p->pmic,p->deadline);
            if(r<0)return fail(p);
            if(!r)return 0;
        }
        p->resource_result = a733_gpu_resources_acquire(p->manager, p->client, A733_GPU_RESOURCE_GPU,
                                                       p->deadline, &p->token, &p->ready);
        if(p->pmic_native)p->pmic.armed=0;
        if (!clock_ok(p)) return -1;
        if (p->resource_result == A733_GPU_RESOURCE_BUSY) return 0;
        if (p->resource_result != A733_GPU_RESOURCE_OK) return fail(p);
        p->phase = A733_GPU_PLATFORM_STARTING;
        if (a733_gpu_power_on(&p->power, p->deadline) != A733_GPU_POWER_AGAIN) return fail(p);
        return 0;
    }
    int health=power_health(p);if(health!=1)return health;
    enum a733_gpu_power_result result = a733_gpu_power_poll(&p->power);
    if (!clock_ok(p)) return -1;
    if (result == A733_GPU_POWER_AGAIN) return 0;
    if (result != A733_GPU_POWER_OK) return fail(p);
    health=pmic_health(p);if(health!=1)return health;
    p->phase = A733_GPU_PLATFORM_ON;
    if(p->perf.enabled) {
        p->perf.current_hz=A733_GPU_CORE_HZ;p->perf.current_uv=A733_GPU_SUPPLY_UV;
        if(p->perf.selected_hz==A733_GPU_LOW_HZ){p->perf.startup=1;return 0;}
    }
    return 1;
}
int a733_gpu_platform_off_begin(struct a733_gpu_platform *p, uint64_t deadline)
{
    if (!p || !p->initialized || p->phase != A733_GPU_PLATFORM_ON) return 0;
    p->deadline = deadline;
    if (!clock_ok(p)) return 0;
    p->phase = A733_GPU_PLATFORM_STOPPING;
    if (a733_gpu_power_off(&p->power, deadline) != A733_GPU_POWER_AGAIN) { fail(p); return 0; }
    return 1;
}
int a733_gpu_platform_off_poll(struct a733_gpu_platform *p)
{
    if (!p || !p->initialized || p->phase == A733_GPU_PLATFORM_FAILED) return -1;
    if (p->phase == A733_GPU_PLATFORM_OFF) return 1;
    if (p->phase != A733_GPU_PLATFORM_STOPPING && p->phase != A733_GPU_PLATFORM_RELEASE) return -1;
    if (!clock_ok(p)) return -1;
    int health=power_health(p);if(health!=1)return health;
    if (p->phase == A733_GPU_PLATFORM_STOPPING) {
        enum a733_gpu_power_result result = a733_gpu_power_poll(&p->power);
        if (!clock_ok(p)) return -1;
        if (result == A733_GPU_POWER_AGAIN) return 0;
        if (result != A733_GPU_POWER_OK) return fail(p);
        p->phase = A733_GPU_PLATFORM_RELEASE;
        return 0;
    }
#ifdef PVR_GPU_PERFORMANCE
    if(p->perf.enabled) {
        int r=a733_gpu_platform_performance_off(p);
        if(r!=1)return r;
    }
#endif
    p->resource_result = a733_gpu_resources_release(p->manager, p->client, p->token, p->deadline);
    /* Record completed release even if the following clock read fails. */
    if (p->resource_result == A733_GPU_RESOURCE_OK) p->token = 0;
    if (!clock_ok(p)) return -1;
    if (p->resource_result == A733_GPU_RESOURCE_BUSY) return 0;
    if (p->resource_result != A733_GPU_RESOURCE_OK) return fail(p);
    p->phase = A733_GPU_PLATFORM_OFF;
    return 1;
}
int a733_gpu_platform_supply_end(struct a733_gpu_platform *p)
{
    if (!p || !p->initialized || p->phase != A733_GPU_PLATFORM_OFF) return -1;
    if (!p->pmic_native || !p->pmic_observed) return 1;
    if (!clock_ok(p)) return -1;
    /* The completed performance sample used its own short transaction bound.
     * OFF is a new bounded operation under the same retained exclusive lease. */
    const int r = p->perf.enabled ?
        a733_pmic_consumer_gpu_begin(&p->pmic,p->deadline,p->perf.current_uv) :
        a733_pmic_consumer_gpu_end(&p->pmic, p->deadline);
    if (r < 0) return fail(p);
    if (!r) return 0;
    p->pmic_observed = 0;
    return 1;
}

int a733_gpu_platform_park(struct a733_gpu_platform *p,uint64_t deadline)
{
    if(!p || !p->initialized || p->phase!=A733_GPU_PLATFORM_OFF || p->token || p->delegated)return -1;
    p->deadline=deadline;
    return a733_gpu_platform_supply_end(p);
}
