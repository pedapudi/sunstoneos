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
int os_wifi_survey(struct os_wifi_scan *scan);
int os_wifi_apply(const struct os_wifi_update *update);
#endif
