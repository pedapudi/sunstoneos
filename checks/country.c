/* SPDX-License-Identifier: Apache-2.0 */
/* The board's country and the regulatory table behind it (apps/os/country.c): what the table lets initiate, that no radar
 * channel ever is, how the country file is read, and what a change writes. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../apps/os/country.c"

static char written[8], removed;
static int fail_write;
int os_storage_file_replace(const char *path, const char *temp, const void *data, size_t bytes)
{
    assert(!strcmp(path, OS_COUNTRY_PATH) && !strcmp(temp, OS_COUNTRY_TEMP) && bytes == 3);
    if (fail_write) return -EIO;
    memcpy(written, data, bytes);
    return 0;
}
long os_storage_settings_file_call(struct ssh_file_request *r)
{
    if (r->op == SSH_FILE_MKDIR) return -EEXIST;
    assert(r->op == SSH_FILE_REMOVE && !strcmp(r->path, OS_COUNTRY_PATH));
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
    assert(os_country_known("US") && os_country_known("00") && os_country_known("DE") && !os_country_known("01"));
    assert(!os_country_known("ZZ") && !os_country_known("us") && !os_country_known("USA") && !os_country_known("U") &&
           !os_country_known("") && !os_country_known(NULL));

    /* The file: two capitals and a line end, or just the two capitals; anything else is as if there were none. */
    char code[2];
    assert(!os_country_get(code));
    os_country_load((const uint8_t *)"ZZ\n", 3); assert(!os_country_get(code));
    os_country_load((const uint8_t *)"us\n", 3); assert(!os_country_get(code));
    os_country_load((const uint8_t *)"US!", 3); assert(!os_country_get(code));
    os_country_load((const uint8_t *)"US\nX", 4); assert(!os_country_get(code));
    os_country_load((const uint8_t *)"U", 1); assert(!os_country_get(code));
    os_country_load((const uint8_t *)"US\n", 3);
    assert(os_country_get(code) && !memcmp(code, "US", 2));
    /* Setting writes the file once and the board uses the new code; an unlisted code or a failed write keeps the old. */
    assert(os_country_set("ZZ") == -EINVAL && os_country_get(code) && !memcmp(code, "US", 2) && !written[0]);
    fail_write = 1;
    assert(os_country_set("DE") == -EIO && os_country_get(code) && !memcmp(code, "US", 2));
    fail_write = 0;
    assert(!os_country_set("DE") && !memcmp(written, "DE\n", 3) && os_country_get(code) && !memcmp(code, "DE", 2));
    /* Setting what is already set writes nothing (SD card wear). */
    written[0] = 0;
    assert(!os_country_set("DE") && !written[0]);
    written[0] = 'D';
    assert(!os_country_clear() && removed && !os_country_get(code));
    assert(!os_country_clear() && !os_country_get(code)); /* removing what is not there is not a fault */
    puts("PASS country: table, radar exclusion, file format, set and clear");
    return 0;
}
