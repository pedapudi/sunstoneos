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

int os_wifi_card_match(const uint8_t *ssid, size_t bytes, int *preference)
{
    /* After the loader publishes the snapshot only the radio owner uses or releases it. */
    int best = -1;
    for (int i = 0; i < count; ++i) {
        const uint8_t *r = profiles[i].record;
        if (bytes == r[20] && !memcmp(r + 32, ssid, bytes) &&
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
static const uint8_t last_join_magic[8] = {'S', 'S', 'L', 'J', 'O', 'I', 'N', '1'};
static int last_join_sane(const struct os_last_join *j)
{
    return j->frequency >= 2412u && j->frequency <= 5895u && j->address && (j->address >> 28) < 14u &&
        os_wifi_name_valid(j->name);
}
void os_last_join_load(const uint8_t file[OS_LAST_JOIN_BYTES], size_t bytes)
{
    struct os_last_join j = {0};
    remembered_valid = 0;
    if (bytes != OS_LAST_JOIN_BYTES || memcmp(file, last_join_magic, sizeof last_join_magic)) return;
    j.frequency = (uint16_t)(file[8] | file[9] << 8);
    j.address = (uint32_t)file[12] << 24 | (uint32_t)file[13] << 16 | (uint32_t)file[14] << 8 | file[15];
    /* A plain loop: the startup pass runs where FP and SIMD registers are off limits, and memchr uses them. */
    unsigned end = 0;
    while (end < OS_WIFI_NAME_BYTES && file[16 + end]) ++end;
    if (end == OS_WIFI_NAME_BYTES) return;
    memcpy(j.name, file + 16, OS_WIFI_NAME_BYTES);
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
int os_last_join_update(const struct os_last_join *now, uint8_t file[OS_LAST_JOIN_BYTES])
{
    if (!last_join_sane(now) || (remembered_valid && remembered.frequency == now->frequency && remembered.address == now->address &&
         !strcmp(remembered.name, now->name))) return 0;
    remembered = *now;
    remembered_valid = 1;
    memset(file, 0, OS_LAST_JOIN_BYTES);
    memcpy(file, last_join_magic, sizeof last_join_magic);
    file[8] = (uint8_t)now->frequency; file[9] = (uint8_t)(now->frequency >> 8);
    file[12] = (uint8_t)(now->address >> 24); file[13] = (uint8_t)(now->address >> 16);
    file[14] = (uint8_t)(now->address >> 8); file[15] = (uint8_t)now->address;
    memcpy(file + 16, now->name, strlen(now->name) + 1);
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
