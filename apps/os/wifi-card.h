#ifndef SUNSTONE_OS_WIFI_CARD_H
#define SUNSTONE_OS_WIFI_CARD_H
#include <stddef.h>
#include <stdint.h>
#define OS_WIFI_NAME_BYTES 41u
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
int os_wifi_record_valid(const volatile uint8_t *record);
int os_wifi_credential_empty(void);
void os_wifi_record_install(const uint8_t *record);
void os_wifi_record_clear(void);
/* The storage service's startup pass (apps/os/storage.c): begin when the OS starts, load each network file of
 * /sunstone/wifi (1 when it was taken), then publish them with loaded, which ends the radio's wait whether or not the
 * volume mounted. The runner looks for os_wifi_card_load to know that an image reads its networks from the card
 * (tools/board.py check_wifi_stage). */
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
/* The session's delivered record (os_wifi_delivered_copy) as a card file of priority 0, through the encoder
 * os_wifi_card_record uses. EL1 only. Returns 0, or os_wifi_delivered_copy's refusal with out untouched. */
int os_wifi_delivered_card_record(uint8_t out[OS_WIFI_CARD_BYTES]);
int32_t os_wifi_card_priority(const uint8_t record[OS_WIFI_CARD_BYTES]);
/* Radio owner only. Returns -1 on failure, 0 for no link change, 1 to reconnect. */
int os_wifi_card_update(const struct os_wifi_update *update);
int os_wifi_survey(struct os_wifi_scan *scan);
int os_wifi_apply(const struct os_wifi_update *update);
#endif
