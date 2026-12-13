/* Card configuration for the radio owner. The loader reads the directory once at startup.
 * A scan result selects a record only after the radio has checked the access point's security. */
#include "wifi-card.h"
#include "app_large.h"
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

static int profile_file(const struct fat32_entry *e)
{
    return !(e->attributes & FAT32_ATTR_DIRECTORY) && e->size == OS_WIFI_CARD_BYTES &&
        os_wifi_name_valid(e->name);
}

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

static int read_profiles(struct fat32 *v, uint32_t directory, const struct os_large_device *device,
                         struct network **out, int *used)
{
    struct fat32_dir d;
    struct fat32_entry e;
    int rc, capacity = 0;
    fat32_dir_open(v, &d, directory);
    while ((rc = fat32_dir_next(v, &d, &e)) > 0) {
        if (!profile_file(&e)) continue;
        if (capacity == INT_MAX) return 0;
        ++capacity;
    }
    if (rc < 0 || !capacity || (size_t)capacity > SIZE_MAX / sizeof **out) return 0;
    struct network *list = sunstone_net_memory((size_t)capacity * sizeof *list);
    if (!list) return 0;
    *out = list;
    fat32_dir_open(v, &d, directory);
    uint8_t *sector = device->buffers;
    while ((rc = fat32_dir_next(v, &d, &e)) > 0) {
        if (!profile_file(&e)) continue;
        struct fat32_file file;
        rc = fat32_open(v, &e, &file);
        if (rc < 0) break;
        /* Read directly into the loader's private DMA buffer, bypassing the SD owner's metadata bounce buffer. */
        const struct fat32_async *io = &device->async;
        if (SS_STACK_CALL(fat32_async.submit, io->submit)(io->context, fat32_cluster_sector(v, file.first_cluster),
                                                         1, sector) != 1) { rc = FAT32_IO; break; }
        do { rc = SS_STACK_CALL(fat32_async.poll, io->poll)(io->context); } while (!rc);
        if (rc < 0) break; /* The SD owner retains a failed transfer. */
        if (!os_wifi_record_valid(sector)) { clear(sector, 512); continue; }
        if (*used == capacity) { clear(sector, 512); rc = FAT32_BAD_DIR; break; }
        struct network *n = &list[(*used)++];
        memcpy(n->record, sector, sizeof n->record);
        n->priority = os_wifi_card_priority(sector);
        memcpy(n->name, e.name, strlen(e.name) + 1);
        clear(sector, 512);
    }
    return rc == 0;
}

__attribute__((noinline)) void os_wifi_card_load(struct fat32 *v, const struct os_large_device *device)
{
    struct fat32_entry entry;
    struct network *list = NULL;
    int used = 0;
    int ok = device && v && fat32_lookup(v, "/sunstone/wifi", &entry) == FAT32_OK && (entry.attributes & FAT32_ATTR_DIRECTORY) &&
        read_profiles(v, entry.first_cluster, device, &list, &used);
    taskENTER_CRITICAL();
    if (os_wifi_card_loading()) {
        if (ok) { profiles = list; count = used; list = NULL; }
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
