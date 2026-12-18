#include "sunstone_board_name.h"
#include "a733_storage_digest.h"
#include <string.h>

static int alnum(uint8_t c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

int os_board_name_parse(char name[SS_BOARD_NAME_MAX + 1], const uint8_t *line, size_t bytes)
{
    if (bytes && line[bytes - 1] == '\n') {
        --bytes;
        if (bytes && line[bytes - 1] == '\r') --bytes;
    }
    if (!bytes || bytes > SS_BOARD_NAME_MAX || !alnum(line[0]) || !alnum(line[bytes - 1]))
        return 0;
    for (size_t i = 1; i + 1 < bytes; ++i)
        if (!alnum(line[i]) && line[i] != '-') return 0;
    memcpy(name, line, bytes);
    name[bytes] = 0;
    return 1;
}

int os_board_name_choose(char name[SS_BOARD_NAME_MAX + 1], const uint8_t *line, size_t bytes, const uint32_t *sid)
{
    if (bytes && os_board_name_parse(name, line, bytes)) return 1;
    if (!sid) return 0;
    os_board_name_default(name, sid);
    return 1;
}

void os_board_name_default(char name[SS_BOARD_NAME_MAX + 1], const uint32_t sid[4])
{
    static const char domain[] = "sunstone-name";
    static const char prefix[] = "sunstone-";
    static const char hex[] = "0123456789abcdef";
    uint8_t digest[32];
    struct storage_digest hash;
    /* Ascending SID register order, least significant byte first. */
    uint8_t bytes[16];
    for (unsigned i = 0; i < sizeof bytes; ++i)
        bytes[i] = (uint8_t)(sid[i / 4] >> (8u * (i % 4)));
    storage_digest_init(&hash);
    storage_digest_add(&hash, domain, sizeof domain - 1);
    storage_digest_add(&hash, bytes, sizeof bytes);
    storage_digest_end(&hash, digest);
    memcpy(name, prefix, sizeof prefix - 1);
    for (unsigned i = 0; i < 3; ++i) {
        name[sizeof prefix - 1 + i * 2] = hex[digest[i] >> 4];
        name[sizeof prefix + i * 2] = hex[digest[i] & 15u];
    }
    name[sizeof prefix - 1 + 6] = 0;
}
