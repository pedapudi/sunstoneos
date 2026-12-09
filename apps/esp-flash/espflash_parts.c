/* SPDX-License-Identifier: Apache-2.0 */
/* Per-part facts. Each entry names an esp-serial-flasher target and adds what espflash needs beyond the library's own
 * target table (src/esp_targets.c): the flasher stub to load, the built-in USB serial identity, the register writes the
 * ROM session needs after connecting over USB-Serial-JTAG, and the eFuse read registers that show secure boot and flash
 * encryption. Adding another variant the library supports is one entry here and its stub source in component.cmake.
 *
 * ESP32-S3 values are esptool 5.4's (esptool/targets/esp32s3.py):
 *   - USB-Serial-JTAG is VID 0x303a, PID 0x1001.
 *   - After a USB-Serial-JTAG reset the RTC watchdog and the super watchdog stay armed and would reset the chip during a
 *     long flash; esptool's disable_watchdogs() unlocks RTC_CNTL_WDTWPROTECT (key 0x50d83aa1), clears WDTCONFIG0 and
 *     sets SWD auto-feed under the SWD key 0x8f1d312a. These are RTC registers of the running session, not eFuses: a reset
 *     restores them.
 *   - Secure boot: EFUSE_RD_REPEAT_DATA2 (0x60007038) bit 20. Flash encryption: SPI_BOOT_CRYPT_CNT, bits 18-20 of
 *     EFUSE_RD_REPEAT_DATA1 (0x60007034), enabled when an odd number of them is set (esptool get_flash_encryption_enabled).
 *     esp-serial-flasher 2.1.0 derives flash encryption from the key-purpose bits of GET_SECURITY_INFO instead, so espflash
 *     reads the count itself. */
#include "espflash.h"
#include <stddef.h>

extern const esp_stub_t esp_stub_esp32s3;

static const struct espflash_register_write esp32s3_after_connect[] = {
    {0x600080b0u, 0x50d83aa1u, 0xffffffffu},   /* RTC_CNTL_WDTWPROTECT: unlock */
    {0x60008098u, 0x00000000u, 0xffffffffu},   /* RTC_CNTL_WDTCONFIG0: RTC watchdog off */
    {0x600080b0u, 0x00000000u, 0xffffffffu},   /* RTC_CNTL_WDTWPROTECT: lock */
    {0x600080b8u, 0x8f1d312au, 0xffffffffu},   /* RTC_CNTL_SWD_WPROTECT: unlock */
    {0x600080b4u, 0x80000000u, 0x80000000u},   /* RTC_CNTL_SWD_CONF: SWD_AUTO_FEED_EN, other bits kept */
    {0x600080b8u, 0x00000000u, 0xffffffffu},   /* RTC_CNTL_SWD_WPROTECT: lock */
};

static const struct espflash_part parts[] = {
    {
        .name = "esp32s3", .chip = ESP32S3_CHIP, .stub = &esp_stub_esp32s3,
        .usb_vid = 0x303a, .usb_pid = 0x1001,
        .after_connect = esp32s3_after_connect,
        .after_connect_count = sizeof(esp32s3_after_connect) / sizeof(esp32s3_after_connect[0]),
        .secure_boot_reg = 0x60007038u, .secure_boot_mask = 1u << 20,
        .crypt_cnt_reg = 0x60007034u, .crypt_cnt_mask = 7u << 18,
    },
};

const struct espflash_part *espflash_part_for_chip(target_chip_t chip)
{
    for(size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) if(parts[i].chip == chip) return &parts[i];
    return NULL;
}

const struct espflash_part *espflash_part_for_usb(uint16_t vid, uint16_t pid)
{
    for(size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
        if(parts[i].usb_vid && parts[i].usb_vid == vid && parts[i].usb_pid == pid) return &parts[i];
    return NULL;
}
