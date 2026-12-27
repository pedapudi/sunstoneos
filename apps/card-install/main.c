/* card-install: installs files, a boot slot and the monitor package (stage 2) onto the microSD card that stays in a board,
 * from a bench run. The runner's volume carries one input, /input/install, which `apps/os/card.py install` builds from a
 * slot plan (tools/boot-slots.py) and the card's files. The card is not the volume on a bench boot, so the application
 * opens it as a block device (ss_card_open) and writes through the card's write fence (include/a733_storage_fence.h): the
 * FAT32 partition with this application's FAT32 code, and below the partition only the window of the one boot target being
 * written (ss_card_boot_begin).
 *
 * The input is a sequence of records, each a 512-byte header followed by its data padded to whole sectors, little-endian:
 *   0   magic "SSINST03"
 *   8   u32 kind: 1 a slot update or monitor, 2 a file, 4 a pending trial slot, 5 first installation
 *   12  u32 the boot target (SS_CARD_SLOT_A, SS_CARD_SLOT_B, SS_CARD_MONITOR); 0 for a file
 *   16  u64 the data's bytes
 *   kind 1: 24 u64 payload first sector, 32 u64 payload sectors, 40 SHA-256 of the payload, 72 SHA-256 of the payload the
 *           plan found on the card, 104 SHA-256 of the header sector, 136 SHA-256 of the header sector the plan found,
 *           168 u32 largest allocation unit in sectors, 172 SHA-256 of the other slot's header (unused for monitor). Data:
 *           the payload sectors, then the header sector, which lies at the target's header sector (a733_card_header).
 *   kind 2: 24 u32 the path's bytes, 32 SHA-256 of the file, 64 the absolute path on the card's FAT32 partition. Data: the
 *           file.
 *   kind 4: like kind 1, but requires an autonomous fallback. A trial must be the only record.
 *   kind 5: like kind 1, but A generation 1 binds B's original header sector without requiring a previous image.
 * A slot's header is the slot header (docs/boot-slots.md); the monitor's is the first sector of the TOC1 package.
 *
 * The order keeps the board recoverable to FEL at every step (docs/designs/card-boot.md, "Failure modes"):
 * 1. Every record's data is checked against its SHA-256 before the card is touched.
 * 2. Every boot target is read and checked before anything is written: its header must hold what the plan found, the new
 *    header or zeros (a run of this application stopped there), and unless the header is zero its payload what the plan
 *    found or the new payload. A card that changed since the plan is refused whole, as `boot-slots.py apply` refuses it:
 *    the plan chose the standby slot from the card as it was, and writing another slot could overwrite the one that boots.
 *    A target that already holds the new header and payload is left alone, so a stopped run is resumed by running it again.
 * 3. The files are written, each with FWR_O_REPLACE: a reader finds the previous file or the complete new one.
 * 4. The boot targets, in the input's order (the plan's: the slot, then the monitor package). For each: the header sector
 *    is written as zeros and read back, so nothing selects the target while its payload is incomplete; the payload is
 *    written and read back; then the header is written and read back. If that read-back differs, the header is written as
 *    zeros again. An interrupted slot leaves the other slot selected (the loader falls back on a missing or invalid header);
 *    an interrupted monitor package leaves no TOC1 header, and boot0 then hangs or returns, which the gate's watchdog arming
 *    ends in FEL (failure mode F4). The first stage at sector 16, whose gate gives that recovery, is never written here.
 * A run with `--wifi NAME` also installs that network: the runner writes its credential from memory into the bench volume's
 * /sunstone/wifi/network (docs/wifi-credentials.md), and step 3 copies that one file to the same path on the card. It is no
 * record of the input, because the input is kept with the run's evidence.
 * The result reports, per record, what was done and the SHA-256 of what reads back from the card: sizes and digests, never
 * contents. The network's entry has no digest, against which its password could be guessed. apps/card-install/host.py
 * decodes it. */
#include "sunstone_app.h"
#include "a733_card_layout.h"
#include "a733_card_trial.h"
#include "fat32_rw.h"
#include <string.h>

void card_install_main(void);
void card_install_init(void);

#define INPUT "/input/install"
#define SECTOR 512u
#define REGION_BYTES (2u << 20)          /* the flush buffer the controller writes from; ss_memory_acquire's granule */
#define MAX_RECORDS 16u
#define TAG UINT64_C(0x4c4c54534e494453)   /* "SDINSTLL" */

enum { KIND_BOOT = 1, KIND_FILE = 2, KIND_NETWORK = 3, KIND_TRIAL = 4, KIND_PROVISION = 5 };
enum { DONE_EQUAL = 1, DONE_WRITTEN = 2 };
enum { OK = 0, E_INPUT = 1, E_MEMORY = 2, E_OPEN = 3, E_READ = 4, E_CHANGED = 5, E_MOUNT = 6, E_FILE = 7, E_WINDOW = 8,
       E_WRITE = 9, E_MISMATCH = 10, E_UNMOUNT = 11, E_READ_ONLY = 12 };

struct record_result {
    uint32_t kind, target, done, recoveries;   /* recoveries: 1 the header re-zeroed after a bad read-back, 2 that failed too */
    uint64_t bytes, first;                     /* data bytes; a boot target's payload first sector */
    uint8_t sha256[32];                        /* what reads back from the card */
};
struct result {
    uint64_t tag, status, detail, record;      /* record: the index the status concerns */
    uint64_t records, card;                    /* card: ss_card_open's answer */
    uint64_t written_sectors, read_sectors;
    struct record_result each[MAX_RECORDS + 1];   /* the input's records, then the network */
};
const uint32_t ss_result_bytes = sizeof(struct result);
static struct result r;

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static uint64_t round_up(uint64_t n) { return (n + SECTOR - 1) / SECTOR * SECTOR; }

static int fat_mounted;
static struct fwr_volume volume;
static uint8_t network[SS_CARD_NETWORK_BYTES];
static void wipe(void *p, size_t n) { for (volatile uint8_t *b = p; n; --n) *b++ = 0; }
static SS_NORETURN void finish(uint64_t status, uint64_t detail)
{
    wipe(network, sizeof network); /* Also on a refusal before network_install. */
    if (fat_mounted) { (void)fwr_unmount(&volume); fat_mounted = 0; }
    if (!r.status) { r.status = status; r.detail = detail; }
    ss_finish(&r, sizeof r);
}

struct record { const uint8_t *head, *data; };
static struct record records[MAX_RECORDS];
static uint32_t boot_unit;

static int boot_kind(uint32_t kind) { return kind == KIND_BOOT || kind == KIND_TRIAL || kind == KIND_PROVISION; }

/* Split the input into records and check each against its digest and the rules above. */
static unsigned parse(const uint8_t *in, uint64_t bytes)
{
    unsigned n = 0;
    for (uint64_t at = 0; at < bytes; ++n) {
        r.record = n;
        if (n == MAX_RECORDS || bytes - at < SECTOR) finish(E_INPUT, 1);
        const uint8_t *h = in + at;
        const uint64_t size = le64(h + 16);
        if (memcmp(h, "SSINST03", 8) || size > bytes - at - SECTOR || round_up(size) > bytes - at - SECTOR) finish(E_INPUT, 2);
        records[n] = (struct record){h, h + SECTOR};
        uint8_t sha[32];
        const uint32_t kind = le32(h + 8);
        if (boot_kind(kind)) {
            const uint32_t target = le32(h + 12);
            const uint64_t first = le64(h + 24), sectors = le64(h + 32);
            if (target > SS_CARD_MONITOR || !sectors || sectors > UINT32_MAX || size != (sectors + 1) * SECTOR) finish(E_INPUT, 3);
            const uint8_t *header = h + SECTOR + sectors * SECTOR;
            if ((kind != KIND_BOOT && target == SS_CARD_MONITOR) ||
                (kind == KIND_TRIAL && (n || bytes != SECTOR + size)))
                finish(E_INPUT, 9);
            storage_digest_bytes(h + SECTOR, sectors * SECTOR, sha);
            if (memcmp(sha, h + 40, 32)) finish(E_INPUT, 4);
            storage_digest_bytes(header, SECTOR, sha);
            if (memcmp(sha, h + 104, 32)) finish(E_INPUT, 5);
            r.each[n] = (struct record_result){.kind = kind, .target = target, .bytes = size, .first = first};
        } else if (kind == KIND_FILE) {
            const uint32_t path = le32(h + 24);
            if (le32(h + 12) || !path || path > FWR_NAME_MAX || h[64] != '/' || memchr(h + 64, 0, path) || h[64 + path]) finish(E_INPUT, 6);
            storage_digest_bytes(h + SECTOR, size, sha);
            if (memcmp(sha, h + 32, 32)) finish(E_INPUT, 7);
            r.each[n] = (struct record_result){.kind = KIND_FILE, .bytes = size};
        } else finish(E_INPUT, 8);
        at += SECTOR + round_up(size);
        ss_progress();
    }
    r.records = n;
    return n;
}

static struct fwr_device device;
static uint8_t *region;
static int card_read(uint64_t sector, uint32_t count, uint8_t *out)
{
    r.read_sectors += count;
    return device.read(device.context, sector, count, out) == 1;
}
/* Slot extent digests omit the padding in the final sector. */
static void card_digest(uint64_t first, uint64_t bytes, uint8_t out[32])
{
    struct storage_digest d;
    storage_digest_init(&d);
    while (bytes) {
        const size_t n = bytes < REGION_BYTES ? bytes : REGION_BYTES;
        const uint32_t sectors = (n + SECTOR - 1) / SECTOR;
        if (!card_read(first, sectors, region)) finish(E_READ, first);
        (void)storage_digest_add(&d, region, n);
        first += sectors;
        bytes -= n;
        ss_progress();
    }
    storage_digest_end(&d, out);
}

static int slot_header_valid(const struct slot_header *h, unsigned slot, unsigned flags)
{
    uint8_t sha[32];
    storage_digest_bytes(h, offsetof(struct slot_header, sha256), sha);
    return h->magic == SLOT_MAGIC && h->version == SLOT_VERSION && h->slot == slot && h->flags == flags &&
           h->generation && h->inverse_generation == ~h->generation && h->count && h->count <= SLOT_EXTENTS &&
           !memcmp(sha, h->sha256, sizeof sha);
}

static void slot_check(const struct record *record)
{
    const uint8_t *h = record->head;
    const unsigned slot = le32(h + 12), peer = slot ^ 1;
    const unsigned kind = le32(h + 8);
    const unsigned flags = SLOT_FLAG_AUTONOMOUS | (kind == KIND_TRIAL ? SLOT_FLAG_PENDING : 0);
    const uint64_t first = le64(h + 24), sectors = le64(h + 32);
    const struct slot_header *candidate = (const void *)(record->data + sectors * SECTOR);
    if (!slot_header_valid(candidate, slot, flags)) finish(E_INPUT, 10);
    for (unsigned i = 0; i < candidate->count; ++i) {
        const struct slot_extent *e = &candidate->extent[i];
        const uint64_t offset = e->first_sector - first;
        if (offset >= sectors || !e->bytes || e->bytes > (sectors - offset) * SECTOR) finish(E_INPUT, 11);
    }

    struct slot_header fallback;
    uint8_t sha[32];
    const uint32_t at = a733_card_header(boot_unit, peer);
    if (!card_read(at, 1, region)) finish(E_READ, at);
    memcpy(&fallback, region, sizeof fallback);
    storage_digest_bytes(&fallback, sizeof fallback, sha);
    if (memcmp(sha, h + 172, 32)) finish(E_CHANGED, 3);
    if (kind == KIND_PROVISION) {
        if (slot != SS_CARD_SLOT_A || candidate->generation != 1) finish(E_INPUT, 10);
        return;
    }
    /* Normal selection also admits a confirmed slot without the autonomous bit. */
    const unsigned required = kind == KIND_TRIAL ? SLOT_FLAG_AUTONOMOUS : fallback.flags & SLOT_FLAG_AUTONOMOUS;
    if (!slot_header_valid(&fallback, peer, required) ||
        fallback.generation >= candidate->generation) finish(E_CHANGED, 3);
    /* Legacy slots share a payload area. Keep the entire write window,
     * including its alignment gaps, out of every fallback allocation unit. */
    const uint64_t mask = ~(uint64_t)(boot_unit - 1);
    for (unsigned i = 0; i < fallback.count; ++i) {
        const struct slot_extent *e = &fallback.extent[i];
        const uint64_t n = round_up(e->bytes) / SECTOR;
        if (!a733_card_payload_valid(boot_unit, peer, e->first_sector, n) ||
            ((first & mask) < e->first_sector + n && (e->first_sector & mask) < first + sectors))
            finish(E_WINDOW, peer);
        card_digest(e->first_sector, e->bytes, sha);
        if (memcmp(sha, e->sha256, 32)) finish(E_CHANGED, 4);
    }
}

/* Step 2 for one boot target: 1 when the card already holds it, 0 when it must be written; refuses a changed card. */
static int boot_check(unsigned i)
{
    const uint8_t *h = records[i].head;
    static const uint8_t zero_sector[SECTOR];
    uint8_t zeros[32], header[32], payload[32];
    storage_digest_bytes(zero_sector, SECTOR, zeros);
    card_digest(a733_card_header(boot_unit, le32(h + 12)), SECTOR, header);
    const int header_new = !memcmp(header, h + 104, 32), header_zero = !memcmp(header, zeros, 32);
    if (!header_new && !header_zero && memcmp(header, h + 136, 32)) { r.record = i; finish(E_CHANGED, 1); }
    if (r.each[i].target != SS_CARD_MONITOR) slot_check(&records[i]);
    card_digest(le64(h + 24), le64(h + 32) * SECTOR, payload);
    const int payload_new = !memcmp(payload, h + 40, 32);
    if (!header_zero && !payload_new && memcmp(payload, h + 72, 32)) { r.record = i; finish(E_CHANGED, 2); }
    return header_new && payload_new;
}

/* Write count sectors of data (zeros when NULL) at first, in pieces from the flush buffer, through the open window. */
static int boot_write(uint64_t first, uint64_t count, const uint8_t *data)
{
    const uint32_t piece = REGION_BYTES / SECTOR;
    for (uint64_t done = 0; done < count;) {
        const uint32_t n = count - done < piece ? (uint32_t)(count - done) : piece;
        if (data) memcpy(region, data + done * SECTOR, (size_t)n * SECTOR);
        else memset(region, 0, (size_t)n * SECTOR);
        if (!ss_card_boot_write(first + done, n, region)) return 0;
        r.written_sectors += n;
        done += n;
        ss_progress();
    }
    return 1;
}
/* 1 when sectors [first, first + count) read back as data (zeros when NULL). */
static int boot_same(uint64_t first, uint64_t count, const uint8_t *data)
{
    /* Keep comparison reads small to stop promptly at the first mismatch. */
    const uint32_t piece = 256;
    for (uint64_t done = 0; done < count;) {
        const uint32_t n = count - done < piece ? (uint32_t)(count - done) : piece;
        if (!card_read(first + done, n, region)) finish(E_READ, first + done);
        for (size_t k = 0; k < (size_t)n * SECTOR; ++k)
            if (region[k] != (data ? data[done * SECTOR + k] : 0)) return 0;
        done += n;
        ss_progress();
    }
    return 1;
}

/* Step 4 for one boot target. */
static void boot_install(unsigned i)
{
    const uint8_t *h = records[i].head, *payload = records[i].data;
    const unsigned target = le32(h + 12);
    const uint64_t first = le64(h + 24), sectors = le64(h + 32), header = a733_card_header(boot_unit, target);
    const uint8_t *header_data = payload + sectors * SECTOR;
    struct record_result *e = &r.each[i];
    r.record = i;
    if (!ss_card_boot_begin(target, first, sectors)) finish(E_WINDOW, target);
    if (!boot_write(header, 1, NULL)) finish(E_WRITE, header);
    if (!boot_same(header, 1, NULL)) finish(E_MISMATCH, header);
    if (!boot_write(first, sectors, payload)) finish(E_WRITE, first);
    if (!boot_same(first, sectors, payload)) finish(E_MISMATCH, first);    /* the header stays zero */
    if (!boot_write(header, 1, header_data)) finish(E_WRITE, header);
    if (!boot_same(header, 1, header_data)) {
        e->recoveries = boot_write(header, 1, NULL) && boot_same(header, 1, NULL) ? 1 : 2;
        finish(E_MISMATCH, header);
    }
    if (!ss_card_boot_end()) finish(E_WINDOW, 0x100 | target);
    e->done = DONE_WRITTEN;
}

/* Create each directory of path's parent. */
static int parents(const char *path)
{
    char dir[FWR_NAME_MAX + 1];
    for (const char *p = strchr(path + 1, '/'); p; p = strchr(p + 1, '/')) {
        memcpy(dir, path, (size_t)(p - path));
        dir[p - path] = 0;
        const int rc = fwr_mkdir(&volume, dir);
        if (rc && rc != FWR_EXISTS) return rc;
    }
    return FWR_OK;
}
/* The SHA-256 of the file at path as the volume holds it; 0, or a negative status. */
static int file_digest(const char *path, uint64_t size, uint8_t out[32])
{
    struct storage_digest d;
    storage_digest_init(&d);
    struct fwr_cursor cursor = {0};
    for (uint64_t at = 0; at < size;) {
        size_t got = 0;
        const size_t n = size - at < REGION_BYTES ? (size_t)(size - at) : REGION_BYTES;
        const int rc = fwr_read_cursor(&volume, &cursor, path, at, region, n, &got);
        if (rc || got != n) return rc ? rc : FWR_IO;
        (void)storage_digest_add(&d, region, n);
        at += n;
        ss_progress();
    }
    storage_digest_end(&d, out);
    return FWR_OK;
}
/* Replace the file at path with data: 0, or the step that failed (0x100 open, 0x200 write, 0x300 close) and its status. */
static uint64_t file_write(const char *path, const uint8_t *data, uint64_t size)
{
    static struct fwr_file file;
    int rc = parents(path);
    if (rc) return (uint64_t)-rc;
    if ((rc = fwr_open(&volume, &file, path, FWR_O_REPLACE, size, region, REGION_BYTES))) return 0x100 | (uint64_t)-rc;
    for (uint64_t put = 0; put < size;) {
        const size_t k = fwr_write(&file, data + put, size - put);
        put += k;
        int64_t flushed = fwr_service(&file, 0);
        if (flushed >= 0 && !k && !flushed) flushed = fwr_wait(&file);   /* the buffer is full while the card writes it */
        if (flushed < 0) { (void)fwr_close(&file); return 0x200 | (uint64_t)-flushed; }
        ss_progress();
    }
    return (rc = fwr_close(&file)) ? 0x300 | (uint64_t)-rc : 0;
}
/* Step 3 for one file. */
static void file_install(unsigned i)
{
    const uint8_t *h = records[i].head, *data = records[i].data;
    const char *path = (const char *)h + 64;
    const uint64_t size = le64(h + 16);
    struct record_result *e = &r.each[i];
    r.record = i;
    uint64_t have = 0;
    int directory = 0;
    if (fwr_exists(&volume, path, &have, &directory) == FWR_OK && !directory && have == size &&
        file_digest(path, size, e->sha256) == FWR_OK && !memcmp(e->sha256, h + 32, 32)) { e->done = DONE_EQUAL; return; }
    const uint64_t failed = file_write(path, data, size);
    if (failed) finish(E_FILE, failed);
    int rc;
    if ((rc = file_digest(path, size, e->sha256))) finish(E_FILE, 0x400 | (uint64_t)-rc);
    if (memcmp(e->sha256, h + 32, 32)) finish(E_MISMATCH, 0);
    e->done = DONE_WRITTEN;
}

/* Request one extra byte so an equal prefix of a longer file cannot match. */
static int network_matches(uint8_t *back)
{
    size_t got;
    const int rc = fwr_read(&volume, SS_CARD_NETWORK_PATH, 0, back, sizeof network + 1, &got);
    if (rc) return rc == FWR_NOT_FOUND ? 0 : rc;
    return got == sizeof network && !memcmp(back, network, sizeof network);
}

/* Step 3 for the network, as entry i of the result. Every buffer the credential passed through is wiped before the result. */
static void network_install(unsigned i)
{
    uint8_t back[sizeof network + 1];
    r.record = i;
    uint64_t failed = 0;
    int match = network_matches(back);
    const int same = match == 1;
    if (!match) {
        failed = file_write(SS_CARD_NETWORK_PATH, network, sizeof network);
        if (!failed) match = network_matches(back);
    }
    wipe(back, sizeof back);
    wipe(network, sizeof network);
    wipe(region, REGION_BYTES);
    wipe(volume.cfg.cluster_buffer, volume.cfg.cluster_buffer_bytes);
    (void)card_read(0, 1, region);   /* through the SD owner's bounce buffer, as apps/os/storage.c wifi_networks does */
    if (failed) finish(E_FILE, failed);
    if (match < 0) finish(E_FILE, 0x400 | (uint64_t)-match);
    if (!match) finish(E_MISMATCH, 2);
    r.each[i].done = same ? DONE_EQUAL : DONE_WRITTEN;
}

/* Mount the card's FAT32 partition with buffers from the ledger. */
static void mount(void)
{
    struct fwr_config c = {0};
    uint8_t sector[FWR_SECTOR];
    c.device = device;
    int rc = fwr_probe(&device, sector, &c.base, &c.sectors, &c.cluster_buffer_bytes, &c.recovery_bitmap_bytes);
    if (rc) finish(E_MOUNT, (uint64_t)-rc);
    void *cluster, *window, *bitmap;
    if (ss_memory_acquire(c.cluster_buffer_bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &cluster) != SS_MEMORY_OK ||
        ss_memory_acquire(2u * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR, SS_MEMORY_READ | SS_MEMORY_WRITE, &window) != SS_MEMORY_OK ||
        ss_memory_acquire(c.recovery_bitmap_bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &bitmap) != SS_MEMORY_OK) finish(E_MEMORY, 2);
    c.cluster_buffer = cluster; c.fat_window = window; c.recovery_bitmap = bitmap;
    if ((rc = fwr_mount(&volume, &c))) finish(E_MOUNT, 0x100 | (uint64_t)-rc);
    fat_mounted = 1;
}

void card_install_init(void)
{
    ss_main_task(2, 32768, SS_CORE(1));
}

void card_install_main(void)
{
    r.tag = TAG;
    uint64_t bytes = 0;
    int directory = 0;
    if (ss_file_stat(INPUT, &bytes, &directory) || directory || !bytes) finish(E_INPUT, 0x11);
    void *in;
    if (ss_memory_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &in) != SS_MEMORY_OK) finish(E_MEMORY, 0);
    const int fd = ss_file_open(INPUT, SS_FILE_READ);
    if (fd < 0) finish(E_INPUT, 0x12);
    for (uint64_t at = 0; at < bytes;) {
        const long got = ss_file_read(fd, at, (uint8_t *)in + at, bytes - at < REGION_BYTES ? (size_t)(bytes - at) : REGION_BYTES);
        if (got <= 0) finish(E_INPUT, 0x13);
        at += (uint64_t)got;
        ss_progress();
    }
    (void)ss_file_close(fd);
    const unsigned n = parse(in, bytes);
    const int has_network = ss_card_network(network);
    if (has_network && r.each[0].kind == KIND_TRIAL) finish(E_INPUT, 9);
    if (has_network < 0) finish(E_INPUT, 0x100 | (uint64_t)-has_network);
    if (has_network) r.each[n] = (struct record_result){.kind = KIND_NETWORK, .bytes = sizeof network};
    r.records = n + (unsigned)has_network;

    void *flush;
    if (ss_memory_acquire(REGION_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE, &flush) != SS_MEMORY_OK) finish(E_MEMORY, 1);
    region = flush;
    const int card = ss_card_open(region, REGION_BYTES, &device);
    r.card = (uint64_t)(int64_t)card;
    if (card < 0) finish(E_OPEN, (uint64_t)-card);
    if (card != 2) finish(E_READ_ONLY, 0);

    boot_unit = ss_card_boot_unit();
    int monitor = 0, has_slot = 0;
    for (unsigned i = 0; i < n; ++i)
        if (boot_kind(r.each[i].kind)) {
            const uint8_t *h = records[i].head;
            r.record = i;
            if (le32(h + 168) != boot_unit ||
                !a733_card_payload_valid(boot_unit, r.each[i].target, r.each[i].first, le64(h + 32)))
                finish(E_WINDOW, r.each[i].target);
            if (r.each[i].target == SS_CARD_MONITOR) {
                if (monitor) finish(E_INPUT, 9);
                /* TOC1 contains one monitor at byte 1024. Its first sector
                 * is the second payload sector after the TOC1 header. */
                if (boot_unit == A733_CARD_WIDE_UNIT &&
                    (r.each[i].first != a733_card_header(boot_unit, SS_CARD_MONITOR) + 1 ||
                     le64(h + 32) < 2 || memcmp(records[i].data + SECTOR + 0x108, "SSAU0001", 8)))
                    finish(E_WINDOW, SS_CARD_MONITOR);
                monitor = 1;
            } else {
                /* A second slot write would invalidate the first one's verified fallback. */
                if (has_slot || monitor) finish(E_INPUT, 9);
                has_slot = 1;
            }
            if (boot_check(i)) r.each[i].done = DONE_EQUAL;
        }
    if (has_slot && !monitor && boot_unit == A733_CARD_WIDE_UNIT) {
        /* A slot-only plan relies on the loader still on the card. */
        const uint32_t sector = a733_card_header(boot_unit, SS_CARD_MONITOR) + 2;
        if (!card_read(sector, 1, region)) finish(E_READ, sector);
        if (memcmp(region + 0x108, "SSAU0001", 8)) finish(E_WINDOW, SS_CARD_MONITOR);
    }
    int files = has_network;
    for (unsigned i = 0; i < n; ++i) files |= r.each[i].kind == KIND_FILE;
    if (files) {
        mount();
        for (unsigned i = 0; i < n; ++i) if (r.each[i].kind == KIND_FILE) file_install(i);
        if (has_network) network_install(n);
        const int rc = fwr_unmount(&volume);
        fat_mounted = 0;
        if (rc) finish(E_UNMOUNT, (uint64_t)-rc);
    }
    for (unsigned i = 0; i < n; ++i)
        if (boot_kind(r.each[i].kind) && !r.each[i].done) boot_install(i);
    for (unsigned i = 0; i < n; ++i)
        if (boot_kind(r.each[i].kind)) {
            const uint8_t *h = records[i].head;
            card_digest(le64(h + 24), le64(h + 32) * SECTOR, r.each[i].sha256);
            if (memcmp(r.each[i].sha256, h + 40, 32)) { r.record = i; finish(E_MISMATCH, 1); }
        }
    r.record = 0;
    finish(OK, 0);
}
