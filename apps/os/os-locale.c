/* The board's locale and the regulatory table behind its territory (apps/os/os-locale.h). */
#include "os-locale.h"
#include "storage.h"
#include "settings-lock.h"
#include <errno.h>
#include <stdatomic.h>
#include <string.h>

#include "regdomain-table.h"

/* Two capital letters, or 00, the database's name for the world domain. */
static int capitals(const char *code)
{
    return (code[0] >= 'A' && code[0] <= 'Z' && code[1] >= 'A' && code[1] <= 'Z') || (code[0] == '0' && code[1] == '0');
}
static int find(const char code[2])
{
    for (size_t i = 0; i < sizeof os_regdomain_table / sizeof *os_regdomain_table; ++i)
        if (os_regdomain_table[i].code[0] == code[0] && os_regdomain_table[i].code[1] == code[1]) return (int)i;
    return -1;
}
int os_regdomain_initiating(const char code[2], unsigned frequency)
{
    const int row = capitals(code) ? find(code) : -1;
    if (row < 0) return 0;
    for (unsigned bit = 0; bit < sizeof os_regdomain_frequency / sizeof *os_regdomain_frequency; ++bit)
        if (os_regdomain_frequency[bit] == frequency) return (int)(os_regdomain_table[row].mask >> bit & 1u);
    return 0;
}

/* The length of the language, 2 or 3 lowercase letters, or 0. */
static size_t language(const char *s)
{
    size_t n = 0;
    while (s[n] >= 'a' && s[n] <= 'z') ++n;
    return n >= 2 && n <= 3 ? n : 0;
}
int os_locale_valid(const char *locale)
{
    if (!locale) return 0;
    const size_t n = language(locale);
    if (!n) return 0;
    if (!locale[n]) return 1;
    return locale[n] == '_' && locale[n + 1] >= 'A' && locale[n + 1] <= 'Z' && locale[n + 2] >= 'A' && locale[n + 2] <= 'Z' &&
           !locale[n + 3];
}
int os_locale_region_listed(const char *locale)
{
    const size_t n = os_locale_valid(locale) ? language(locale) : 0;
    return n && locale[n] && find(locale + n + 1) >= 0;
}

/* The locale is one 64-bit word: its characters (at most OS_LOCALE_MAX) from the low byte up, zero padded; zero is unset.
 * A reader loads it once and so sees one locale whole, never the language of one change and the territory of another,
 * which could name a different regulatory region than either (the radio reads it at its first scan, while a task may
 * change it). A change stores it once, after the card write. */
static _Atomic uint64_t current;
static uint64_t pack(const char *text)
{
    uint64_t word = 0;
    for (size_t i = 0; text[i]; ++i) word |= (uint64_t)(uint8_t)text[i] << (8 * i);
    return word;
}
static void unpack(uint64_t word, char text[OS_LOCALE_MAX + 1])
{
    for (size_t i = 0; i <= OS_LOCALE_MAX; ++i) text[i] = (char)(word >> (8 * i));
}

void os_locale_load(const uint8_t *file, size_t bytes)
{
    char text[OS_LOCALE_MAX + 2] = {0};
    if (bytes && file[bytes - 1] == '\n') --bytes;
    if (!bytes || bytes > OS_LOCALE_MAX) return;
    memcpy(text, file, bytes);
    /* A NUL inside the file ends the text early: refuse it. A loop, not memchr, which uses SIMD registers
     * (checks/irq-general-regs.py walks this from the storage worker). */
    for (size_t i = 0; i < bytes; ++i)
        if (!text[i]) return;
    if (!os_locale_valid(text)) return;
    atomic_store_explicit(&current, pack(text), memory_order_release);
}
int os_locale_get(char out[OS_LOCALE_MAX + 1])
{
    const uint64_t word = atomic_load_explicit(&current, memory_order_acquire);
    if (!word) return 0;
    unpack(word, out);
    return 1;
}
int os_locale_territory(char code[2])
{
    char text[OS_LOCALE_MAX + 1];
    if (!os_locale_get(text)) return 0;
    const size_t n = language(text);
    if (!text[n]) return 0;
    memcpy(code, text + n + 1, 2);
    return 1;
}

static int directory(void)
{
    const long rc = os_storage_settings_file_call(&(struct ssh_file_request){.op = SSH_FILE_MKDIR, .path = "/sunstone"});
    return rc == -EEXIST ? 0 : (int)rc;
}
/* Under the settings lock: the card and the copy change in one order (apps/os/settings-lock.h). */
static int set_locked(const char *text)
{
    /* The card is written only when the locale changes: a file holds it already, from the startup pass or an earlier set. */
    if (atomic_load_explicit(&current, memory_order_acquire) == pack(text)) return 0;
    int rc = directory();
    if (!rc) {
        char line[OS_LOCALE_MAX + 2];
        const size_t n = strlen(text);
        memcpy(line, text, n);
        line[n] = '\n';
        rc = os_storage_file_replace(OS_LOCALE_PATH, OS_LOCALE_TEMP, line, n + 1);
    }
    if (rc) return rc;
    atomic_store_explicit(&current, pack(text), memory_order_release);
    return 0;
}
static int clear_locked(void)
{
    const long rc = os_storage_settings_file_call(&(struct ssh_file_request){.op = SSH_FILE_REMOVE, .path = OS_LOCALE_PATH});
    if (rc && rc != -ENOENT) return (int)rc;
    atomic_store_explicit(&current, 0, memory_order_release);
    return 0;
}
int os_locale_set(const char *text)
{
    if (!os_locale_valid(text)) return -EINVAL;
    os_settings_lock();
    const int rc = set_locked(text);
    os_settings_unlock();
    return rc;
}
int os_locale_clear(void)
{
    os_settings_lock();
    const int rc = clear_locked();
    os_settings_unlock();
    return rc;
}
