/* Exercise the USB serial path end to end on an attached device: identity, line coding, control lines, a reset that
 * makes the device enumerate again, and bulk data both ways.
 *
 * Any USB serial device can be identified and configured. The reset and the data exchange use the Espressif ROM
 * loader, which every ESP32 with a USB-Serial/JTAG port (303a:1001) answers: DTR and RTS reset the chip into download
 * mode, the chip enumerates again, and the loader answers a SYNC command. The sequences follow esptool's
 * USB-Serial/JTAG reset and SYNC (esptool reset.py USBJTAGSerialReset, loader.py sync); apps/esp-flash drives the
 * same loader through esp-serial-flasher.
 *
 * The result (64 bytes): the VID and PID before the reset, the attachment numbers before and after, whether the device
 * left the bus and came back (flags),
 * the number of SYNC replies, the bytes received, the first reply's first 16 decoded bytes and the serial number's
 * first 27 bytes. */
#include "usbserial_probe-app.h"
#include <string.h>

enum { WAIT_US = 20000, RESET_STEP_US = 100000, SYNC_TRIES = 10, SYNC_WAIT_US = 100000 };
static uint64_t config_sequence, write_sequence;
static struct {
    uint16_t vid, pid;
    uint32_t first, second;
    /* flags: 1 the device left the bus after the watchdog reset, 2 it came back with a new attachment, 7:4 the
     * WRITE_REG answers */
    uint16_t flags, replies;
    uint32_t received;
    uint8_t reply[16];
    char serial[28];
} result;
_Static_assert(sizeof(result) == 64, "result fills the output limit");

static uint64_t now_us(void) { return ss_counter_ticks() / 24; }
/* Each step has its own limit, so a device that stops answering fails with the step's code instead of the run's deadline.
 * The failure value is the bytes received (bits 23:0) and the SYNC replies (31:24). */
static uint64_t step_until;
static unsigned step_code;
static void step(unsigned code, uint64_t us) { step_code = code; step_until = now_us() + us; }
static void pace(void)
{
    ss_progress();
    if (now_us() >= step_until) ss_fail_value(0x100 | step_code, (result.received & 0xffffff) | (uint32_t)result.replies << 24);
}
static void sleep_us(uint64_t us)
{
    const uint64_t until = now_us() + us;
    while (now_us() < until) { ss_progress(); ss_wait_until(until); }
}
/* Wait for an identified device whose attachment number is above `after`; 1 when one came, 0 when the step's limit
 * passed first and `optional` is set. Notes in result.flags whether the device was ever absent meanwhile. */
static int identity(uint64_t after, struct ss_usb_serial_identity *id, int optional)
{
    for (;;) {
        const int r = ss_usb_serial_identity(id);
        if (r < 0) ss_fail(step_code);
        if (r == 0) result.flags |= 1;
        if (r == 1 && id->attachment > after) return 1;
        if (optional && now_us() >= step_until) return 0;
        pace();
        ss_usb_wait(WAIT_US);
    }
}
/* The result of the configure or control request `sequence`. */
static int request_result(uint64_t sequence)
{
    for (;;) {
        const int r = ss_usb_serial_config_result(sequence);
        if (r) return r;
        pace();
        ss_usb_wait(WAIT_US);
    }
}
/* Set DTR (bit 0) and RTS (bit 1). 1 when the device acknowledged, -1 when it refused or left. */
static int lines(unsigned value)
{
    for (;;) {
        const int r = ss_usb_serial_control(config_sequence + 1, value);
        if (r < 0) return -1;
        if (r == 1) break;
        pace();
        ss_usb_wait(WAIT_US);
    }
    return request_result(++config_sequence);
}
static void configure(unsigned code)
{
    const struct ss_usb_serial_line line = {115200, 8, 0, 0, 0};
    for (;;) {
        const int r = ss_usb_serial_configure(config_sequence + 1, &line);
        if (r < 0) ss_fail(code);
        if (r == 1) break;
        pace();
        ss_usb_wait(WAIT_US);
    }
    if (request_result(++config_sequence) != 1) ss_fail(code + 1);
}
static void write_all(const uint8_t *data, size_t bytes, unsigned code)
{
    ++write_sequence;
    for (;;) {
        const int r = ss_usb_serial_write(write_sequence, data, bytes);
        if (r < 0) ss_fail(code);
        if (r == 1) break;
        pace();
        ss_usb_wait(WAIT_US);
    }
    size_t actual = 0;
    for (;;) {
        const int r = ss_usb_serial_write_result(write_sequence, &actual);
        if (r < 0 || (r == 1 && actual != bytes)) ss_fail(code + 1);
        if (r == 1) return;
        pace();
        ss_usb_wait(WAIT_US);
    }
}
/* SLIP decoding across receive buffers: frames lie between 0xc0 bytes; bytes outside a frame (the ROM's boot text)
 * are skipped. A frame that starts 0x01 0x08 is a SYNC response, 0x01 0x09 a WRITE_REG response. */
static unsigned write_acks;
static struct { unsigned in_frame, escaped, length; uint8_t frame[64]; } slip;
static void receive_byte(uint8_t b)
{
    if (b == 0xc0) {
        if (slip.in_frame && slip.length >= 2 && slip.frame[0] == 0x01 && slip.frame[1] == 0x08) {
            if (!result.replies) memcpy(result.reply, slip.frame, slip.length < 16 ? slip.length : 16);
            ++result.replies;
        }
        if (slip.in_frame && slip.length >= 2 && slip.frame[0] == 0x01 && slip.frame[1] == 0x09) ++write_acks;
        slip.in_frame = !slip.in_frame || slip.length == 0; /* An empty frame is a start marker after an end. */
        slip.length = slip.escaped = 0;
        return;
    }
    if (!slip.in_frame) return;
    if (slip.escaped) { b = b == 0xdc ? 0xc0 : b == 0xdd ? 0xdb : b; slip.escaped = 0; }
    else if (b == 0xdb) { slip.escaped = 1; return; }
    if (slip.length < sizeof(slip.frame)) slip.frame[slip.length++] = b;
}
static void receive_until(uint64_t until)
{
    while (now_us() < until) {
        struct ss_usb_serial_buffer buffer;
        const int r = ss_usb_serial_acquire(&buffer);
        if (r < 0) ss_fail(40);
        if (r == 1) {
            for (size_t i = 0; i < buffer.bytes; ++i) receive_byte(buffer.data[i]);
            result.received += (uint32_t)buffer.bytes;
            if (ss_usb_serial_release(buffer.token) != 1) ss_fail(41);
            continue;
        }
        ss_progress();
        ss_usb_wait(WAIT_US);
    }
}

void usbserial_probe_main(const struct ss_grant *grant)
{
    if (grant->devices != SS_DEVICE_USB_SERIAL || grant->region_count) ss_fail(1);
    struct ss_usb_serial_identity first, second;
    step(2, 3000000);
    (void)identity(0, &first, 0);
    result.vid = first.vid; result.pid = first.pid; result.first = (uint32_t)first.attachment;
    memcpy(result.serial, first.serial, sizeof(result.serial) - 1);
    step(3, 1000000);
    configure(3);
    /* esptool's USB-Serial/JTAG reset: idle, DTR (GPIO0 low), then RTS through (1,1) to (RTS, no DTR), which resets the
     * chip into download mode. The ESP32-S3 keeps its USB-Serial/JTAG connection through this reset (entry
     * 1796805162197867005-5d3068f0), so the loader answers on the same attachment. */
    step(5, 2000000);
    if (lines(0) != 1) ss_fail(5);
    sleep_us(RESET_STEP_US);
    if (lines(SS_USB_SERIAL_DTR) != 1) ss_fail(6);
    sleep_us(RESET_STEP_US);
    if (lines(SS_USB_SERIAL_DTR | SS_USB_SERIAL_RTS) != 1) ss_fail(7);
    if (lines(SS_USB_SERIAL_RTS) != 1) ss_fail(8);
    sleep_us(RESET_STEP_US);
    if (lines(0) != 1) ss_fail(9);
    /* SYNC: direction 0, command 0x08, 36 data bytes 07 07 12 20 and 32 x 0x55, checksum 0; none needs escaping. */
    uint8_t sync[46] = {0xc0, 0x00, 0x08, 36, 0, 0, 0, 0, 0, 0x07, 0x07, 0x12, 0x20};
    memset(sync + 13, 0x55, 32);
    sync[45] = 0xc0;
    step(20, 2000000);
    for (unsigned i = 0; i < SYNC_TRIES && !result.replies; ++i) {
        write_all(sync, sizeof(sync), 20);
        receive_until(now_us() + SYNC_WAIT_US);
    }
    if (!result.replies) ss_fail_value(30, result.received);
    receive_until(now_us() + SYNC_WAIT_US); /* The loader answers each SYNC up to eight times. */
    /* Reconnect: arm the RTC watchdog through the loader's WRITE_REG (command 0x09: address, value, mask, delay) so it
     * resets the whole chip, which takes the USB-Serial/JTAG connection down; the device then enumerates again.
     * Registers from ESP-IDF soc/esp32s3 rtc_cntl_reg.h and hal rwdt_ll.h: WDTWPROTECT 0x600080b0 takes the write key
     * 0x50d83aa1; WDTCONFIG1 0x6000809c is the stage 0 timeout in RTC slow clock cycles (5000, about 37 ms at 136 kHz);
     * WDTCONFIG0 0x60008098: enable (31), stage 0 action 4 = RTC reset (30:28), CPU and system reset lengths 1 (18:16,
     * 15:13), flash boot mode (12), whole-chip reset (8), chip reset width 20 (7:0). */
    static const uint32_t writes[4][2] = {{0x600080b0u, 0x50d83aa1u}, {0x6000809cu, 5000u},
                                          {0x60008098u, 0xc0013114u}, {0x600080b0u, 0u}};
    step(21, 2000000);
    for (unsigned i = 0; i < 4; ++i) {
        uint8_t packet[24] = {0x00, 0x09, 16, 0};
        for (unsigned k = 0; k < 4; ++k) {
            packet[8 + k] = (uint8_t)(writes[i][0] >> 8 * k);
            packet[12 + k] = (uint8_t)(writes[i][1] >> 8 * k);
            packet[16 + k] = 0xff;
        }
        /* SLIP: 0xc0 becomes 0xdb 0xdc and 0xdb becomes 0xdb 0xdd (the configuration word holds a 0xc0 byte). */
        uint8_t frame[2 + 2 * sizeof(packet)];
        size_t n = 0;
        frame[n++] = 0xc0;
        for (size_t k = 0; k < sizeof(packet); ++k) {
            if (packet[k] == 0xc0 || packet[k] == 0xdb) { frame[n++] = 0xdb; frame[n++] = packet[k] == 0xc0 ? 0xdc : 0xdd; }
            else frame[n++] = packet[k];
        }
        frame[n++] = 0xc0;
        write_all(frame, n, 22);
        receive_until(now_us() + 20000);
    }
    result.flags = (uint16_t)((write_acks > 15 ? 15 : write_acks) << 4);
    step(24, 3000000);
    if (!identity(first.attachment, &second, 1)) ss_fail_value(0x118, result.flags);
    result.flags |= 2;
    result.second = (uint32_t)second.attachment;
    ss_finish(&result, sizeof(result));
}
