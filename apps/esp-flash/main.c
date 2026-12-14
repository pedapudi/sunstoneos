/* SPDX-License-Identifier: Apache-2.0 */
/* esp-flash: write the package in the file /input/package (apps/esp-flash/package.py) to the Espressif chip on USB
 * serial, check every region's MD5 on the chip, reset it into the new firmware and run the package's console check.
 *
 * The result (struct result, decoded by host.py) holds the espflash report, which of the console expectations were met
 * and the console text captured after the reset. The application finishes with that record whatever the outcome; it
 * fails only when the input is unusable. It reads the whole package into memory it takes from the ledger. */
#include "sunstone_app.h"
#include "espflash.h"
#include "espflash_package.h"
#include "espflash_port.h"
#include <string.h>

#define MAGIC UINT64_C(0x31485346505345)   /* "ESPFSH1", checked by host.py */
#define VERSION 2u
#define CONSOLE_KEEP 64512u  /* 63 KiB: with the 720-byte head the result is 65,232 bytes.
                                 * A boot log and a second of mimus STREAM audio (about 43 KB of base64) fit. */
#define EXPECT_WINDOW 256u   /* longest expectation; each is matched against the stream, kept text or not */
#define MAX_EXPECT 16u
#define PROGRESS_WINDOW_US 2000000u   /* the supervision window that esp_flash_init sets (ss_progress_window) */

/* The USB link as the console phase left it, read once the capture ends. A firmware that hangs shows as silence on an
 * unchanged attachment; one that resets by a watchdog, or moves its console off the USB-Serial-JTAG, leaves the bus and
 * enumerates again (a new attachment, perhaps another VID:PID or serial number). */
struct link {
    int32_t identity;             /* ss_usb_serial_identity at the end: 1 attached, 0 identity pending, SS_USB_NO_DEVICE none, SS_USB_HOST_FAILED host failed */
    uint16_t vid, pid;            /* of the device attached at the end */
    uint32_t serial_same;         /* 1: its USB serial number is the one flashed (the number itself stays out) */
    uint32_t attaches;            /* attachments during the console phase: end number minus the number at its start */
    uint32_t drops, cancels, gone;   /* port counters during the console phase (struct espflash_port) */
    uint32_t sent, send_failed;   /* console lines written, and those the device did not take */
    uint32_t first_byte_ms, last_byte_ms;   /* after the reset; 0 when nothing arrived */
    uint32_t resets;              /* "! reset" lines carried out: the chip reset into its firmware again */
    uint32_t control_failures;    /* DTR/RTS requests that failed during the console phase */
    uint32_t receive_failures;    /* receive calls that failed during the console phase */
    /* The class's halt record for the attachment at the end (ss_usb_serial_identity): endpoint halts the host recovered,
     * those already counted when the console phase began, and the last halt's xHCI completion code, endpoint address
     * and endpoint context state, and the CLEAR_FEATURE(ENDPOINT_HALT) requests the device accepted. */
    uint32_t halts, halts_before, halt_code, halt_endpoint, halt_state, clears;
};

struct result {
    uint64_t magic;
    uint32_t version, stage, status, expected, met, console_bytes, console_lost;
    uint32_t interrupted;   /* 1: the package's interrupt_after stopped the write on purpose */
    struct espflash_report report;
    struct link link;
    char console[CONSOLE_KEEP];
};
/* The result is larger than the fixed 48-byte record. */
const uint32_t ss_result_bytes = sizeof(struct result);

enum { STAGE_PACKAGE = 1, STAGE_CONNECT, STAGE_WRITE, STAGE_RUN, STAGE_CONSOLE, STAGE_DONE };

static struct result result;
static struct espflash_port port;
static struct espflash flash;
static struct espflash_package package;
static struct espflash_memory input;

/* Fault injection (package interrupt_after): each region's source passes reads through until the package's stored bytes
 * read so far reach interrupt_after, then fails, which stops espflash_write in the middle of a region with sectors erased
 * and partly written. */
static struct interrupting { struct espflash_source inner; } interrupting[ESPFLASH_PACKAGE_REGIONS];
static uint64_t read_so_far;

static int interrupting_read(void *context, uint32_t pos, void *buffer, uint32_t bytes)
{
    const struct interrupting *s = context;
    if(read_so_far + bytes > package.interrupt_after) return -1;
    read_so_far += bytes;
    return s->inner.read(s->inner.context, pos, buffer, bytes);
}

static void finish(uint32_t stage, int status)
{
    espflash_port_close(&port);   /* a held receive lease would keep the USB service from idle at return */
    result.stage = stage;
    result.status = (uint32_t)status;
    ss_finish(&result, offsetof(struct result, console) + result.console_bytes);
}

/* Expectations are matched as bytes arrive, against the last EXPECT_WINDOW bytes, so text past CONSOLE_KEEP still
 * counts: every occurrence of an expectation ends at some byte. */
static struct { const uint8_t *text; uint32_t bytes; } expect[MAX_EXPECT];
static uint32_t expects;
static uint8_t window[EXPECT_WINDOW];
static uint64_t streamed;

static void match(uint8_t byte)
{
    window[streamed++ % EXPECT_WINDOW] = byte;
    for(uint32_t i = 0; i < expects; i++) {
        uint32_t n = expect[i].bytes;
        if((result.met >> i & 1u) || !n || n > EXPECT_WINDOW || n > streamed) continue;
        uint32_t j = 0;
        while(j < n && window[(streamed - n + j) % EXPECT_WINDOW] == expect[i].text[j]) j++;
        if(j == n) result.met |= 1u << i;
    }
}

static void keep(const uint8_t *data, size_t n)
{
    for(size_t i = 0; i < n; i++) match(data[i]);
    size_t room = CONSOLE_KEEP - result.console_bytes;
    size_t take = n < room ? n : room;
    memcpy(result.console + result.console_bytes, data, take);
    result.console_bytes += (uint32_t)take;
    result.console_lost += (uint32_t)(n - take);
}

static uint64_t console_reset_us;

static void capture_until(uint64_t deadline_us)
{
    /* A byte at a time, so that the first and last byte times are when they arrived. */
    for(;;) {
        uint8_t byte;
        if(!espflash_port_read_until(&port, &byte, 1, deadline_us)) {
            /* Nothing by the deadline, or the device left: the port follows a new attachment unless it is gone. */
            if(port.gone || espflash_now_us() >= deadline_us) return;
            continue;
        }
        uint32_t ms = (uint32_t)((espflash_now_us() - console_reset_us) / 1000u);
        if(!result.link.first_byte_ms) result.link.first_byte_ms = ms ? ms : 1u;
        result.link.last_byte_ms = ms ? ms : 1u;
        keep(&byte, 1);
    }
}

/* Run the console script: "> CMD" sends CMD and a newline, "~ MS" captures for MS milliseconds, "! reset" resets the
 * chip into its firmware again (a firmware that went quiet then shows whether the USB link still carries a boot log),
 * "? TEXT" is an expectation checked against everything captured. Capture continues until console_ms after the first
 * reset. */
static void console(const uint8_t *script, uint32_t bytes, uint64_t reset_us, uint32_t console_ms)
{
    expects = 0; streamed = 0;
    for(uint32_t pos = 0; pos < bytes;) {   /* the expectations first: they are matched while the script runs */
        uint32_t end = pos;
        while(end < bytes && script[end] != '\n') end++;
        if(end - pos >= 2 && script[pos] == '?' && script[pos + 1] == ' ' && expects < MAX_EXPECT) {
            expect[expects].text = script + pos + 2; expect[expects].bytes = end - pos - 2; expects++;
        }
        pos = end + 1;
    }
    struct ss_usb_serial_identity start;
    if(ss_usb_serial_identity(&start) != 1) start = port.device;
    result.link.halts_before = start.attachment == port.device.attachment ? start.halts : 0;
    uint32_t drops = port.drops, cancels = port.cancels;
    uint32_t control_failures = port.control_failures, receive_failures = port.receive_failures;
    console_reset_us = reset_us;
    for(uint32_t pos = 0; pos < bytes;) {
        uint32_t end = pos;
        while(end < bytes && script[end] != '\n') end++;
        if(end - pos >= 2 && script[pos + 1] == ' ') {
            const uint8_t *arg = script + pos + 2;
            uint32_t n = end - pos - 2;
            if(script[pos] == '>') {
                port.timer_end_us = espflash_now_us() + (uint64_t)ESPFLASH_MIN_TIMEOUT_MS * 1000u;
                result.link.sent++;
                if(espflash_port_write(&port, arg, n) != ESP_LOADER_SUCCESS ||
                   espflash_port_write(&port, (const uint8_t *)"\n", 1) != ESP_LOADER_SUCCESS ||
                   espflash_port_flush(&port) != ESP_LOADER_SUCCESS)
                    result.link.send_failed++;
            } else if(script[pos] == '!' && n == 5 && !memcmp(arg, "reset", 5)) {
                /* Counted when its line requests completed and a device is attached afterwards. */
                uint64_t first_reset_us = result.report.reset_us;
                uint32_t failed = port.control_failures, cancelled = port.cancels;
                if(espflash_run(&flash) == ESPFLASH_OK && port.control_failures == failed && port.cancels == cancelled)
                    result.link.resets++;
                result.report.reset_us = first_reset_us;   /* the report keeps the reset after the write */
            } else if(script[pos] == '~') {
                uint32_t ms = 0;
                for(uint32_t i = 0; i < n && arg[i] >= '0' && arg[i] <= '9'; i++) ms = ms * 10u + (uint32_t)(arg[i] - '0');
                capture_until(espflash_now_us() + (uint64_t)ms * 1000u);
            }
        }
        pos = end + 1;
    }
    capture_until(reset_us + (uint64_t)console_ms * 1000u);
    struct ss_usb_serial_identity end;
    memset(&end, 0, sizeof(end));
    result.link.identity = ss_usb_serial_identity(&end);
    if(result.link.identity == 1) {
        result.link.vid = end.vid; result.link.pid = end.pid;
        result.link.serial_same = !strncmp(end.serial, start.serial, sizeof(end.serial));
        result.link.attaches = (uint32_t)(end.attachment - start.attachment);
        result.link.halts = end.halts; result.link.halt_code = end.halt_code;
        result.link.halt_endpoint = end.halt_endpoint; result.link.halt_state = end.halt_state;
        result.link.clears = end.clears;
    }
    result.link.drops = port.drops - drops;
    result.link.cancels = port.cancels - cancels;
    result.link.gone = (uint32_t)port.gone;
    result.link.control_failures = port.control_failures - control_failures;
    result.link.receive_failures = port.receive_failures - receive_failures;
    result.expected = expects;
}

void esp_flash_main(void);
void esp_flash_init(void);

/* The main task on core 2 with a 16 KiB stack, and a 2 s progress window. */
void esp_flash_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
    ss_progress_window(PROGRESS_WINDOW_US);
}

/* The package, read whole into memory from /input/package: the console script is read from it in place. It is read a
 * mebibyte at a time so that the progress record moves between the storage service's reads. */
static void load_package(void)
{
    static const char path[] = "/input/package";
    uint64_t size = 0;
    int directory = 0;
    if (ss_file_stat(path, &size, &directory) || directory || !size || size > UINT32_MAX)
        ss_fail(1);
    void *base = NULL;
    if (ss_memory_acquire(size, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY, &base) != SS_MEMORY_OK) ss_fail(2);
    const int fd = ss_file_open(path, SS_FILE_READ);
    if (fd < 0) ss_fail(1);
    for (uint64_t at = 0; at < size;) {
        const uint64_t left = size - at;
        const long got = ss_file_read(fd, at, (uint8_t *)base + at, (size_t)(left < (1u << 20) ? left : 1u << 20));
        if (got <= 0) ss_fail(1);
        at += (uint64_t)got;
        ss_progress();
    }
    (void)ss_file_close(fd);
    input = (struct espflash_memory){base, (size_t)size};
}

void esp_flash_main(void)
{
    memset(&result, 0, sizeof(result));
    read_so_far = 0;
    result.magic = MAGIC;
    result.version = VERSION;
    load_package();
    int status = espflash_package_parse(&package, espflash_memory_source(&input), (uint32_t)input.bytes);
    if(status != ESPFLASH_OK) finish(STAGE_PACKAGE, status);

    espflash_port_init(&port);
    espflash_port_progress(PROGRESS_WINDOW_US / 2u);
    status = espflash_connect(&flash, &port, &package.target, &result.report);
    if(status != ESPFLASH_OK) finish(STAGE_CONNECT, status);
    if(package.interrupt_after)
        for(uint32_t i = 0; i < package.region_count; i++) {
            interrupting[i].inner = package.region[i].source;
            package.region[i].source = (struct espflash_source){interrupting_read, &interrupting[i]};
        }
    status = espflash_write(&flash, package.region, package.region_count);
    if(status != ESPFLASH_OK && package.interrupt_after) {
        /* Reset into whatever the cut-off write left in flash, as a power loss at this point would, and record what that
         * firmware prints: the console script shows whether it still runs. */
        result.interrupted = 1;
        uint64_t cut_at = espflash_now_us();
        if(espflash_run(&flash) == ESPFLASH_OK && (package.console_ms || package.console_bytes))
            console((const uint8_t *)input.base + package.console_offset, package.console_bytes, cut_at, package.console_ms);
    }
    if(status != ESPFLASH_OK) finish(STAGE_WRITE, status);
    if(package.stay) finish(STAGE_DONE, ESPFLASH_OK);   /* the chip stays in its loader */
    uint64_t reset_at = espflash_now_us();
    status = espflash_run(&flash);
    if(status != ESPFLASH_OK) finish(STAGE_RUN, status);
    if(package.console_ms || package.console_bytes)
        console((const uint8_t *)input.base + package.console_offset, package.console_bytes, reset_at, package.console_ms);
    finish(STAGE_DONE, ESPFLASH_OK);
}
