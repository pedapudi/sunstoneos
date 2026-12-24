/* SPDX-License-Identifier: Apache-2.0 */
/* Host model for checks/esp-flash.py: the SunstoneOS USB serial calls the esp-flash application uses, and behind them an
 * ESP32-S3 on USB-Serial-JTAG: its ROM loader, the flasher stub once loaded, 8 MB of SPI NOR flash and a firmware that
 * answers console lines. Time is virtual; waits advance it to the next event.
 *
 * What the model takes from references, and how sure it is of each:
 *   - Packet formats: esp-serial-flasher 2.1.0 private_include/protocol.h and esptool 5.4 loader.py. Responses carry
 *     four status bytes from the ROM (status, error, two reserved) and two from the stub (esptool check_command).
 *     SYNC is answered eight times (protocol_uart.c reads eight). The stub announces itself with "OHAI".
 *   - GET_SECURITY_INFO: 20 data bytes (flags, crypt count, key purposes, chip ID, ECO version), chip ID 9 for the S3.
 *   - eFuse read words: the MAC at 0x60007044/48, secure boot at 0x60007038 bit 20, SPI_BOOT_CRYPT_CNT at 0x60007034
 *     bits 18-20 (esptool targets/esp32s3.py).
 *   - USB-Serial-JTAG reset: the model resets the chip when the lines enter DTR=0 RTS=1 and selects download mode when
 *     the state before had DTR=1. The USB connection stays up through that reset, as on the ESP32-S3 (board entry
 *     1796806484924109101-9476a4b9: the DTR/RTS reset kept attachment 1; only an RTC watchdog reset enumerated again);
 *     bytes not yet read are lost. A power loss or an unplug takes the connection down. That reproduces the two
 *     sequences esptool and esp-serial-flasher send (download: DTR, DTR+RTS, RTS, none; run: RTS, none); it is not a
 *     full description of the peripheral.
 *   - Re-enumeration after a reset takes 300 ms of virtual time; flash erase 150 ms per 64 KiB and program 0.7 ms per
 *     256 B (typical SPI NOR datasheet values); USB moves 1 byte per microsecond. Only their order against the
 *     flasher's timeouts matters, and the timeouts are 3 s and more.
 *   - Back-pressure: the device takes no USB data while it is still processing a command (busy_until): a write then
 *     waits, as the host's transfer is NAKed, and its bytes reach the device only when the transfer completes. A write
 *     cancelled before that delivers the bytes taken so far (ss_usb_serial_write_cancel, result 2).
 *   - Flash state a firmware leaves behind (mutant "hpm-dc"): ESP-IDF's high-performance mode with changed dummy cycles
 *     survives a chip reset, and the ROM then fails to load a DIO-mode bootloader ("Invalid image block, can't boot",
 *     board entry 1796809720787368558-bf7a2b8c). The JEDEC software reset (0x66 then 0x99 through the SPI1 user
 *     command) clears it, as the ESP-IDF bootloader option BOOTLOADER_FLASH_DC_AWARE describes. Which commands the ROM
 *     reads with is not modelled; only that the flash must be reset before the firmware runs.
 *   - Duplicate data packets: the stub applies a data packet only when its sequence number is the next one and
 *     answers an error otherwise. The real stub's handling of a repeated sequence number is not modelled. */
#include "sunstone_app.h"
#include "sunstone_storage.h"
void esp_flash_main(void);    /* apps/esp-flash/main.c */
#include "md5_hash.h"
#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#define FLASH_BYTES (8u << 20)
#define FLASH_ID 0x174020u          /* RDID bytes: manufacturer 0x20, type 0x40, capacity 0x17 = 8 MB */
#define REENUMERATE_US 300000u
#define CHUNK 4096u
enum mode { ABSENT, ROM, STUB, FIRMWARE, RESETTING };
#define BOOT_US 50000u              /* from the reset to the ROM or firmware answering */

static struct {
    /* scenario */
    const char *mutant;
    uint32_t chip_id, security_flags, secure_boot_word, crypt_word;
    uint8_t mac[6];
    long drop_after, corrupt_block, bad_checksum_block;
    int drop_forever;
    /* state */
    uint64_t now, ready_at[4096];
    enum mode mode;
    int attached, disconnected, lines;
    uint64_t attachment, attach_at, reset_at, other;
    uint64_t watchdog_at; int watchdog_armed;
    /* mutant "hpm-dc": the running firmware left the flash in high-performance mode with changed dummy cycles, so the
     * ROM reads a DIO bootloader wrongly until the flash takes a software reset (0x66 then 0x99). */
    int flash_dc; uint8_t last_opcode;   /* mutant "watchdog": the firmware's RTC watchdog resets the chip */
    enum mode reset_to;
    uint8_t *flash;
    uint8_t in[0x8000]; size_t in_len; int in_escape, in_frame;
    struct { uint8_t data[CHUNK]; size_t bytes; uint64_t at, attachment; } rx[4096];
    unsigned rx_head, rx_tail;
    int rx_leased;
    uint64_t tx_seq, tx_done_at, tx_start, cfg_seq, busy_until; int tx_busy, tx_failed, tx_cancelled, cfg_result;
    uint8_t tx_data[CHUNK]; size_t tx_bytes, tx_actual; long stall_block; uint64_t stall_us;
    /* flash operations */
    uint32_t op_offset, op_size, op_block, op_written, op_expected_seq; int op_kind; z_stream z; int z_open;
    long data_bytes_since_attach, data_packets;
    uint32_t regs[64]; uint32_t reg_addr[64]; unsigned reg_count;
    /* observations */
    unsigned flash_resets;
    unsigned efuse_writes, resets, download_resets, flash_begins, retries_same_seq, stubs, attaches, wrong_seq, cancels;
    uint32_t last_seq; int last_seq_valid;
    char console_line[256]; size_t console_len;
} m;

static jmp_buf finished;
static uint8_t result[1 << 16];
static size_t result_bytes;
static uint32_t fail_detail;
/* The run's /input/package. */
static const uint8_t *package_bytes;
static size_t package_size;

/* ---- device output ---- */
static void emit_raw(const uint8_t *data, size_t n, uint64_t at)
{
    while(n) {
        unsigned i = m.rx_tail % 4096u;
        if(m.rx_tail - m.rx_head >= 4096u) { fprintf(stderr, "model: receive queue full\n"); exit(3); }
        size_t take = n < CHUNK ? n : CHUNK;
        memcpy(m.rx[i].data, data, take);
        m.rx[i].bytes = take; m.rx[i].at = at; m.rx[i].attachment = m.attachment;
        m.rx_tail++; data += take; n -= take;
    }
}

static void emit_slip(const uint8_t *data, size_t n, uint64_t at)
{
    uint8_t out[2 * 512 + 2]; size_t k = 0;
    out[k++] = 0xc0;
    for(size_t i = 0; i < n; i++) {
        if(data[i] == 0xc0) { out[k++] = 0xdb; out[k++] = 0xdc; }
        else if(data[i] == 0xdb) { out[k++] = 0xdb; out[k++] = 0xdd; }
        else out[k++] = data[i];
    }
    out[k++] = 0xc0;
    emit_raw(out, k, at);
}

static void respond(uint8_t cmd, uint32_t value, const uint8_t *data, size_t n, int failed, uint8_t error, uint64_t at)
{
    uint8_t p[512]; size_t status = m.mode == STUB ? 2u : 4u;
    p[0] = 1; p[1] = cmd;
    uint16_t size = (uint16_t)(n + status);
    memcpy(p + 2, &size, 2); memcpy(p + 4, &value, 4);
    if(n)memcpy(p + 8, data, n);
    memset(p + 8 + n, 0, status);
    p[8 + n] = (uint8_t)failed; p[9 + n] = error;
    emit_slip(p, 8 + n + status, at);
}

/* ---- attach and reset ---- */
static void detach(void)
{
    if(!m.attached) return;
    m.attached = 0; m.disconnected = 1;
    m.rx_head = m.rx_tail; m.rx_leased = 0;
    if(m.tx_busy) m.tx_failed = 1;
    m.in_len = 0; m.in_frame = 0; m.in_escape = 0;
    if(m.z_open) { inflateEnd(&m.z); m.z_open = 0; }
    m.op_kind = 0;
}

static void boot(enum mode mode, uint64_t delay)
{
    detach();
    m.mode = mode;
    m.attach_at = m.now + delay; m.busy_until = 0;
    m.data_bytes_since_attach = 0;
    m.console_len = 0;   /* a booting firmware starts with an empty console line */
}

static void service_attach(void)
{
    if(m.watchdog_at && m.now >= m.watchdog_at) {
        /* An RTC watchdog reset resets the USB-Serial-JTAG with the chip: the device leaves the bus and enumerates again
         * (board entry 1796806484924109101-9476a4b9), here after 300 ms, running the firmware once more. */
        m.watchdog_at = 0;
        boot(FIRMWARE, 300000u);
    }
    if(m.mode == RESETTING && m.now >= m.reset_at) {
        m.mode = m.reset_to;
        if(m.mode == FIRMWARE && m.watchdog_armed) { m.watchdog_armed = 0; m.watchdog_at = m.now + 1000000u; }
        static const char rom[] = "ESP-ROM:esp32s3-20210327\nwaiting for download\n";
        static const char app[] = "ESP-ROM:esp32s3-20210327\nmodel firmware booted\n";
        static const char invalid[] = "ESP-ROM:esp32s3-20210327\nInvalid image block, can't boot.\n";
        if(m.other && m.mode == FIRMWARE) {
            emit_raw((const uint8_t *)"other ESP", 9, m.now);
            m.rx[(m.rx_tail - 1u) % 4096u].attachment = m.other;
        }
        if(m.mode == ROM) emit_raw((const uint8_t *)rom, sizeof(rom) - 1, m.now);
        else if(m.flash_dc) emit_raw((const uint8_t *)invalid, sizeof(invalid) - 1, m.now + 20000);
        else emit_raw((const uint8_t *)app, sizeof(app) - 1, m.now + 20000);
    }
    if(!m.attached && m.mode != ABSENT && m.attach_at && m.now >= m.attach_at) {
        m.attached = 1; m.disconnected = 0; m.attachment++; m.attaches++; m.attach_at = 0; m.lines = 0;
        if(m.mode == FIRMWARE) {
            static const char banner[] = "ESP-ROM:esp32s3\nmodel firmware booted\n";
            emit_raw((const uint8_t *)banner, sizeof(banner) - 1, m.now + 20000);
        }
    }
}

/* ---- flash ---- */
static uint64_t program_us(uint64_t bytes) { return bytes * 700u / 256u; }

static void flash_store(uint32_t at, const uint8_t *data, uint32_t n)
{
    memcpy(m.flash + at, data, n);
}

static uint64_t erase(uint32_t offset, uint32_t size)
{
    uint32_t start = offset & ~4095u, end = (offset + size + 4095u) & ~4095u;
    if(end > FLASH_BYTES) end = FLASH_BYTES;
    memset(m.flash + start, 0xff, end - start);
    return (uint64_t)(end - start) * 150000u / 65536u;
}

static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static uint32_t reg_read(uint32_t address)
{
    switch(address) {
    case 0x40001000u: return 9u;                         /* chip magic (S3) */
    case 0x60007044u: return (uint32_t)m.mac[2] << 24 | (uint32_t)m.mac[3] << 16 | (uint32_t)m.mac[4] << 8 | m.mac[5];
    case 0x60007048u: return (uint32_t)m.mac[0] << 8 | m.mac[1];
    case 0x60007038u: return m.secure_boot_word;
    case 0x60007034u: return m.crypt_word;
    case 0x60002000u: return 0;                          /* SPI CMD: the user command has completed */
    case 0x60002058u: return FLASH_ID;                   /* SPI W0 after RDID */
    default: break;
    }
    for(unsigned i = 0; i < m.reg_count; i++) if(m.reg_addr[i] == address) return m.regs[i];
    return 0;
}

static void reg_write(uint32_t address, uint32_t value)
{
    if(address >= 0x60007000u && address < 0x60008000u) m.efuse_writes++;
    if(address == 0x60002000u && (value & (1u << 18))) {   /* SPI CMD: run the user command whose opcode is in USR2 */
        uint8_t opcode = (uint8_t)reg_read(0x60002020u);
        if(opcode == 0x99 && m.last_opcode == 0x66) { m.flash_resets++; m.flash_dc = 0; }
        m.last_opcode = opcode;
    }
    for(unsigned i = 0; i < m.reg_count; i++) if(m.reg_addr[i] == address) { m.regs[i] = value; return; }
    if(m.reg_count < 64) { m.reg_addr[m.reg_count] = address; m.regs[m.reg_count++] = value; }
}

static int data_checksum_ok(const uint8_t *data, uint32_t n, uint32_t checksum)
{
    uint8_t c = 0xef;
    for(uint32_t i = 0; i < n; i++) c ^= data[i];
    return c == (uint8_t)checksum;
}

/* One data packet; returns the virtual time it takes, or sets *error. */
static uint64_t data_packet(uint8_t cmd, const uint8_t *body, size_t n, uint32_t checksum, int *failed, uint8_t *error)
{
    uint32_t size = get32(body), seq = get32(body + 4);
    const uint8_t *data = body + 16;
    if(n < 16 || size > n - 16) { *failed = 1; *error = 0xc0; return 0; }
    if(!data_checksum_ok(data, size, checksum)) { *failed = 1; *error = m.mode == STUB ? 0xc1 : 0x07; return 0; }
    if(m.last_seq_valid && seq == m.last_seq) m.retries_same_seq++;
    m.last_seq = seq; m.last_seq_valid = 1;
    if(cmd == 0x07) return size;    /* MEM_DATA: RAM, not modelled further */
    if(seq != m.op_expected_seq) { m.wrong_seq++; *failed = 1; *error = 0xc6; return 0; }
    m.data_packets++;
    if(m.bad_checksum_block >= 0 && m.data_packets == m.bad_checksum_block + 1) {
        m.bad_checksum_block = -1; m.data_packets--;   /* corrupted in transit: the stub rejects it, nothing applied */
        *failed = 1; *error = 0xc1; return 0;
    }
    m.op_expected_seq++;
    m.data_bytes_since_attach += size;
    uint64_t cost = 0;
    if(cmd == 0x03) {
        uint32_t at = m.op_offset + seq * m.op_block;
        if(at + size > m.op_offset + m.op_size + m.op_block || at + size > FLASH_BYTES) { *failed = 1; *error = 0xc9; return 0; }
        uint8_t copy[0x4000]; memcpy(copy, data, size);
        if(m.corrupt_block >= 0 && m.data_packets == m.corrupt_block + 1) copy[size / 2] ^= 0x5a;
        flash_store(at, copy, size);
        cost = program_us(size);
    } else {
        uint8_t out[0x8000];
        m.z.next_in = (Bytef *)(uintptr_t)data; m.z.avail_in = size;
        do {
            m.z.next_out = out; m.z.avail_out = sizeof(out);
            int r = inflate(&m.z, Z_NO_FLUSH);
            if(r != Z_OK && r != Z_STREAM_END && r != Z_BUF_ERROR) { *failed = 1; *error = 0xc7; return 0; }
            uint32_t got = (uint32_t)(sizeof(out) - m.z.avail_out);
            if(m.op_written + got > m.op_size) { *failed = 1; *error = 0xc9; return 0; }
            if(got && m.corrupt_block >= 0 && m.data_packets == m.corrupt_block + 1) { out[got / 2] ^= 0x5a; m.corrupt_block = -1; }
            flash_store(m.op_offset + m.op_written, out, got);
            m.op_written += got; cost += program_us(got);
        } while(m.z.avail_in || !m.z.avail_out);
    }
    if(m.drop_after >= 0 && m.data_bytes_since_attach >= m.drop_after) {
        m.drop_after = -1;
        /* Another ESP takes the next attachment number while the target is away. */
        if(!m.drop_forever) m.other = ++m.attachment;
        boot(m.drop_forever ? ABSENT : FIRMWARE, 500000u);   /* power returns after 500 ms, DTR low: firmware */
    }
    return cost;
}

static void command(const uint8_t *p, size_t n)
{
    if(n < 8 || p[0] != 0) return;
    uint8_t cmd = p[1]; uint16_t size; memcpy(&size, p + 2, 2);
    uint32_t checksum = get32(p + 4);
    const uint8_t *body = p + 8;
    size_t body_n = n - 8;
    uint64_t at = m.now + n;   /* 1 us per byte over USB */
    uint32_t value = 0; uint8_t data[64]; size_t data_n = 0; int failed = 0; uint8_t error = 0;
    switch(cmd) {
    case 0x08:   /* SYNC */
        if(m.mode != ROM && m.mode != STUB) return;
        for(int i = 0; i < 8; i++) respond(cmd, 0, NULL, 0, 0, 0, at + (uint64_t)i * 100u);
        return;
    case 0x0a: value = reg_read(get32(body)); break;
    case 0x09: reg_write(get32(body), get32(body + 4)); break;
    case 0x14:
        if(m.mode != ROM) { failed = 1; error = 0x05; break; }
        memset(data, 0, 20);
        memcpy(data, &m.security_flags, 4);
        data[4] = (uint8_t)((m.crypt_word >> 18) & 7u);
        memcpy(data + 12, &m.chip_id, 4);
        data_n = 20;
        break;
    case 0x05: m.op_expected_seq = 0; break;                          /* MEM_BEGIN */
    case 0x07: (void)data_packet(cmd, body, body_n, checksum, &failed, &error); break;
    case 0x06:                                                         /* MEM_END: run the stub */
        respond(cmd, 0, NULL, 0, 0, 0, at);
        m.mode = STUB; m.stubs++; m.last_seq_valid = 0;
        emit_slip((const uint8_t *)"OHAI", 4, at + 1000u);
        return;
    case 0x0d: case 0x0b: break;                                       /* SPI_ATTACH, SPI_SET_PARAMS */
    case 0x02: case 0x10: {                                            /* FLASH_BEGIN, FLASH_DEFL_BEGIN */
        m.flash_begins++;
        m.op_kind = cmd; m.op_size = get32(body); m.op_block = get32(body + 8); m.op_offset = get32(body + 12);
        m.op_written = 0; m.op_expected_seq = 0; m.last_seq_valid = 0;
        if(m.op_offset + m.op_size > FLASH_BYTES) { failed = 1; error = 0x05; break; }
        at += erase(m.op_offset, m.op_size);
        if(cmd == 0x10) {
            if(m.z_open) inflateEnd(&m.z);
            memset(&m.z, 0, sizeof(m.z)); inflateInit(&m.z); m.z_open = 1;
        }
        break;
    }
    case 0x03: case 0x11:
        if(m.op_kind != (cmd == 0x03 ? 0x02 : 0x10)) { failed = 1; error = 0xc6; break; }
        at += data_packet(cmd, body, body_n, checksum, &failed, &error);
        if(!m.attached) return;   /* the device dropped while writing */
        break;
    case 0x04: case 0x12:
        if(m.z_open) { inflateEnd(&m.z); m.z_open = 0; }
        m.op_kind = 0;
        break;
    case 0x13: {                                                       /* SPI_FLASH_MD5 */
        uint32_t addr = get32(body), len = get32(body + 4);
        if(addr + len > FLASH_BYTES) { failed = 1; error = 0x05; break; }
        struct MD5Context c; uint8_t d[16];
        MD5Init(&c); MD5Update(&c, m.flash + addr, len); MD5Final(d, &c);
        at += (uint64_t)len / 64u;
        if(m.mode == STUB) { memcpy(data, d, 16); data_n = 16; }
        else { for(int i = 0; i < 16; i++) sprintf((char *)data + 2 * i, "%02x", d[i]); data_n = 32; }
        break;
    }
    default: failed = 1; error = 0x05; break;
    }
    (void)size;
    if(at > m.busy_until) m.busy_until = at;
    /* The stall comes after the stall_block'th data packet of the region at 0xd0000 (random data: about 6 s per block). */
    if(m.stall_block >= 0 && (cmd == 0x03 || cmd == 0x11) && !failed && m.op_offset == 0xd0000u &&
       m.op_expected_seq == (uint32_t)m.stall_block + 1u) { m.busy_until = at + m.stall_us; m.stall_block = -1; }
    respond(cmd, value, data, data_n, failed, error, at);
}

static void device_input(const uint8_t *data, size_t n)
{
    if(m.mode == RESETTING) return;   /* nothing runs to read it */
    if(m.mode == FIRMWARE) {
        for(size_t i = 0; i < n; i++) {
            if(data[i] == '\n') {
                char reply[300];
                int k = snprintf(reply, sizeof(reply), "OK %.*s\n", (int)m.console_len, m.console_line);
                emit_raw((const uint8_t *)reply, (size_t)k, m.now + 2000u);
                m.console_len = 0;
            } else if(m.console_len < sizeof(m.console_line)) m.console_line[m.console_len++] = (char)data[i];
        }
        return;
    }
    for(size_t i = 0; i < n && m.attached; i++) {
        uint8_t b = data[i];
        if(b == 0xc0) {
            if(m.in_frame && m.in_len) command(m.in, m.in_len);
            m.in_frame = 1; m.in_len = 0; m.in_escape = 0;
            continue;
        }
        if(!m.in_frame) continue;
        if(m.in_escape) { b = b == 0xdc ? 0xc0 : 0xdb; m.in_escape = 0; }
        else if(b == 0xdb) { m.in_escape = 1; continue; }
        if(m.in_len < sizeof(m.in)) m.in[m.in_len++] = b;
    }
}

/* A reset that keeps the USB connection: the chip stops answering, unread bytes are lost, and after BOOT_US the ROM
 * loader or the firmware runs. */
static void reset_in_place(enum mode to)
{
    m.rx_tail = m.rx_head + (unsigned)m.rx_leased;
    m.in_len = 0; m.in_frame = 0; m.in_escape = 0; m.console_len = 0;
    if(m.z_open) { inflateEnd(&m.z); m.z_open = 0; }
    m.op_kind = 0; m.last_seq_valid = 0;
    m.mode = RESETTING; m.reset_to = to; m.reset_at = m.now + BOOT_US; m.busy_until = 0;
}

static void set_lines(unsigned lines)
{
    unsigned before = (unsigned)m.lines;
    m.lines = (int)lines;
    if(lines == SS_USB_SERIAL_RTS && before != SS_USB_SERIAL_RTS) {
        m.resets++;
        int download = (before & SS_USB_SERIAL_DTR) != 0;
        if(download) m.download_resets++;
        reset_in_place(download ? ROM : FIRMWARE);
    }
}

/* ---- SunstoneOS calls ---- */
uint64_t ss_counter_ticks(void) { return m.now * 24u; }

/* Class notifications are edges: a wait ends at the next event after it began, not at one already pending. */
static uint64_t next_event(void)
{
    uint64_t next = UINT64_MAX;
    if(!m.attached && m.attach_at && m.mode != ABSENT && m.attach_at > m.now) next = m.attach_at;
    for(unsigned i = m.rx_head; m.attached && i != m.rx_tail; i++)
        if(m.rx[i % 4096u].at > m.now) { if(m.rx[i % 4096u].at < next) next = m.rx[i % 4096u].at; break; }
    if(m.tx_busy && m.tx_done_at > m.now && m.tx_done_at < next) next = m.tx_done_at;
    if(m.mode == RESETTING && m.reset_at > m.now && m.reset_at < next) next = m.reset_at;
    if(m.watchdog_at > m.now && m.watchdog_at < next) next = m.watchdog_at;
    return next;
}

static void service_tx(void);
static void advance(uint64_t until)
{
    uint64_t next = next_event();
    m.now = next < until ? next : until;
    if(m.now > 4000000000ull) { fprintf(stderr, "model: virtual time past 4000 s\n"); exit(4); }
    service_attach();
    service_tx();
}

void ss_wait_until(uint64_t absolute_us) { if(absolute_us > m.now) advance(absolute_us); service_attach(); }
void ss_usb_wait(uint32_t wait_us) { advance(m.now + wait_us); }
void ss_progress(void) {}

/* The storage service with the one input file, /input/package. */
static const char package_path[] = "/input/package";
int ss_file_stat(const char *path, uint64_t *size, int *directory)
{
    if(strcmp(path, package_path)) return -ENOENT;
    *size = package_size; *directory = 0;
    return 0;
}
int ss_file_open(const char *path, unsigned flags) { return strcmp(path, package_path) ? -ENOENT : flags == SS_FILE_READ ? 3 : -EACCES; }
long ss_file_read(int fd, uint64_t offset, void *data, size_t bytes)
{
    if(fd != 3) return -EBADF;
    if(offset >= package_size) return 0;
    if(bytes > package_size - offset) bytes = (size_t)(package_size - offset);
    memcpy(data, package_bytes + offset, bytes);
    return (long)bytes;
}
int ss_file_close(int fd) { return fd == 3 ? 0 : -EBADF; }
static void *package_memory;
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base)
{
    (void)access;
    if(package_memory || !(package_memory = malloc(bytes ? bytes : 1))) return SS_MEMORY_FAILED;
    *base = package_memory;
    return SS_MEMORY_OK;
}
int ss_main_task(unsigned priority, uint32_t stack_bytes, uint32_t affinity) { (void)priority; (void)stack_bytes; (void)affinity; return 0; }
int ss_progress_window(uint64_t window_us) { (void)window_us; return 0; }

static int target_identity(struct ss_usb_serial_identity *id)
{
    memset(id, 0, sizeof(*id));
    id->attachment = m.attachment; id->vid = 0x303a; id->pid = 0x1001;
    snprintf(id->serial, sizeof(id->serial), "%02X:%02X:%02X:%02X:%02X:%02X", m.mac[0], m.mac[1], m.mac[2], m.mac[3],
             m.mac[4], m.mac[5]);
    return 1;
}

int ss_usb_serial_next(uint64_t after, struct ss_usb_serial_identity *id)
{
    service_attach();
    if(after < m.other) {
        *id = (struct ss_usb_serial_identity){.attachment = m.other, .vid = 0x303a, .pid = 0x1001,
                                             .serial = "02:00:00:00:00:02"};
        return 1;
    }
    if(!m.attached || after >= m.attachment) return SS_USB_NO_DEVICE;
    return target_identity(id);
}

int ss_usb_serial_identity(struct ss_usb_serial_identity *id)
{
    service_attach();
    if(m.other && m.attached) return -1;
    return ss_usb_serial_next(0, id);
}

int ss_usb_serial_acquire(struct ss_usb_serial_buffer *b)
{
    service_attach();
    if(!m.attached) return m.disconnected && !m.other ? -1 : 0;
    if(m.rx_leased) { fprintf(stderr, "model: second lease\n"); exit(3); }
    if(m.rx_head == m.rx_tail || m.rx[m.rx_head % 4096u].at > m.now) return 0;
    unsigned i = m.rx_head % 4096u;
    b->attachment = m.rx[i].attachment;
    b->token = m.rx_head + 1u; b->sequence = m.rx_head; b->data = m.rx[i].data; b->bytes = m.rx[i].bytes;
    m.rx_leased = 1;
    return 1;
}

int ss_usb_serial_release(uint64_t token)
{
    if(!m.rx_leased || token != m.rx_head + 1u) return -1;
    m.rx_leased = 0; m.rx_head++;
    return 1;
}

int ss_usb_serial_write_to(uint64_t attachment, uint64_t sequence, const void *data, size_t bytes)
{
    service_attach();
    if(!m.attached || attachment != m.attachment || !bytes || bytes > CHUNK || sequence <= m.tx_seq) return -1;
    if(m.tx_busy) return 0;
    m.tx_seq = sequence; m.tx_busy = 1; m.tx_failed = 0; m.tx_cancelled = 0; m.tx_actual = 0;
    memcpy(m.tx_data, data, bytes); m.tx_bytes = bytes;
    m.tx_start = m.busy_until > m.now ? m.busy_until : m.now;
    m.tx_done_at = m.tx_start + bytes;
    return 1;
}

/* The device takes a write's bytes when its transfer completes (service_tx, from every advance of time). */
static void service_tx(void)
{
    if(m.tx_busy && !m.tx_failed && !m.tx_cancelled && m.tx_actual < m.tx_bytes && m.now >= m.tx_done_at) {
        m.tx_actual = m.tx_bytes;
        device_input(m.tx_data, m.tx_bytes);
    }
}

int ss_usb_serial_write_result(uint64_t sequence, size_t *actual)
{
    if(!m.tx_busy || sequence != m.tx_seq) return -1;
    service_tx();
    if(m.tx_failed) { m.tx_busy = 0; return -1; }
    if(m.tx_cancelled) { m.tx_busy = 0; *actual = m.tx_actual; return 2; }
    if(m.tx_actual < m.tx_bytes) return 0;
    m.tx_busy = 0; *actual = m.tx_actual;
    return 1;
}

int ss_usb_serial_write_cancel(uint64_t sequence)
{
    if(!m.tx_busy || sequence != m.tx_seq) return -1;
    service_tx();
    if(m.tx_actual == m.tx_bytes || m.tx_failed || m.tx_cancelled) return 1;   /* finished first: its own result */
    size_t taken = m.now > m.tx_start ? (size_t)(m.now - m.tx_start) : 0;
    if(taken > m.tx_bytes) taken = m.tx_bytes;
    taken &= ~(size_t)63;                       /* whole 64-byte full-speed packets */
    m.tx_cancelled = 1; m.tx_actual = taken; m.cancels++;
    if(taken) device_input(m.tx_data, taken);
    return 1;
}

int ss_usb_serial_config_cancel(uint64_t sequence) { return sequence == m.cfg_seq ? 1 : -1; }

int ss_usb_serial_control_on(uint64_t attachment, uint64_t sequence, unsigned lines)
{
    service_attach();
    if(!m.attached || attachment != m.attachment) return -1;
    m.cfg_seq = sequence; m.cfg_result = 1;
    set_lines(lines);
    return 1;
}

int ss_usb_serial_config_result(uint64_t sequence) { return sequence == m.cfg_seq ? m.cfg_result : -1; }

void ss_finish(const void *data, size_t bytes)
{
    memcpy(result, data, bytes < sizeof(result) ? bytes : sizeof(result));
    result_bytes = bytes;
    longjmp(finished, 1);
}
void ss_fail(uint32_t detail) { fail_detail = detail; longjmp(finished, 2); }
void ss_fail_value(uint32_t detail, uint32_t value) { (void)value; ss_fail(detail); }

/* ---- driver ---- */
static uint8_t *read_file(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if(!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(*n ? *n : 1);
    if(fread(p, 1, *n, f) != *n) exit(2);
    fclose(f);
    return p;
}

static int run(const char *package_path, const char *out_path)
{
    size_t n; uint8_t *package = read_file(package_path, &n);
    package_bytes = package; package_size = n;
    int how = setjmp(finished);
    if(!how) esp_flash_main();
    FILE *f = fopen(out_path, "wb");
    if(how == 1) fwrite(result, 1, result_bytes, f);
    fclose(f);
    free(package);
    free(package_memory); package_memory = NULL;
    return how == 1 ? 0 : (int)fail_detail;
}

static void observations(const char *path)
{
    FILE *f = fopen(path, "w");
    fprintf(f, "{\"efuse_writes\": %u, \"resets\": %u, \"download_resets\": %u, \"flash_begins\": %u, "
               "\"flash_resets\": %u, \"retries_same_seq\": %u, \"stubs\": %u, \"attaches\": %u, "
               "\"wrong_seq\": %u, \"cancels\": %u, \"now_us\": %llu}\n",
            m.efuse_writes, m.resets, m.download_resets, m.flash_begins, m.flash_resets, m.retries_same_seq, m.stubs,
            m.attaches, m.wrong_seq, m.cancels, (unsigned long long)m.now);
    fclose(f);
}

static void dump_flash(const char *path)
{
    FILE *f = fopen(path, "wb");
    fwrite(m.flash, 1, FLASH_BYTES, f);
    fclose(f);
}

/* usage: esp-flash-model MUTANT OUTDIR PACKAGE [PACKAGE2] */
int main(int argc, char **argv)
{
    if(argc < 4) { fprintf(stderr, "usage: %s MUTANT OUTDIR PACKAGE [RERUN-PACKAGE]\n", argv[0]); return 2; }
    m.mutant = argv[1];
    m.flash = malloc(FLASH_BYTES);
    srand(1);
    for(uint32_t i = 0; i < FLASH_BYTES; i++) m.flash[i] = (uint8_t)rand();
    memcpy(m.mac, (const uint8_t[]){0x02, 0x00, 0x00, 0x00, 0x00, 0x01}   /* a locally administered placeholder */, 6);
    m.chip_id = 9; m.drop_after = -1; m.corrupt_block = -1; m.bad_checksum_block = -1; m.stall_block = -1;
    if(!strcmp(m.mutant, "wrong-chip")) m.chip_id = 5;                       /* ESP32-C3 */
    if(!strcmp(m.mutant, "secure-boot")) m.secure_boot_word = 1u << 20;
    if(!strcmp(m.mutant, "encrypted")) m.crypt_word = 1u << 18;
    if(!strcmp(m.mutant, "secure-download")) m.security_flags = 1u << 2;
    if(!strcmp(m.mutant, "corrupt-block")) m.corrupt_block = 3;
    if(!strcmp(m.mutant, "bad-checksum")) m.bad_checksum_block = 5;
    if(!strcmp(m.mutant, "drop")) m.drop_after = 300000;
    /* The stub stops taking data for 10 s after the third data packet of the 0xd0000 region: longer than one block's
     * timeout there (about 6 s), shorter than three. */
    if(!strcmp(m.mutant, "stall")) { m.stall_block = 2; m.stall_us = 10000000u; }
    if(!strcmp(m.mutant, "unplug")) { m.drop_after = 300000; m.drop_forever = 1; }
    /* The new firmware hangs and its watchdog resets the chip 1 s after the reset into it (the bootloader's RTC
     * watchdog does this to a firmware that stops in its startup). */
    if(!strcmp(m.mutant, "watchdog")) m.watchdog_armed = 1;
    if(!strcmp(m.mutant, "hpm-dc")) m.flash_dc = 1;
    /* The device is running its firmware and attached when the run starts. */
    m.mode = FIRMWARE; m.attach_at = 1; m.now = 0;
    service_attach(); advance(1);
    char path[4096];
    snprintf(path, sizeof(path), "%s/result.bin", argv[2]);
    int status = run(argv[3], path);
    if(argc > 4) {
        /* The rerun: the device is plugged back in, running whatever the interrupted write left in flash. */
        boot(FIRMWARE, 100000u);
        m.drop_after = -1; m.drop_forever = 0;
        m.rx_head = m.rx_tail;
        m.tx_seq = 0; m.tx_busy = 0; m.cfg_seq = 0;   /* a new run starts the USB service's sequence numbers again */
        advance(m.now + 200000u);
        snprintf(path, sizeof(path), "%s/result-rerun.bin", argv[2]);
        status |= run(argv[4], path);
    }
    snprintf(path, sizeof(path), "%s/observations.json", argv[2]);
    observations(path);
    snprintf(path, sizeof(path), "%s/flash.bin", argv[2]);
    dump_flash(path);
    return status;
}
