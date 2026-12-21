/* SPDX-License-Identifier: Apache-2.0 */
/* The board's locale and the regulatory table behind its territory (apps/os/os-locale.c): what the table lets initiate, that no
 * radar channel ever is, which texts are locales, how the locale file is read, and what a change writes. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../apps/os/os-locale.c"

static char written[16], removed;
/* The settings lock is not recursive, and a change holds it across the card write and the change of the copy in memory, so
 * that two changes at once (the USB console and the SSH settings task) leave the copy and the card in the same order. The
 * stub refuses a second holder, as the mutex would block it, and the card stubs insist on a holder; the copy changes in
 * set_locked and clear_locked, which only the locking functions call. */
static int held, locks;
void os_settings_lock(void) { assert(!held); held = 1; ++locks; }
void os_settings_unlock(void) { assert(held); held = 0; }
static int fail_write;
int os_storage_file_replace(const char *path, const char *temp, const void *data, size_t bytes)
{
    assert(held);
    assert(!strcmp(path, OS_LOCALE_PATH) && !strcmp(temp, OS_LOCALE_TEMP) && bytes >= 3 && bytes <= OS_LOCALE_MAX + 1);
    if (fail_write) return -EIO;
    memset(written, 0, sizeof written);
    memcpy(written, data, bytes);
    return 0;
}
long os_storage_settings_file_call(struct ssh_file_request *r)
{
    assert(held);
    if (r->op == SSH_FILE_MKDIR) return -EEXIST;
    assert(r->op == SSH_FILE_REMOVE && !strcmp(r->path, OS_LOCALE_PATH));
    if (!written[0]) return -ENOENT;
    written[0] = 0;
    removed = 1;
    return 0;
}

static int allowed(const char *code, unsigned frequency) { return os_regdomain_initiating(code, frequency); }

int main(void)
{
    const size_t rows = sizeof os_regdomain_table / sizeof *os_regdomain_table;
    const size_t channels = sizeof os_regdomain_frequency / sizeof *os_regdomain_frequency;
    assert(rows > 100 && channels == 36);
    /* The table is sorted and has no code twice; no mask holds a bit past the catalogue; no country lists a channel that
     * requires radar detection (5250 to 5350 and 5470 to 5725 MHz) or one a band's ends cannot hold. */
    uint64_t radar = 0;
    for (size_t bit = 0; bit < channels; ++bit) {
        const unsigned f = os_regdomain_frequency[bit];
        assert((f >= 2412 && f <= 2462) || (f >= 5180 && f <= 5825));
        if ((f >= 5250 && f <= 5350) || (f >= 5470 && f <= 5725)) radar |= 1ull << bit;
        for (size_t other = 0; other < bit; ++other) assert(os_regdomain_frequency[other] != f);
    }
    assert(radar);
    for (size_t i = 0; i < rows; ++i) {
        assert(capitals(os_regdomain_table[i].code));
        assert(!(os_regdomain_table[i].mask >> channels) && !(os_regdomain_table[i].mask & radar));
        if (i) assert(memcmp(os_regdomain_table[i - 1].code, os_regdomain_table[i].code, 2) < 0);
    }
    /* The world domain: the 2.4 GHz channels 1 to 11 and nothing at 5 GHz, as the database's 00 rules say. */
    for (unsigned f = 2412; f <= 2462; f += 5) assert(allowed("00", f));
    assert(!allowed("00", 5180) && !allowed("00", 5745) && !allowed("00", 2467) && !allowed("00", 2484));
    /* The United States: U-NII-1 and U-NII-3 as well; none of the radar channels, whatever the rules allow. */
    assert(allowed("US", 5180) && allowed("US", 5240) && allowed("US", 5745) && allowed("US", 5825) && allowed("US", 2412));
    assert(!allowed("US", 5260) && !allowed("US", 5500) && !allowed("US", 5720) && !allowed("US", 5190));
    /* Where the low 5 GHz channels are indoor only the board does not assume it is indoors. */
    assert(!allowed("DE", 5180) && allowed("DE", 5745));
    /* A code the table does not list, or that is not two capitals, lets nothing initiate and is not known. */
    assert(!allowed("ZZ", 2412) && !allowed("us", 2412) && !allowed("U", 2412) && !allowed("0", 2412));
    assert(os_locale_region_listed("en_US") && os_locale_region_listed("de_DE") && os_locale_region_listed("eng_US"));
    assert(!os_locale_region_listed("en") && !os_locale_region_listed("en_ZZ") && !os_locale_region_listed("en_00") &&
           !os_locale_region_listed("en-US") && !os_locale_region_listed(NULL));

    /* The locale is one lock-free 64-bit word, so a reader loads it whole: the radio's first scan cannot see the language of
     * one change with the territory of another (which could name a third region) while a task changes it. */
    _Static_assert(sizeof current == 8 && ATOMIC_LLONG_LOCK_FREE == 2, "the locale is one lock-free word");
    _Static_assert(OS_LOCALE_MAX <= 7, "and holds the longest locale");

    /* Which texts are locales: ll_CC with a language of 2 or 3 lowercase letters, or the language alone. Hyphenated tags
     * (en-US, BCP 47) are refused, not translated: one setting has one spelling, and the board's files and commands use
     * the POSIX form. Case matters: EN_us and en_us are refused rather than corrected. */
    const char *good[] = {"en_US", "en", "eng_US", "eng", "ast_ES", "zh_CN", "en_ZZ"};
    const char *bad[] = {"", "e", "engl", "EN_us", "en_us", "EN_US", "En_US", "en-US", "en_", "en_U", "en_USA", "_US", "en_US ",
                         " en_US", "en_US\n", "en.UTF-8", "en_US.UTF-8", "e1_US", "en_U1", "none_US", "en__US", "en_US_US", "00"};
    for (size_t i = 0; i < sizeof good / sizeof *good; ++i) assert(os_locale_valid(good[i]));
    for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i) assert(!os_locale_valid(bad[i]));
    assert(!os_locale_valid(NULL) && !os_locale_valid("overlong_locale_text"));

    /* The file: the locale and a line end, or just the locale; anything else is as if there were none. */
    char text[OS_LOCALE_MAX + 1], code[2];
    assert(!os_locale_get(text) && !os_locale_territory(code));
    os_locale_load((const uint8_t *)"EN_us\n", 6); assert(!os_locale_get(text));
    os_locale_load((const uint8_t *)"en-US\n", 6); assert(!os_locale_get(text));
    os_locale_load((const uint8_t *)"en_US!", 6); assert(!os_locale_get(text));
    os_locale_load((const uint8_t *)"en_US\nX", 7); assert(!os_locale_get(text));
    os_locale_load((const uint8_t *)"engl_US\n", 8); assert(!os_locale_get(text));
    os_locale_load((const uint8_t *)"\n", 1); assert(!os_locale_get(text));
    os_locale_load((const uint8_t *)"", 0); assert(!os_locale_get(text));
    os_locale_load((const uint8_t *)"en\0x\n", 5); assert(!os_locale_get(text));
    os_locale_load((const uint8_t *)"en\n", 3);
    assert(os_locale_get(text) && !strcmp(text, "en") && !os_locale_territory(code));   /* a language alone has no region */
    os_locale_load((const uint8_t *)"eng_US", 6);
    assert(os_locale_get(text) && !strcmp(text, "eng_US") && os_locale_territory(code) && !memcmp(code, "US", 2));
    /* Setting writes the file once and the board uses the new locale; a refused text or a failed write keeps the old. */
    assert(os_locale_set("en-US") == -EINVAL && os_locale_set("en_us") == -EINVAL && os_locale_set("") == -EINVAL &&
           os_locale_get(text) && !strcmp(text, "eng_US") && !written[0]);
    fail_write = 1;
    assert(os_locale_set("de_DE") == -EIO && os_locale_get(text) && !strcmp(text, "eng_US"));
    fail_write = 0;
    assert(!os_locale_set("de_DE") && !strcmp(written, "de_DE\n") && os_locale_get(text) && !strcmp(text, "de_DE") &&
           os_locale_territory(code) && !memcmp(code, "DE", 2));
    /* Setting what is already set writes nothing (SD card wear). */
    written[0] = 0;
    assert(!os_locale_set("de_DE") && !written[0]);
    /* A territory the table does not list is kept and shown; it opens no channel. */
    assert(!os_locale_set("en_ZZ") && !strcmp(written, "en_ZZ\n") && os_locale_territory(code) && !os_regdomain_initiating(code, 2412));
    assert(!os_locale_set("fr") && !strcmp(written, "fr\n") && os_locale_get(text) && !strcmp(text, "fr") && !os_locale_territory(code));
    written[0] = 'D';
    assert(!os_locale_clear() && removed && !os_locale_get(text));
    assert(!os_locale_clear() && !os_locale_get(text)); /* removing what is not there is not a fault */
    /* Every set that reached the card, and every clear, took the lock once and released it; a refused text takes none. */
    assert(locks == 7 && !held);

    puts("PASS locale: table, radar exclusion, locale syntax, file format, set and clear");
    return 0;
}
