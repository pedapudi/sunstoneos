/* The Wi-Fi credential receiver of the OS image (include/sunstone_wifi_credential.h, docs/wifi-credentials.md).
 *
 * The runner writes one 256-byte record into the EL1-only radio profile span before launch. This file validates it
 * once and gives the supplicant pointers into it, and wipes it at the end of the session and on a fault. The value
 * never goes into a result word, a failure note or a diagnostic: nothing in this file formats or records a byte of it. */
#include "sunstone_wifi_credential.h"
#include "wifi-card.h"
#include <stdatomic.h>
#include <string.h>

#ifndef SS_WIFI_CREDENTIAL_BASE
#define SS_WIFI_CREDENTIAL_BASE ((volatile uint8_t *)(uintptr_t)SS_WIFI_CREDENTIAL_ADDRESS)
#endif
#define RECORD_MAGIC "SSWIFIC1"
#define RECORD_VERSION 1u
#define FLAG_PMK 1u
#define FLAG_PASSWORD 2u
#define SSID_OFFSET 32u
#define PMK_OFFSET 64u
#define PASSWORD_OFFSET 96u
#define E_NOENT 2
#define E_INVAL 22

static atomic_uint wiped;
/* Set when the slot first holds anything but the runner's upload: a card network installed over it or a clear. Only
 * the runner's record is the session's delivered network (os_wifi_delivered_copy). */
static atomic_uint replaced;

/* Volatile stores and a memory barrier: the compiler cannot treat the zeroing as dead because the buffer is not read
 * afterwards, and cannot reorder it past the barrier. */
static void zero(volatile uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; ++i) p[i] = 0;
    __asm__ volatile("" ::: "memory");
}

static uint32_t word(const volatile uint8_t *record, unsigned offset)
{
    uint32_t v = 0;
    for (unsigned i = 4; i--;) v = v << 8 | record[offset + i];
    return v;
}

/* Every byte of [from, to) is zero. */
static int zeros(const volatile uint8_t *record, unsigned from, unsigned to)
{
    uint8_t any = 0;
    for (unsigned i = from; i < to; ++i) any |= record[i];
    return !any;
}

int os_wifi_record_valid(const volatile uint8_t *record)
{
    uint32_t flags = word(record, 16), ssid_bytes = word(record, 20), password_bytes = word(record, 24);
    for (unsigned i = 0; i < 8; ++i)
        if (record[i] != (uint8_t)RECORD_MAGIC[i]) return 0;
    return word(record, 8) == RECORD_VERSION && !word(record, 12) && (flags & FLAG_PMK) && !(flags & ~(FLAG_PMK | FLAG_PASSWORD)) &&
        ssid_bytes >= 1 && ssid_bytes <= 32 && !word(record, 28) &&
        ((flags & FLAG_PASSWORD) ? password_bytes >= 1 && password_bytes <= 64 : password_bytes == 0) &&
        zeros(record, SSID_OFFSET + ssid_bytes, PMK_OFFSET) && zeros(record, PASSWORD_OFFSET + password_bytes, 160) &&
        zeros(record, 160, SS_WIFI_CREDENTIAL_RECORD_BYTES);
}

int ss_wifi_credential(const uint8_t **ssid, size_t *ssid_len, const uint8_t **pmk32, const uint8_t **password,
                       size_t *password_len)
{
    if (!ssid || !ssid_len || !pmk32 || !password || !password_len) return -E_INVAL;
    *ssid = *pmk32 = *password = NULL;
    *ssid_len = *password_len = 0;
    if (atomic_load_explicit(&wiped, memory_order_acquire)) return -E_NOENT;
    volatile uint8_t *base = SS_WIFI_CREDENTIAL_BASE;
    uint32_t flags = word(base, 16), ssid_bytes = word(base, 20), password_bytes = word(base, 24);
    if (zeros(base, 0, SS_WIFI_CREDENTIAL_RECORD_BYTES)) return -E_NOENT;
    if (!os_wifi_record_valid(base)) return -E_INVAL;
    *ssid = (const uint8_t *)(uintptr_t)(base + SSID_OFFSET);
    *ssid_len = ssid_bytes;
    *pmk32 = (const uint8_t *)(uintptr_t)(base + PMK_OFFSET);
    if (flags & FLAG_PASSWORD) {
        *password = (const uint8_t *)(uintptr_t)(base + PASSWORD_OFFSET);
        *password_len = password_bytes;
    }
    return 0;
}

int os_wifi_credential_empty(void)
{
    return !atomic_load_explicit(&wiped, memory_order_acquire) && zeros(SS_WIFI_CREDENTIAL_BASE, 0, SS_WIFI_CREDENTIAL_RECORD_BYTES);
}

void os_wifi_record_install(const uint8_t *record)
{
    if (atomic_load_explicit(&wiped, memory_order_acquire)) return;
    atomic_store_explicit(&replaced, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);  /* a copier that sees these stores sees replaced */
    for (size_t i = 0; i < SS_WIFI_CREDENTIAL_RECORD_BYTES; ++i) SS_WIFI_CREDENTIAL_BASE[i] = record[i];
    /* A failure on another core may have started the terminal wipe during this copy. */
    if (atomic_load_explicit(&wiped, memory_order_acquire)) os_wifi_credential_wipe();
}

int os_wifi_credential_wiped(void){return atomic_load_explicit(&wiped, memory_order_acquire);}

int os_wifi_delivered_copy(uint8_t out[SS_WIFI_CREDENTIAL_RECORD_BYTES])
{
    int rc = 0;
    if (atomic_load_explicit(&wiped, memory_order_acquire) || atomic_load_explicit(&replaced, memory_order_acquire) ||
        zeros(SS_WIFI_CREDENTIAL_BASE, 0, SS_WIFI_CREDENTIAL_RECORD_BYTES)) rc = -E_NOENT;
    for (size_t i = 0; !rc && i < SS_WIFI_CREDENTIAL_RECORD_BYTES; ++i) out[i] = SS_WIFI_CREDENTIAL_BASE[i];
    /* An install, a clear or the wipe during the copy marked the slot first: the copy may mix two records. */
    atomic_thread_fence(memory_order_acquire);
    if (!rc && (atomic_load_explicit(&wiped, memory_order_relaxed) || atomic_load_explicit(&replaced, memory_order_relaxed)))
        rc = -E_NOENT;
    if (!rc && !os_wifi_record_valid(out)) rc = -E_INVAL;
    if (rc) zero(out, SS_WIFI_CREDENTIAL_RECORD_BYTES);
    return rc;
}

void os_wifi_record_clear(void)
{
    atomic_store_explicit(&replaced, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    zero(SS_WIFI_CREDENTIAL_BASE, SS_WIFI_CREDENTIAL_RECORD_BYTES);
#if defined(__aarch64__)
    /* The block is write-back: clean the lines so that DRAM holds zeros, not just the cache. */
    for (uintptr_t a = (uintptr_t)SS_WIFI_CREDENTIAL_BASE & ~(uintptr_t)63;
         a < (uintptr_t)SS_WIFI_CREDENTIAL_BASE + SS_WIFI_CREDENTIAL_RECORD_BYTES; a += 64)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

void os_wifi_credential_wipe(void)
{
    atomic_store_explicit(&wiped, 1, memory_order_release);
    os_wifi_record_clear();
}
