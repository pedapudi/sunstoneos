/* Exercise the USB serial path end to end on an attached device: identity, line coding, control lines, a reset that
 * makes the device enumerate again, and bulk data both ways.
 *
 * Any USB serial device can be identified and configured. The resets and the data exchange use the Espressif ROM
 * loader, which every ESP32 with a USB-Serial/JTAG port (303a:1001) answers: DTR and RTS reset the chip into download
 * mode and the loader answers a SYNC command (esptool reset.py USBJTAGSerialReset, loader.py sync; apps/esp-flash
 * drives the same loader through esp-serial-flasher). The ESP32-S3 keeps its USB connection through that reset, so the
 * probe then resets the whole chip through its RTC watchdog, which takes the connection down; the device enumerates
 * again, and the probe repeats the DTR/RTS reset and SYNC on the new attachment.
 *
 * The result (64 bytes): the VID and PID, the attachment numbers before and after the watchdog reset, flags, the SYNC
 * replies before the watchdog reset, the bytes received, the first reply's first 16 decoded bytes and the serial
 * number's first 27 bytes. When the volume holds the file /input/timing (its content is not read), the result instead
 * records a sequence of timed SYNC exchanges without resetting the chip through the watchdog (timing.py decodes it).
 */
#include "sunstone_app.h"
#include <string.h>

enum { WAIT_US = 20000, RESET_STEP_US = 100000, SYNC_TRIES = 10, SYNC_WAIT_US = 100000,
       SYNC_REPLIES = 8, TIMING_SAMPLES = 32, TIMING_PACKETS = 16 };
/* Counter ticks at app submit, write result and each received buffer, for each of TIMING_SAMPLES exchanges. */
struct sync_timing {
    uint64_t submit, written, received[TIMING_PACKETS];
    uint32_t packets, replies;
};
_Static_assert(sizeof(struct sync_timing) == 152, "serial timing result record");
static uint64_t config_sequence, write_sequence;
static struct ss_usb_serial_identity device;
static struct {
    uint16_t vid, pid;
    uint32_t first, second;
    /* flags: 1 the device was seen absent, 2 it came back with a new attachment, 7:4 the WRITE_REG answers, 15:8 the
     * SYNC replies on the new attachment */
    uint16_t flags, replies;
    uint32_t received;
    uint8_t reply[16];
    char serial[28];
} result;
_Static_assert(sizeof(result) == 64, "the probe's result");
static struct sync_timing timings[TIMING_SAMPLES];
/* The timed exchanges are the larger result. */
const uint32_t ss_result_bytes = sizeof(timings);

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
/* First select the only serial function. After the watchdog reset, wait
 * for the same ESP to return with a new attachment. */
static void identify(void)
{
    for (;;) {
        struct ss_usb_serial_identity id;
        const int r = device.attachment ? ss_usb_serial_follow(&device, &id) : ss_usb_serial_identity(&id);
        if (r == -1 || r == SS_USB_HOST_FAILED) ss_fail(step_code);
        if (r == SS_USB_NO_DEVICE) result.flags |= 1;
        if (r == 1 && id.attachment != device.attachment) {
            if (id.vid != 0x303a || id.pid != 0x1001) ss_fail(step_code);
            device = id;
            return;
        }
        if (device.attachment && now_us() >= step_until) ss_fail_value(0x118, result.flags);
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
        const int r = ss_usb_serial_control_on(device.attachment, config_sequence + 1, value);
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
        const int r = ss_usb_serial_configure_on(device.attachment, config_sequence + 1, &line);
        if (r < 0) ss_fail(code);
        if (r == 1) break;
        pace();
        ss_usb_wait(WAIT_US);
    }
    if (request_result(++config_sequence) != 1) ss_fail(code + 1);
}
static void write_all(const uint8_t *data, size_t bytes, unsigned code, struct sync_timing *timing)
{
    ++write_sequence;
    for (;;) {
        const uint64_t submit = timing ? ss_counter_ticks() : 0;
        const int r = ss_usb_serial_write_to(device.attachment, write_sequence, data, bytes);
        if (r < 0) ss_fail(code);
        if (r == 1) {
            if (timing) timing->submit = submit;
            break;
        }
        pace();
        ss_usb_wait(WAIT_US);
    }
    size_t actual = 0;
    for (;;) {
        const int r = ss_usb_serial_write_result(write_sequence, &actual);
        if (r < 0 || (r == 1 && actual != bytes)) ss_fail(code + 1);
        if (r == 1) {
            if (timing) timing->written = ss_counter_ticks();
            return;
        }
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
/* Receive and decode until `until`; a departing device ends it early when `may_leave` is set. */
static void receive_until(uint64_t until, int may_leave, struct sync_timing *timing)
{
    const unsigned before = result.replies;
    while (now_us() < until) {
        struct ss_usb_serial_buffer buffer;
        const int r = ss_usb_serial_acquire(&buffer);
        if (r < 0 && may_leave) return;
        if (r < 0) ss_fail(40);
        if (r == 1) {
            if (buffer.attachment != device.attachment) {
                if (ss_usb_serial_release(buffer.token) != 1) ss_fail(41);
                continue;
            }
            if (timing) {
                if (timing->packets == TIMING_PACKETS) ss_fail(42);
                timing->received[timing->packets++] = ss_counter_ticks();
            }
            for (size_t i = 0; i < buffer.bytes; ++i) receive_byte(buffer.data[i]);
            result.received += (uint32_t)buffer.bytes;
            if (ss_usb_serial_release(buffer.token) != 1) ss_fail(41);
            if (timing) {
                timing->replies = result.replies - before;
                if (timing->replies >= SYNC_REPLIES) return;
            }
            continue;
        }
        ss_progress();
        ss_usb_wait(WAIT_US);
    }
}

/* esptool's USB-Serial/JTAG reset: idle, DTR (GPIO0 low), then RTS through (1,1) to (RTS, no DTR), which resets the
 * chip into download mode. Failure codes code..code+4 name the step. */
static void download_reset(unsigned code)
{
    if (lines(0) != 1) ss_fail(code);
    sleep_us(RESET_STEP_US);
    if (lines(SS_USB_SERIAL_DTR) != 1) ss_fail(code + 1);
    sleep_us(RESET_STEP_US);
    if (lines(SS_USB_SERIAL_DTR | SS_USB_SERIAL_RTS) != 1) ss_fail(code + 2);
    if (lines(SS_USB_SERIAL_RTS) != 1) ss_fail(code + 3);
    sleep_us(RESET_STEP_US);
    if (lines(0) != 1) ss_fail(code + 4);
}
/* Direction 0, command 0x08, 36 data bytes 07 07 12 20 and 32 x 0x55,
 * checksum 0. None of those bytes needs escaping. */
static void send_sync(unsigned code, struct sync_timing *timing)
{
    uint8_t frame[46] = {0xc0, 0x00, 0x08, 36, 0, 0, 0, 0, 0, 0x07, 0x07, 0x12, 0x20};
    memset(frame + 13, 0x55, 32);
    frame[45] = 0xc0;
    write_all(frame, sizeof(frame), code, timing);
}
static unsigned sync(unsigned code)
{
    const unsigned before = result.replies;
    for (unsigned i = 0; i < SYNC_TRIES && result.replies == before; ++i) {
        send_sync(code, NULL);
        receive_until(now_us() + SYNC_WAIT_US, 0, NULL);
    }
    if (result.replies == before) ss_fail_value(code + 10, result.received);
    receive_until(now_us() + SYNC_WAIT_US, 0, NULL); /* The loader answers each SYNC up to eight times. */
    return result.replies - before;
}
/* The loader's WRITE_REG (command 0x09: address, value, mask 0xffffffff, delay 0), SLIP-escaped. */
static void write_reg(uint32_t address, uint32_t value, unsigned code)
{
    uint8_t packet[24] = {0x00, 0x09, 16, 0};
    for (unsigned k = 0; k < 4; ++k) {
        packet[8 + k] = (uint8_t)(address >> 8 * k);
        packet[12 + k] = (uint8_t)(value >> 8 * k);
        packet[16 + k] = 0xff;
    }
    uint8_t frame[2 + 2 * sizeof(packet)];
    size_t n = 0;
    frame[n++] = 0xc0;
    for (size_t k = 0; k < sizeof(packet); ++k) {
        if (packet[k] == 0xc0 || packet[k] == 0xdb) { frame[n++] = 0xdb; frame[n++] = packet[k] == 0xc0 ? 0xdc : 0xdd; }
        else frame[n++] = packet[k];
    }
    frame[n++] = 0xc0;
    write_all(frame, n, code, NULL);
}
void usbserial_probe_main(void);
void usbserial_probe_init(void);

/* The main task on core 2 with an 8 KiB stack. */
void usbserial_probe_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}

void usbserial_probe_main(void)
{
    uint64_t size = 0;
    int directory = 0;
    struct sync_timing *timing = !ss_file_stat("/input/timing", &size, &directory) && !directory ? timings : NULL;
    step(2, 3000000);
    identify();
    result.vid = device.vid; result.pid = device.pid; result.first = (uint32_t)device.attachment;
    if (!timing) memcpy(result.serial, device.serial, sizeof(result.serial) - 1);
    step(3, 1000000);
    configure(3);
    step(5, 2000000);
    download_reset(5);
    step(20, 2000000);
    (void)sync(20);
    if (timing) {
        /* The ordinary SYNC drained outstanding replies. Each timed command
         * waits for its own eight replies before submitting the next one. */
        step(22, TIMING_SAMPLES * SYNC_WAIT_US + 1000000);
        for (unsigned i = 0; i < TIMING_SAMPLES; ++i) {
            ss_progress();
            send_sync(22, &timing[i]);
            receive_until(now_us() + SYNC_WAIT_US, 0, &timing[i]);
            if (timing[i].replies != SYNC_REPLIES) ss_fail_value(42, i);
        }
        ss_finish(timing, TIMING_SAMPLES * sizeof(*timing));
    }
    /* Reconnect: arm the chip's RTC watchdog so it resets the whole chip, which takes the USB-Serial/JTAG connection
     * down. Registers from ESP-IDF soc/esp32s3 rtc_cntl_reg.h and hal rwdt_ll.h: WDTWPROTECT 0x600080b0 takes the write
     * key 0x50d83aa1; WDTCONFIG1 0x6000809c is the stage 0 timeout in RTC slow clock cycles (5000, about 37 ms at
     * 136 kHz); WDTCONFIG0 0x60008098: enable (31), stage 0 action 4 = RTC reset (30:28), CPU and system reset lengths
     * 1 (18:16, 15:13), flash boot mode (12), whole-chip reset (8), chip reset width 20 (7:0). The RTC reset clears the
     * watchdog, so the chip resets once; it then boots its flashed program, whose USB-Serial/JTAG port is the same
     * hardware and answers the same DTR/RTS reset. */
    step(21, 2000000);
    write_reg(0x600080b0u, 0x50d83aa1u, 21);
    receive_until(now_us() + 20000, 0, NULL);
    write_reg(0x6000809cu, 5000u, 21);
    receive_until(now_us() + 20000, 0, NULL);
    write_reg(0x60008098u, 0xc0013114u, 21);
    receive_until(now_us() + 20000, 1, NULL); /* The chip may already be resetting. */
    result.flags = (uint16_t)((write_acks > 15 ? 15 : write_acks) << 4);
    step(24, 5000000);
    identify();
    memset(&slip, 0, sizeof(slip));
    result.flags |= 2;
    result.second = (uint32_t)device.attachment;
    /* Data on the new attachment: the same reset into the loader and SYNC. */
    const unsigned replies = result.replies;
    step(25, 1000000);
    configure(25);
    step(30, 2000000);
    download_reset(30);
    step(40, 2000000);
    const unsigned after = sync(40);
    result.replies = (uint16_t)replies;
    result.flags |= (uint16_t)((after > 255 ? 255 : after) << 8);
    ss_finish(&result, sizeof(result));
}
