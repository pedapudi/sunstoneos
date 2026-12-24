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
    /* The last join: placeholders only (example channels and an address of TEST-NET-1, 192.0.2.0/24). The name resolves
     * to the configured network without regard to case; the file is written when it changes and not again. */
    assert(os_wifi_card_index("y") == os_wifi_card_index("Y") && os_wifi_card_index("Y") >= 0 && os_wifi_card_index("none") < 0);
    assert(!strcmp(os_wifi_card_name(os_wifi_card_index("Z")), "Z") && !os_wifi_card_name(-1) && !os_wifi_card_name(3));
    struct os_last_join j = {.address = 0xc0000207u, .count = 2, .frequency = {2412, 5180}}, got;
    uint8_t file[OS_LAST_JOIN_BYTES];
    assert(!os_last_join_get(&got));
    strcpy(j.name, "Y");
    assert(os_last_join_update(&j, file) && !os_last_join_update(&j, file));
    assert(os_last_join_get(&got) && got.count == 2 && got.frequency[0] == 2412 && got.frequency[1] == 5180 &&
           got.address == 0xc0000207u && !strcmp(got.name, "Y"));
    /* The set is what the full scan saw: another node on a new channel changes it, and the file is written once. */
    j.count = 3; j.frequency[1] = 2437; j.frequency[2] = 5180;
    assert(os_last_join_update(&j, file) && !os_last_join_update(&j, file));
    j.address = 0xc0000208u;
    assert(os_last_join_update(&j, file) && !os_last_join_update(&j, file));
    j.count = 1; j.frequency[0] = 2462;
    assert(os_last_join_update(&j, file));
    /* A file that was written loads back; a short, foreign, impossible or unterminated one is as if absent. */
    uint8_t bad[OS_LAST_JOIN_BYTES];
    os_last_join_load(file, sizeof file);
    assert(os_last_join_get(&got) && got.count == 1 && got.frequency[0] == 2462 && got.address == 0xc0000208u &&
           !strcmp(got.name, "Y"));
    /* Every catalogue channel fits: a full set of frequencies is kept as it is, with no cut. */
    struct os_last_join full = {.address = 0xc0000209u, .count = OS_LAST_JOIN_CHANNELS};
    strcpy(full.name, "Y");
    for (unsigned i = 0; i < OS_LAST_JOIN_CHANNELS; ++i) full.frequency[i] = (uint16_t)(5000 + 5 * i);
    assert(os_last_join_update(&full, bad));
    os_last_join_load(bad, sizeof bad);
    assert(os_last_join_get(&got) && got.count == OS_LAST_JOIN_CHANNELS && !memcmp(got.frequency, full.frequency, sizeof got.frequency));
    os_last_join_load(file, sizeof file);
    memcpy(bad, file, sizeof bad); bad[0] = 'X'; os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got));
    /* The files of the first two versions name one channel, or one channel and an access point: ignored, and the first
     * scan then covers every channel. */
    memcpy(bad, file, sizeof bad); bad[7] = '1'; os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got));
    memcpy(bad, file, sizeof bad); bad[7] = '2'; os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got));
    os_last_join_load(file, sizeof file - 1); assert(!os_last_join_get(&got));
    memcpy(bad, file, sizeof bad); bad[12] = bad[13] = 0; os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got)); /* no channel */
    memcpy(bad, file, sizeof bad); bad[12] = OS_LAST_JOIN_CHANNELS + 1; os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got));
    memcpy(bad, file, sizeof bad); bad[56] = bad[57] = 0; os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got));
    memcpy(bad, file, sizeof bad); memset(bad + 8, 0, 4); os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got));
    memcpy(bad, file, sizeof bad); memset(bad + 14, 'n', OS_WIFI_NAME_BYTES); os_last_join_load(bad, sizeof bad); assert(!os_last_join_get(&got));
    /* The first scan's channels: the catalogue positions of the remembered frequencies; a frequency the catalogue lacks
     * (the plan changed), or no memory, is the full scan; the scan is enough only when the network was seen on every
     * one of them. */
    static const uint16_t plan[] = {2412, 2437, 2462, 5180, 5200};
    os_last_join_load(file, sizeof file);                                /* remembers 2462 */
    assert(os_last_join_mask(plan, 5) == 4u);
    j.count = 3; j.frequency[0] = 2412; j.frequency[1] = 2462; j.frequency[2] = 5200;
    assert(os_last_join_update(&j, file) && os_last_join_mask(plan, 5) == (1u | 4u | 16u));
    static const uint16_t moved[] = {2412, 2437, 5180, 5200};            /* 2462 is gone from the plan */
    assert(os_last_join_mask(moved, 4) == 0);
    assert(os_last_join_complete(1u | 4u | 16u, 1u | 4u | 16u, 1));      /* unchanged plan: the narrow scan decides */
    assert(os_last_join_complete(1u | 4u | 16u, 1u | 4u | 16u | 2u, 1));
    assert(!os_last_join_complete(1u | 4u | 16u, 1u | 16u, 1));          /* one remembered channel empty: full scan */
    assert(!os_last_join_complete(1u | 4u | 16u, 0, 0));                 /* nothing found: full scan */
    assert(!os_last_join_complete(0, 0, 1));
    memcpy(bad, file, sizeof bad); bad[7] = '1'; os_last_join_load(bad, sizeof bad);
    assert(os_last_join_mask(plan, 5) == 0);                             /* an old file: no memory, the full scan */
    os_last_join_load(file, sizeof file);
    /* The channels of the network a scan chooses (two configured networks: L of lower priority, H of higher). L heard
     * first starts the set; H, which outranks the best so far, starts it again; L heard after H adds nothing. A narrow
     * scan that misses a remembered channel looks once more at that channel alone, and the set it keeps is what both
     * saw; a channel still missing means a full scan, whose set is saved sorted. */
    {
        int card = -1; uint64_t mask = 0;
        os_join_seen_note(&card, &mask, 1, 1, 0);          /* L on catalogue channel 0, the first network: preference 1 */
        assert(card == 1 && mask == 1u);
        os_join_seen_note(&card, &mask, 1, 0, 3);          /* L again, the same network: its channel joins */
        assert(card == 1 && mask == (1u | 8u));
        os_join_seen_note(&card, &mask, 0, 1, 4);          /* H outranks L: the set starts again */
        assert(card == 0 && mask == 16u);
        os_join_seen_note(&card, &mask, 1, -1, 2);         /* L now ranks below the best so far: not the choice */
        assert(card == 0 && mask == 16u);
        os_join_seen_note(&card, &mask, 0, 0, 1);
        assert(card == 0 && mask == (16u | 2u));
        struct os_last_join set = {0};
        static const uint16_t cat[] = {5200, 2437, 2412, 5180, 2462};   /* the catalogue is not in frequency order */
        assert(os_last_join_set(&set, cat, 5, mask) == 2 && set.frequency[0] == 2437 && set.frequency[1] == 2462);
        uint64_t narrow = 2u | 16u, seen = 0;               /* remembered: channels 1 and 4 */
        assert(!os_last_join_complete(narrow, seen, 0));     /* nothing found: no second look is useful, full scan */
        seen = 2u;
        assert(!os_last_join_complete(narrow, seen, 1) && os_last_join_missing(narrow, seen) == 16u);   /* one missing */
        seen |= 16u;                                        /* the second look at channel 4 found it: a lost beacon */
        assert(os_last_join_complete(narrow, seen, 1) && !os_last_join_missing(narrow, seen));
        seen = 2u;                                          /* still missing after the second look: the plan changed */
        assert(!os_last_join_complete(narrow, seen, 1));
    }
    /* A higher-priority network configured since the join is never skipped by the shortcut: priority comes from the
     * records, as os_wifi_card_match ranks them. */
    assert(os_wifi_card_outranked(-1) == 0 && !os_wifi_card_outranked(os_wifi_card_index("A")) &&
           os_wifi_card_outranked(os_wifi_card_index("Y")) && os_wifi_card_outranked(os_wifi_card_index("Z")));
    /* Frequencies must ascend. */
    struct os_last_join unsorted = j; unsorted.count = 2; unsorted.frequency[0] = 5180; unsorted.frequency[1] = 2412;
    assert(!os_last_join_update(&unsorted, bad));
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
    assert(os_wifi_card_selected() == -1);
    none_installed();
    for (unsigned i = 0; i < OS_WIFI_RECORD_BYTES; ++i) assert(!installed_copy[i]);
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
