/* Card configuration for the radio owner. The storage service reads the directory once at startup.
 * A scan result selects a record only after the radio has checked the access point's security. */
#include "wifi-card.h"
#include "sunstone_stack_callbacks.h"
#include "sunstone_wifi_credential.h"
#include "sunstone_net_memory.h"
#include "FreeRTOS.h"
#include "task.h"
#include <limits.h>
#include <stdatomic.h>
#include <string.h>

enum { UNUSED, LOADING, LOADED, CLOSED };
static atomic_uint state;
struct network {
    uint8_t record[SS_WIFI_CREDENTIAL_RECORD_BYTES];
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

int os_wifi_card_begin(void)
{
    if (!os_wifi_credential_empty()) return 0;
    atomic_store_explicit(&state, LOADING, memory_order_release);
    return 1;
}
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
    int ok = index >= 0 && index < count && !os_wifi_credential_wiped();
    if (ok && selected != index) {
        selected = index;
        os_wifi_record_install(profiles[index].record);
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
    if (os_wifi_credential_wiped() || !os_wifi_name_valid(u->name)) return -1;
    int i = 0;
    while (i < count && !same_name(profiles[i].name, u->name)) ++i;
    if (!u->record) {
        if (i == count) return 0; /* A bench upload is independent of the files. */
        if (preferred == i) preferred = -1;
        else if (preferred > i) --preferred;
        if (selected == i) {
            /* Retire the configuration immediately. The live link already owns its session keys. */
            selected = -1;
            os_wifi_record_clear();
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
    if (!reconnect) os_wifi_record_install(profiles[i].record);
    atomic_store_explicit(&state, LOADED, memory_order_release);
    return reconnect;
}

void os_wifi_card_release(void)
{
    unsigned s = atomic_load_explicit(&state, memory_order_acquire);
    if (s == UNUSED || s == CLOSED) return;
    taskENTER_CRITICAL();
    struct network *old = profiles;
    int n = count;
    profiles = NULL; count = 0; selected = preferred = -1;
    atomic_store_explicit(&state, CLOSED, memory_order_release);
    taskEXIT_CRITICAL();
    release(old, n);
}
