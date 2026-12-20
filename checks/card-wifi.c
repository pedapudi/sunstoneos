/* The radio's card network list (apps/os/wifi_card.c), as the storage service's startup pass fills it: the files of
 * /sunstone/wifi are the only source of a credential. No fixture or diagnostic contains credential bytes. Mode "empty"
 * runs a pass that found no network; mode "list" loads, selects, updates and releases. */
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../apps/os/wifi-card.h"

static unsigned allocations;
static const uint8_t *installed_copy;   /* the one allocation of a single record: the copy installed for the supplicant */
void deadline_host_enter(void) {}
void deadline_host_exit(void) {}
struct block { size_t bytes; };
void *sunstone_net_memory(size_t bytes)
{
    struct block *b = calloc(1, sizeof *b + bytes);
    assert(b);
    b->bytes = bytes;
    ++allocations;
    if (bytes == OS_WIFI_RECORD_BYTES) { assert(!installed_copy); installed_copy = (const uint8_t *)(b + 1); }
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
/* A one-byte SSID id and a PMK of 2 * id, with its priority after the 256-byte record. */
static void record(uint8_t out[OS_WIFI_CARD_BYTES], uint8_t id, int32_t priority)
{
    memset(out, 0, OS_WIFI_CARD_BYTES);
    memcpy(out,"SSWIFIC1",8); out[8]=1; out[16]=1; out[20]=1;
    out[32] = id; out[64] = (uint8_t)(id * 2);
    put32(out + 256, (uint32_t)priority);
}
static void installed_is(uint8_t id)
{
    const uint8_t *s,*k,*p; size_t n,pn;
    assert(!ss_wifi_credential(&s,&n,&k,&p,&pn) && n==1 && s[0]==id && k[0]==2*id && !p && !pn && !os_wifi_card_idle());
}
static void none_installed(void)
{
    const uint8_t *s,*k,*p; size_t n,pn;
    assert(ss_wifi_credential(&s,&n,&k,&p,&pn) == -2 && !s && !n && !k && !p && !pn && os_wifi_card_idle());
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    uint8_t r[OS_WIFI_CARD_BYTES];
    /* The list is loading from boot: the radio waits for the storage service's pass. */
    assert(os_wifi_card_loading() && !os_wifi_card_active() && os_wifi_card_begin() && !os_wifi_card_profiles());
    if (!strcmp(argv[1], "empty")) {
        /* A pass that found no network (no volume, or no directory) still ends the radio's wait. */
        os_wifi_card_loaded();
        assert(os_wifi_card_active() && !os_wifi_card_loading() && !os_wifi_card_profiles() && !allocations);
        uint8_t id = 3; int rank = 0;
        assert(os_wifi_card_match(&id,1,&rank) < 0 && !os_wifi_card_select(0));
        none_installed();
        os_wifi_card_release();
        assert(!allocations && !os_wifi_card_begin() && !os_wifi_card_active());
        return 0;
    }
    assert(!strcmp(argv[1], "list"));
    /* The storage service's pass (apps/os/storage.c) hands over each file of /sunstone/wifi with its name. */
    record(r, 3, INT32_MIN); assert(os_wifi_card_load("Z", r));
    record(r, 4, INT32_MAX); assert(os_wifi_card_load("Y", r));
    record(r, 5, INT32_MAX); assert(os_wifi_card_load("A", r));
    record(r, 6, 0); r[255] = 1; assert(!os_wifi_card_load("BAD", r));   /* an invalid record is refused */
    record(r, 7, 0); assert(!os_wifi_card_load("bad/name", r));          /* so is an invalid name */
    assert(allocations == 1 && os_wifi_card_loading() && !os_wifi_card_active() && !os_wifi_card_profiles());
    none_installed();
    os_wifi_card_loaded();
    assert(os_wifi_card_active() && !os_wifi_card_loading() && os_wifi_card_profiles() == 3);
    record(r, 8, 0); assert(!os_wifi_card_load("late", r));             /* the list is published once */
    int rank = 0;
    for (uint8_t id = 3; id <= 5; ++id) {
        int idx = os_wifi_card_match(&id,1,&rank);
        assert(idx >= 0 && rank > 0 && os_wifi_card_select(idx));
        installed_is(id);
        assert(os_wifi_card_match(&id,1,&rank) == idx && rank == 0);
    }
    assert(allocations == 2);                                            /* the list and the installed copy */
    uint8_t id = 3;
    assert(os_wifi_card_match(&id,1,&rank) >= 0 && rank < 0);            /* higher-priority winner survives a later scan result */
    id = 6; assert(os_wifi_card_match(&id,1,&rank) < 0);                 /* an invalid file is never selected */
    /* The last join: placeholders only (an example channel and an address of TEST-NET-1, 192.0.2.0/24). The name resolves
     * to the configured network without regard to case; the file is written when it changes and not again. */
    assert(os_wifi_card_index("y") == os_wifi_card_index("Y") && os_wifi_card_index("Y") >= 0 && os_wifi_card_index("none") < 0);
    assert(!strcmp(os_wifi_card_name(os_wifi_card_index("Z")), "Z") && !os_wifi_card_name(-1) && !os_wifi_card_name(3));
    struct os_last_join j = {.frequency = 5180, .address = 0xc0000207u}, got;
    uint8_t file[OS_LAST_JOIN_BYTES];
    assert(!os_last_join_get(&got));
    strcpy(j.name, "Y");
    assert(os_last_join_update(&j, file) && !os_last_join_update(&j, file));
    assert(os_last_join_get(&got) && got.frequency == 5180 && got.address == 0xc0000207u && !strcmp(got.name, "Y"));
    j.address = 0xc0000208u;
    assert(os_last_join_update(&j, file) && !os_last_join_update(&j, file));
    j.frequency = 2412;
    assert(os_last_join_update(&j, file));
    /* A file that was written loads back; a short, foreign, impossible or unterminated one is as if absent. */
    uint8_t bad[OS_LAST_JOIN_BYTES];
    os_last_join_load(file, sizeof file);
    assert(os_last_join_get(&got) && got.frequency == 2412 && got.address == 0xc0000208u && !strcmp(got.name, "Y"));
    memcpy(bad, file, sizeof bad); bad[0] = 'X'; os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got));
    os_last_join_load(file, sizeof file - 1); assert(!os_last_join_get(&got));
    memcpy(bad, file, sizeof bad); bad[8] = bad[9] = 0; os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got));
    memcpy(bad, file, sizeof bad); bad[12] = 0; bad[13] = bad[14] = bad[15] = 0; os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got));
    memcpy(bad, file, sizeof bad); memset(bad + 16, 'n', OS_WIFI_NAME_BYTES); os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got));
    j.address = 0xe0000001u; assert(!os_last_join_update(&j, file)); /* a multicast address is no lease */
    os_last_join_load(file, sizeof file); assert(os_last_join_get(&got));
    /* The same network under a name that differs only in case replaces the file and keeps the link. */
    record(r, 5, 7);
    assert(!os_wifi_card_update(&(struct os_wifi_update){.name="a", .record=r}));
    installed_is(5);
    assert(os_wifi_card_profiles() == 3);
    /* A new network is added and asks for a reconnect; an invalid one is refused. */
    record(r, 9, 0);
    assert(os_wifi_card_update(&(struct os_wifi_update){.name="new", .record=r}) == 1 && os_wifi_card_profiles() == 4);
    r[255] = 1; assert(os_wifi_card_update(&(struct os_wifi_update){.name="other", .record=r}) == -1);
    assert(os_wifi_card_update(&(struct os_wifi_update){.name="bad/name", .record=NULL}) == -1);
    /* Forgetting the selected network wipes the installed copy at once. */
    id = 5; assert(os_wifi_card_select(os_wifi_card_match(&id,1,&rank)));
    installed_is(5);
    assert(!os_wifi_card_update(&(struct os_wifi_update){.name="A"}));
    none_installed();
    assert(os_wifi_card_match(&id,1,&rank) < 0 && os_wifi_card_profiles() == 3);
    assert(!os_wifi_card_update(&(struct os_wifi_update){.name="gone"}));   /* forgetting an absent name changes nothing */
    /* The radio's shutdown releases and wipes every record; nothing can be selected or loaded after it. The installed
     * copy keeps its memory, which the supplicant's pointers named, and holds zeros. */
    os_wifi_card_release();
    assert(allocations == 1 && installed_copy && !os_wifi_card_begin() && !os_wifi_card_active() && !os_wifi_card_select(0));
    for (unsigned i = 0; i < OS_WIFI_RECORD_BYTES; ++i) assert(!installed_copy[i]);
    none_installed();
    return 0;
}
