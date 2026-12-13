/* The radio's card network list, as the storage service's startup pass fills it. No fixture or diagnostic contains
 * credential bytes. */
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../apps/os/wifi-card.h"

static volatile uint8_t buffer[256];
#define SS_WIFI_CREDENTIAL_BASE buffer
#include "../apps/os/wifi_credential.c"

static unsigned allocations;
void deadline_host_enter(void) {}
void deadline_host_exit(void) {}
struct block { size_t bytes; };
void *sunstone_net_memory(size_t bytes)
{
    struct block *b = calloc(1, sizeof *b + bytes);
    assert(b);
    b->bytes = bytes;
    ++allocations;
    return b + 1;
}
void sunstone_net_memory_release(void *p)
{
    struct block *b = (struct block *)p - 1;
    for (size_t i = 0; i < b->bytes; ++i) assert(((uint8_t *)p)[i] == 0);   /* every record is wiped */
    assert(allocations);
    --allocations;
    free(b);
}
static void put32(uint8_t *p, uint32_t x)
{
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(x >> (8*i));
}
static void record(uint8_t out[OS_WIFI_CARD_BYTES], uint8_t id, int32_t priority)
{
    memset(out, 0, OS_WIFI_CARD_BYTES);
    memcpy(out,"SSWIFIC1",8); out[8]=1; out[16]=1; out[20]=1;
    out[32] = id; out[64] = (uint8_t)(id * 2);
    put32(out + 256, (uint32_t)priority);
}
int main(void)
{
    uint8_t r[OS_WIFI_CARD_BYTES];
    buffer[0] = 1;
    assert(!os_wifi_card_begin());  /* corrupt uploaded record is never replaced */
    memcpy((void *)buffer,"SSWIFIC1",8); buffer[8]=1; buffer[16]=1; buffer[20]=1;
    assert(!os_wifi_card_begin()); /* valid upload also wins */
    record(r, 3, 0);
    assert(!os_wifi_card_load("Z", r));  /* nothing is taken unless the pass began */
    memset((void *)buffer,0,sizeof buffer);
    /* A pass that found no network (no volume, or no directory) still ends the radio's wait. */
    assert(os_wifi_card_begin() && os_wifi_card_loading());
    os_wifi_card_loaded();
    assert(os_wifi_card_active() && !allocations && os_wifi_credential_empty());
    os_wifi_card_release();

    /* The storage service's pass (apps/os/storage.c) hands over each file of /sunstone/wifi with its name. */
    assert(os_wifi_card_begin() && os_wifi_card_loading());
    record(r, 3, INT32_MIN); assert(os_wifi_card_load("Z", r));
    record(r, 4, INT32_MAX); assert(os_wifi_card_load("Y", r));
    record(r, 5, INT32_MAX); assert(os_wifi_card_load("A", r));
    record(r, 6, 0); r[255] = 1; assert(!os_wifi_card_load("BAD", r));   /* an invalid record is refused */
    record(r, 7, 0); assert(!os_wifi_card_load("bad/name", r));          /* so is an invalid name */
    assert(allocations == 1 && os_wifi_card_loading() && !os_wifi_card_active());
    os_wifi_card_loaded();
    assert(os_wifi_card_active() && !os_wifi_card_loading());
    record(r, 8, 0); assert(!os_wifi_card_load("late", r));             /* the list is published once */
    int rank=0;
    for (uint8_t id=3; id<=5; ++id) {
        int idx=os_wifi_card_match(&id,1,&rank);
        assert(idx>=0 && rank>0 && os_wifi_card_select(idx));
        const uint8_t *s,*k,*p; size_t n,pn;
        assert(!ss_wifi_credential(&s,&n,&k,&p,&pn) && n==1 && s[0]==id && k[0]==2*id);
        assert(os_wifi_card_match(&id,1,&rank)==idx && rank==0);
    }
    uint8_t id=3;
    assert(os_wifi_card_match(&id,1,&rank)>=0 && rank<0); /* higher-priority winner survives a later scan result */
    id=6; assert(os_wifi_card_match(&id,1,&rank)<0); /* invalid file never selected */
    uint8_t replacement[OS_WIFI_CARD_BYTES] = {0};
    memcpy(replacement, (const void *)buffer, sizeof buffer);
    put32(replacement + sizeof buffer, 0);
    assert(!os_wifi_card_update(&(struct os_wifi_update){.name="a", .record=replacement}));
    assert(!os_wifi_card_update(&(struct os_wifi_update){.name="A"}));
    assert(os_wifi_credential_empty());
    id=5; assert(os_wifi_card_match(&id,1,&rank)<0);
    os_wifi_credential_wipe();
    assert(!os_wifi_card_select(0)); /* fault handler can stop use before the owner gets CPU time */
    os_wifi_card_release();
    assert(!allocations && !os_wifi_card_begin() && !os_wifi_card_select(0));
    for (size_t i=0; i<sizeof buffer; ++i) assert(!buffer[i]);
    return 0;
}
