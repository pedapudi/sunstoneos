#include "wifi-card.h"
#include "sunstone_wifi_credential.h"
#include <string.h>

int pbkdf2_sha1(const char *passphrase, const uint8_t *ssid, size_t ssid_len,
               int iterations, uint8_t *buf, size_t buflen);

static int alnum_ascii(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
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
    const uint8_t *p = record + SS_WIFI_CREDENTIAL_RECORD_BYTES;
    return (int32_t)((uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]);
}

int os_wifi_card_record(uint8_t out[OS_WIFI_CARD_BYTES], const char *ssid, const char *passphrase, int32_t priority)
{
    size_t n = strlen(ssid), p = strlen(passphrase);
    if (!n || n > 32 || p < 8 || p > 63) return 0;
    for (size_t i = 0; i < p; ++i)
        if ((unsigned char)passphrase[i] < 32 || (unsigned char)passphrase[i] > 126) return 0;
    memset(out, 0, OS_WIFI_CARD_BYTES);
    memcpy(out, "SSWIFIC1", 8);
    out[8] = 1;
    out[16] = 3;
    out[20] = (uint8_t)n;
    out[24] = (uint8_t)p;
    memcpy(out + 32, ssid, n);
    if (pbkdf2_sha1(passphrase, out + 32, n, 4096, out + 64, 32)) return 0;
    memcpy(out + 96, passphrase, p);
    for (unsigned i = 0; i < 4; ++i)
        out[SS_WIFI_CREDENTIAL_RECORD_BYTES + i] = (uint8_t)((uint32_t)priority >> (i * 8));
    return 1;
}
