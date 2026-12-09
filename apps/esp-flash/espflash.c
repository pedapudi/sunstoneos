/* SPDX-License-Identifier: Apache-2.0 */
/* espflash core: device identity, connection, refusal of locked or wrong chips, region checks, writes with derived
 * timeouts, MD5 checks, re-synchronization after a dropped device, and the reset into the firmware. */
#include "espflash.h"
#include "espflash_port.h"
#include "esp_loader_protocol.h"
#include "esp_targets.h"
#include <string.h>

/* esptool's attempts: WRITE_BLOCK_ATTEMPTS (3) per block, done inside esp-serial-flasher with the block's sequence
 * number, and DEFAULT_CONNECT_ATTEMPTS (7) for a connection. A region whose writes fail even after the block retries is
 * rewritten from its start after a re-synchronization, up to REGION_ATTEMPTS times in all: each attempt erases the
 * region again, so a region either completes and passes its MD5 or the call fails with the last error. */
#define CONNECT_ATTEMPTS 7
#define REGION_ATTEMPTS 3
/* SYNC: esptool's SYNC_TIMEOUT (100 ms) per attempt, esp-serial-flasher's default trial count. */
#define SYNC_TIMEOUT_MS 100
#define SYNC_TRIALS 10
#define SECTOR 4096u
#define STUB_BLOCK 0x4000u    /* esptool FLASH_WRITE_SIZE with the stub */
#define ROM_BLOCK 0x400u      /* the ROM loader's FLASH_WRITE_SIZE */
/* The stub inflates into a 32 KiB buffer and erases one 64 KiB flash block ahead of each buffer cycle and one before
 * the first (esptool cmds.py _get_flash_defl_block_timeout). */
#define STUB_INFLATE_BUFFER 0x8000u
#define FLASH_BLOCK 0x10000u

uint32_t espflash_timeout_ms(uint32_t ms_per_mb, uint64_t bytes)
{
    uint64_t ms = (uint64_t)ms_per_mb * bytes / 1000000u;
    if(ms < ESPFLASH_MIN_TIMEOUT_MS) ms = ESPFLASH_MIN_TIMEOUT_MS;
    return ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
}

static uint32_t deflate_block_timeout(uint32_t inflated)
{
    uint64_t erases = (inflated + STUB_INFLATE_BUFFER - 1u) / STUB_INFLATE_BUFFER + 1u;
    return espflash_timeout_ms(ESPFLASH_ERASE_WRITE_MS_PER_MB, inflated + erases * FLASH_BLOCK);
}

static int memory_read(void *context, uint32_t pos, void *buffer, uint32_t bytes)
{
    const struct espflash_memory *m = context;
    if(pos > m->bytes || bytes > m->bytes - pos) return -1;
    memcpy(buffer, m->base + pos, bytes);
    return 0;
}

struct espflash_source espflash_memory_source(struct espflash_memory *memory)
{
    return (struct espflash_source){memory_read, memory};
}

/* "02:00:00:00:00:01" (USB-Serial-JTAG's serial-number string) to bytes; 0 when the string is not a MAC. */
int espflash_serial_mac(const char *text, uint8_t mac[6])
{
    for(int i = 0; i < 6; i++) {
        unsigned v = 0;
        for(int k = 0; k < 2; k++) {
            char c = *text++;
            unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0') : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) :
                         c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16u;
            if(d > 15u) return 0;
            v = v * 16u + d;
        }
        mac[i] = (uint8_t)v;
        if(i < 5 && *text++ != ':') return 0;
    }
    return *text == 0;
}

static int fail(struct espflash *flash, int status, esp_loader_error_t error)
{
    flash->report->drops = flash->port ? flash->port->drops : 0;
    flash->report->cancels = flash->port ? (uint16_t)flash->port->cancels : 0;
    flash->report->status = (uint32_t)status;
    flash->report->loader_error = (uint32_t)error;
    return status;
}

static int bits_odd(uint32_t v)
{
    int odd = 0;
    for(; v; v &= v - 1u) odd ^= 1;
    return odd;
}

/* After the chip answered: refuse a wrong or locked chip, prepare the ROM session and choose the stub. Runs from
 * esp-serial-flasher's stub provider, between chip detection and the stub upload. */
struct provider_state { struct espflash *flash; int status; esp_loader_error_t error; };

static const esp_stub_t *provide(esp_loader_t *loader, target_chip_t chip, void *context)
{
    struct provider_state *s = context;
    struct espflash *flash = s->flash;
    struct espflash_report *report = flash->report;
    const struct espflash_part *part = espflash_part_for_chip(chip);
    report->chip_id = (uint32_t)chip;
    if(flash->target.chip && (!part || strcmp(flash->target.chip, part->name))) { s->status = ESPFLASH_WRONG_CHIP; return NULL; }
    if(!part) { s->status = ESPFLASH_UNSUPPORTED_CHIP; return NULL; }
    memcpy(report->part, part->name, strnlen(part->name, sizeof(report->part) - 1u));
    esp_loader_target_security_info_t info;
    if((s->error = esp_loader_get_security_info(loader, &info)) == ESP_LOADER_SUCCESS) {
        if(info.secure_download_mode_enabled) { s->status = ESPFLASH_SECURE_DOWNLOAD; return NULL; }
        report->revision = info.eco_version;
    }
    uint32_t value = 0;
    if((s->error = esp_loader_read_register(loader, part->secure_boot_reg, &value)) != ESP_LOADER_SUCCESS) return NULL;
    if(value & part->secure_boot_mask) { s->status = ESPFLASH_SECURE_BOOT; return NULL; }
    if((s->error = esp_loader_read_register(loader, part->crypt_cnt_reg, &value)) != ESP_LOADER_SUCCESS) return NULL;
    if(bits_odd(value & part->crypt_cnt_mask)) { s->status = ESPFLASH_FLASH_ENCRYPTED; return NULL; }
    if((s->error = esp_loader_read_mac(loader, report->mac)) != ESP_LOADER_SUCCESS) return NULL;
    if(flash->target.mac && memcmp(flash->target.mac, report->mac, 6)) { s->status = ESPFLASH_WRONG_DEVICE; return NULL; }
    for(size_t i = 0; i < part->after_connect_count; i++) {
        const struct espflash_register_write *w = &part->after_connect[i];
        uint32_t v = w->value;
        if(w->mask != 0xffffffffu) {
            if((s->error = esp_loader_read_register(loader, w->address, &v)) != ESP_LOADER_SUCCESS) return NULL;
            v = (v & ~w->mask) | (w->value & w->mask);
        }
        if((s->error = esp_loader_write_register(loader, w->address, v)) != ESP_LOADER_SUCCESS) return NULL;
    }
    flash->part = part;
    s->status = ESPFLASH_OK;
    return part->stub;
}

static int connect_once(struct espflash *flash)
{
    struct provider_state state = {flash, ESPFLASH_NO_SYNC, ESP_LOADER_SUCCESS};
    esp_loader_connect_args_t args = {.sync_timeout = SYNC_TIMEOUT_MS, .trials = SYNC_TRIALS};
    flash->port->floor_ms = 0;
    esp_loader_error_t e = esp_loader_init_serial(&flash->loader, &flash->port->base);
    if(e == ESP_LOADER_SUCCESS)
        e = esp_loader_connect_with_stub_provider(&flash->loader, &args, provide, &state);
    if(e == ESP_LOADER_SUCCESS) { flash->report->stub = flash->part->stub != NULL; return ESPFLASH_OK; }
    if(state.status != ESPFLASH_OK && state.status != ESPFLASH_NO_SYNC) return fail(flash, state.status, e);
    if(e == ESP_LOADER_ERROR_INVALID_TARGET || e == ESP_LOADER_ERROR_UNSUPPORTED_CHIP)
        return fail(flash, ESPFLASH_UNSUPPORTED_CHIP, e);
    return fail(flash, ESPFLASH_NO_SYNC, state.error != ESP_LOADER_SUCCESS ? state.error : e);
}

/* The flash size comes from the chip's SPI flash ID; esp-serial-flasher reads it and caches it in the loader. */
static int detect_flash(struct espflash *flash)
{
    uint32_t bytes = 0;
    flash->port->floor_ms = ESPFLASH_MIN_TIMEOUT_MS;
    esp_loader_error_t e = esp_loader_flash_detect_size(&flash->loader, &bytes);
    if(e != ESP_LOADER_SUCCESS) return fail(flash, ESPFLASH_UNSUPPORTED_CHIP, e);
    /* Cache it where esp-serial-flasher keeps it: without this its flash_start detects again and, should that read fail,
     * falls back to a 2 MB default instead of failing. */
    flash->loader._target_flash_size = bytes;
    flash->report->flash_bytes = bytes;
    return ESPFLASH_OK;
}

/* One SPI flash command with no address and no data, sent through the chip's SPI1 user-command registers (the
 * target's register table in esp-serial-flasher). The same sequence as esp-serial-flasher's own spi_flash_command,
 * which it keeps static. */
static esp_loader_error_t flash_command(struct espflash *flash, uint8_t opcode)
{
    enum { USR_COMMAND = 1u << 31, CMD_USR = 1u << 18, COMMAND_BITS_SHIFT = 28, POLLS = 10 };
    esp_loader_t *l = &flash->loader;
    const target_registers_t *reg = l->_reg;
    uint32_t usr, usr2, cmd = CMD_USR;
    RETURN_ON_ERROR(esp_loader_read_register(l, reg->usr, &usr));
    RETURN_ON_ERROR(esp_loader_read_register(l, reg->usr2, &usr2));
    RETURN_ON_ERROR(esp_loader_write_register(l, reg->usr, USR_COMMAND));
    RETURN_ON_ERROR(esp_loader_write_register(l, reg->usr2, (7u << COMMAND_BITS_SHIFT) | opcode));
    RETURN_ON_ERROR(esp_loader_write_register(l, reg->w0, 0));
    RETURN_ON_ERROR(esp_loader_write_register(l, reg->cmd, CMD_USR));
    for(unsigned i = 0; i < POLLS && (cmd & CMD_USR); i++) RETURN_ON_ERROR(esp_loader_read_register(l, reg->cmd, &cmd));
    if(cmd & CMD_USR) return ESP_LOADER_ERROR_TIMEOUT;
    RETURN_ON_ERROR(esp_loader_write_register(l, reg->usr, usr));
    return esp_loader_write_register(l, reg->usr2, usr2);
}

/* Return the flash chip to its power-on state with the JEDEC software reset (Reset Enable 0x66, then Reset 0x99).
 * A firmware may leave volatile settings in the flash that the ROM's boot read does not expect: ESP-IDF's high-
 * performance mode with changed dummy cycles (SPI_FLASH_HPM_DC, which mimus uses) makes the ROM read a DIO-mode
 * bootloader wrongly, so a firmware written over it does not boot (board entry 1796809720787368558-bf7a2b8c,
 * "Invalid image block, can't boot"). A chip reset does not reset the flash; esptool sends the same two commands
 * when it attaches the flash (esptool/cmds.py). The flash needs at most tens of microseconds to reset (tRST in
 * common NOR datasheets); waiting 1 ms, as esptool does, covers it. */
static int reset_flash_chip(struct espflash *flash)
{
    esp_loader_error_t e = flash_command(flash, 0x66);
    if(e == ESP_LOADER_SUCCESS) e = flash_command(flash, 0x99);
    if(e != ESP_LOADER_SUCCESS) return fail(flash, ESPFLASH_UNSUPPORTED_CHIP, e);
    flash->port->base.ops->delay_ms(&flash->port->base, 1);
    return ESPFLASH_OK;
}

static int reconnect(struct espflash *flash)
{
    if(flash->port->gone && !espflash_port_attached(flash->port, ESPFLASH_REENUMERATE_MS))
        return fail(flash, ESPFLASH_NO_DEVICE, 0);
    int status = ESPFLASH_NO_SYNC;
    for(int i = 0; i < CONNECT_ATTEMPTS && status == ESPFLASH_NO_SYNC && !flash->port->gone; i++)
        status = connect_once(flash);
    if(flash->port->gone) status = fail(flash, ESPFLASH_NO_DEVICE, 0);
    if(status == ESPFLASH_OK) status = detect_flash(flash);
    if(status == ESPFLASH_OK) status = reset_flash_chip(flash);
    flash->connected = status == ESPFLASH_OK;
    return status;
}

int espflash_connect(struct espflash *flash, struct espflash_port *port, const struct espflash_target *target,
                     struct espflash_report *report)
{
    memset(flash, 0, sizeof(*flash));
    memset(report, 0, sizeof(*report));
    flash->port = port;
    flash->report = report;
    if(target) flash->target = *target;
    uint64_t start = espflash_now_us();
    if(!espflash_port_attached(port, ESPFLASH_REENUMERATE_MS)) return fail(flash, ESPFLASH_NO_DEVICE, 0);
    report->vid = port->device.vid; report->pid = port->device.pid;
    if(!espflash_part_for_usb(port->device.vid, port->device.pid)) return fail(flash, ESPFLASH_NO_DEVICE, 0);
    /* USB-Serial-JTAG reports the chip's MAC as its serial number: refuse another device before resetting it. */
    uint8_t mac[6];
    if(flash->target.mac && espflash_serial_mac(port->device.serial, mac) && memcmp(mac, flash->target.mac, 6))
        return fail(flash, ESPFLASH_WRONG_DEVICE, 0);
    int status = reconnect(flash);
    report->connect_us = espflash_now_us() - start;
    if(status == ESPFLASH_OK) report->status = ESPFLASH_OK;
    return status;
}

/* Every region is checked before the first write, so a bad set writes nothing. */
static int validate(struct espflash *flash, const struct espflash_region *r, size_t count)
{
    uint32_t flash_bytes = flash->report->flash_bytes;
    for(size_t i = 0; i < count; i++) {
        flash->report->failed_region = (uint32_t)i;
        if(!r[i].size || r[i].size % 4u || r[i].offset % SECTOR || !r[i].source.read || !r[i].stored ||
           (r[i].encoding != ESPFLASH_RAW && r[i].encoding != ESPFLASH_ZLIB) ||
           (r[i].encoding == ESPFLASH_RAW && r[i].stored != r[i].size) ||
           (r[i].encoding == ESPFLASH_ZLIB && (!r[i].block || r[i].block > STUB_BLOCK || !r[i].inflate_max)))
            return fail(flash, ESPFLASH_BAD_REGION, 0);
        uint64_t end = (uint64_t)r[i].offset + ((uint64_t)r[i].size + SECTOR - 1u) / SECTOR * SECTOR;
        if(end > flash_bytes) return fail(flash, ESPFLASH_PAST_END, 0);
        for(size_t j = 0; j < count; j++) {
            if(j == i) continue;
            uint64_t other_end = (uint64_t)r[j].offset + ((uint64_t)r[j].size + SECTOR - 1u) / SECTOR * SECTOR;
            if(r[i].offset < other_end && r[j].offset < end) return fail(flash, ESPFLASH_OVERLAP, 0);
        }
    }
    flash->report->failed_region = 0;
    return ESPFLASH_OK;
}

static uint8_t block_buffer[STUB_BLOCK];

static esp_loader_error_t write_raw(struct espflash *flash, const struct espflash_region *r, uint32_t *status)
{
    uint32_t block = flash->report->stub ? STUB_BLOCK : ROM_BLOCK;
    esp_loader_flash_cfg_t cfg = {.offset = r->offset, .image_size = r->size, .block_size = block};
    flash->port->floor_ms = espflash_timeout_ms(ESPFLASH_ERASE_WRITE_MS_PER_MB, r->size);
    RETURN_ON_ERROR(esp_loader_flash_start(&flash->loader, &cfg));
    flash->port->floor_ms = espflash_timeout_ms(ESPFLASH_ERASE_WRITE_MS_PER_MB, block);
    for(uint32_t pos = 0; pos < r->size; pos += block) {
        uint32_t n = r->size - pos < block ? r->size - pos : block;
        if(r->source.read(r->source.context, pos, block_buffer, n)) { *status = ESPFLASH_SOURCE; return ESP_LOADER_ERROR_FAIL; }
        RETURN_ON_ERROR(esp_loader_flash_write(&flash->loader, &cfg, block_buffer, n));
    }
    /* esp_loader_flash_finish checks the MD5 of the bytes sent; the region's MD5 is checked separately by verify(). */
    flash->port->floor_ms = espflash_timeout_ms(ESPFLASH_MD5_MS_PER_MB, r->size);
    cfg.skip_verify = true;
    return esp_loader_flash_finish(&flash->loader, &cfg);
}

static esp_loader_error_t write_zlib(struct espflash *flash, const struct espflash_region *r, uint32_t *status)
{
    esp_loader_flash_deflate_cfg_t cfg = {.offset = r->offset, .image_size = r->size, .compressed_size = r->stored,
                                          .block_size = r->block};
    flash->port->floor_ms = espflash_timeout_ms(ESPFLASH_ERASE_WRITE_MS_PER_MB, r->size);
    RETURN_ON_ERROR(esp_loader_flash_deflate_start(&flash->loader, &cfg));
    flash->port->floor_ms = deflate_block_timeout(r->inflate_max);
    for(uint32_t pos = 0; pos < r->stored; pos += r->block) {
        uint32_t n = r->stored - pos < r->block ? r->stored - pos : r->block;
        if(r->source.read(r->source.context, pos, block_buffer, n)) { *status = ESPFLASH_SOURCE; return ESP_LOADER_ERROR_FAIL; }
        RETURN_ON_ERROR(esp_loader_flash_deflate_write(&flash->loader, &cfg, block_buffer, n));
    }
    /* The end command waits for the stub to finish writing what it has inflated. */
    flash->port->floor_ms = deflate_block_timeout(r->inflate_max);
    return esp_loader_flash_deflate_finish(&flash->loader, &cfg);
}

static esp_loader_error_t verify(struct espflash *flash, const struct espflash_region *r)
{
    static const char hex[] = "0123456789abcdef";
    uint8_t text[33];
    for(int i = 0; i < 16; i++) { text[2 * i] = (uint8_t)hex[r->md5[i] >> 4]; text[2 * i + 1] = (uint8_t)hex[r->md5[i] & 15]; }
    text[32] = 0;
    flash->port->floor_ms = espflash_timeout_ms(ESPFLASH_MD5_MS_PER_MB, r->size);
    return esp_loader_flash_verify_known_md5(&flash->loader, r->offset, r->size, text);
}

int espflash_write(struct espflash *flash, const struct espflash_region *regions, size_t count)
{
    struct espflash_report *report = flash->report;
    if(!flash->connected) return fail(flash, ESPFLASH_STATE, 0);
    int status = validate(flash, regions, count);
    if(status != ESPFLASH_OK) return status;
    report->regions = (uint32_t)count;
    for(size_t i = 0; i < count; i++) {
        const struct espflash_region *r = &regions[i];
        struct espflash_region_report *rr = i < ESPFLASH_MAX_REPORTED_REGIONS ? &report->region[i] : NULL;
        if(rr) { rr->offset = r->offset; rr->size = r->size; }
        report->failed_region = (uint32_t)i;
        esp_loader_error_t e = ESP_LOADER_ERROR_FAIL;
        uint32_t region_status = ESPFLASH_WRITE;
        for(int attempt = 1; attempt <= REGION_ATTEMPTS; attempt++) {
            if(rr) rr->attempts = (uint32_t)attempt;
            if(!flash->connected) {
                report->resyncs++;
                status = reconnect(flash);
                if(status != ESPFLASH_OK) return status;
            }
            uint32_t drops = flash->port->drops;
            uint64_t start = espflash_now_us();
            region_status = ESPFLASH_WRITE;
            e = r->encoding == ESPFLASH_ZLIB ? write_zlib(flash, r, &region_status) : write_raw(flash, r, &region_status);
            uint64_t written = espflash_now_us();
            if(e == ESP_LOADER_SUCCESS) {
                e = verify(flash, r);
                if(e == ESP_LOADER_ERROR_INVALID_MD5) region_status = ESPFLASH_MD5;
            }
            if(rr) { rr->write_us = written - start; rr->verify_us = espflash_now_us() - written; }
            if(e == ESP_LOADER_SUCCESS) { region_status = ESPFLASH_OK; break; }
            /* A wrong MD5 from a device that stayed attached is a result, not a transfer error: report it. */
            if(region_status == ESPFLASH_MD5 && flash->port->drops == drops) break;
            if(region_status == ESPFLASH_SOURCE) break;
            /* Re-synchronize only a device that left the bus; on the same attachment the region starts again from its
             * begin command. */
            if(flash->port->drops != drops || flash->port->gone) flash->connected = 0;
        }
        if(rr) rr->status = region_status;
        if(region_status != ESPFLASH_OK) return fail(flash, (int)region_status, e);
    }
    report->failed_region = 0;
    report->drops = flash->port->drops;
    report->cancels = (uint16_t)flash->port->cancels;
    report->status = ESPFLASH_OK;
    return ESPFLASH_OK;
}

int espflash_run(struct espflash *flash)
{
    if(!flash->port) return fail(flash, ESPFLASH_STATE, 0);
    uint64_t start = espflash_now_us();
    (void)espflash_port_flush(flash->port);
    esp_loader_reset_target(&flash->loader);
    flash->connected = 0;
    /* A chip whose USB serial port is part of the chip may keep its USB connection through this reset (the ESP32-S3's
     * USB-Serial-JTAG does: board entry 1796806484924109101-9476a4b9) or enumerate again; either attachment will do. */
    int back = espflash_port_attached(flash->port, ESPFLASH_REENUMERATE_MS);
    flash->report->reset_us = espflash_now_us() - start;
    flash->report->drops = flash->port->drops;
    flash->report->cancels = (uint16_t)flash->port->cancels;
    return back ? ESPFLASH_OK : fail(flash, ESPFLASH_RESET, 0);
}

/* esp-serial-flasher's SPI and SDIO transports are not built; their initializers are never called. */
const struct esp_loader_protocol_ops_s *esp_loader_get_spi_ops(void) { return NULL; }
const struct esp_loader_protocol_ops_s *esp_loader_get_sdio_ops(void) { return NULL; }
