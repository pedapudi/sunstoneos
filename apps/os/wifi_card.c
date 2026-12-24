/* Card configuration for the radio owner. The storage service reads the directory once at startup.
 * A scan result selects a record only after the radio has checked the access point's security. */
#include "wifi-card.h"
#include "sunstone_net_memory.h"
#include "FreeRTOS.h"
#include "task.h"
#include <limits.h>
#include <stdatomic.h>
#include <string.h>

/* The list is loading from boot until the storage service's startup pass publishes it. */
enum { LOADING, LOADED, CLOSED };
static atomic_uint state;
struct network {
    uint8_t record[OS_WIFI_RECORD_BYTES];
    int32_t priority;
    struct os_wifi_retry retry;
    char name[OS_WIFI_NAME_BYTES];
};
static struct network *profiles;
static int count, selected = -1, preferred = -1;

static void clear(void *base, size_t bytes)
{
    volatile uint8_t *p = base;
    for (size_t i = 0; i < bytes; ++i) p[i] = 0;
#if defined(__aarch64__)
    for (uintptr_t a = (uintptr_t)base & ~(uintptr_t)63; a < (uintptr_t)base + bytes; a += 64)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
#endif
}
static void release(struct network *list, int entries)
{
    if (list) {
        clear(list, (size_t)entries * sizeof *list);
        sunstone_net_memory_release(list);
    }
}

/* The network installed for the supplicant: a copy of the selected profile's record in the network's memory, which
 * only EL1 maps, taken at the first selection. The copy stays where it is while the list of profiles is rebuilt, so the
 * supplicant's pointers hold. Radio owner only. */
static uint8_t *installed;
static int installed_set;
static int install(const uint8_t *record)
{
    if (!installed && !(installed = sunstone_net_memory(OS_WIFI_RECORD_BYTES))) return 0;
    memcpy(installed, record, OS_WIFI_RECORD_BYTES);
    installed_set = 1;
    return 1;
}
static void uninstall(void)
{
    installed_set = 0;
    if (installed) clear(installed, OS_WIFI_RECORD_BYTES);
}
int os_wifi_card_idle(void) { return !installed_set; }
int ss_wifi_credential(const uint8_t **ssid, size_t *ssid_len, const uint8_t **pmk32, const uint8_t **password,
                       size_t *password_len)
{
    if (!ssid || !ssid_len || !pmk32 || !password || !password_len) return -22;
    *ssid = *pmk32 = *password = NULL;
    *ssid_len = *password_len = 0;
    if (!installed_set) return -2;
    *ssid = installed + 32;
    *ssid_len = installed[20];
    *pmk32 = installed + 64;
    if (installed[16] & 2u) {
        *password = installed + 96;
        *password_len = installed[24];
    }
    return 0;
}

int os_wifi_card_begin(void) { return os_wifi_card_loading(); }
int os_wifi_card_loading(void) { return atomic_load_explicit(&state, memory_order_acquire) == LOADING; }
int os_wifi_card_active(void) { return atomic_load_explicit(&state, memory_order_acquire) == LOADED; }
int os_wifi_card_profiles(void) { return os_wifi_card_active() ? count : 0; }

/* The storage service's startup pass (apps/os/storage.c) adds each network file, then publishes them at once. Only
 * that pass runs while the state is LOADING, and the radio owner reads the list only after it is LOADED. */
static struct network *staged;
static int staged_count;
int os_wifi_card_load(const char *name, const uint8_t record[OS_WIFI_CARD_BYTES])
{
    if (!os_wifi_card_loading() || !os_wifi_name_valid(name) || !os_wifi_record_valid(record) ||
        staged_count == INT_MAX || (size_t)staged_count + 1 > SIZE_MAX / sizeof *staged) return 0;
    struct network *list = sunstone_net_memory((size_t)(staged_count + 1) * sizeof *list);
    if (!list) return 0;
    if (staged_count) memcpy(list, staged, (size_t)staged_count * sizeof *list);
    release(staged, staged_count);
    staged = list;
    struct network *n = &staged[staged_count++];
    memcpy(n->record, record, sizeof n->record);
    n->retry = (struct os_wifi_retry){0};
    n->priority = os_wifi_card_priority(record);
    memcpy(n->name, name, strlen(name) + 1);
    return 1;
}

void os_wifi_card_loaded(void)
{
    struct network *list = staged;
    int used = staged_count;
    staged = NULL;
    staged_count = 0;
    taskENTER_CRITICAL();
    if (os_wifi_card_loading()) {
        profiles = list; count = used; list = NULL;
        atomic_store_explicit(&state, LOADED, memory_order_release);
    }
    taskEXIT_CRITICAL();
    release(list, used);
}

static int compare(const struct network *a, const struct network *b)
{
    if (a == b) return 0;
    if (preferred >= 0 && (a == &profiles[preferred] || b == &profiles[preferred]))
        return a == &profiles[preferred] ? 1 : -1;
    if (a->priority != b->priority) return a->priority > b->priority ? 1 : -1;
    return strcmp(b->name, a->name);
}

struct os_wifi_retry *os_wifi_card_retry(void)
{
    return selected < 0 ? NULL : &profiles[selected].retry;
}

uint64_t os_wifi_card_ready(uint64_t now)
{
    uint64_t first = count ? UINT64_MAX : now;
    for (int i = 0; i < count; ++i) {
        uint64_t until = profiles[i].retry.until_us;
        if (until <= now) { profiles[i].retry.until_us = 0; first = now; }
        else if (until < first) first = until;
    }
    return first;
}

int os_wifi_card_match(const uint8_t *ssid, size_t bytes, int *preference)
{
    /* After the loader publishes the snapshot only the radio owner uses or releases it. */
    int best = -1;
    for (int i = 0; i < count; ++i) {
        const uint8_t *r = profiles[i].record;
        if (!profiles[i].retry.until_us && bytes == r[20] && !memcmp(r + 32, ssid, bytes) &&
            (best < 0 || compare(&profiles[i], &profiles[best]) > 0)) best = i;
    }
    if (best >= 0)
        *preference = selected < 0 ? 1 : compare(&profiles[best], &profiles[selected]);
    return best;
}
int os_wifi_card_select(int index)
{
    int ok = index >= 0 && index < count;
    if (ok && selected != index) {
        ok = install(profiles[index].record);
        if (ok) selected = index;
    }
    return ok;
}
static char folded(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
}

static int same_name(const char *a, const char *b)
{
    while (*a && folded(*a) == folded(*b)) { ++a; ++b; }
    return folded(*a) == folded(*b);
}

int os_wifi_card_update(const struct os_wifi_update *u)
{
    if (!os_wifi_name_valid(u->name)) return -1;
    int i = 0;
    while (i < count && !same_name(profiles[i].name, u->name)) ++i;
    if (!u->record) {
        if (i == count) return 0;
        if (preferred == i) preferred = -1;
        else if (preferred > i) --preferred;
        if (selected == i) {
            /* Retire the configuration immediately. The live link already owns its session keys. */
            selected = -1;
            uninstall();
        }
        else if (selected > i) --selected;
        --count;
        memmove(&profiles[i], &profiles[i + 1], (size_t)(count - i) * sizeof *profiles);
        clear(&profiles[count], sizeof *profiles);
        return 0;
    }
    if (!os_wifi_record_valid(u->record)) return -1;
    if (i == count) {
        if (count == INT_MAX || (size_t)(count + 1) > SIZE_MAX / sizeof *profiles) return -1;
        struct network *list = sunstone_net_memory((size_t)(count + 1) * sizeof *list);
        if (!list) return -1;
        if (count) memcpy(list, profiles, (size_t)count * sizeof *list);
        release(profiles, count);
        profiles = list;
        ++count;
    }
    const uint8_t *ssid, *pmk, *password;
    size_t ssid_bytes, password_bytes;
    int reconnect = ss_wifi_credential(&ssid, &ssid_bytes, &pmk, &password, &password_bytes) != 0 ||
        ssid_bytes != u->record[20] || memcmp(ssid, u->record + 32, ssid_bytes) ||
        memcmp(pmk, u->record + 64, 32);
    memcpy(profiles[i].record, u->record, sizeof profiles[i].record);
    strcpy(profiles[i].name, u->name);
    profiles[i].retry = (struct os_wifi_retry){0};
    profiles[i].priority = os_wifi_card_priority(u->record);
    preferred = i;
    /* Keep the existing association when it already uses this SSID and PMK. */
    selected = reconnect ? -1 : i;
    if (!reconnect && !install(profiles[i].record)) return -1;
    atomic_store_explicit(&state, LOADED, memory_order_release);
    return reconnect;
}

int os_wifi_card_index(const char *name)
{
    if (!name) return -1;
    for (int i = 0; i < count; ++i)
        if (same_name(profiles[i].name, name)) return i;
    return -1;
}
const char *os_wifi_card_name(int index) { return index >= 0 && index < count ? profiles[index].name : NULL; }
int os_wifi_card_selected(void) { return selected; }
static struct os_last_join remembered;
static int remembered_valid;
static const uint8_t last_join_magic[8] = {'S', 'S', 'L', 'J', 'O', 'I', 'N', '3'};
static int last_join_sane(const struct os_last_join *j)
{
    if (!j->address || (j->address >> 28) >= 14u || !os_wifi_name_valid(j->name) || !j->count ||
        j->count > OS_LAST_JOIN_CHANNELS) return 0;
    for (unsigned i = 0; i < j->count; ++i)
        if (j->frequency[i] < 2412u || j->frequency[i] > 5895u || (i && j->frequency[i] <= j->frequency[i - 1u])) return 0;
    return 1;
}
void os_last_join_load(const uint8_t file[OS_LAST_JOIN_BYTES], size_t bytes)
{
    struct os_last_join j = {0};
    remembered_valid = 0;
    if (bytes != OS_LAST_JOIN_BYTES || memcmp(file, last_join_magic, sizeof last_join_magic)) return;
    j.address = (uint32_t)file[8] << 24 | (uint32_t)file[9] << 16 | (uint32_t)file[10] << 8 | file[11];
    j.count = (unsigned)(file[12] | file[13] << 8);
    /* A plain loop: the startup pass runs where FP and SIMD registers are off limits, and memchr uses them. */
    unsigned end = 0;
    while (end < OS_WIFI_NAME_BYTES && file[14 + end]) ++end;
    if (end == OS_WIFI_NAME_BYTES || j.count > OS_LAST_JOIN_CHANNELS) return;
    memcpy(j.name, file + 14, OS_WIFI_NAME_BYTES);
    for (unsigned i = 0; i < j.count; ++i) j.frequency[i] = (uint16_t)(file[56 + 2 * i] | file[57 + 2 * i] << 8);
    if (!last_join_sane(&j)) return;
    remembered = j;
    remembered_valid = 1;
}
int os_last_join_get(struct os_last_join *out)
{
    if (!remembered_valid) return 0;
    *out = remembered;
    return 1;
}
uint64_t os_last_join_mask(const uint16_t *catalogue, unsigned n)
{
    uint64_t mask = 0;
    if (!remembered_valid || n > 64u) return 0;
    for (unsigned k = 0; k < remembered.count; ++k) {
        unsigned i = 0;
        while (i < n && catalogue[i] != remembered.frequency[k]) ++i;
        if (i == n) return 0;
        mask |= (uint64_t)1 << i;
    }
    return mask;
}
int os_last_join_complete(uint64_t narrow, uint64_t seen, int found)
{
    return found && narrow && !os_last_join_missing(narrow, seen);
}
uint64_t os_last_join_missing(uint64_t narrow, uint64_t seen) { return narrow & ~seen; }
void os_join_seen_note(int *card, uint64_t *mask, int card_index, int preference, unsigned channel)
{
    if (card_index < 0 || channel >= 64u || (*card >= 0 && card_index != *card && preference <= 0)) return;
    if (card_index != *card) { *card = card_index; *mask = 0; }
    *mask |= (uint64_t)1 << channel;
}
unsigned os_last_join_set(struct os_last_join *join, const uint16_t *catalogue, unsigned n, uint64_t mask)
{
    join->count = 0;
    for (unsigned i = 0; i < n && i < 64u && join->count < OS_LAST_JOIN_CHANNELS; ++i)
        if (mask >> i & 1u) join->frequency[join->count++] = catalogue[i];
    /* The catalogue is not sorted by frequency: the file's set is. */
    for (unsigned i = 1; i < join->count; ++i)
        for (unsigned k = i; k && join->frequency[k] < join->frequency[k - 1u]; --k) {
            const uint16_t t = join->frequency[k]; join->frequency[k] = join->frequency[k - 1u]; join->frequency[k - 1u] = t; }
    return join->count;
}
int os_wifi_card_outranked(int index)
{
    if (index < 0 || index >= count) return 0;
    for (int i = 0; i < count; ++i)
        if (i != index && compare(&profiles[i], &profiles[index]) > 0) return 1;
    return 0;
}
int os_last_join_update(const struct os_last_join *now, uint8_t file[OS_LAST_JOIN_BYTES])
{
    if (!last_join_sane(now) || (remembered_valid && remembered.address == now->address && remembered.count == now->count &&
         !memcmp(remembered.frequency, now->frequency, now->count * sizeof now->frequency[0]) &&
         !strcmp(remembered.name, now->name))) return 0;
    remembered = *now;
    remembered_valid = 1;
    memset(file, 0, OS_LAST_JOIN_BYTES);
    memcpy(file, last_join_magic, sizeof last_join_magic);
    file[8] = (uint8_t)(now->address >> 24); file[9] = (uint8_t)(now->address >> 16);
    file[10] = (uint8_t)(now->address >> 8); file[11] = (uint8_t)now->address;
    file[12] = (uint8_t)now->count; file[13] = (uint8_t)(now->count >> 8);
    memcpy(file + 14, now->name, strlen(now->name) + 1);
    for (unsigned i = 0; i < now->count; ++i) { file[56 + 2 * i] = (uint8_t)now->frequency[i]; file[57 + 2 * i] = (uint8_t)(now->frequency[i] >> 8); }
    return 1;
}

void os_wifi_card_release(void)
{
    if (atomic_load_explicit(&state, memory_order_acquire) == CLOSED) return;
    uninstall();
    taskENTER_CRITICAL();
    struct network *old = profiles;
    int n = count;
    profiles = NULL; count = 0; selected = preferred = -1;
    atomic_store_explicit(&state, CLOSED, memory_order_release);
    taskEXIT_CRITICAL();
    release(old, n);
}
