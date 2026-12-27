# Flash an Espressif microcontroller over USB serial

Status is implemented, host-tested against a model of the ESP32-S3 loader, and qualified on board 3-3 with an ESP32-S3 on USB-Serial-JTAG ([Board results](#board-results)). Other Espressif chips remain untested on hardware.

This directory contains two layers.

- **espflash** is an application-linkable C component (`espflash.h`) that writes flash regions to an Espressif microcontroller attached over USB host serial, verifies every region's MD5 checksum on the chip, and resets into the new firmware.
- **esp-flash** is a standalone application (`main.c`) that reads a packaged image from `/input/package`, flashes it through `espflash`, captures post-reset console output, and publishes a structured report.

The component wraps Espressif's [esp-serial-flasher](https://github.com/espressif/esp-serial-flasher) 2.1.0 (Apache-2.0), pinned in `sources.lock.json` and fetched via `tools/fetch-sources.py esp-serial-flasher`. `espflash_port.c` implements its transport port on the SunstoneOS USB serial class. The OS core contains no flashing logic.

## What the component does

`espflash_connect` runs eight steps in order and stops on the first error.

1. Wait for a USB serial device whose Vendor ID and Product ID match a known part entry (`0x303a:0x1001` for the ESP32-S3 built-in USB-Serial-JTAG). If the caller specifies a Media Access Control (MAC) address, verify that the USB serial string matches before resetting the device.
2. Pulse Data Terminal Ready (DTR) and Request to Send (RTS) in the USB-Serial-JTAG download-mode sequence (DTR, DTR+RTS, RTS, none), wait for re-enumeration, and synchronize with the mask-ROM bootloader.
3. Read the chip ID and refuse an unexpected or unsupported chip.
4. Read security information and one-time programmable eFuse words, refusing secure download mode, secure boot, or flash encryption. Unsigned plaintext writes would fail to boot, and `component.cmake` omits the upstream eFuse module so no eFuse write can be linked.
5. Read the MAC address from eFuse and compare it against the caller's target MAC if specified.
6. Disable the Real-Time Clock (RTC) and super watchdogs (matching `esptool`) so download mode does not reset mid-transfer, then upload the chip's RAM flasher stub.
7. Detect flash capacity from the Serial Peripheral Interface (SPI) flash ID.
8. Issue a JEDEC software reset (`0x66`, then `0x99`) to the flash chip. A chip reset alone leaves external flash in whatever mode prior firmware configured, and ESP-IDF high-performance mode with custom dummy cycles (`SPI_FLASH_HPM_DC`, used by mimus) causes the ROM to misread a Dual I/O (DIO) bootloader (`Invalid image block, can't boot`).

`espflash_write` validates all regions before erasing any sector. Each region must be non-empty, 4 KiB sector-aligned, 4-byte word-sized, non-overlapping after rounding up to full 4 KiB erase sectors, and within detected flash capacity. It then writes each region and compares the chip's on-device MD5 against the region's expected MD5.

`espflash_run` resets the chip into its flash firmware and accepts either a retained USB connection (as on ESP32-S3 USB-Serial-JTAG) or fresh enumeration.

Every API function returns an `enum espflash_status` (`ESPFLASH_OK` is 0) and prints nothing. `struct espflash_report` captures chip identity, revision, MAC, flash size, USB VID/PID, connection and reset durations, per-region status, attempts, write and verify times, and the underlying `esp-serial-flasher` error code on failure.

### Recovery

- **Corrupted or lost packet.** `esp-serial-flasher` retries a block up to three times with the same sequence number.
- **Stalled write.** The USB host sets no per-packet deadline because the chip may NAK while erasing flash. Instead, the port applies the operation timeout below, cancels the stalled write or line-control request on expiry, and lets the loader resend the block. Persistent block failures restart the region from its begin command.
- **Bus disconnect.** If the device drops off the bus (power loss or unplug, indicated by no device or a new attachment number), the port waits for re-enumeration, re-synchronizes in ROM download mode, and rewrites the region from offset 0. Each region gets up to three attempts.
- **Missing device.** If the device fails to return within 5.15 s (the USB 2.0 bound for attach debounce, port reset, and one request), the call fails with `ESPFLASH_NO_DEVICE`. Mask ROM remains reachable over USB-Serial-JTAG for a later retry.
- **MD5 mismatch without disconnect.** Returns `ESPFLASH_MD5` immediately without retrying.

Firmware requiring power-loss tolerance during field updates should use dual Over-the-Air (OTA) application slots or keep a factory slot intact and write it last.

### Timeouts

Timeouts match `esptool` 5.4 bounds for SPI NOR erase and program rates. Erase and write allow 40 s per MB, MD5 verification allows 8 s per MB, and the minimum timeout is 3 s. Compressed blocks account for the maximum sectors the stub may erase before writing. `espflash_timeout_ms(ms_per_mb, bytes)` implements this formula.

## Linking the component

Include `component.cmake` and add its variables to your application target. Every OS image links the USB serial service, which starts the USB host on the first serial call. `ESPFLASH_DEFINITIONS` disables upstream library logging and renames its MD5 symbols so they do not collide with the OS core's Wi-Fi MD5 implementation.

```cmake
include("${SUNSTONE_SOURCE_ROOT}/apps/esp-flash/component.cmake")
add_sunstone_application(my-robot
  SOURCES main.c ${ESPFLASH_SOURCES}
  INCLUDE_DIRECTORIES ${ESPFLASH_INCLUDE_DIRECTORIES})
target_compile_definitions(my-robot PRIVATE ${ESPFLASH_DEFINITIONS})
```

Minimal application example (keep `struct espflash_port` static because its transmit buffers take about 9 KB).

```c
#include "espflash.h"
#include "espflash_port.h"

static struct espflash_port port;

int update_mcu(const uint8_t *image, size_t bytes, const uint8_t md5[16])
{
    struct espflash flash; struct espflash_report report;
    struct espflash_memory memory = {image, bytes};
    struct espflash_region region = {.offset = 0x10000, .size = bytes, .stored = bytes, .encoding = ESPFLASH_RAW,
                                     .source = espflash_memory_source(&memory)};
    memcpy(region.md5, md5, 16);
    struct espflash_target target = {.chip = "esp32s3", .mac = NULL};
    espflash_port_init(&port);
    int status = espflash_connect(&flash, &port, &target, &report);
    if (status == ESPFLASH_OK) status = espflash_write(&flash, &region, 1);
    if (status == ESPFLASH_OK) status = espflash_run(&flash);
    return status;
}
```

Pad images with `0xFF` to a 4-byte boundary and compute MD5 over the padded bytes. `package.py` handles both.

### Region sources

Regions pull bytes through `struct espflash_source`, a read callback with an opaque context. In-memory buffers use `espflash_memory_source`. To stream directly from a microSD file via `include/sunstone_storage.h`, provide a callback like the one below.

```c
static int volume_read(void *context, uint32_t pos, void *buffer, uint32_t bytes)
{
    const int fd = *(const int *)context;
    return ss_file_read(fd, pos, buffer, bytes) == (long)bytes ? 0 : -1;
}
```

### Compressed regions

A zlib region stores a single level-9 zlib stream that the flasher stub inflates on the microcontroller, reducing typical firmware transfer size by about one-third while adding only 0.03% overhead on random data. Compressed regions are therefore the default. `package.py` records the block size and maximum per-block inflated size (`inflate_max`) so the host can compute safe per-block timeouts.

### Adding a chip

Per-part parameters live in `espflash_parts.c` (name, `esp-serial-flasher` chip ID, stub pointer, USB VID/PID, post-connect register writes, and eFuse secure-boot and encryption registers). Supporting another chip already handled by `esp-serial-flasher` requires adding one table entry and its stub source in `component.cmake`. Only ESP32-S3 is currently configured.

## The esp-flash application

Build with `SUNSTONE_A733_OS=ON` and `SUNSTONE_APPLICATION=esp-flash` (target `sunstone-a733-os-esp-flash`). The application reads `/input/package` into ledger memory, flashes it, and optionally checks post-reset console output.

Build the package with `package.py`. Use [queued submission](../../docs/board-runner.md#build-package-submit-and-wait)
with `--input package=out.espf` on the approved target port. Confirm the
attached chip and authorization before writing its flash.

```sh
python3 apps/esp-flash/package.py out.espf --flash-args BUILD/flash_args --chip esp32s3 \
    --console-ms 3000 --send VER --expect "OK VER"
```

- `--flash-args` imports `(offset, file)` pairs from an ESP-IDF build, and `--region OFFSET=FILE` adds individual regions.
- `--mac` restricts flashing to one MAC address. `--raw` disables zlib compression. `--identify` builds a zero-region package that identifies and resets the chip only.
- `--interrupt-after BYTES` injects a fault by aborting reads after `BYTES` stored bytes, resetting into partial flash, and reporting a write-stage failure so recovery can be verified on a subsequent normal run.
- After resetting into firmware, the application captures console text for `--console-ms` milliseconds, sends each `--send` line (`~MS` pauses, `!reset` resets into firmware again), and matches `--expect` substrings against the full received stream. The console phase follows re-enumeration (such as after a watchdog reset).

`package.py` rejects overlapping or unaligned regions on the host, and the component repeats all checks against live flash size on the device.

The binary result (`struct result` in `main.c`) holds the reached stage, status, `espflash_report`, post-console USB link telemetry (final VID/PID, serial-number continuity, attachments, drops, cancellations, failed transfers, recovered endpoint halts, and first/last byte timestamps), and up to 63 KiB of console text. The application releases any held receive lease before exit. Decode results with `python3 apps/esp-flash/host.py result.bin`.

## Board results

Runs used Orange Pi Zero 3W board 3-3 connected over its USB-C host port to a Seeed XIAO ESP32-S3 Sense (camera detached). Each ID below is a board-queue entry.

- **Two firmware layouts.** Mimus firmware (bootloader, partition table, application, and 7.4 MB model at `0xd0000`) flashed and passed MD5 checks in about 41 s (`1796809093718794892-4f3b2ab2`). An ESP-IDF counter firmware (application at `0x20000`) overwrote it in 1.6 s and booted cleanly (`1796809952799172101-3d1b929f`) once the JEDEC flash reset was added.
- **Interrupted write recovery.** Aborting 3,000,000 stored bytes into the model left bootloader and application intact (`1796811835285410900-8181862b`). Mimus booted, reported `no model: kCrcMismatch`, and answered console commands (`1796811977423415128-b84640a6`). A subsequent normal package recovered the chip through ROM download mode (`1796810266533320890-dc3698b6`).
- **USB halt recovery.** Bulk-IN endpoint halts occur during mimus PSRAM timing calibration at boot. With USB host halt recovery enabled, each boot recovered two halts and preserved console output (`1796811775041400189-41e5cab9`).
- **Microphone verification.** After restoring mimus, two `STAT` queries 4 s apart reported 179,200 and 243,200 samples at 15,986 Hz with zero overruns (`1796812250858247192-776ccf75`). Two 0.5 s `STREAM` captures decoded to 8,000 samples each at the room noise floor (RMS 10 to 11 counts around DC offset, peaks 31 to 39 counts, about -70 dBFS, `1796812307981604529-fe838f0c`).

Two earlier OS-level failures returned no application result. One stalled in a USB shutdown wait (`1796810436316088341-ab725f6e`), and one hit a thermal-owner clock fault during a `STREAM` capture (`1796812119762570071-958c0ace`).

## What the USB serial class provides

The port binds to one identified serial function and addresses writes and DTR/RTS requests to its attachment number while releasing buffers from other ports unread. After a disconnect, it accepts a replacement attachment only if VID, PID, non-empty serial string, hub path, and interface number match the original device.

## Host check

`checks/esp-flash.py` builds the application, component, and unmodified `esp-serial-flasher` with AddressSanitizer and UndefinedBehaviorSanitizer against `checks/esp-flash-model.c` (modeling the USB serial class, ESP32-S3 ROM loader, stub, 8 MB flash, and echoing firmware). It exercises ESP-IDF (compressed and raw), merged, and identify-only packages, recovers from corrupted packets, mid-region power loss, unplugs, high-performance flash mode, and firmware watchdog resets, and verifies refusal of MD5 errors, out-of-bounds, overlapping, or unaligned regions, wrong chip or MAC, secure boot, flash encryption, secure download mode, and any eFuse write.

## Findings in esp-serial-flasher 2.1.0

- `esp_loader_get_security_info` derives `flash_encryption_enabled` from key-purpose bits instead of `SPI_BOOT_CRYPT_CNT` parity (odd bit count). `espflash` reads `SPI_BOOT_CRYPT_CNT` from eFuse directly.
- Upstream does not issue a JEDEC flash reset after attaching and keeps its SPI command helper private. `espflash` drives the SPI1 user-command registers directly.
- Upstream silently defaults to 2 MB when flash-size detection fails. `espflash` detects and stores flash size itself before checking region bounds.
- `esp_loader.c` shifts `1` into the sign bit of a signed `int` when building the SPI command register (undefined behavior in C, though target compilers emit the expected bitmask). The host check suppresses only that sanitizer check.
