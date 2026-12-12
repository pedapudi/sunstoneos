#ifndef SUNSTONE_OS_WIFI_CARD_H
#define SUNSTONE_OS_WIFI_CARD_H
#include <stddef.h>
#include <stdint.h>
struct fat32;
struct os_large_device;
int os_wifi_record_valid(const volatile uint8_t *record);
int os_wifi_credential_empty(void);
void os_wifi_record_install(const uint8_t *record);
void os_wifi_card_load(struct fat32 *volume, const struct os_large_device *device);
int os_wifi_card_loading(void);
int os_wifi_card_wait(void);
int os_wifi_card_begin(void);
int os_wifi_card_active(void);
/* Return the candidate index or -1. Preference compares it to the selected network. */
int os_wifi_card_match(const uint8_t *ssid, size_t bytes, int *preference);
int os_wifi_card_select(int index);
void os_wifi_card_release(void);
#endif
