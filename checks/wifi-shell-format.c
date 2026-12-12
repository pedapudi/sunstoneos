#include "wifi-card.h"
#include <assert.h>
#include <limits.h>
#include <string.h>

void forced_memzero(void *base, size_t size)
{
    volatile unsigned char *p = base;
    while (size--) *p++ = 0;
}

int main(void)
{
    assert(os_wifi_name_valid("Fixture-12.1"));
    assert(!os_wifi_name_valid("../fixture"));
    assert(!os_wifi_name_valid("ends-in-dot."));
    assert(!os_wifi_name_valid("contains space"));
    assert(!os_wifi_name_valid("01234567890123456789012345678901234567890"));
    uint8_t profile[OS_WIFI_CARD_BYTES];
    assert(!os_wifi_card_record(profile, "", "password", 0));
    assert(!os_wifi_card_record(profile, "IEEE", "short", 0));
    assert(!os_wifi_card_record(profile, "IEEE", "control\tbyte", 0));
    assert(os_wifi_card_record(profile, "IEEE", "password", INT32_MIN));
    static const uint8_t pmk[] = {0xf4,0x2c,0x6f,0xc5,0x2d,0xf0,0xeb,0xef,
        0x9e,0xbb,0x4b,0x90,0xb3,0x8a,0x5f,0x90,0x2e,0x83,0xfe,0x1b,0x13,0x5a,0x70,0xe2,
        0x3a,0xed,0x76,0x2e,0x97,0x10,0xa1,0x2e};
    assert(os_wifi_card_priority(profile) == INT32_MIN);
    assert(!memcmp(profile, "SSWIFIC1", 8));
    assert(profile[8] == 1 && profile[16] == 3 && profile[20] == 4 && profile[24] == 8);
    assert(!memcmp(profile + 64, pmk, sizeof pmk));
    assert(!memcmp(profile + 96, "password", 8));
    assert(os_wifi_card_record(profile, "IEEE",
        "F42C6FC52DF0EBEF9EBB4B90B38A5F902E83FE1B135A70E23AED762E9710A12E", 0));
    assert(profile[16] == 1 && profile[24] == 0 && !memcmp(profile + 64, pmk, sizeof pmk));
    for (unsigned i = 96; i < 160; ++i) assert(profile[i] == 0);
    assert(!os_wifi_card_record(profile, "IEEE",
        "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12z", 0));
}
