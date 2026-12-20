#ifndef SUNSTONE_OS_WIFI_CARD_H
#define SUNSTONE_OS_WIFI_CARD_H
#include <stddef.h>
#include <stdint.h>
/* A network of the Wi-Fi station is one file /sunstone/wifi/<name> on the volume (docs/wifi-credentials.md): the
 * 256-byte credential record that tools/wifi-credential.py writes, then the network's priority as four little-endian
 * bytes. The record (little-endian):
 *   0   magic "SSWIFIC1"   8  version (1)   12  reserved (0)
 *   16  flags (bit 0 PMK present, bit 1 password present)   20  ssid_bytes (1..32)
 *   24  password_bytes (1..64 with the password flag, else 0)   28  reserved (0)
 *   32  ssid[32]   64  pmk[32]   96  password[64]   160  zero padding to 256
 * The storage service's startup pass reads the files into the network's memory, which only EL1 maps; there is no other
 * source of a credential, and no fixed address holds one. */
#define OS_WIFI_NAME_BYTES 41u
#define OS_WIFI_RECORD_BYTES 256u
#define OS_WIFI_CARD_BYTES 260u
#define OS_WIFI_SCAN_ROWS 255u /* The firmware completes a scan with an 8-bit result count. */
struct os_wifi_scan_row {
    uint8_t ssid[32], bytes;
    int8_t dbm;
    enum { WIFI_OPEN, WIFI_PROTECTED, WIFI_WPA2_PSK } security;
};
struct os_wifi_scan {
    unsigned count;
    int overflow;
    struct os_wifi_scan_row rows[OS_WIFI_SCAN_ROWS];
};
struct os_wifi_update {
    const char *name;
    const uint8_t *record; /* NULL forgets; otherwise OS_WIFI_CARD_BYTES bytes */
};
int os_wifi_record_valid(const uint8_t *record);
/* The network the supplicant uses: the record that os_wifi_card_select installed, as pointers into it. Radio owner
 * only. 0 with all five outputs set; -ENOENT (-2) when no network is installed, -EINVAL (-22) for a null output; the
 * outputs are then NULL and 0. *pmk32 points to 32 bytes; *password is NULL, with *password_len 0, when the file holds
 * only the PMK. The pointers stay valid until another network is installed or the radio shuts down
 * (os_wifi_card_release), which zero the record. */
int ss_wifi_credential(const uint8_t **ssid, size_t *ssid_len, const uint8_t **pmk32, const uint8_t **password,
                       size_t *password_len);
/* 1 while no network is installed for the supplicant. */
int os_wifi_card_idle(void);
/* The storage service's startup pass (apps/os/storage.c) loads each network file of /sunstone/wifi (1 when it was
 * taken), then publishes them with loaded, which ends the radio's wait whether or not the volume mounted. The list is
 * loading from boot, so begin has nothing to do and stays for its caller. */
int os_wifi_card_begin(void);
int os_wifi_card_load(const char *name, const uint8_t record[OS_WIFI_CARD_BYTES]);
void os_wifi_card_loaded(void);
int os_wifi_card_loading(void);
int os_wifi_card_active(void);
/* The profiles loaded from the card or joined since; 0 before the card has loaded. Radio owner only. */
int os_wifi_card_profiles(void);
/* Return the candidate index or -1. Preference compares it to the selected network. */
int os_wifi_card_match(const uint8_t *ssid, size_t bytes, int *preference);
int os_wifi_card_select(int index);
void os_wifi_card_release(void);
int os_wifi_name_valid(const char *name);
int os_wifi_card_record(uint8_t out[OS_WIFI_CARD_BYTES], const char *ssid, const char *secret, int32_t priority);
int32_t os_wifi_card_priority(const uint8_t record[OS_WIFI_CARD_BYTES]);
/* Radio owner only. Returns -1 on failure, 0 for no link change, 1 to reconnect. */
int os_wifi_card_update(const struct os_wifi_update *update);
/* The configured network of that name (compared without case) and the name of one: the index, or -1; the name, or NULL.
 * Radio owner only. */
int os_wifi_card_index(const char *name);
const char *os_wifi_card_name(int index);
/* The installed network's index, -1 for none. */
int os_wifi_card_selected(void);
/* What the board remembers of its last join, so the next boot can look for that network where it was and ask for the
 * address it held (docs/wifi-credentials.md). One file, /sunstone/lastjoin, of OS_LAST_JOIN_BYTES: the magic
 * "SSLJOIN1", the channel's frequency in MHz (16 bits, little-endian) at 8, the leased IPv4 address (four bytes, network
 * order) at 12 and the network's file name, NUL-terminated, at 16. It holds radio data and stays on the card; nothing
 * logs it. The width and band of the channel follow from the frequency and the access point's beacon, and an INIT-REBOOT
 * request carries no server identifier (RFC 2131 4.3.2), so neither the width nor the server is kept. */
#define OS_LAST_JOIN_BYTES 64u
#define OS_LAST_JOIN_PATH "/sunstone/lastjoin"
#define OS_LAST_JOIN_TEMP "/sunstone/.lastjoin.tmp"
struct os_last_join { char name[OS_WIFI_NAME_BYTES]; uint16_t frequency; uint32_t address; };
/* The storage service's startup pass hands over the file's bytes; a file that does not parse is as if absent. */
void os_last_join_load(const uint8_t file[OS_LAST_JOIN_BYTES], size_t bytes);
/* 1 and the remembered join, or 0. */
int os_last_join_get(struct os_last_join *out);
/* Record a join: 1 with the file's bytes when it differs from what is remembered, so the caller writes it; 0 when
 * nothing changed. */
int os_last_join_update(const struct os_last_join *now, uint8_t file[OS_LAST_JOIN_BYTES]);
int os_wifi_survey(struct os_wifi_scan *scan);
int os_wifi_apply(const struct os_wifi_update *update);
#endif
