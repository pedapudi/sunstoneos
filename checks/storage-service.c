/* The storage service (apps/os/storage.c) with its real worker, FAT32 volume and the host FreeRTOS scheduler. The only
 * device here is the fixture's disk image: on a card boot behind a stub SD0 owner, on a bench boot loaded into memory
 * as the runner's volume. The SD0 owner, the boot record and the Wi-Fi card list are stubs that record what the service
 * asks of them. */
#include "host_rtos.h"
#include "sunstone_notify.h"
#include "os-task.h"
#include "os-services.h"
#include "storage.h"
#include "device-boot.h"
#include "ssh_identity.h"
#include "volume.h"
#include "ssh_internal.h"
#include "sd-file-region.h"
#include "sunstone_storage.h"
#include "sunstone_board_name.h"
#include "os-boot.h"
#include "wifi-card.h"
#include "os-locale.h"
#include "owner-memory.h"
#include "quiesce.h"
#include "sd_hw.h"
#include "../apps/os/board.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *disk;
static uint64_t sectors;
enum { FILE_SLOTS = 9, FLUSH_BYTES = 8192 };
static unsigned writes, written_sectors, reads, behind_writes;
static bool flight, fail_read, stopping;
/* grant: the card's fence is bound (the card volume is writable); bench: the boot is a bench boot, whose volume is the
 * image in memory. */
static int grant, bench;
static uint8_t *ram_volume;
static const char *host_key, *public_key;
static size_t owner_bytes;
static void *interrupt_open;
static const struct os_file_ops *ops;

static void cancel_open(void *ticket) { ops->cancel(ops->ctx, ticket); }

static int disk_read(void *ctx, uint64_t sector, uint32_t count, uint8_t *out)
{
    assert(!ctx && sector <= sectors && count <= sectors - sector);
    ++reads;
    if (fail_read) { assert(stopping); fail_read = false; return 0; }
    assert(!fseek(disk, (long)(sector * FWR_SECTOR), SEEK_SET));
    return fread(out, FWR_SECTOR, count, disk) == count;
}
/* FAT 1's first sector, which holds the volume's clean flag (FAT[1] bit 27, byte 7 bit 3), and the writes that turned it
 * to dirty and to clean. */
static uint64_t flag_sector = UINT64_MAX;
static unsigned to_dirty, to_clean;
static int dirty_disk_read(void *ctx, uint64_t sector, uint32_t count, uint8_t *out)
{
    if (!disk_read(ctx, sector, count, out)) return 0;
    if (flag_sector >= sector && flag_sector - sector < count)
        out[(flag_sector - sector) * FWR_SECTOR + 7] &= (uint8_t)~0x08u;
    return 1;
}

static void read_only_mount(void)
{
    struct fwr_volume volume;
    struct fwr_config config = {.device = {.read = disk_read, .sectors = sectors}};
    uint8_t sector[FWR_SECTOR], window[2 * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR];
    assert(fwr_probe(&config.device, sector, &config.base, &config.sectors, &config.cluster_buffer_bytes,
                     &config.recovery_bitmap_bytes) == FWR_OK);
    config.cluster_buffer = malloc(config.cluster_buffer_bytes);
    config.fat_window = window;
    config.recovery_bitmap = malloc(config.recovery_bitmap_bytes);
    assert(config.cluster_buffer && config.recovery_bitmap);
    memset(config.recovery_bitmap, 0xa5, config.recovery_bitmap_bytes);
    assert(fwr_mount(&volume, &config) == FWR_OK);
    assert(fwr_mkdir(&volume, "/refused") == FWR_REFUSED);
    assert(fwr_unmount(&volume) == FWR_OK);
    config.device.read = dirty_disk_read;
    assert(fwr_mount(&volume, &config) == FWR_NEEDS_RECOVERY);
    assert(!volume.wear.recoveries && !writes);
    for (size_t i = 0; i < config.recovery_bitmap_bytes; ++i) assert(config.recovery_bitmap[i] == 0xa5);
    free(config.recovery_bitmap);
    free(config.cluster_buffer);
}

static bool volume_clean(void)
{
    uint8_t s[FWR_SECTOR];
    assert(!fseek(disk, (long)(flag_sector * FWR_SECTOR), SEEK_SET) && fread(s, FWR_SECTOR, 1, disk) == 1);
    return s[7] & 0x08;
}
static int disk_write(void *ctx, uint64_t sector, uint32_t count, const uint8_t *in)
{
    assert(!ctx && grant && sector <= sectors && count <= sectors - sector);
    ++writes;
    written_sectors += count;
    if (flag_sector >= sector && flag_sector - sector < count) {
        const bool was = volume_clean(), now = in[(flag_sector - sector) * FWR_SECTOR + 7] & 0x08;
        to_dirty += was && !now; to_clean += !was && now;
    }
    assert(!fseek(disk, (long)(sector * FWR_SECTOR), SEEK_SET));
    return fwrite(in, FWR_SECTOR, count, disk) == count;
}

/* A file's write-behind, from the writer's own heap buffer: the real SD owner copies each piece into its DMA buffer
 * (apps/os/large_sd.c hw_write_piece). */
static int disk_start(void *ctx, uint64_t sector, uint32_t count, const uint8_t *data, uint32_t token)
{
    (void)token;
    assert(!flight);
    ++behind_writes;
    assert(disk_write(ctx, sector, count, data));
    flight = true;
    return 1;
}

static int disk_status(void *ctx, int wait)
{
    (void)ctx; (void)wait;
    assert(flight);
    flight = false;
    return 1;
}

/* --- the boot record and the SD0 owner --------------------------------------------------------------------------- */
static struct os_boot boot_record;
const struct os_boot *os_boot(void) { return &boot_record; }
/* The bench volume (apps/os/large.c os_volume_memory): the image the runner placed in DRAM. */
void *os_volume_memory(uint64_t *bytes)
{
    assert(bench);
    *bytes = sectors * FWR_SECTOR;
    return ram_volume;
}
/* The card's open (apps/os/sd_owner.c): the owner binds the fence when the card's partition table allows, which grant
 * models. A bench boot never opens the card. */
static unsigned card_opens;
int os_sd_card_open(void) { assert(!bench && !card_opens++); return 1; }
int os_sd_file_device(struct fwr_device *d)
{
    assert(!bench && card_opens == 1);
    *d = (struct fwr_device){.read=disk_read, .write=grant ? disk_write : NULL,
                             .write_start=grant ? disk_start : NULL, .write_status=grant ? disk_status : NULL,
                             .sectors=sectors, .au_sectors=8, .max_write_sectors=8};
    return 1;
}
int os_sd_file_writable(void) { assert(!bench); return grant; }

/* --- the application -------------------------------------------------------------------------------------------- */
static TaskHandle_t main_task;
static int main_waiting;
TaskHandle_t os_application_main_task(void) { return main_task; }
int os_application_wake_task_locked(TaskHandle_t task)
{
    assert(task && task == main_task);
    if (!main_waiting) return 0;
    xTaskNotifyGiveIndexed(task, SS_NOTIFY_DEADLINE);
    return 1;
}
int os_application_wait_overdue(int (*ready)(void *), void *context) { abort(); }
int os_application_wait_ready(uint64_t until, int (*ready)(void *), void *context)
{
    assert(until == UINT64_MAX && main_task == xTaskGetCurrentTaskHandle());
    taskENTER_CRITICAL();
    main_waiting = !ready(context);
    taskEXIT_CRITICAL();
    if (main_waiting) assert(ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE, pdTRUE, portMAX_DELAY));
    main_waiting = 0;
    return 1;
}

/* --- the radio's Wi-Fi list (apps/os/wifi_card.c) -------------------------------------------------------------- */
struct board_application board;
static int wifi_state;   /* 0 not wanted, 1 loading, 2 loaded */
static unsigned wifi_records;
static char wifi_names[4][OS_WIFI_NAME_BYTES];
int os_wifi_card_begin(void) { wifi_state = 1; return 1; }
int os_wifi_card_loading(void) { return wifi_state == 1; }
int os_wifi_name_valid(const char *name) { return strlen(name) < OS_WIFI_NAME_BYTES && strcmp(name, "BAD"); }
int os_wifi_card_load(const char *name, const uint8_t record[OS_WIFI_CARD_BYTES])
{
    assert(wifi_state == 1 && wifi_records < 4);
    for (unsigned i = 0; i < OS_WIFI_CARD_BYTES; ++i) assert(record[i] == (uint8_t)(i ^ (unsigned char)name[0]));
    strcpy(wifi_names[wifi_records++], name);
    return 1;
}
void os_wifi_card_loaded(void) { assert(wifi_state == 1); wifi_state = 2; }
/* The locale file the startup pass handed over. */
static unsigned locale_loads;
static size_t locale_bytes;
static uint8_t locale_file[8];
void os_locale_load(const uint8_t *file, size_t bytes)
{
    ++locale_loads;
    locale_bytes = bytes;
    memcpy(locale_file, file, bytes < sizeof locale_file ? bytes : sizeof locale_file);
}
/* The last-join file the startup pass handed over, and how many times it did. */
static unsigned join_loads;
static size_t join_bytes;
static uint8_t join_file[OS_LAST_JOIN_BYTES];
void os_last_join_load(const uint8_t file[OS_LAST_JOIN_BYTES], size_t bytes)
{
    ++join_loads;
    join_bytes = bytes;
    memcpy(join_file, file, bytes < sizeof join_file ? bytes : sizeof join_file);
}

/* --- memory and tasks ------------------------------------------------------------------------------------------ */
struct extent_header { _Alignas(64) size_t bytes; };
void *os_owner_memory(uint64_t bytes, uint64_t align, unsigned attributes)
{
    assert(bytes && !align && attributes == OS_MEMORY_CACHED);
    struct extent_header *h = aligned_alloc(64, (sizeof *h + bytes + 63u) & ~(size_t)63u);
    assert(h);
    h->bytes = bytes;
    owner_bytes += bytes;
    if (interrupt_open) {
        /* Cancel a directory open while its cursor is being allocated. */
        void *ticket = interrupt_open;
        interrupt_open = NULL;
        host_run_now(cancel_open, ticket);
    }
    return memset(h + 1, 0, bytes);
}
/* The deadline clock, which dates the startup pass's settlement (os_storage_settled_us). */
uint64_t sunstone_deadline_now_us(void) { return host_time_us(); }
int os_owner_private_memory_release(void *memory)
{
    struct extent_header *h = (struct extent_header *)memory - 1;
    assert(owner_bytes >= h->bytes);
    owner_bytes -= h->bytes;
    free(h);
    return 1;
}

static unsigned starts, disabled, ignored;
void os_device_tasks_start(unsigned flags)
{
    assert(!starts && !os_storage_settled() && wifi_state == 1);
    ++starts;
    disabled = flags;
}

/* The boot milestones of a mount (apps/os/storage.c): "volume probed" once the boot sector is read, then "volume
 * mounted" once the volume is mounted, never on a failed mount. */
static unsigned card_probed, card_mounted;
void os_log_milestone(const char *event)
{
    if (!strcmp(event, "boot.txt ignored")) { ++ignored; return; }
    if (!strcmp(event, "volume probed")) { assert(card_probed == card_mounted); ++card_probed; return; }
    assert(!strcmp(event, "volume mounted") && card_probed == card_mounted + 1);
    ++card_mounted;
}

void *os_guarded_task_stack(uint32_t words)
{
    static StackType_t stack[64u * 1024u / sizeof(StackType_t)];
    assert(words <= sizeof stack / sizeof *stack);
    return stack;
}

TaskHandle_t os_task_create_static_affinity_set(const void *space, TaskFunction_t entry, const char *name,
        uint32_t words, void *arg, UBaseType_t priority, StackType_t *stack, StaticTask_t *tcb, UBaseType_t affinity)
{
    assert(!space && stack && words && affinity == 1 && !strcmp(name, "storage"));
    return host_task_create(name, entry, arg, priority);
}

/* --- SSH's use of the worker (apps/os/ssh.c) ------------------------------------------------------------------- */
static int login_run(struct os_volume *f, void *context)
{
    (void)context;
    uint8_t *keys;
    size_t n;
    assert(ssh_files_login_keys(f, &keys, &n) && n > 12 && !memcmp(keys, "ssh-ed25519 ", 12));
    f->release(NULL, keys, n);
    return 1;
}
struct identity_request { uint8_t *seed; bool writable; };
static int identity_run(struct os_volume *f, void *context)
{
    struct identity_request *r = context;
    return ssh_files_identity(f, r->seed, r->writable);
}

/* The stop routine's storage step (apps/os/cpu-return.c steps it from the supervisor), the service's one retirement:
 * asked without waiting, with a bound derived from the writes left. */
int os_stop_requested(void) { return stopping; }
int os_stop_resident(void) { return stopping; }
static void stop_retire(bool failed)
{
    stopping = true;
    enum os_quiesce_result r;
    while ((r = os_quiesce_step_to(NULL, OS_QUIESCE_QUEUES, NULL)) == OS_QUIESCE_PENDING) {
        assert(os_quiesce_class_bound(OS_QUIESCE_QUEUES, 0) >= 2u * OS_SD_WRITE_US);
        (void)ulTaskNotifyTake(pdTRUE, 1);
    }
    assert(os_storage_mounted() == -ENODEV && r == (failed ? OS_QUIESCE_FAULT : OS_QUIESCE_DONE));
    assert(os_quiesce_faulted() == (failed ? 1u << OS_QUIESCE_STORAGE_SERVICE : 0));
}

/* One writer reserves all space. The newer handle closes first, so its buffered byte cannot reach the card. */
static int reserve_free(struct os_volume *v, void *unused)
{
    struct fwr_volume *volume = v->volume->volume;
    return fwr_preallocate(volume->files, (uint64_t)volume->free_clusters * volume->csize);
}

static void shutdown_error(void *mode)
{
    assert(os_storage_start() && os_storage_mounted() == 2);
    const bool reported = !strcmp(mode, "reported");
    void *ticket = NULL;
    if (!strcmp(mode, "unmount")) {
        fail_read = true;   /* The final checkpoint reads FSInfo. */
    } else {
        assert(ss_file_open("/held", SS_FILE_WRITE | SS_FILE_CREATE | SS_FILE_TRUNCATE) >= 0);
        assert(!os_storage_exclusive(reserve_free, NULL));
        int fd = ss_file_open("/pending", SS_FILE_WRITE | SS_FILE_CREATE);
        assert(fd >= 0 && ss_file_write(fd, 0, "x", 1) == 1);
        if (reported) assert(ss_file_close(fd) == -ENOSPC);
        if (!strcmp(mode, "queued")) {
            /* The caller stops in WORK. Its close completes before QUEUES, with the reply still unclaimed. */
            ops = os_storage_file_queue();
            struct os_file_request close = {.op = OS_FILE_CLOSE, .fd = fd};
            assert(!ops->submit(ops->ctx, &close, &ticket));
            stopping = true;
            assert(ulTaskNotifyTake(pdTRUE, portMAX_DELAY));
        }
    }
    stop_retire(!reported);
    if (ticket) {
        long result;
        assert(ops->poll(ops->ctx, ticket, NULL, &result) && result == -ENOSPC);
    }
    assert(!fail_read && !os_storage_clean() && !owner_bytes);
}

static long finish(void *ticket, struct os_file_request *out)
{
    long result;
    while (!ops->poll(ops->ctx, ticket, out, &result))
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return result;
}

static void transfer_pair(const struct os_file_system *f)
{
    static uint8_t bytes[SSH_MIN_PAYLOAD_BYTES];
    int fd = f->open(f->ctx, "/pair.bin", SS_FILE_WRITE|SS_FILE_CREATE|SS_FILE_TRUNCATE);
    assert(fd >= 0);
    const size_t baseline = owner_bytes;
    for (size_t i = 0; i < sizeof bytes; ++i) bytes[i] = (uint8_t)i;
    struct os_file_request r = {.op=OS_FILE_WRITE,.fd=fd,.offset=UINT64_MAX,.data=bytes,.bytes=sizeof bytes};
    void *first, *second;
    assert(!ops->submit(ops->ctx, &r, &first));
    assert(!ops->submit(ops->ctx, &r, &second));
    assert(owner_bytes - baseline >= 2 * sizeof bytes);
    memset(bytes, 0, sizeof bytes);
    ops->cancel(ops->ctx, second);
    assert(finish(first, NULL) == sizeof bytes);
    assert(!f->close(f->ctx, fd));   /* the canceled write precedes this close */
    assert(owner_bytes == baseline);

    fd = f->open(f->ctx, "/pair.bin", SS_FILE_READ);
    assert(fd >= 0);
    r = (struct os_file_request){.op=OS_FILE_READ,.fd=fd,.offset=0,.bytes=sizeof bytes};
    assert(!ops->submit(ops->ctx, &r, &first));
    assert(!ops->submit(ops->ctx, &r, &second));
    assert(owner_bytes - baseline >= 2 * sizeof bytes);
    r.data = bytes;
    assert(finish(first, &r) == sizeof bytes);
    for (size_t i = 0; i < sizeof bytes; ++i) assert(bytes[i] == (uint8_t)i);
    vTaskDelay(1);                   /* cancel the second read after it completed */
    ops->cancel(ops->ctx, second);
    assert(owner_bytes == baseline);
    assert(f->read(f->ctx, fd, sizeof bytes, bytes, sizeof bytes) == 0);
    assert(!f->close(f->ctx, fd));
    assert(!f->remove(f->ctx, "/pair.bin"));
}

/* Provision the test volume through the same writer before reading it as card identity. */
/* A replacement takes the original's name only through its caller's close. */
static int replacement(const char *body)
{
    struct os_file_request r = {.op=OS_FILE_OPEN,.path="/kept.bin.part-0",.path2="/kept.bin",
                                 .flags=SS_FILE_WRITE|SS_FILE_CREATE|SS_FILE_EXCLUSIVE};
    void *ticket;
    assert(!ops->submit(ops->ctx, &r, &ticket));
    if (!body) { ops->cancel(ops->ctx, ticket); return -1; }
    const int fd = (int)finish(ticket, NULL);
    assert(fd >= 0);
    r = (struct os_file_request){.op=OS_FILE_WRITE,.fd=fd,.offset=UINT64_MAX,.data=(void *)body,.bytes=strlen(body)};
    assert(!ops->submit(ops->ctx, &r, &ticket) && finish(ticket, NULL) == (long)strlen(body));
    return fd;
}
static void kept_is(const struct os_file_system *f, const char *body)
{
    char bytes[16];
    struct os_file_stat st;
    const int fd = f->open(f->ctx, "/kept.bin", SS_FILE_READ);
    assert(fd >= 0 && f->read(f->ctx, fd, 0, bytes, sizeof bytes) == (long)strlen(body));
    assert(!memcmp(bytes, body, strlen(body)) && !f->close(f->ctx, fd));
    assert(f->stat(f->ctx, "/kept.bin.part-0", &st) == -ENOENT);
}
static void replacements(const struct os_file_system *f)
{
    struct os_file_request r = {.op=OS_FILE_CLOSE,.fd=replacement("first")};
    void *ticket;
    assert(!ops->submit(ops->ctx, &r, &ticket) && !finish(ticket, NULL));
    kept_is(f, "first");
    ops->abandon(ops->ctx, replacement("second"), false);
    kept_is(f, "first");
    (void)replacement(NULL);          /* canceled before or while it opens */
    vTaskDelay(1);
    kept_is(f, "first");
    r.fd = replacement("third");
    assert(!ops->submit(ops->ctx, &r, &ticket));
    ops->cancel(ops->ctx, ticket);    /* its caller closed it: it still takes the name */
    kept_is(f, "third");
    /* Another's file of that name is refused and stays. */
    int fd = f->open(f->ctx, "/kept.bin.part-0", SS_FILE_WRITE|SS_FILE_CREATE);
    assert(fd >= 0 && !f->close(f->ctx, fd));
    r = (struct os_file_request){.op=OS_FILE_OPEN,.path="/kept.bin.part-0",.path2="/kept.bin",
                                  .flags=SS_FILE_WRITE|SS_FILE_CREATE|SS_FILE_EXCLUSIVE};
    assert(!ops->submit(ops->ctx, &r, &ticket) && finish(ticket, NULL) == -EEXIST);
    assert(!f->remove(f->ctx, "/kept.bin.part-0"));
    assert(!f->remove(f->ctx, "/kept.bin"));
}

static void import_file(const struct os_file_system *f, const char *path, const char *source)
{
    FILE *in = fopen(source, "rb");
    assert(in && !fseek(in, 0, SEEK_END));
    long size = ftell(in);
    assert(size > 0 && !fseek(in, 0, SEEK_SET));
    uint8_t *data = malloc((size_t)size);
    assert(data && fread(data, 1, (size_t)size, in) == (size_t)size && !fclose(in));
    int fd = f->open(f->ctx, path, SS_FILE_WRITE|SS_FILE_CREATE|SS_FILE_TRUNCATE);
    assert(fd >= 0);
    assert(f->write(f->ctx, fd, UINT64_MAX, data, (size_t)size) == size && !f->close(f->ctx, fd));
    free(data);
}

/* Every writer opens with nothing declared, each with its own buffer: nine writers, a reader beside eight of them, and
 * a closed writer's descriptor reused. Each writer's full allocation units go to the card behind it. */
static void writer_capacity(const struct os_file_system *f)
{
    char names[FILE_SLOTS][24];
    int fds[FILE_SLOTS];
    unsigned flags = SS_FILE_WRITE | SS_FILE_CREATE | SS_FILE_TRUNCATE;
    static const uint8_t data[FLUSH_BYTES];
    for (unsigned i = 0; i < FILE_SLOTS; ++i) {
        snprintf(names[i], sizeof names[i], "/slot%u.bin", i);
        const unsigned before = behind_writes;
        fds[i] = f->open(f->ctx, names[i], flags);
        assert(fds[i] >= 0 && f->write(f->ctx, fds[i], 0, data, sizeof data) == sizeof data);
        assert(bench || behind_writes > before);
    }
    size_t hole = FILE_SLOTS / 2;
    assert(!f->close(f->ctx, fds[hole]));
    const int reader = f->open(f->ctx, names[hole], SS_FILE_READ);
    assert(reader >= 0 && !f->close(f->ctx, reader));
    const unsigned before = behind_writes;
    assert(f->open(f->ctx, names[hole], flags) == fds[hole]);
    assert(f->write(f->ctx, fds[hole], 0, data, sizeof data) == sizeof data && (bench || behind_writes > before));
    for (unsigned i = 0; i < FILE_SLOTS; ++i) {
        assert(!f->close(f->ctx, fds[i]));
        assert(!f->remove(f->ctx, names[i]));
    }
}

static void login_with_many_readers(const struct os_file_system *f, const char *path)
{
    /* The caller holds one file and one directory; more readers open beside them. Identity reads through a private
     * FAT cursor of its own. */
    int fds[FILE_SLOTS - 1];
    for (unsigned i = 0; i < FILE_SLOTS - 1; ++i) {
        fds[i] = f->open(f->ctx, path, SS_FILE_READ);
        assert(fds[i] >= 0);
    }
    assert(os_storage_exclusive(login_run, NULL) == 1);
    for (unsigned i = 0; i < FILE_SLOTS - 1; ++i) assert(!f->close(f->ctx, fds[i]));
}

/* The application's interface (include/sunstone_storage.h): a counter file written, read back and renamed over. */
static void application_files(void)
{
    struct ss_volume_space before, space;
    const unsigned initial_reads = reads, initial_writes = writes;
    assert(ss_storage_space(NULL) == -EINVAL && !ss_storage_space(&before));
    /* The USB and SSH df command uses the asynchronous queue for this same snapshot. */
    struct os_file_request query = {.op = OS_FILE_SPACE, .fd = -1};
    void *ticket;
    assert(!ops->submit(ops->ctx, &query, &ticket) && !finish(ticket, &query));
    assert(query.space.capacity_bytes == before.capacity_bytes && query.space.cluster_bytes == before.cluster_bytes);
    assert(query.space.available_known == before.available_known && query.space.available_bytes == before.available_bytes);
    assert(reads == initial_reads && writes == initial_writes);
    assert(before.cluster_bytes == 4096 && before.capacity_bytes >= 65525ull * 4096 && before.capacity_bytes < (512u << 20));
    assert(before.available_known == !bench);
    if (bench || !grant) assert(!before.available_bytes);
    if (!grant) {
        assert(ss_file_open("/count", SS_FILE_WRITE | SS_FILE_CREATE) == -EROFS);
        return;
    }
    int fd = ss_file_open("/count.tmp", SS_FILE_WRITE | SS_FILE_CREATE | SS_FILE_TRUNCATE);
    assert(fd >= 0 && ss_file_write(fd, UINT64_MAX, "7", 1) == 1);
    if (!bench) {
        /* One buffered byte needs one cluster. Sync reserves ahead, then close releases the unused clusters. */
        assert(!ss_storage_space(&space) && space.available_known);
        assert(space.available_bytes + before.cluster_bytes == before.available_bytes);
        assert(!ss_file_sync(fd) && !ss_storage_space(&space) && space.available_known);
        assert(space.available_bytes + (16u << 20) == before.available_bytes);
    }
    assert(!ss_file_close(fd));
    assert(!ss_storage_space(&space) && space.available_known == !bench);
    if (!bench) assert(space.available_bytes + before.cluster_bytes == before.available_bytes);
    assert(!ss_file_rename("/count.tmp", "/count"));
    uint64_t size = 0;
    int directory = 1;
    assert(!ss_file_stat("/count", &size, &directory) && size == 1 && !directory);
    char c = 0;
    fd = ss_file_open("/count", SS_FILE_READ);
    /* The open handle count (the leak check's, apps/os/pools.c) holds it until its close. */
    assert(fd >= 0 && os_storage_open_files() == 1);
    size = 0;
    assert(!ss_file_fstat(fd, &size, NULL) && size == 1);
    assert(ss_file_read(fd, 0, &c, 1) == 1 && c == '7' && !ss_file_close(fd) && !os_storage_open_files());
    directory = 1;
    assert(ss_file_fstat(fd, &size, &directory) == -EBADF && size == 1 && directory == 1);
    assert(!ss_file_remove("/count"));
    /* A sync makes what is written durable with the file open: the directory entry shows it before the close. */
    fd = ss_file_open("/listed.bin", SS_FILE_WRITE | SS_FILE_CREATE);
    assert(fd >= 0 && ss_file_write(fd, UINT64_MAX, "abc", 3) == 3);
    assert(!ss_file_fstat(fd, &size, &directory) && size == 3 && !directory);
    size = 0;
    assert(!ss_file_sync(fd) && !ss_file_stat("/listed.bin", &size, &directory) && size == 3);
    assert(ss_file_sync(-1) < 0 && ss_file_sync(fd + 100) < 0);
    assert(!ss_file_close(fd));
    /* A directory is created, listed with each entry's size and kind, and removed. */
    assert(!ss_file_mkdir("/listed.d"));
    int listing = ss_dir_open("/");
    assert(listing >= 0 && os_storage_open_files() == 1);
    unsigned found = 0;
    char name[32];
    uint64_t entry_size = 99;
    int entry_directory = -1, r;
    while ((r = ss_dir_read(listing, name, sizeof name, &entry_size, &entry_directory)) == 1) {
        if (!strcmp(name, "listed.bin")) { assert(entry_size == 3 && !entry_directory); found |= 1; }
        else if (!strcmp(name, "listed.d")) { assert(!entry_size && entry_directory); found |= 2; }
        assert(strcmp(name, ".") && strcmp(name, ".."));
    }
    assert(r == 0 && found == 3 && ss_dir_read(listing, name, sizeof name, NULL, NULL) == 0);
    assert(!ss_dir_close(listing) && !os_storage_open_files() && ss_dir_close(listing) == -EBADF);
    /* A name that does not fit is refused, not cut. */
    listing = ss_dir_open("/");
    assert(listing >= 0 && ss_dir_read(listing, name, 2, NULL, NULL) == -ENAMETOOLONG && !ss_dir_close(listing));
    assert(ss_dir_open("/absent.d") == -ENOENT && ss_dir_open("/listed.bin") == -ENOTDIR);
    assert(ss_file_remove("/listed.d") == -EISDIR && ss_file_rmdir("/listed.bin") == -ENOTDIR);
    listing = ss_dir_open("/listed.d");
    assert(listing >= 0 && !ss_dir_read(listing, name, sizeof name, NULL, NULL));
    assert(ss_file_rmdir("/LISTED.D") == -EBUSY && !ss_dir_close(listing));
    assert(!ss_file_remove("/listed.bin") && !ss_file_rmdir("/listed.d") && !os_storage_open_files());
    assert(ss_dir_open("/listed.d") == -ENOENT);
}

/* The worker marks the volume clean when its queue drains with no file open for writing (apps/os/storage.c
 * checkpoint_drained), so a board whose power is removed at idle leaves a clean volume and the next mount reads no FAT.
 * A write burst sets the dirty flag once and clears it once, not while a writer is open, and a drain with the volume
 * clean reads and writes nothing. */
static void clean_at_drain(void)
{
    assert(volume_clean() && !to_dirty && !to_clean);
    int fd = ss_file_open("/drain.bin", SS_FILE_WRITE | SS_FILE_CREATE | SS_FILE_TRUNCATE);
    assert(fd >= 0 && ss_file_write(fd, UINT64_MAX, "drained", 7) == 7 && !ss_file_sync(fd));
    vTaskDelay(1);
    assert(!volume_clean() && to_dirty == 1 && !to_clean);       /* synced, but a writer is open */
    assert(!ss_file_close(fd));
    vTaskDelay(1);
    assert(volume_clean() && to_dirty == 1 && to_clean == 1);
    assert(!ss_file_rename("/drain.bin", "/drained.bin") && !ss_file_remove("/drained.bin"));
    vTaskDelay(1);
    assert(volume_clean() && to_dirty == 3 && to_clean == 3);    /* each call drained the queue: a burst each */
    /* A request that touches no sector (a sync of the closed descriptor) drains the queue with the volume clean: the
     * drain reads and writes nothing. */
    const unsigned read_before = reads, written_before = writes;
    assert(ss_file_sync(fd) == -EBADF);
    vTaskDelay(1);
    assert(reads == read_before && writes == written_before);
}

static void run(void *unused)
{
    assert(os_storage_start());
    assert(os_storage_mounted() == (grant ? 2 : 1) && ss_storage_mounted() == os_storage_mounted());
    assert(card_mounted == 1 && os_storage_settled());
    /* A card boot opens the card once and is writable only with the card's fence bound; a bench boot never opens it. */
    assert(card_opens == !bench);
    main_task = xTaskGetCurrentTaskHandle();
    /* The first open is served at once: the file system answers, with nothing declared. */
    assert(os_storage_file_call(&(struct os_file_request){.op=OS_FILE_OPEN,.path="/absent.bin",.flags=SS_FILE_READ}) ==
           -ENOENT);
    uint8_t line[SS_BOARD_NAME_READ_BYTES];
    assert(!os_storage_board_name(line));
    assert(!ulTaskNotifyTakeIndexed(SS_NOTIFY_REQUEST_WAIT, pdTRUE, 0));
    main_task = NULL;
    const struct os_file_system *f = os_storage_file_system();
    ops = os_storage_file_queue();
    assert(f && ops);
    if (grant && !bench) clean_at_drain();
    application_files();
    const char *name = "/script.py";
    assert(f->open(f->ctx, "/a/../script.py", SS_FILE_READ) == -EINVAL);
    int dir = f->opendir(f->ctx, "/");
    assert(dir >= 0);
    if (grant) {
        transfer_pair(f);
        writer_capacity(f);
        replacements(f);
        char path[] = "/script.py";
        struct os_file_request r = {.op=OS_FILE_OPEN,.path=path,.flags=SS_FILE_WRITE|SS_FILE_CREATE|SS_FILE_TRUNCATE};
        void *ticket;
        assert(!ops->submit(ops->ctx, &r, &ticket));
        path[1] = '?';
        int fd = (int)finish(ticket, &r);
        assert(fd >= 0);
        char body[] = "print(13)\n";
        r = (struct os_file_request){.op=OS_FILE_WRITE,.fd=fd,.offset=UINT64_MAX,.data=body,.bytes=sizeof body-1};
        assert(!ops->submit(ops->ctx, &r, &ticket));
        body[0] = '?';
        assert(finish(ticket, NULL) == sizeof body-1);
        r = (struct os_file_request){.op=OS_FILE_CLOSE,.fd=fd};
        assert(!ops->submit(ops->ctx, &r, &ticket));
        ops->cancel(ops->ctx, ticket);  /* a queued close still commits the written file */
    } else {
        assert(f->open(f->ctx, name, SS_FILE_WRITE|SS_FILE_TRUNCATE) == -EROFS);
        assert(f->mkdir(f->ctx, "/new") == -EROFS);
    }
    if (grant) {
        assert(!f->mkdir(f->ctx, "/ssh"));
        import_file(f, "/ssh/host_ed25519", host_key);
        import_file(f, "/ssh/host_ed25519.pub", public_key);
        import_file(f, "/ssh/authorized_keys", public_key);
    } else {
        assert(f->open(f->ctx, "/ssh/host_ed25519", SS_FILE_READ) == -EACCES);
        struct os_file_request req = {.op=OS_FILE_OPEN,.path="/SSH/HOST_ED25519",.flags=SS_FILE_READ};
        void *ticket;
        assert(!ops->submit(ops->ctx, &req, &ticket));
        assert(finish(ticket, NULL) == -EACCES);
    }
    struct os_file_stat st;
    assert(!f->stat(f->ctx, name, &st) && st.size == 10);
    /* Cancel a directory open while its cursor is being allocated. */
    struct os_file_request r = {.op=OS_FILE_OPENDIR,.path="/"};
    void *ticket;
    assert(!ops->submit(ops->ctx, &r, &ticket));
    interrupt_open = ticket;
    vTaskDelay(1);
    assert(!interrupt_open);
    /* Cancel a completed file open before claiming its descriptor. */
    r = (struct os_file_request){.op=OS_FILE_OPEN,.path=name,.flags=SS_FILE_READ};
    assert(!ops->submit(ops->ctx, &r, &ticket));
    vTaskDelay(1);
    ops->cancel(ops->ctx, ticket);
    int fd = f->open(f->ctx, name, SS_FILE_READ);
    assert(fd >= 0);
    if (!grant) login_with_many_readers(f, name);
    char bytes[32];
    r = (struct os_file_request){.op=OS_FILE_READ,.fd=fd,.offset=UINT64_MAX,.bytes=6};
    assert(!ops->submit(ops->ctx, &r, &ticket));
    r.data = bytes;
    assert(finish(ticket, &r) == 6 && !memcmp(bytes, "print(", 6));
    assert(f->read(f->ctx, fd, UINT64_MAX, bytes, sizeof bytes) == 4 && !memcmp(bytes, "13)\n", 4));
    ops->abandon(ops->ctx, fd, false);
    assert(f->open(f->ctx, name, SS_FILE_READ) == fd);
    assert(f->readdir(f->ctx, dir, bytes, sizeof bytes, &st) == 1 && !strcmp(bytes, "script.py"));
    /* The remaining open file and directory belong to the OS stop. */
    stop_retire(false);
    assert(os_storage_clean());
    assert(!owner_bytes && !os_storage_file_queue() && os_storage_mounted() == -ENODEV);
    assert(ss_storage_space(&(struct ss_volume_space){0}) == -ENODEV);
    assert(ops->submit(ops->ctx, &r, &ticket) == -ENODEV);
    assert((writes != 0) == (grant && !bench));
}

static void card_config(void *mode)
{
    const char *phase = mode;
    const bool prepare = !strcmp(phase, "prepare");
    const bool damage = !strcmp(phase, "damage");
    assert(os_storage_start() && os_storage_mounted() == (grant ? 2 : 1) && os_storage_settled_us());
    const struct os_file_system *f = os_storage_file_system();
    uint8_t line[SS_BOARD_NAME_READ_BYTES];
    char board_name[SS_BOARD_NAME_MAX + 1] = {0};
    const size_t name_bytes = os_storage_board_name(line);
    if (name_bytes) assert(os_board_name_parse(board_name, line, name_bytes));
    if (prepare || damage) {
        assert(wifi_state == 2 && !wifi_records);   /* no /sunstone/wifi yet: the radio's wait still ends */
        assert(!f->mkdir(f->ctx, "/sunstone"));
        assert(!f->mkdir(f->ctx, "/sunstone/ssh"));
        const char *options = prepare ? "disable=display,camera\r\n" : "disable=display,unknown\n";
        assert(!os_storage_file_replace("/sunstone/boot.txt", "/sunstone/.boot.tmp", options, strlen(options)));
        if (prepare) {
            static const char temp[] = "/sunstone/.name.tmp";
            static const char label[] = "setup-fixture\n";
            assert(!os_storage_file_replace(SS_BOARD_NAME_PATH, temp, "initial\n", 8));
            assert(!os_storage_file_replace(SS_BOARD_NAME_PATH, temp, label, sizeof label - 1));
            /* A name set while the OS runs is the one read next. */
            assert(os_storage_board_name(line) == sizeof label - 1 && !memcmp(line, label, sizeof label - 1));
            struct os_file_stat st;
            assert(f->stat(f->ctx, temp, &st) == -ENOENT);
            assert(os_storage_file_replace("/sunstone/ssh", temp, "unused", 6) < 0);
            assert(f->stat(f->ctx, temp, &st) == -ENOENT);
            assert(!join_loads && !locale_loads);   /* no last-join or locale file yet */
            assert(!os_storage_file_replace(OS_LOCALE_PATH, OS_LOCALE_TEMP, "de_DE\n", 6));
            /* A blocked temporary path fails on the worker after admission. The next join retries. */
            uint8_t join[OS_LAST_JOIN_BYTES + 1];
            for (unsigned b = 0; b < sizeof join; ++b) join[b] = (uint8_t)(b ^ 0x5a);
            join[11] ^= 1;
            assert(!f->mkdir(f->ctx, OS_LAST_JOIN_TEMP));
            assert(!os_storage_save_last_join(join));
            assert(f->stat(f->ctx, OS_LAST_JOIN_PATH, &st) == -ENOENT);
            assert(!f->rmdir(f->ctx, OS_LAST_JOIN_TEMP));
            vTaskDelay(1); /* Let the preceding directory checkpoint finish. */
            const unsigned before = written_sectors;
            assert(!os_storage_save_last_join(join));
            assert(!f->stat(f->ctx, OS_LAST_JOIN_PATH, &st) && st.size == OS_LAST_JOIN_BYTES);
            vTaskDelay(1);
            const unsigned after = written_sectors;
            assert(after > before && !os_storage_save_last_join(join));
            assert(!f->stat(f->ctx, OS_LAST_JOIN_PATH, &st) && written_sectors == after);
            printf("Last join wrote %u sectors including checkpoint, identical repeat wrote 0\n", after - before);
            /* Repair an external edit even when its first 140 bytes still match. */
            assert(!os_storage_file_replace(OS_LAST_JOIN_PATH, OS_LAST_JOIN_TEMP, join, sizeof join));
            assert(!os_storage_save_last_join(join));
            assert(!f->stat(f->ctx, OS_LAST_JOIN_PATH, &st) && st.size == OS_LAST_JOIN_BYTES);
            /* Change one address byte at the same size. The next boot checks all 140 bytes. */
            join[11] ^= 1;
            assert(!os_storage_save_last_join(join));
            assert(!os_storage_settings_file_call(&(struct os_file_request){
                .op=OS_FILE_MKDIR, .path="/sunstone/wifi"}));
            assert(f->stat(f->ctx, OS_LAST_JOIN_TEMP, &st) == -ENOENT);
            const char *path = "/sunstone/wifi/fixture";
            assert(!os_storage_file_replace(path, "/sunstone/wifi/.new", "fixture bytes", 13));
            assert(f->open(f->ctx, "/SUNSTONE/WIFI/FIXTURE", SS_FILE_READ) == -EACCES);
            assert(f->opendir(f->ctx, "/sunstone/wifi") == -EACCES);
            assert(f->remove(f->ctx, path) == -EACCES);
            /* Network files for the next startup pass: two whole records, one with a refused name, one short. */
            uint8_t record[OS_WIFI_CARD_BYTES];
            static const char *const files[] = {"first", "BAD", "second"};
            for (unsigned i = 0; i < 3; ++i) {
                char path[40];
                snprintf(path, sizeof path, "/sunstone/wifi/%s", files[i]);
                for (unsigned b = 0; b < sizeof record; ++b) record[b] = (uint8_t)(b ^ (unsigned char)files[i][0]);
                assert(!os_storage_file_replace(path, "/sunstone/wifi/.new", record, sizeof record));
            }
            assert(!os_storage_file_replace("/sunstone/wifi/short", "/sunstone/wifi/.new", record, 100));
        }
        import_file(f, "/sunstone/ssh/authorized_keys", public_key);
        assert(!f->mkdir(f->ctx, "/ssh"));
        import_file(f, "/ssh/host_ed25519", host_key);
        if (damage) {
            int fd = f->open(f->ctx, "/sunstone/ssh/host_key", SS_FILE_WRITE|SS_FILE_CREATE|SS_FILE_TRUNCATE);
            assert(fd >= 0 && f->write(f->ctx, fd, UINT64_MAX, "?", 1) == 1 && !f->close(f->ctx, fd));
        }
    } else if (!strcmp(phase, "next-boot")) {
        /* The startup pass found the two whole records with valid names. */
        assert(wifi_state == 2 && wifi_records == 2);
        const bool ordered = !strcmp(wifi_names[0], "first");
        assert(!strcmp(wifi_names[!ordered], "first") && !strcmp(wifi_names[ordered], "second"));
        assert(!strcmp(board_name, "setup-fixture"));
        /* The startup pass handed over the last-join file as written, once. */
        assert(locale_loads == 1 && locale_bytes == 6 && !memcmp(locale_file, "de_DE\n", 6));
        assert(join_loads == 1 && join_bytes == OS_LAST_JOIN_BYTES);
        for (unsigned b = 0; b < OS_LAST_JOIN_BYTES; ++b) assert(join_file[b] == (uint8_t)(b ^ 0x5a));
        assert(os_storage_file_replace(SS_BOARD_NAME_PATH, "/sunstone/.name.tmp", "unused", 6) == -EROFS);
        assert(f->open(f->ctx, "/sunstone/ssh/host_key", SS_FILE_READ) == -EACCES);
        assert(f->open(f->ctx, "/SUNSTONE/SSH/HOST_KEY.TMP", SS_FILE_READ) == -EACCES);
        const char *path = "/sunstone/wifi/fixture";
        assert(f->open(f->ctx, path, SS_FILE_READ) == -EACCES);
        long fd = os_storage_settings_file_call(&(struct os_file_request){.op=OS_FILE_OPEN,
            .path=path, .flags=SS_FILE_READ});
        assert(fd >= 0);
        char profile[13];
        assert(os_storage_settings_file_call(&(struct os_file_request){.op=OS_FILE_READ,
            .fd=(int)fd, .data=profile, .bytes=sizeof profile}) == sizeof profile);
        assert(!memcmp(profile, "fixture bytes", sizeof profile));
        assert(!os_storage_settings_file_call(&(struct os_file_request){.op=OS_FILE_CLOSE, .fd=(int)fd}));
        /* A list of files in one request, served by the storage code (the radio's bring-up): private files too, each
         * whole, into the caller's buffer or memory of its own; the first absent or oversized file ends the list. */
        static const char label[] = "setup-fixture\n";
        char fixture[sizeof profile];
        struct os_storage_file_read list[4] = {{path, fixture, sizeof fixture, 0}, {SS_BOARD_NAME_PATH, NULL, UINT64_MAX, 0},
                                               {"/sunstone/absent", NULL, UINT64_MAX, 0}, {path, fixture, sizeof fixture, 0}};
        assert(os_storage_read_files(list, 4) == 2 && list[0].bytes == sizeof fixture && !memcmp(fixture, "fixture bytes", sizeof fixture));
        assert(list[1].data && list[1].bytes == sizeof label - 1 && !memcmp(list[1].data, label, sizeof label - 1));
        assert(!list[2].data && !list[2].bytes && !list[3].bytes);
        assert(os_owner_private_memory_release(list[1].data));
        list[0] = (struct os_storage_file_read){path, fixture, sizeof fixture - 1, 0};
        assert(os_storage_read_files(list, 1) == 0 && !list[0].bytes);
        assert(os_storage_open_files() == 0);
    } else {
        /* SSH fills the candidate seed from its generator; a card that has a seed keeps it. */
        uint8_t seed[32];
        const bool create = !strcmp(phase, "create");
        for (unsigned i = 0; i < 32; ++i) seed[i] = create ? (uint8_t)(i + 1) : 0xee;
        const unsigned before = writes;
        struct identity_request identity = {seed, grant != 0};
        int rc = os_storage_exclusive(identity_run, &identity);
        if (!strcmp(phase, "invalid")) {
            assert(rc == -EINVAL && writes == before);
            for (unsigned i = 0; i < 32; ++i) assert(!seed[i]);
            stop_retire(false);
            return;
        }
        assert(!rc && (writes != before) == create);
        assert(!strcmp(board_name, "setup-fixture"));
        for (unsigned i = 0; i < 32; ++i) assert(seed[i] == i + 1);
        assert(os_storage_exclusive(login_run, NULL) == 1);
        assert(f->open(f->ctx, "/SUNSTONE/SSH/HOST_KEY", SS_FILE_READ) == -EACCES);
        assert(f->open(f->ctx, "/SSH/host_ed25519", SS_FILE_READ) == -EACCES);
        assert(f->open(f->ctx, "/sunstone/ssh/host_key.tmp", SS_FILE_READ) == -EACCES);
        assert(f->rename(f->ctx, "/SUNSTONE", "/other") < 0);
    }
    stop_retire(false);
    assert(os_storage_clean() && !owner_bytes);
    assert((writes != 0) == (grant != 0));
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    host_key = argv[3];
    public_key = argv[4];
    const char *mode = argv[2];
    /* rw: a card whose fence is bound; ro: a card without one (read-only); bench: the runner's volume in memory. */
    bool files = !strcmp(mode, "rw") || !strcmp(mode, "ro") || !strcmp(mode, "bench");
    const bool error = !strcmp(mode, "reported") || !strcmp(mode, "forced") || !strcmp(mode, "queued") || !strcmp(mode, "unmount");
    bench = !strcmp(mode, "bench");
    grant = error || bench || !strcmp(mode, "rw") || !strcmp(mode, "prepare") || !strcmp(mode, "create") || !strcmp(mode, "damage");
    boot_record = (struct os_boot){.boot_source = bench ? A733_BOOT_SOURCE_BENCH : A733_BOOT_SOURCE_CARD, .ready = 1};
    disk = fopen(argv[1], grant && !bench ? "r+b" : "rb");
    assert(disk && !fseek(disk, 0, SEEK_END));
    sectors = (uint64_t)ftell(disk) / FWR_SECTOR;
    if (!bench) {   /* the partition's first sector from the MBR, then its reserved sectors from the boot sector */
        uint8_t s[FWR_SECTOR];
        assert(!fseek(disk, 0, SEEK_SET) && fread(s, FWR_SECTOR, 1, disk) == 1);
        const uint64_t base = s[454] | s[455] << 8 | s[456] << 16 | (uint64_t)s[457] << 24;
        assert(!fseek(disk, (long)(base * FWR_SECTOR), SEEK_SET) && fread(s, FWR_SECTOR, 1, disk) == 1);
        flag_sector = base + (s[14] | s[15] << 8);
    }
    if (!strcmp(mode, "ro")) read_only_mount();
    uint8_t *original = NULL;
    if (bench) {
        ram_volume = malloc(sectors * FWR_SECTOR);
        original = malloc(sectors * FWR_SECTOR);
        assert(ram_volume && original && !fseek(disk, 0, SEEK_SET) && fread(ram_volume, FWR_SECTOR, sectors, disk) == sectors);
        memcpy(original, ram_volume, sectors * FWR_SECTOR);
    }
    /* Run at OS_PRIORITY_STORAGE (the highest caller priority, e.g. board-radio) so two queued async submits stay
     * pending in this single-core host model until finish() blocks, exercising cancel-while-queued in transfer_pair(). */
    host_rtos_run(error ? shutdown_error : files ? run : card_config, (void *)mode, OS_PRIORITY_STORAGE, 100000);
    if (files || error) printf("%s: %u reads, %u writes, shutdown faults %#x\n", mode, reads, writes, os_quiesce_faulted());
    assert(starts == 1);
    const bool configured = !strcmp(mode, "create") || !strcmp(mode, "reuse") || !strcmp(mode, "next-boot");
    assert(disabled == (configured ? OS_DISABLE_DISPLAY | OS_DISABLE_CAMERA : 0));
    assert(ignored == (!strcmp(mode, "invalid")));
    /* The bench volume took the writes in memory; the card image is untouched. */
    if (bench) assert(memcmp(original, ram_volume, sectors * FWR_SECTOR) && !writes);
    free(original);
    assert(!fclose(disk));
    return 0;
}
