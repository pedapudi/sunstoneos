# Flash an Espressif microcontroller over USB serial

Status: implemented, host-tested against a model of the ESP32-S3 loader, and qualified on board 3-3 with an ESP32-S3
on USB-Serial-JTAG (see "Board results"). Other Espressif chips are untested on a board.

This directory holds two things:

- **espflash**, a component that any SunstoneOS application can link. It writes a set of flash regions to an Espressif
  chip attached to a USB host port, checks every region's MD5 on the chip and resets the chip into the new firmware. A
  robot application uses it to update a peripheral microcontroller in the field.
- **esp-flash**, an application built on the component. It takes a package of regions as a session input, flashes it,
  captures the new firmware's console output and returns a report.

The component drives Espressif's
[esp-serial-flasher](https://github.com/espressif/esp-serial-flasher) 2.1.0 (Apache-2.0), pinned in `sources.lock.json`
and fetched with `tools/fetch-sources.py esp-serial-flasher`. `espflash_port.c` implements its port layer on the
SunstoneOS USB serial class. The OS contains no flashing code.

## What the component does

`espflash_connect` performs these steps, in order, and stops at the first failure:

1. Waits for a USB serial device whose vendor and product ID a part entry declares (0x303a:0x1001 is the ESP32-S3's
   built-in USB-Serial-JTAG). When the caller names a MAC, the device's USB serial number must carry that MAC. A
   mismatch is refused before the device is reset.
2. Resets the chip into ROM download mode with the USB-Serial-JTAG line sequence (DTR, DTR+RTS, RTS, none), waits for
   the device to enumerate again and synchronizes with the ROM loader.
3. Reads the chip ID and refuses a chip that differs from the one the caller named, or one that no part entry
   describes.
4. Reads the security information and the eFuse words, and refuses secure download mode, secure boot and flash
   encryption. These chips would not run a plaintext, unsigned image, and changing their state needs eFuse writes,
   which the component cannot make: the eFuse module of esp-serial-flasher is not compiled.
5. Reads the MAC from eFuse and compares it with the caller's.
6. Disables the RTC and super watchdogs, which otherwise reset the chip in download mode over USB-Serial-JTAG (the same
   register writes esptool makes), and loads the part's flasher stub.
7. Reads the flash size from the SPI flash ID.
8. Resets the flash chip with the JEDEC software reset (0x66, then 0x99), as esptool does when it attaches the flash. A
   chip reset leaves the flash as the old firmware set it. ESP-IDF's high-performance mode with changed dummy cycles
   (SPI_FLASH_HPM_DC, used by mimus) then makes the ROM misread a DIO-mode bootloader, and the new firmware does not
   boot ("Invalid image block, can't boot").

`espflash_write` then checks the regions as a set before it writes anything. Each region must be non-empty, start on a
4 KiB sector and have a size that is a multiple of 4 bytes. Regions must not overlap once rounded out to whole sectors,
since erasing one would erase part of another. Every region must end within the detected flash. It then writes each
region and compares the chip's MD5 of the written range with the region's MD5.

`espflash_run` resets the chip into its flash firmware. A chip whose USB serial port is part of the chip may keep its
USB connection through the reset (the ESP32-S3's USB-Serial-JTAG does) or enumerate again; either attachment will do.

Each call returns an `enum espflash_status` (0 is success). Nothing prints. `struct espflash_report` records the chip,
its revision, MAC, flash size, the USB identity, connection and reset times, and for each region its status, attempts,
write time and verify time. A failure records the esp-serial-flasher error code behind it.

### Recovery

- **Lost or corrupted packet.** esp-serial-flasher sends a block up to three times with the same sequence number.
- **Device stops taking data.** The host sets no deadline on a transfer, because a device may NAK while it is busy,
  for example while the stub erases flash. The port's deadline is the operation's own timeout (below). When it passes,
  the port cancels its pending write or line-control request and the loader resends the block with the same sequence
  number on the same connection. A region whose blocks keep failing starts again from its begin command.
- **Device drops off the bus** (a power loss or an unplug; the identity reads no device or a new attachment number).
  The port waits for the device to enumerate again, the
  component re-synchronizes through ROM download mode, and the region is rewritten from its start. A region gets three
  attempts.
- **Device does not return** within 5.15 s, the USB 2.0 bound for attach debounce, port reset and one request. The
  call fails with `ESPFLASH_NO_DEVICE`. Flash may hold a partial image, but the ROM loader is in mask ROM and is always
  reachable over USB-Serial-JTAG, so a later run completes the write.
- **MD5 mismatch with no drop.** The component reports `ESPFLASH_MD5` without retrying, since the same bytes would
  produce the same result.

Firmware that must survive a power loss during an update should use two OTA application slots, or keep its factory
application intact and write it last, so that a cut-off update still leaves a bootable application and the ROM loader
is never the only way back.

### Timeouts

Timeouts follow esptool 5.4, which sizes them from SPI NOR erase and program times: 40 s per MB erased and written,
8 s per MB hashed, and never less than 3 s. A compressed block's timeout includes the sectors the stub may erase
before writing it. `espflash_timeout_ms(ms_per_mb, bytes)` computes the rule.

## Linking the component

Include `component.cmake`, then add its sources, include directories and definitions to the application:

```cmake
include("${SUNSTONE_SOURCE_ROOT}/apps/esp-flash/component.cmake")
add_sunstone_application(my-robot
  SOURCES main.c ${ESPFLASH_SOURCES}
  INCLUDE_DIRECTORIES ${ESPFLASH_INCLUDE_DIRECTORIES})
target_compile_definitions(my-robot PRIVATE ${ESPFLASH_DEFINITIONS})
```

The application's session must grant the `usb-serial` device (`tools/session.py build --device usb-serial`), and the
image must be built with `SUNSTONE_A733_OS_USB_CLASSES=ON`. The definitions compile out the library's logging and rename its MD5 functions, which
would otherwise collide with the MD5 that the OS core links for Wi-Fi.

A minimal use:

```c
#include "espflash.h"
#include "espflash_port.h"

static struct espflash_port port;          /* about 9 KB of transmit buffers: keep it off the stack */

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
    if(status == ESPFLASH_OK) status = espflash_write(&flash, &region, 1);
    if(status == ESPFLASH_OK) status = espflash_run(&flash);
    return status;
}
```

Images must be padded to a multiple of 4 bytes, and the MD5 covers the padded bytes. `package.py` does both.

### Region sources

A region reads its stored bytes through `struct espflash_source`, a read callback with a context. Session inputs use
`espflash_memory_source`. A file on the microSD card uses a read over the SDK file API:

```c
struct card_file { struct ss_fs *fs; int fd; };

static int card_read(void *context, uint32_t pos, void *buffer, uint32_t bytes)
{
    struct card_file *f = context;
    if(ss_lseek(f->fs, f->fd, pos, SEEK_SET) != pos) return -1;
    return ss_read(f->fs, f->fd, buffer, bytes) == (ssize_t)bytes ? 0 : -1;
}
```

The SDK file API is host-tested only; no OS image links it yet.

### Compressed regions

A zlib region stores one zlib stream of the image. The stub inflates it on the chip, which cuts the transfer for
firmware images by about a third. The region also carries the block size it is sent in and the largest output any one
block inflates to. `package.py` computes both, and they bound the per-block timeout. For random data zlib adds about
0.03% to the transfer, so compressed regions are the default for every image.

### Adding a chip

Per-part facts live in `espflash_parts.c`: the part name, the esp-serial-flasher chip ID, the flasher stub, the USB
vendor and product ID, the register writes made after connecting, and the eFuse read registers and masks for secure
boot and the flash-encryption count. A variant that esp-serial-flasher supports needs one more entry and its stub
source in `component.cmake`. Only the ESP32-S3 entry exists.

## The esp-flash application

The application reads one session input, `package`, of up to 16 MiB. `package.py` builds it from images on the host:

```
python3 apps/esp-flash/package.py out.espf --flash-args BUILD/flash_args --chip esp32s3 \
    --console-ms 3000 --send VER --expect "OK VER"
```

- `--flash-args` reads an ESP-IDF `flash_args` file; `--region OFFSET=FILE` adds a region.
- `--mac` limits the package to one device. `--raw` stores regions uncompressed. `--identify` builds a package with no
  regions, which identifies and resets the chip only.
- `--interrupt-after BYTES` is fault injection for qualification. The application stops writing after reading BYTES
  stored bytes, resets the chip into its partly written flash and reports the write stage as interrupted. A later run
  of a normal package must complete.
- After the reset into the new firmware, the application captures the console for `--console-ms` milliseconds,
  sends each `--send` line (`~MS` waits instead; `!reset` resets the chip into its firmware again) and records which
  `--expect` strings appeared. The console follows the device if it leaves the bus and enumerates again, as after a
  watchdog reset. A second reset shows whether a firmware that went quiet still has a working USB link: the ROM's
  boot log arrives if it does.

`package.py` refuses a package whose regions overlap or are not sector aligned. The component checks again on the
device, against the flash size the chip reports.

The result record holds the stage reached, the status, the espflash report, the USB link as the console phase left it
and up to 63 KiB of console text. Expectations are matched against everything received, kept or not. The link part tells
a firmware that went quiet on the same connection from one that left the bus: the identity at the end (VID:PID, whether
the serial number is unchanged), the attachments, drops and cancelled requests during the console phase, failed
line-control and receive calls, the lines the device did not take, the class's record of endpoint halts it recovered
(count, last completion code, endpoint and state), and when the first and last bytes arrived after the reset. The
application releases any receive lease it holds before it finishes.

`host.py` decodes it: `python3 apps/esp-flash/host.py result.bin`. Its `failures()` lists a stage short of the end, a
region that failed and each unmet expectation.

Build the image with `SUNSTONE_A733_OS=ON`, `SUNSTONE_A733_OS_USB_CLASSES=ON`, `SUNSTONE_BOARD_USB2_IRQ=ON` and
`SUNSTONE_APPLICATION=esp-flash`; the target is `sunstone-a733-os-esp-flash`.

## Board results

Board 3-3, an Orange Pi with an A733, has a Seeed XIAO ESP32-S3 Sense (camera detached) on its USB-C host port. Each
run below is a board-queue entry; its record holds the console text and the link record.

- **Two programs with different layouts.** Mimus's speech-recognition firmware (bootloader, partition table,
  application and a 7.4 MB model at 0xd0000) wrote and passed its MD5 checks in about 41 s (entry
  1796809093718794892-4f3b2ab2). An ESP-IDF counter program (application at 0x20000) wrote over it in 1.6 s and ran
  (1796809952799172101-3d1b929f), once the component reset the flash chip after connecting.
- **An interrupted write.** A write stopped 3,000,000 stored bytes into the model left the bootloader and application
  intact (1796811835285410900-8181862b). Mimus booted, found the model's checksum wrong ("no model: kCrcMismatch")
  and kept answering its console (1796811977423415128-b84640a6). A full rewrite through ROM download mode recovered
  the chip (1796810266533320890-dc3698b6).
- **USB link.** The host's bulk IN endpoint halts on transaction errors while mimus tunes its PSRAM timing at boot.
  With halt recovery in the USB host, each mimus boot shows two recovered halts and the console continues
  (1796811775041400189-41e5cab9).
- **Microphone.** With mimus restored (model loaded, checksums correct), two STAT readings 4 s apart showed 179,200
  and 243,200 samples at 15,986 Hz with no overruns (1796812250858247192-776ccf75). Two 0.5 s audio captures through
  mimus's STREAM command decoded to 8,000 samples each with an RMS of 10 to 11 counts about the DC offset and peaks of
  31 to 39 counts, about -70 dBFS (1796812307981604529-fe838f0c). The microphone delivers samples at its rate; no
  sound was played to it, so these figures are the room's noise floor.

Two runs failed in the OS and returned no result: a USB shutdown wait at return (1796810436316088341-ab725f6e), and a
thermal-owner clock failure during a console phase that carried STREAM audio (1796812119762570071-958c0ace).

## What the USB serial class provides

Besides data transfers, the component uses three USB serial calls that are general to serial devices:

- `ss_usb_serial_control(sequence, lines)` sets DTR (bit 0) and RTS (bit 1) with a CDC-ACM SET_CONTROL_LINE_STATE
  request; its result arrives through `ss_usb_serial_config_result`. The reset sequences hold each line state for
  50 to 100 ms.
- `ss_usb_serial_identity(&identity)` returns the attached device's vendor ID, product ID, serial-number string and an
  attachment counter that changes on every new enumeration. The counter is how the port tells a device that left the
  bus from a request that was only lost.
- `ss_usb_serial_write_cancel` and `ss_usb_serial_config_cancel` end the port's own request at its deadline; the result
  call then returns 2.

`usb_serial_lines.h` declares the first two for a tree that predates them.

## Host check

`checks/esp-flash.py` compiles the application, the component and esp-serial-flasher unmodified, with address and
undefined-behaviour sanitizers, against `checks/esp-flash-model.c`. The model stands in for the USB serial class and,
behind it, an ESP32-S3: the ROM loader, the stub, 8 MB of flash and a firmware that echoes console lines. Its header
lists the references it follows and how sure it is of each.

The check writes two layouts (an ESP-IDF layout with bootloader, partition table, application and data partition,
compressed and raw; and a merged image with a data region at 2 MiB) and an identify-only package. It recovers from a
packet corrupted in transit, from a power loss in the middle of a region, and from an unplug followed by a rerun on the
half-written chip. It resets flash left in high-performance mode, so the new firmware boots. Its console follows a
firmware whose watchdog resets the chip and enumerates it again. It requires the expected refusal for a block written
wrongly (MD5), a region past the end of flash, overlapping regions, an unaligned region, the wrong chip, the wrong MAC,
secure boot, flash encryption and secure download mode. No run may write an eFuse register.

## Findings in esp-serial-flasher 2.1.0

- `esp_loader_get_security_info` derives `flash_encryption_enabled` from the key-purpose bits. Flash encryption is
  enabled when SPI_BOOT_CRYPT_CNT has an odd number of bits set. The component reads that count from eFuse itself.
- The library does not reset the flash chip after attaching it, as esptool does, and keeps its SPI flash command
  function private. The component sends the reset through the same SPI1 user-command registers itself.
- When flash-size detection fails, the library falls back to 2 MB without reporting it. The component detects the
  size first and stores it, so the region checks use the size the chip reports.
- `esp_loader.c` shifts 1 into the sign bit of an `int` when it builds the SPI command register. C leaves that
  undefined; target compilers produce the intended value. The host check disables only that sanitizer check.
