#include "a733_gpu_resources.h"
#include "a733_range.h"
#include "a733_clock_reference.h"
#include "a733_gpu_opp.h"
#include <stddef.h>

#define CCU UINT32_C(0x02002000)
#define RCCU UINT32_C(0x07010000)
#define RTC UINT32_C(0x07090000)
#define PCK UINT32_C(0x07060000)
static uint32_t expand(uint32_t mask)
{
    if (mask & (A733_GPU_RESOURCE_PARENT | A733_GPU_RESOURCE_PCK |
                A733_GPU_RESOURCE_AHB | A733_GPU_RESOURCE_MBUS | A733_GPU_RESOURCE_NPU_FABRIC)) mask |= A733_GPU_RESOURCE_OSC;
    return mask;
}
static int valid(uint32_t mask)
{
    return mask && !(mask & ~A733_GPU_RESOURCE_SUPPORTED) &&
        (!(mask & A733_GPU_RESOURCE_LOCAL) || mask == A733_GPU_RESOURCE_ALL || mask == A733_GPU_RESOURCE_GPU);
}
static enum a733_gpu_resource_result enter(struct a733_gpu_resource_manager *m)
{
    if (!m || !m->initialized) return A733_GPU_RESOURCE_INVALID;
    unsigned expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&m->busy, &expected, 1,
            memory_order_acquire, memory_order_relaxed)) return A733_GPU_RESOURCE_BUSY;
    if (m->failed) {
        atomic_store_explicit(&m->busy, 0, memory_order_release);
        return A733_GPU_RESOURCE_FAULT;
    }
    return A733_GPU_RESOURCE_OK;
}
static enum a733_gpu_resource_result leave(struct a733_gpu_resource_manager *m,
                                           enum a733_gpu_resource_result result)
{ atomic_store_explicit(&m->busy, 0, memory_order_release); return result; }
static const struct a733_gpu_resource_lease *client_at(const struct a733_gpu_resource_manager *m,size_t i)
{return m->clients ? &m->clients[i].lease : &m->leases[i];}
static size_t find_client(const struct a733_gpu_resource_manager *m,unsigned client)
{
    if(!m || !m->initialized)return SIZE_MAX;
    if(!m->clients)return client<m->client_count ? client : SIZE_MAX;
    for(size_t i=0;i<m->client_count;++i)
        if(m->clients[i].id==client)return i;
    return SIZE_MAX;
}
const struct a733_gpu_resource_lease *a733_gpu_resources_client(
    const struct a733_gpu_resource_manager *m,unsigned client)
{
    const size_t slot=find_client(m,client);
    return slot==SIZE_MAX ? NULL : client_at(m,slot);
}
static size_t client_token_slot(const struct a733_gpu_resource_manager *m,unsigned client,uint64_t token)
{
    if(!m || !m->initialized || !token)return SIZE_MAX;
    if(!m->clients)return client<m->client_count ? client : SIZE_MAX;
    /* The lowest bit distinguishes ordinary leases from rail guards. The
     * next bits encode the dense slot, followed by the token generation. */
    const size_t slot=(token>>1)&m->client_index_mask;
    return (token&1) && slot<m->client_count && m->clients[slot].id==client ? slot : SIZE_MAX;
}
int a733_gpu_resources_empty(const struct a733_gpu_resource_manager *m)
{
    if(!m || !m->initialized)return 0;
    for(size_t i=0;i<m->client_count;++i)
        if(client_at(m,i)->mode!=A733_GPU_RESOURCE_FREE || client_at(m,i)->token)return 0;
    for(size_t i=0;i<A733_GPU_RESOURCE_GUARDS;++i)
        if(m->guards[i].mode!=A733_GPU_RESOURCE_FREE || m->guards[i].token)return 0;
    return 1;
}
static int private_object(const struct a733_gpu_resource_manager *m,const void *object,size_t bytes)
{
    return a733_ranges_disjoint(m,sizeof(*m),object,bytes) &&
        (!m->clients || a733_ranges_disjoint(m->clients,m->client_count*sizeof(*m->clients),object,bytes));
}
enum a733_gpu_resource_result a733_gpu_resources_status(struct a733_gpu_resource_manager *m,
    unsigned client,const struct a733_gpu_resource_lease *token)
{
    if(!m || !private_object(m,token,sizeof(*token)))return A733_GPU_RESOURCE_INVALID;
    const size_t slot=client_token_slot(m,client,token->token);
    if(slot==SIZE_MAX)return A733_GPU_RESOURCE_INVALID;
    enum a733_gpu_resource_result r=enter(m);
    if(r!=A733_GPU_RESOURCE_OK)return r;
    const struct a733_gpu_resource_lease *held=client_at(m,slot);
    int exact=token->mode==A733_GPU_RESOURCE_STABLE &&
        token->token==held->token && token->mask==held->mask && token->mode==held->mode;
    return leave(m,exact ? A733_GPU_RESOURCE_OK : A733_GPU_RESOURCE_INVALID);
}
static int fail(struct a733_gpu_resource_manager *m, enum a733_gpu_resource_error error)
{ m->failed = 1; m->error = error; return 0; }
static int time_ok(struct a733_gpu_resource_manager *m)
{
    uint64_t now;
    if (!m->ops.now(m->context, &now)) return fail(m, A733_GPU_RESOURCE_IO);
    if (now < m->last_now) return fail(m, A733_GPU_RESOURCE_CLOCK);
    m->last_now = now;
    if (now >= m->deadline) return fail(m, A733_GPU_RESOURCE_TIMEOUT);
    return 1;
}
static int read32(struct a733_gpu_resource_manager *m, uintptr_t address, uint32_t *out)
{
    ++m->stage;
    if (!time_ok(m)) return 0;
    if (!m->ops.read32(m->context, address, out)) return fail(m, A733_GPU_RESOURCE_IO);
    m->last_value = *out;
    return time_ok(m);
}
static int check(struct a733_gpu_resource_manager *m, uintptr_t address,
                 uint32_t mask, uint32_t value, enum a733_gpu_resource_error error)
{
    uint32_t v;
    return read32(m, address, &v) && ((v & mask) == value || fail(m, error));
}
static int gate(struct a733_gpu_resource_manager *m, uintptr_t address, uint32_t bit, uint32_t key, int may_enable)
{
    uint32_t v;
    if (!read32(m, address, &v)) return 0;
    if (!(v & bit)) {
        if (!may_enable) return fail(m, A733_GPU_RESOURCE_GATE);
        if ((v & (key & ~bit)) != (key & ~bit)) return fail(m, A733_GPU_RESOURCE_GATE);
        ++m->stage;
        if (!time_ok(m)) return 0;
        if (!m->ops.update32(m->context, address, key & ~bit, bit | key, m->deadline))
            return fail(m, A733_GPU_RESOURCE_IO);
        if (!time_ok(m)) return 0;
        if (!check(m, address, bit, bit, A733_GPU_RESOURCE_GATE)) return 0;
    }
    return 1;
}
static int clocks(struct a733_gpu_resource_manager *m, uint32_t mask,
                  struct a733_gpu_power_resources *ready)
{
    uint32_t osc, ref, peri, sdm0, sdm1, gate_config, gate_status;
    if (!(mask & A733_GPU_RESOURCE_OSC)) return 1;
    if (!read32(m, RTC + 0x160, &osc)) return 0;
    /* OSC ownership protects the detected input; consumers below use PLL_REF. */
    if ((osc & UINT32_C(0x10000002)) != UINT32_C(0x10000002))
        return fail(m, A733_GPU_RESOURCE_OSCILLATOR);
    if (!(mask & A733_GPU_RESOURCE_PARENT)) return 1;
    if (!read32(m, CCU, &ref) || !read32(m, CCU + 0xa0, &peri) ||
        !read32(m, CCU + 0xa8, &sdm0) || !read32(m, CCU + 0xac, &sdm1) ||
        !read32(m, CCU + 0x1908, &gate_config) || !read32(m, CCU + 0x1988, &gate_status)) return 0;
    /* Manual 4.1.6.249/258: PERI0 2X, 400M-all and 400M must each
     * remain No-Auto, software enabled, and effectively enabled. */
    const uint32_t branches = (1u << 11) | (1u << 2) | (1u << 1);
    const uint32_t enabled = branches << 16, required = branches | enabled;
    if ((gate_config & required) != required || (gate_status & enabled) != enabled)
        return fail(m, A733_GPU_RESOURCE_PLL);
    /* User Manual 4.1.6.6: inherited rate calculation requires M1=1. */
    if ((ref & 0xf8000000) != 0xf8000000 || (peri & 0xfe000000) != 0xfe000000 ||
        (peri & 2) || (sdm0 & 0x80000000) || (sdm1 & 0x08000000))
        return fail(m, A733_GPU_RESOURCE_PLL);
    /* PERI0 has fixed PLL_REF ancestry, not raw DCXO. */
    uint64_t nperi = ((peri >> 8) & 255) + 1, mperi = ((peri >> 20) & 7) + 1;
    if (!a733_clock_ref24_valid(osc, ref) || nperi < 53 || nperi > 105 ||
        UINT64_C(24000000) * nperi != (uint64_t)A733_GPU_INITIAL_HZ * mperi * 3)
        return fail(m, A733_GPU_RESOURCE_PLL);
    ready->parent_hz = A733_GPU_INITIAL_HZ;
    return 1;
}
static int supply(struct a733_gpu_resource_manager *m, uint32_t mask,
                  struct a733_gpu_power_resources *ready)
{
    if (!(mask & A733_GPU_RESOURCE_RAIL)) return 1;
    ++m->stage;
    if (!time_ok(m)) return 0;
    if (!m->ops.rail(m->context, &m->rail, m->deadline)) return fail(m, A733_GPU_RESOURCE_IO);
    if (!time_ok(m)) return 0;
    const struct a733_gpu_resource_rail *r = &m->rail;
    /* DCDC4 at the GPU operating point, which the GPU platform set before
     * this acquisition (a733_gpu_opp.h). */
    if (r->page_before || r->page_after || r->chip != 3 || r->revision != 0 ||
        !(r->enable & 8) || (r->voltage & 127) != A733_GPU_DCDC4_SELECTOR) return fail(m, A733_GPU_RESOURCE_SUPPLY);
    ready->supply_uv = A733_GPU_SUPPLY_UV;
    return 1;
}
static int initialize(struct a733_gpu_resource_manager *m,
    const struct a733_gpu_resource_ops *ops,void *context,
    struct a733_gpu_resource_client *clients,size_t count)
{
    if(!a733_ranges_disjoint(m,sizeof(*m),ops,sizeof(*ops)) ||
       m->initialized || !ops->now || !ops->read32 || !ops->update32 || !ops->rail)return 0;
    uint64_t client_index_mask=0;
    if(clients)for(size_t bits=count-1;bits;bits>>=1)client_index_mask=(client_index_mask<<1)|1;
    *m=(struct a733_gpu_resource_manager){.ops=*ops,.context=context,.next_token=1,
        .clients=clients,.client_count=count,.client_index_mask=client_index_mask,.initialized=1};
    atomic_init(&m->busy,0);
    return 1;
}
int a733_gpu_resources_init(struct a733_gpu_resource_manager *m,
    const struct a733_gpu_resource_ops *ops,void *context)
{return initialize(m,ops,context,NULL,A733_GPU_RESOURCE_CLIENTS);}
int a733_gpu_resources_init_clients(struct a733_gpu_resource_manager *m,
    const struct a733_gpu_resource_ops *ops,void *context,
    struct a733_gpu_resource_client *clients,size_t count)
{
    if(count>UINT64_C(1)+UINT32_MAX || count>SIZE_MAX/sizeof(*clients) ||
       (count && (uintptr_t)clients%_Alignof(struct a733_gpu_resource_client)))
        return 0;
    const size_t bytes=count*sizeof(*clients);
    if(!a733_ranges_disjoint_or_empty(clients,bytes,m,sizeof(*m)) ||
       !a733_ranges_disjoint_or_empty(clients,bytes,ops,sizeof(*ops)))return 0;
    for(size_t i=0;i<count;++i) {
        if(clients[i].lease.mode!=A733_GPU_RESOURCE_FREE || clients[i].lease.token || clients[i].lease.mask)return 0;
        for(size_t j=0;j<i;++j)if(clients[i].id==clients[j].id)return 0;
    }
    return initialize(m,ops,context,count?clients:NULL,count);
}
static int conflicts(const struct a733_gpu_resource_lease *lease,uint32_t mask,enum a733_gpu_resource_mode mode)
{
    const uint32_t common=mask & lease->mask;
    return common && (mode==A733_GPU_RESOURCE_CHANGE || lease->mode==A733_GPU_RESOURCE_CHANGE ||
        (common & A733_GPU_RESOURCE_LOCAL));
}
static uint64_t next_token(const struct a733_gpu_resource_manager *m,size_t slot)
{
    if(!m->next_token || !m->clients)return m->next_token;
    const uint64_t stride=slot==SIZE_MAX ? 2 : (m->client_index_mask+1)*2;
    const uint64_t offset=slot==SIZE_MAX ? 0 : (uint64_t)slot*2+1;
    if(m->next_token>(UINT64_MAX-offset)/stride)return 0;
    return m->next_token*stride+offset;
}
static enum a733_gpu_resource_result reserve(struct a733_gpu_resource_manager *m,
    struct a733_gpu_resource_lease *lease,size_t slot,uint32_t mask,enum a733_gpu_resource_mode mode,uint64_t *token)
{
    if(lease->mode!=A733_GPU_RESOURCE_FREE)return A733_GPU_RESOURCE_BUSY;
    const uint64_t issued=next_token(m,slot);
    if(!issued)return A733_GPU_RESOURCE_BUSY;
    for(size_t i=0;i<m->client_count;++i)
        if(conflicts(client_at(m,i),mask,mode))return A733_GPU_RESOURCE_BUSY;
    for(size_t i=0;i<A733_GPU_RESOURCE_GUARDS;++i)
        if(conflicts(&m->guards[i],mask,mode))return A733_GPU_RESOURCE_BUSY;
    ++m->next_token;
    *token=issued;
    *lease=(struct a733_gpu_resource_lease){issued,mask,mode};
    return A733_GPU_RESOURCE_OK;
}
enum a733_gpu_resource_result a733_gpu_resources_acquire(
    struct a733_gpu_resource_manager *m, unsigned client, uint32_t mask,
    uint64_t deadline, uint64_t *token, struct a733_gpu_power_resources *ready)
{
    const size_t slot=find_client(m,client);
    if (slot==SIZE_MAX || !valid(mask) || !private_object(m,token,sizeof(*token)) ||
        !private_object(m,ready,sizeof(*ready)) ||
        !a733_ranges_disjoint(token, sizeof(*token), ready, sizeof(*ready))) return A733_GPU_RESOURCE_INVALID;
    enum a733_gpu_resource_result result = enter(m);
    if (result != A733_GPU_RESOURCE_OK) return result;
    mask = expand(mask);
    struct a733_gpu_resource_lease *lease=(struct a733_gpu_resource_lease *)client_at(m,slot);
    result = reserve(m, lease, slot, mask, A733_GPU_RESOURCE_STABLE, token);
    if (result != A733_GPU_RESOURCE_OK) return leave(m, result);
    m->deadline = deadline; m->stage = 0;
    struct a733_gpu_power_resources r = {0};
    int ok = time_ok(m) && clocks(m, mask, &r) && supply(m, mask, &r);
    if (ok && (mask & A733_GPU_RESOURCE_LOCAL))
        ok = check(m, CCU + 0xb20, 0x80000000, 0, A733_GPU_RESOURCE_LIVE) &&
             check(m, CCU + 0xb24, 0x10001, 0, A733_GPU_RESOURCE_LIVE);
    /* Manual 4.1.6.82/83: independent R/W fields. The vendor helper's
     * broad OR constants overlap other devices' gates; preserve those fields.
     * Both NPU fabric gates precede every PCK-domain access. */
    if (ok && (mask & A733_GPU_RESOURCE_NPU_FABRIC))
        ok = gate(m, CCU + 0x5c0, 1u << 6, 0, 1) &&
             gate(m, CCU + 0x5e0, 1u << 18, 0, 1);
    if (ok && (mask & A733_GPU_RESOURCE_PCK)) ok = gate(m, RCCU + 0x1ac, 1, 0, 1);
    /* A TOP5 OFF closed the GPU AHB master gate, and it took no write while
     * TOP5 was OFF (board-session-20261025-7, s11-gpo-run: 0x5c0 read
     * 0x1101037f after the write); the MBUS gate was not read and is treated
     * the same way. With TOP5 OFF the
     * GPU owner leaves them to the controller, which requires them after
     * TOP5 ON; the shared leases still keep every other client off them. */
    uint32_t top5 = 8;
    if (ok && (mask & A733_GPU_RESOURCE_LOCAL)) {
        ok = read32(m, PCK + 0x5008, &top5);
        if (ok && (top5 & 15) != 0 && (top5 & 15) != 8) ok = fail(m, A733_GPU_RESOURCE_LIVE);
    }
    const int gates = (top5 & 15) == 8;
    if (ok && gates && (mask & A733_GPU_RESOURCE_AHB))
        ok = gate(m, CCU + 0x5c0, 0x80, 0x010000ff, mask & A733_GPU_RESOURCE_LOCAL);
    if (ok && gates && (mask & A733_GPU_RESOURCE_MBUS))
        ok = gate(m, CCU + 0x5e0, 0x10000, 0x41055800, mask & A733_GPU_RESOURCE_LOCAL);
    if (!ok) {
        lease->mode = A733_GPU_RESOURCE_RETAINED;
        return leave(m, A733_GPU_RESOURCE_FAULT);
    }
    *ready = r;
    return leave(m, A733_GPU_RESOURCE_OK);
}
enum a733_gpu_resource_result a733_gpu_resources_change(
    struct a733_gpu_resource_manager *m, unsigned client, uint32_t mask, uint64_t *token)
{
    const size_t slot=find_client(m,client);
    if (slot==SIZE_MAX || !valid(mask) || !private_object(m,token,sizeof(*token)))
        return A733_GPU_RESOURCE_INVALID;
    enum a733_gpu_resource_result result = enter(m);
    if (result != A733_GPU_RESOURCE_OK) return result;
    struct a733_gpu_resource_lease *lease=(struct a733_gpu_resource_lease *)client_at(m,slot);
    return leave(m, reserve(m, lease, slot, mask, A733_GPU_RESOURCE_CHANGE, token));
}
enum a733_gpu_resource_result a733_gpu_resources_change_end(
    struct a733_gpu_resource_manager *m, unsigned client, uint64_t token, int success)
{
    const size_t slot=client_token_slot(m,client,token);
    if (slot==SIZE_MAX || (success != 0 && success != 1))
        return A733_GPU_RESOURCE_INVALID;
    enum a733_gpu_resource_result result = enter(m);
    if (result != A733_GPU_RESOURCE_OK) return result;
    struct a733_gpu_resource_lease *l=(struct a733_gpu_resource_lease *)client_at(m,slot);
    if (l->mode != A733_GPU_RESOURCE_CHANGE || l->token != token)
        return leave(m, A733_GPU_RESOURCE_INVALID);
    if (!success) { l->mode = A733_GPU_RESOURCE_RETAINED; fail(m, A733_GPU_RESOURCE_IO); }
    else *l = (struct a733_gpu_resource_lease){0};
    return leave(m, success ? A733_GPU_RESOURCE_OK : A733_GPU_RESOURCE_FAULT);
}
enum a733_gpu_resource_result a733_gpu_resources_release(
    struct a733_gpu_resource_manager *m, unsigned client, uint64_t token, uint64_t deadline)
{
    const size_t slot=client_token_slot(m,client,token);
    if (slot==SIZE_MAX) return A733_GPU_RESOURCE_INVALID;
    enum a733_gpu_resource_result result = enter(m);
    if (result != A733_GPU_RESOURCE_OK) return result;
    struct a733_gpu_resource_lease *l=(struct a733_gpu_resource_lease *)client_at(m,slot);
    if (l->mode != A733_GPU_RESOURCE_STABLE || l->token != token)
        return leave(m, A733_GPU_RESOURCE_INVALID);
    m->deadline = deadline; m->stage = 0;
    int ok = time_ok(m);
    if (ok && (l->mask & A733_GPU_RESOURCE_LOCAL))
        ok = check(m, CCU + 0xb20, 0x80000000, 0, A733_GPU_RESOURCE_LIVE) &&
             check(m, CCU + 0xb24, 0x10001, 0, A733_GPU_RESOURCE_LIVE) &&
             check(m, CCU + 0xe0, 0x80000000, 0, A733_GPU_RESOURCE_LIVE) &&
             check(m, PCK + 0x5008, 15, 0, A733_GPU_RESOURCE_LIVE) &&
             check(m, PCK + 0x6000, UINT32_MAX, 0, A733_GPU_RESOURCE_LIVE) &&
             check(m, PCK + 0x6008, UINT32_MAX, 0, A733_GPU_RESOURCE_LIVE);
    if (!ok) { l->mode = A733_GPU_RESOURCE_RETAINED; return leave(m, A733_GPU_RESOURCE_FAULT); }
    *l = (struct a733_gpu_resource_lease){0};
    return leave(m, A733_GPU_RESOURCE_OK);
}

static int exact_guard(struct a733_gpu_resource_manager *m, const struct a733_gpu_rail_guard *g)
{
    const unsigned i=g->client-A733_GPU_RESOURCE_CLIENTS;
    if(i>=A733_GPU_RESOURCE_GUARDS)return 0;
    const struct a733_gpu_resource_lease *l=&m->guards[i];
    return g->lease.token && g->lease.token == l->token &&
        g->lease.mask == A733_GPU_RESOURCE_RAIL && g->lease.mask == l->mask &&
        g->lease.mode == l->mode &&
        (l->mode == A733_GPU_RESOURCE_STABLE || l->mode == A733_GPU_RESOURCE_CHANGE);
}
enum a733_gpu_resource_result a733_gpu_rail_guard_acquire(
    struct a733_gpu_resource_manager *m, int change, struct a733_gpu_rail_guard *out)
{
    if ((change != 0 && change != 1) || !m || !private_object(m,out,sizeof(*out)))
        return A733_GPU_RESOURCE_INVALID;
    enum a733_gpu_resource_result r = enter(m);
    if (r != A733_GPU_RESOURCE_OK) return r;
    unsigned i=0;
    while(i<A733_GPU_RESOURCE_GUARDS && m->guards[i].mode!=A733_GPU_RESOURCE_FREE)++i;
    if(i==A733_GPU_RESOURCE_GUARDS)return leave(m,A733_GPU_RESOURCE_BUSY);
    uint64_t token;
    r=reserve(m,&m->guards[i],SIZE_MAX,A733_GPU_RESOURCE_RAIL,
        change ? A733_GPU_RESOURCE_CHANGE : A733_GPU_RESOURCE_STABLE,&token);
    if(r==A733_GPU_RESOURCE_OK)
        *out=(struct a733_gpu_rail_guard){m->guards[i],A733_GPU_RESOURCE_CLIENTS+i};
    return leave(m,r);
}
enum a733_gpu_resource_result a733_gpu_rail_guard_status(
    struct a733_gpu_resource_manager *m, const struct a733_gpu_rail_guard *g)
{
    if (!m || !private_object(m,g,sizeof(*g))) return A733_GPU_RESOURCE_INVALID;
    enum a733_gpu_resource_result r = enter(m);
    if (r != A733_GPU_RESOURCE_OK) return r;
    return leave(m,exact_guard(m,g) ? A733_GPU_RESOURCE_OK : A733_GPU_RESOURCE_INVALID);
}
enum a733_gpu_resource_result a733_gpu_rail_guard_end(
    struct a733_gpu_resource_manager *m, const struct a733_gpu_rail_guard *g)
{
    if (!m || !private_object(m,g,sizeof(*g))) return A733_GPU_RESOURCE_INVALID;
    enum a733_gpu_resource_result r = enter(m);
    if (r != A733_GPU_RESOURCE_OK) return r;
    if (!exact_guard(m,g)) return leave(m,A733_GPU_RESOURCE_INVALID);
    m->guards[g->client-A733_GPU_RESOURCE_CLIENTS]=(struct a733_gpu_resource_lease){0};
    return leave(m,A733_GPU_RESOURCE_OK);
}
