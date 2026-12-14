#include "a733_ce_engine.h"
#include <stddef.h>
_Static_assert(ATOMIC_INT_LOCK_FREE==2,"engine fault observation must be lock-free");
static int outside(const struct device_memory_pool *p,const void *a,size_t n)
{return a733_ranges_disjoint(a,n,(const void *)p->backing.cpu,p->backing.bytes) && a733_ranges_disjoint(a,n,p,sizeof(*p));}
/* Usable while initialized and neither the engine nor its controller has faulted. */
static int usable(const struct a733_ce_engine *s)
{return s && s->initialized && !atomic_load_explicit(&s->fault,memory_order_acquire) && !s->controller.fault;}
int a733_ce_engine_bind(struct a733_ce_engine *s,struct device_memory_pool *pool,
    struct device_memory_lease lease,const struct a733_ce_config *c,const struct a733_ce_ops *o,
    void *cookie,struct a733_clock_leases *registry,const struct a733_clock_token *token)
{
    if (!s || s->initialized || !pool || !pool->initialized || !c || !o || !registry || !token ||
        lease.owner!=c->owner) return 0;
    const void *objects[]={s,pool,c,o,registry,token};
    const size_t sizes[]={sizeof(*s),sizeof(*pool),sizeof(*c),sizeof(*o),sizeof(*registry),sizeof(*token)};
    for (unsigned i=0;i<6;++i) {
        if (i!=1 && !outside(pool,objects[i],sizes[i])) return 0;
        if (objects[i]!=registry && !a733_clock_storage_disjoint(registry,objects[i],sizes[i])) return 0;
        for (unsigned j=i+1;j<6;++j) if (!a733_ranges_disjoint(objects[i],sizes[i],objects[j],sizes[j])) return 0;
    }
    if (registry->holder_count && !outside(pool,registry->holders,
        sizeof(*registry->holders)*registry->holder_count)) return 0;
    struct device_memory_extent e;enum device_memory_state state;
    if (!device_memory_describe(pool,lease,&e,&state) || state!=DEVICE_MEMORY_CPU || e.bytes!=DEVICE_MEMORY_PAGE) return 0;
    struct a733_ce_config config=*c;
    config.descriptor_physical=e.physical;
    config.output_physical=e.physical+offsetof(struct a733_ce_memory,output);
    if (!a733_ce_init(&s->controller,&config,o,cookie,registry,token,(struct a733_ce_memory *)e.cpu)) return 0;
    s->self=(uintptr_t)s;s->binding.pool=pool;s->binding.lease=lease;
    s->binding.registry=registry;s->binding.token=*token;
    s->next_generation=1;atomic_init(&s->fault,0);s->initialized=1;
    device_memory_lookup(pool,lease)->state=DEVICE_MEMORY_DEVICE;
    return 1;
}

int a733_ce_engine_outside(const struct a733_ce_engine *s,const void *p,size_t n)
{return s && s->initialized && a733_ranges_disjoint(s,sizeof(*s),p,n) && outside(s->binding.pool,p,n) &&
    a733_clock_storage_disjoint(s->binding.registry,p,n);}
enum a733_ce_result a733_ce_engine_retain(struct a733_ce_engine *s)
{
    if (!s || !s->initialized) return A733_CE_INVALID;
    atomic_store_explicit(&s->fault,1,memory_order_release);
    (void)device_memory_retain(s->binding.pool,s->binding.lease);
    /* The engine's fault is its controller's: the same path ends with the CE block reset and gated and the token
     * released (a733_ce_fault). The page stays retained: a DMA cut short by the reset may still have touched it. */
    if (a733_ce_fault(&s->controller)==A733_CE_BUSY) return A733_CE_BUSY;
    if (a733_clock_retain(s->binding.registry,&s->binding.token)==A733_CLOCK_BUSY) return A733_CE_BUSY;
    s->terminal=1;return A733_CE_RETAINED;
}
enum a733_ce_result a733_ce_engine_claim(struct a733_ce_engine *s,const void *client,size_t n,
    enum a733_ce_client kind,uint64_t *generation)
{
    if (!s || !s->initialized) return A733_CE_INVALID;
    if (s->terminal) return A733_CE_RETAINED;
    if (!usable(s)) return a733_ce_engine_retain(s);
    if (!client || !n || !generation || !a733_ce_engine_outside(s,client,n) ||
        !a733_ce_engine_outside(s,generation,sizeof(*generation)) ||
        (kind!=A733_CE_CLIENT_ENTROPY && kind!=A733_CE_CLIENT_SHA256 && kind!=A733_CE_CLIENT_AES128) ||
        (kind==A733_CE_CLIENT_ENTROPY && !(a733_ce_capabilities(s->controller.config.profile)&A733_CE_CAP_TRNG)) ||
        (kind==A733_CE_CLIENT_SHA256 && !(a733_ce_capabilities(s->controller.config.profile)&A733_CE_CAP_SHA256)) ||
        (kind==A733_CE_CLIENT_AES128 && !(a733_ce_capabilities(s->controller.config.profile)&A733_CE_CAP_AES128)) ||
        !s->next_generation) return A733_CE_INVALID;
    if (s->client) return A733_CE_BUSY;
    if (!a733_ce_idle(&s->controller)) return a733_ce_engine_retain(s);
    s->client=client;s->client_bytes=n;s->kind=(unsigned)kind;s->generation=s->next_generation++;
    *generation=s->generation;return A733_CE_PENDING;
}
int a733_ce_engine_client(struct a733_ce_engine *s,const void *client,enum a733_ce_client kind,uint64_t generation)
{return usable(s) && s->client==client && s->kind==(unsigned)kind &&
    generation && s->generation==generation;}
int a733_ce_engine_done(struct a733_ce_engine *s,const void *client,enum a733_ce_client kind,uint64_t generation)
{
    if (!a733_ce_engine_client(s,client,kind,generation) || !a733_ce_idle(&s->controller)) return 0;
    s->client=0;s->client_bytes=0;s->kind=0;return 1;
}

/* One physical native CE instance. Serialized boot is a constructor prerequisite;
 * successful ownership is permanent, including after retained faults. */
static struct a733_ce_engine *native_owner;
int a733_ce_engine_native_claim(struct a733_ce_engine *s)
{
    if (!s || s->initialized || native_owner) return 0;
    native_owner=s;return 1;
}
void a733_ce_engine_native_abort(struct a733_ce_engine *s)
{
    if (s && native_owner==s && !s->initialized) native_owner=0;
}
