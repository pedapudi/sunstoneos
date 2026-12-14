#include "wifi-card.h"
#include <string.h>

int pbkdf2_sha1(const char *passphrase, const uint8_t *ssid, size_t ssid_len,
               int iterations, uint8_t *buf, size_t buflen);

static int alnum_ascii(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

static uint32_t word(const uint8_t *record, unsigned offset)
{
    return (uint32_t)record[offset + 3] << 24 | (uint32_t)record[offset + 2] << 16 | (uint32_t)record[offset + 1] << 8 |
        record[offset];
}
/* Every byte of [from, to) is zero. */
static int zeros(const uint8_t *record, unsigned from, unsigned to)
{
    uint8_t any = 0;
    for (unsigned i = from; i < to; ++i) any |= record[i];
    return !any;
}
/* A well-formed credential record (wifi-card.h): the PMK is always present, the password optional. */
int os_wifi_record_valid(const uint8_t *record)
{
    const uint32_t flags = word(record, 16), ssid_bytes = word(record, 20), password_bytes = word(record, 24);
    return !memcmp(record, "SSWIFIC1", 8) && word(record, 8) == 1 && !word(record, 12) && (flags & 1u) && !(flags & ~3u) &&
        ssid_bytes >= 1 && ssid_bytes <= 32 && !word(record, 28) &&
        ((flags & 2u) ? password_bytes >= 1 && password_bytes <= 64 : password_bytes == 0) &&
        zeros(record, 32 + ssid_bytes, 64) && zeros(record, 96 + password_bytes, OS_WIFI_RECORD_BYTES);
}

int os_wifi_name_valid(const char *name)
{
    if (!name || !alnum_ascii(*name)) return 0;
    size_t bytes = strlen(name);
    if (bytes >= OS_WIFI_NAME_BYTES || name[bytes - 1] == '.') return 0;
    for (size_t i = 1; i < bytes; ++i)
        if (!alnum_ascii(name[i]) && name[i] != '_' && name[i] != '.' && name[i] != '-') return 0;
    return 1;
}

int32_t os_wifi_card_priority(const uint8_t record[OS_WIFI_CARD_BYTES])
{
    const uint8_t *p = record + OS_WIFI_RECORD_BYTES;
    return (int32_t)((uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]);
}

static int hex_digit(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int os_wifi_card_record(uint8_t out[OS_WIFI_CARD_BYTES], const char *ssid, const char *secret, int32_t priority)
{
    size_t n = strlen(ssid), p = strlen(secret);
    if (!n || n > 32 || p < 8 || p > 64) return 0;
    memset(out, 0, OS_WIFI_CARD_BYTES);
    memcpy(out, "SSWIFIC1", 8);
    out[8] = 1;
    out[16] = 1;
    out[20] = (uint8_t)n;
    memcpy(out + 32, ssid, n);
    if (p == 64) {
        for (unsigned i = 0; i < 32; ++i) {
            int high = hex_digit((unsigned char)secret[2 * i]);
            int low = hex_digit((unsigned char)secret[2 * i + 1]);
            if (high < 0 || low < 0) return 0;
            out[64 + i] = (uint8_t)(high * 16 + low);
        }
    } else {
        for (size_t i = 0; i < p; ++i)
            if ((unsigned char)secret[i] < 32 || (unsigned char)secret[i] > 126) return 0;
        if (pbkdf2_sha1(secret, out + 32, n, 4096, out + 64, 32)) return 0;
        out[16] |= 2;
        out[24] = (uint8_t)p;
        memcpy(out + 96, secret, p);
    }
    for (unsigned i = 0; i < 4; ++i)
        out[OS_WIFI_RECORD_BYTES + i] = (uint8_t)((uint32_t)priority >> (i * 8));
    return 1;
}
