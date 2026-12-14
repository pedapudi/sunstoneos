#ifndef SUNSTONE_A733_CE_ENGINE_H
#define SUNSTONE_A733_CE_ENGINE_H
#include "a733_ce.h"
#include "device_memory_pool.h"
enum a733_ce_client { A733_CE_CLIENT_ENTROPY=1,A733_CE_CLIENT_SHA256=2,A733_CE_CLIENT_AES128=3 };
struct a733_ce_engine {
    uintptr_t self;
    struct {
        struct device_memory_pool *pool;
        struct device_memory_lease lease;
        struct a733_clock_leases *registry;
        struct a733_clock_token token;
    } binding;
    struct a733_ce controller;
    const void *client;
    size_t client_bytes;
    uint64_t generation,next_generation;
    unsigned initialized,kind;
    atomic_uint fault; /* Acquire-load permits copied consumers to observe retention. */
    unsigned terminal;
};
/* The one owner of the crypto engine: one DEVICE page and one retained CE token, shared by the entropy,
 * SHA-256 and AES-128 clients one at a time. Zero once. The pool service lock serializes every operation and
 * all client calls. No other controller borrows this CE token or the physical engine; clients use this
 * engine, never the embedded controller directly. The platform authorize operation checks capability and
 * mapping authority before MMIO. */
int a733_ce_engine_bind(struct a733_ce_engine *,struct device_memory_pool *,struct device_memory_lease,
    const struct a733_ce_config *,const struct a733_ce_ops *,void *,struct a733_clock_leases *,const struct a733_clock_token *);
int a733_ce_engine_native_init(struct a733_ce_engine *,const struct a733_ce_config *,const struct a733_ce_ops *,
    void *,struct a733_clock_leases *,const struct a733_clock_token *);
/* The boot constructor uses the singleton pool before concurrent users and admits one native engine owner,
 * even across tokens. An initialized native owner is permanent; clients share its address. Abort undoes only
 * an uninitialized construction, never a live or retained engine. */
int a733_ce_engine_native_claim(struct a733_ce_engine *);
void a733_ce_engine_native_abort(struct a733_ce_engine *);
int a733_ce_engine_outside(const struct a733_ce_engine *,const void *,size_t);
enum a733_ce_result a733_ce_engine_claim(struct a733_ce_engine *,const void *client,size_t,
    enum a733_ce_client,uint64_t *generation);
int a733_ce_engine_client(struct a733_ce_engine *,const void *,enum a733_ce_client,uint64_t);
/* Release only the software client slot at a consumed-task boundary. The page,
 * token and platform authority remain retained; no global drain is claimed. */
int a733_ce_engine_done(struct a733_ce_engine *,const void *,enum a733_ce_client,uint64_t);
enum a733_ce_result a733_ce_engine_retain(struct a733_ce_engine *);
#endif
