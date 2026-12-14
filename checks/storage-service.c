/* The storage service (apps/os/storage.c) with its real worker, FAT32 volume and the host FreeRTOS scheduler. The only
 * device here is the fixture's disk image; the SD0 owner, the session's input fact and the Wi-Fi card list are stubs
 * that record what the service asks of them. */
#include "host_rtos.h"
#include "os-task.h"
#include "storage.h"
#include "ssh_files.h"
#include "ssh_internal.h"
#include "sd-file-region.h"
#include "sunstone_storage.h"
#include "sunstone_board_name.h"
#include "sunstone_session.h"
#include "a733_storage_digest.h"
#include "wifi-card.h"
#include "quiesce.h"
#include "sd_hw.h"
#include "../apps/board/application.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *disk;
static uint64_t sectors;
/* Nine files exercise a declaration beyond the eight buffers of the legacy initializer. */
enum { FILE_SLOTS = 9, FLUSH_BYTES = 8192 };
static unsigned writes, reads, slot_writes[FILE_SLOTS];
static bool flight;
static int grant;
static const char *host_key, *public_key;
static size_t registered, owner_bytes;
static void *pool, *interrupt_open;
static const struct ssh_file_ops *ops;

static void cancel_open(void *ticket) { ops->cancel(ops->ctx, ticket); }

static int disk_read(void *ctx, uint64_t sector, uint32_t count, uint8_t *out)
{
    assert(!ctx && sector <= sectors && count <= sectors - sector);
    ++reads;
    assert(!fseek(disk, (long)(sector * FWR_SECTOR), SEEK_SET));
    return fread(out, FWR_SECTOR, count, disk) == count;
}
static int disk_write(void *ctx, uint64_t sector, uint32_t count, const uint8_t *in)
{
    assert(!ctx && grant && sector <= sectors && count <= sectors - sector);
    ++writes;
    assert(!fseek(disk, (long)(sector * FWR_SECTOR), SEEK_SET));
    return fwrite(in, FWR_SECTOR, count, disk) == count;
}

/* The real SD owner can issue direct data writes only from its registered
 * region. Check every file write-behind against that range and its individual
 * buffer, including when a closed writer's slot is reused. */
static int disk_start(void *ctx, uint64_t sector, uint32_t count, const uint8_t *data, uint32_t token)
{
    (void)token;
    assert(!flight && registered == FILE_SLOTS * FLUSH_BYTES);
    uintptr_t base = (uintptr_t)pool, addr = (uintptr_t)data;
    size_t bytes = (size_t)count * FWR_SECTOR;
    assert(!(addr & 63u) && addr >= base && addr - base < registered);
    size_t offset = addr - base;
    assert(bytes <= FLUSH_BYTES - offset % FLUSH_BYTES);
    ++slot_writes[offset / FLUSH_BYTES];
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

/* --- the SD0 owner --------------------------------------------------------------------------------------------- */
static const uint8_t bounds[80] = "SSBW0004 fixture bounds";
static unsigned enables, read_opens;
int os_sd_writes_enable(const void *blob, size_t bytes)
{
    assert(blob == bounds && bytes == sizeof bounds && !enables++);
    return grant;
}
int os_sd_reads_open(void) { assert(!read_opens++ && !grant); return 1; }
/* The owner's grant (apps/os/sd_owner.c os_sd_session_bounds): the first input, when the session grants card writes and the
 * input's bytes are those the sealed session names. */
static bool card_write, bound;
const struct ss_input_fact *os_session_inputs(unsigned *count);
int os_sd_session_bounds(const uint8_t **blob, size_t *bytes)
{
    unsigned count = 0;
    const struct ss_input_fact *in = os_session_inputs(&count);
    uint8_t hash[32];
    if (!card_write || !count || !in->bytes) return 0;
    storage_digest_bytes((const void *)(uintptr_t)in->address, (size_t)in->bytes, hash);
    if (memcmp(hash, in->sha256, sizeof hash)) return 0;
    *blob = (const uint8_t *)(uintptr_t)in->address;
    *bytes = (size_t)in->bytes;
    return 1;
}
int os_sd_file_device(struct fwr_device *d)
{
    *d = (struct fwr_device){.read=disk_read, .write=disk_write, .write_start=disk_start, .write_status=disk_status,
                             .sectors=sectors, .au_sectors=8, .max_write_sectors=8};
    return 1;
}
int os_sd_file_writable(void) { return grant; }
int os_sd_file_region(void *base, size_t bytes)
{
    assert(grant && base && !pool && !registered && !((uintptr_t)base & 63u));
    pool = base;
    registered = bytes;
    return 1;
}
int os_sd_release_file_region(void *base, size_t bytes)
{
    assert(base == pool && registered && bytes == registered && !flight);
    registered = 0;
    return 1;
}

/* --- the session and the application --------------------------------------------------------------------------- */
static struct ss_input_fact fact;
static unsigned inputs = 1;
const struct ss_input_fact *os_session_inputs(unsigned *count) { *count = inputs; return &fact; }
TaskHandle_t os_application_main_task(void) { return NULL; }
void os_application_wake_task(TaskHandle_t task) { xTaskNotifyGive(task); }
int os_application_wait_ready(uint64_t until, int (*ready)(void *), void *context)
{ (void)until; (void)ready; (void)context; abort(); }

/* --- the radio's Wi-Fi list (apps/os/wifi_card.c) -------------------------------------------------------------- */
struct board_application board;
static struct board_radio_profile profile;
const struct board_radio_profile *os_radio_profile(void) { return &profile; }
/* The session's radio device: the station runs, so the profile's stage decides the Wi-Fi read (apps/os/radio.c). */
int board_radio_station(void) { return 1; }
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
/* `wifi save`'s record (apps/os/wifi-card-format.c, checked in checks/wifi-shell-format.py): none until a delivery,
 * then a record the next startup pass recognizes by its name's first letter. The worker must call it, not the caller. */
static int wifi_delivered;
static TaskHandle_t wifi_save_caller;
int os_wifi_delivered_card_record(uint8_t out[OS_WIFI_CARD_BYTES])
{
    assert(xTaskGetCurrentTaskHandle() != wifi_save_caller);
    if (!wifi_delivered) return -ENOENT;
    for (unsigned i = 0; i < OS_WIFI_CARD_BYTES; ++i) out[i] = (uint8_t)(i ^ (unsigned char)'s');
    return 0;
}

/* --- memory and tasks ------------------------------------------------------------------------------------------ */
struct extent_header { _Alignas(64) size_t bytes; };
void *sunstone_net_memory(size_t bytes)
{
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
    return h + 1;
}
void sunstone_net_memory_release(void *memory)
{
    struct extent_header *h = (struct extent_header *)memory - 1;
    assert(owner_bytes >= h->bytes);
    owner_bytes -= h->bytes;
    if (memory == pool) { assert(!registered); pool = NULL; }
    free(h);
}

/* The boot milestone of a mount (apps/os/storage.c): logged once the volume is mounted, never on a failed mount. */
static unsigned card_mounted;
void os_log_milestone(const char *event)
{
    assert(!strcmp(event, "card mounted"));
    ++card_mounted;
}

void *os_guarded_task_stack(uint32_t words)
{
    static StackType_t stack[48u * 1024u / sizeof(StackType_t)];
    assert(words <= sizeof stack / sizeof *stack);
    return stack;
}

TaskHandle_t os_task_create_static_affinity_set(const void *space, TaskFunction_t entry, const char *name,
        uint32_t words, void *arg, UBaseType_t priority, StackType_t *stack, StaticTask_t *tcb, UBaseType_t affinity)
{
    assert(!space && stack && words && affinity == 1 && !strcmp(name, "storage") && os_storage_task_privileged(entry, arg));
    return host_task_create(name, entry, arg, priority);
}

/* --- SSH's use of the worker (apps/os/ssh.c) ------------------------------------------------------------------- */
struct login_request { const uint8_t **data; size_t *bytes; };
static int login_run(struct ssh_files *f, void *context)
{
    struct login_request *l = context;
    return ssh_files_login_keys(f, l->data, l->bytes);
}
static int login_keys(const uint8_t **data, size_t *bytes)
{
    struct login_request login = {data, bytes};
    return os_storage_exclusive(login_run, &login) == 1;
}
struct identity_request { uint8_t *seed; bool writable; };
static int identity_run(struct ssh_files *f, void *context)
{
    struct identity_request *r = context;
    return ssh_files_identity(f, r->seed, r->writable);
}

static void retire(void)
{
    os_storage_retire();
    while (!os_storage_retired()) (void)ulTaskNotifyTake(pdTRUE, 10);
}

/* The stop routine's storage step (apps/os/cpu-return.c steps it from the supervisor): the same retirement, asked
 * without waiting, with a bound derived from the writes left. */
static struct os_quiesce *stop_owner;
int os_stop_resident(void) { return 1; }
int os_quiesce_register(struct os_quiesce *q)
{
    assert(!stop_owner && q->owner == OS_QUIESCE_STORAGE_SERVICE && q->order == OS_QUIESCE_QUEUES);
    stop_owner = q;
    return 1;
}
static void stop_retire(void)
{
    enum os_quiesce_result r;
    while ((r = stop_owner->step(stop_owner)) == OS_QUIESCE_PENDING) {
        assert(stop_owner->bound_us >= 2u * OS_SD_WRITE_US);
        (void)ulTaskNotifyTake(pdTRUE, 1);
    }
    assert(r == OS_QUIESCE_DONE && os_storage_retired());
}

static long finish(void *ticket, struct ssh_file_request *out)
{
    long result;
    while (!ops->poll(ops->ctx, ticket, out, &result))
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return result;
}

static void transfer_pair(const struct ssh_fs *f)
{
    static uint8_t bytes[SSH_MIN_PAYLOAD_BYTES];
    int fd = f->open(f->ctx, "/pair.bin", SSH_FS_WRITE|SSH_FS_CREATE|SSH_FS_TRUNCATE);
    assert(fd >= 0);
    const size_t baseline = owner_bytes;
    for (size_t i = 0; i < sizeof bytes; ++i) bytes[i] = (uint8_t)i;
    struct ssh_file_request r = {.op=SSH_FILE_WRITE,.fd=fd,.offset=UINT64_MAX,.data=bytes,.bytes=sizeof bytes};
    void *first, *second;
    assert(!ops->submit(ops->ctx, &r, &first));
    assert(!ops->submit(ops->ctx, &r, &second));
    assert(owner_bytes - baseline >= 2 * sizeof bytes);
    memset(bytes, 0, sizeof bytes);
    ops->cancel(ops->ctx, second);
    assert(finish(first, NULL) == sizeof bytes);
    assert(!f->close(f->ctx, fd));   /* the canceled write precedes this close */
    assert(owner_bytes == baseline);

    fd = f->open(f->ctx, "/pair.bin", SSH_FS_READ);
    assert(fd >= 0);
    r = (struct ssh_file_request){.op=SSH_FILE_READ,.fd=fd,.offset=0,.bytes=sizeof bytes};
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
static void import_file(const struct ssh_fs *f, const char *path, const char *source)
{
    FILE *in = fopen(source, "rb");
    assert(in && !fseek(in, 0, SEEK_END));
    long size = ftell(in);
    assert(size > 0 && !fseek(in, 0, SEEK_SET));
    uint8_t *data = malloc((size_t)size);
    assert(data && fread(data, 1, (size_t)size, in) == (size_t)size && !fclose(in));
    int fd = f->open(f->ctx, path, SSH_FS_WRITE|SSH_FS_CREATE|SSH_FS_TRUNCATE);
    assert(fd >= 0);
    assert(f->write(f->ctx, fd, UINT64_MAX, data, (size_t)size) == size && !f->close(f->ctx, fd));
    free(data);
}

static void writer_capacity(const struct ssh_fs *f)
{
    char names[FILE_SLOTS][24];
    int fds[FILE_SLOTS];
    unsigned flags = SSH_FS_WRITE | SSH_FS_CREATE | SSH_FS_TRUNCATE;
    static const uint8_t data[FLUSH_BYTES];
    memset(slot_writes, 0, sizeof slot_writes);
    for (unsigned i = 0; i < FILE_SLOTS; ++i) {
        snprintf(names[i], sizeof names[i], "/slot%u.bin", i);
        fds[i] = f->open(f->ctx, names[i], flags);
        assert(fds[i] >= 0 && f->write(f->ctx, fds[i], 0, data, sizeof data) == sizeof data);
        assert(slot_writes[i]);  /* first-fit writer, backed by its registered buffer */
    }
    assert(f->open(f->ctx, "/overflow.bin", flags) == -EMFILE);
    assert(f->open(f->ctx, "/script.py", SSH_FS_READ) == -EMFILE);
    size_t hole = FILE_SLOTS / 2;
    assert(!f->close(f->ctx, fds[hole]));
    unsigned before = slot_writes[hole];
    assert(f->open(f->ctx, names[hole], flags) == fds[hole]);
    assert(f->write(f->ctx, fds[hole], 0, data, sizeof data) == sizeof data && slot_writes[hole] > before);
    for (unsigned i = 0; i < FILE_SLOTS; ++i) {
        assert(!f->close(f->ctx, fds[i]));
        assert(!f->remove(f->ctx, names[i]));
    }
}

static void login_with_full_table(const struct ssh_fs *f, const char *path)
{
    /* The caller holds one file and one directory. Fill the rest with readers.
     * Identity uses a private FAT cursor without borrowing a public slot. */
    int fds[FILE_SLOTS - 1];
    for (unsigned i = 0; i < FILE_SLOTS - 1; ++i) {
        fds[i] = f->open(f->ctx, path, SSH_FS_READ);
        assert(fds[i] >= 0);
    }
    assert(f->open(f->ctx, path, SSH_FS_READ) == -EMFILE);
    const uint8_t *keys;
    size_t n;
    assert(login_keys(&keys, &n) && n > 12 && !memcmp(keys, "ssh-ed25519 ", 12));
    assert(f->open(f->ctx, path, SSH_FS_READ) == -EMFILE);
    for (unsigned i = 0; i < FILE_SLOTS - 1; ++i) assert(!f->close(f->ctx, fds[i]));
}

/* The application's interface (include/sunstone_storage.h): a counter file written, read back and renamed over. */
static void application_files(void)
{
    if (!grant) {
        assert(ss_file_open("/count", SS_FILE_WRITE | SS_FILE_CREATE) == -EROFS);
        return;
    }
    int fd = ss_file_open("/count.tmp", SS_FILE_WRITE | SS_FILE_CREATE | SS_FILE_TRUNCATE);
    assert(fd >= 0 && ss_file_write(fd, UINT64_MAX, "7", 1) == 1 && !ss_file_close(fd));
    assert(!ss_file_rename("/count.tmp", "/count"));
    uint64_t size = 0;
    int directory = 1;
    assert(!ss_file_stat("/count", &size, &directory) && size == 1 && !directory);
    char c = 0;
    fd = ss_file_open("/count", SS_FILE_READ);
    assert(fd >= 0 && ss_file_read(fd, 0, &c, 1) == 1 && c == '7' && !ss_file_close(fd));
    assert(!ss_file_remove("/count"));
}

static void run(void *unused)
{
    assert(os_storage_start());
    assert(os_storage_mounted() == (grant ? 2 : 1) && ss_storage_mounted() == os_storage_mounted());
    assert(card_mounted == 1);
    /* Without the session's grant (no card-write device, or a first input that differs from the sealed one) the owner is
     * never asked to enable writes, and the volume mounts read-only. */
    assert(enables == (unsigned)bound && read_opens == !grant);
    /* Before a declaration the volume opens no file; a declaration too large for memory is refused. */
    assert(os_storage_file_call(&(struct ssh_file_request){.op=SSH_FILE_OPEN,.path="/script.py",.flags=SSH_FS_READ}) ==
           -EMFILE);
    assert(os_storage_declare(FILE_SLOTS, SIZE_MAX & ~(size_t)(FWR_SECTOR - 1)) == -EINVAL);
    assert(os_storage_declare(FILE_SLOTS, FLUSH_BYTES) == 0);
    assert(os_storage_declare(FILE_SLOTS - 1, FLUSH_BYTES) == 0 && os_storage_declare(FILE_SLOTS + 1, FLUSH_BYTES) == -EBUSY);
    assert(registered == (grant ? FILE_SLOTS * FLUSH_BYTES : 0));
    uint8_t line[SS_BOARD_NAME_READ_BYTES];
    assert(!os_storage_board_name(line));
    const struct ssh_fs *f = os_storage_file_system();
    ops = os_storage_file_queue();
    assert(f && ops);
    application_files();
    const char *name = "/script.py";
    assert(f->open(f->ctx, "/a/../script.py", SSH_FS_READ) == -EINVAL);
    int dir = f->opendir(f->ctx, "/");
    assert(dir >= 0);
    if (grant) {
        transfer_pair(f);
        writer_capacity(f);
        char path[] = "/script.py";
        struct ssh_file_request r = {.op=SSH_FILE_OPEN,.path=path,.flags=SSH_FS_WRITE|SSH_FS_CREATE|SSH_FS_TRUNCATE};
        void *ticket;
        assert(!ops->submit(ops->ctx, &r, &ticket));
        path[1] = '?';
        int fd = (int)finish(ticket, &r);
        assert(fd >= 0);
        char body[] = "print(13)\n";
        r = (struct ssh_file_request){.op=SSH_FILE_WRITE,.fd=fd,.offset=UINT64_MAX,.data=body,.bytes=sizeof body-1};
        assert(!ops->submit(ops->ctx, &r, &ticket));
        body[0] = '?';
        assert(finish(ticket, NULL) == sizeof body-1);
        r = (struct ssh_file_request){.op=SSH_FILE_CLOSE,.fd=fd};
        assert(!ops->submit(ops->ctx, &r, &ticket));
        ops->cancel(ops->ctx, ticket);  /* a queued close still commits the written file */
    } else {
        assert(f->open(f->ctx, name, SSH_FS_WRITE|SSH_FS_TRUNCATE) == -EROFS);
        assert(f->mkdir(f->ctx, "/new") == -EROFS);
    }
    if (grant) {
        assert(!f->mkdir(f->ctx, "/ssh"));
        import_file(f, "/ssh/host_ed25519", host_key);
        import_file(f, "/ssh/host_ed25519.pub", public_key);
        import_file(f, "/ssh/authorized_keys", public_key);
    } else {
        assert(f->open(f->ctx, "/ssh/host_ed25519", SSH_FS_READ) == -EACCES);
        struct ssh_file_request req = {.op=SSH_FILE_OPEN,.path="/SSH/HOST_ED25519",.flags=SSH_FS_READ};
        void *ticket;
        assert(!ops->submit(ops->ctx, &req, &ticket));
        assert(finish(ticket, NULL) == -EACCES);
    }
    struct ssh_fs_stat st;
    assert(!f->stat(f->ctx, name, &st) && st.size == 10);
    /* Cancel a directory open while its cursor is being allocated. */
    struct ssh_file_request r = {.op=SSH_FILE_OPENDIR,.path="/"};
    void *ticket;
    assert(!ops->submit(ops->ctx, &r, &ticket));
    interrupt_open = ticket;
    vTaskDelay(1);
    assert(!interrupt_open);
    /* Cancel a completed file open before claiming its descriptor. */
    r = (struct ssh_file_request){.op=SSH_FILE_OPEN,.path=name,.flags=SSH_FS_READ};
    assert(!ops->submit(ops->ctx, &r, &ticket));
    vTaskDelay(1);
    ops->cancel(ops->ctx, ticket);
    int fd = f->open(f->ctx, name, SSH_FS_READ);
    assert(fd >= 0);
    if (!grant) login_with_full_table(f, name);
    char bytes[32];
    r = (struct ssh_file_request){.op=SSH_FILE_READ,.fd=fd,.offset=UINT64_MAX,.bytes=6};
    assert(!ops->submit(ops->ctx, &r, &ticket));
    r.data = bytes;
    assert(finish(ticket, &r) == 6 && !memcmp(bytes, "print(", 6));
    assert(f->read(f->ctx, fd, UINT64_MAX, bytes, sizeof bytes) == 4 && !memcmp(bytes, "13)\n", 4));
    ops->abandon(ops->ctx, fd, false);
    assert(f->open(f->ctx, name, SSH_FS_READ) == fd);
    assert(f->readdir(f->ctx, dir, bytes, sizeof bytes, &st) == 1 && !strcmp(bytes, "script.py"));
    /* The remaining open file and directory belong to the application's finish. */
    retire();
    assert(os_storage_clean());
    assert(!registered && !pool && !owner_bytes && !os_storage_file_queue() && os_storage_mounted() == -ENODEV);
    assert(ops->submit(ops->ctx, &r, &ticket) == -ENODEV);
    assert((writes != 0) == (grant != 0));
}

static void card_config(void *mode)
{
    const char *phase = mode;
    const bool prepare = !strcmp(phase, "prepare");
    const bool damage = !strcmp(phase, "damage");
    assert(os_storage_start() && os_storage_mounted() == (grant ? 2 : 1));
    assert(!os_storage_declare(FILE_SLOTS, FLUSH_BYTES));
    const struct ssh_fs *f = os_storage_file_system();
    uint8_t line[SS_BOARD_NAME_READ_BYTES];
    char board_name[SS_BOARD_NAME_MAX + 1] = {0};
    const size_t name_bytes = os_storage_board_name(line);
    if (name_bytes) assert(os_board_name_parse(board_name, line, name_bytes));
    if (prepare || damage) {
        assert(wifi_state == 2 && !wifi_records);   /* no /sunstone/wifi yet: the radio's wait still ends */
        assert(!f->mkdir(f->ctx, "/sunstone"));
        assert(!f->mkdir(f->ctx, "/sunstone/ssh"));
        if (prepare) {
            static const char temp[] = "/sunstone/.name.tmp";
            static const char label[] = "setup-fixture\n";
            assert(!os_storage_file_replace(SS_BOARD_NAME_PATH, temp, "initial\n", 8));
            assert(!os_storage_file_replace(SS_BOARD_NAME_PATH, temp, label, sizeof label - 1));
            struct ssh_fs_stat st;
            assert(f->stat(f->ctx, temp, &st) == -ENOENT);
            assert(os_storage_file_replace("/sunstone/ssh", temp, "unused", 6) < 0);
            assert(f->stat(f->ctx, temp, &st) == -ENOENT);
            assert(!os_storage_settings_file_call(&(struct ssh_file_request){
                .op=SSH_FILE_MKDIR, .path="/sunstone/wifi"}));
            const char *path = "/sunstone/wifi/fixture";
            assert(!os_storage_file_replace(path, "/sunstone/wifi/.new", "fixture bytes", 13));
            assert(f->open(f->ctx, "/SUNSTONE/WIFI/FIXTURE", SSH_FS_READ) == -EACCES);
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
            /* `wifi save`: refused without a delivered record, before the temporary file exists; with one, the worker
             * writes the whole record. */
            wifi_save_caller = xTaskGetCurrentTaskHandle();
            assert(os_storage_wifi_save("/sunstone/wifi/saved", "/sunstone/wifi/.new") == -ENOENT);
            assert(os_storage_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_STAT,
                .path="/sunstone/wifi/saved"}) == -ENOENT);
            assert(os_storage_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_STAT,
                .path="/sunstone/wifi/.new"}) == -ENOENT);
            wifi_delivered = 1;
            assert(!os_storage_wifi_save("/sunstone/wifi/saved", "/sunstone/wifi/.new"));
            assert(os_storage_wifi_save("/sunstone/wifi/saved", "/sunstone/wifi/saved") == -EINVAL);
        }
        import_file(f, "/sunstone/ssh/authorized_keys", public_key);
        assert(!f->mkdir(f->ctx, "/ssh"));
        import_file(f, "/ssh/host_ed25519", host_key);
        if (damage) {
            int fd = f->open(f->ctx, "/sunstone/ssh/host_key", SSH_FS_WRITE|SSH_FS_CREATE|SSH_FS_TRUNCATE);
            assert(fd >= 0 && f->write(f->ctx, fd, UINT64_MAX, "?", 1) == 1 && !f->close(f->ctx, fd));
        }
    } else if (!strcmp(phase, "session")) {
        /* The startup pass found the two whole records with valid names. */
        assert(wifi_state == 2 && wifi_records == 3);
        unsigned seen = 0;
        for (unsigned i = 0; i < 3; ++i)
            seen |= !strcmp(wifi_names[i], "first") | !strcmp(wifi_names[i], "second") << 1 | !strcmp(wifi_names[i], "saved") << 2;
        assert(seen == 7);
        assert(!strcmp(board_name, "setup-fixture"));
        assert(os_storage_file_replace(SS_BOARD_NAME_PATH, "/sunstone/.name.tmp", "unused", 6) == -EROFS);
        assert(f->open(f->ctx, "/sunstone/ssh/host_key", SSH_FS_READ) == -EACCES);
        assert(f->open(f->ctx, "/SUNSTONE/SSH/HOST_KEY.TMP", SSH_FS_READ) == -EACCES);
        const char *path = "/sunstone/wifi/fixture";
        assert(f->open(f->ctx, path, SSH_FS_READ) == -EACCES);
        long fd = os_storage_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_OPEN,
            .path=path, .flags=SSH_FS_READ});
        assert(fd >= 0);
        char profile[13];
        assert(os_storage_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_READ,
            .fd=(int)fd, .data=profile, .bytes=sizeof profile}) == sizeof profile);
        assert(!memcmp(profile, "fixture bytes", sizeof profile));
        assert(!os_storage_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_CLOSE, .fd=(int)fd}));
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
            retire();
            return;
        }
        assert(!rc && (writes != before) == create);
        assert(!strcmp(board_name, "setup-fixture"));
        for (unsigned i = 0; i < 32; ++i) assert(seed[i] == i + 1);
        const uint8_t *keys;
        size_t n;
        assert(login_keys(&keys, &n) && n > 12 && !memcmp(keys, "ssh-ed25519 ", 12));
        assert(f->open(f->ctx, "/SUNSTONE/SSH/HOST_KEY", SSH_FS_READ) == -EACCES);
        assert(f->open(f->ctx, "/SSH/host_ed25519", SSH_FS_READ) == -EACCES);
        assert(f->open(f->ctx, "/sunstone/ssh/host_key.tmp", SSH_FS_READ) == -EACCES);
        assert(f->rename(f->ctx, "/SUNSTONE", "/other") < 0);
    }
    /* The created card retires through the stop's step; the others through the application's finish. */
    if (!strcmp(phase, "create")) stop_retire(); else retire();
    assert(os_storage_clean() && !registered && !pool && !owner_bytes);
    assert((writes != 0) == (grant != 0));
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    host_key = argv[3];
    public_key = argv[4];
    const char *mode = argv[2];
    bool legacy = !strcmp(mode, "rw") || !strcmp(mode, "ro") || !strcmp(mode, "unbound") || !strcmp(mode, "nogrant");
    card_write = strcmp(mode, "nogrant");
    bound = card_write && strcmp(mode, "unbound");
    grant = !strcmp(mode, "rw") || !strcmp(mode, "prepare") || !strcmp(mode, "create") || !strcmp(mode, "damage");
    disk = fopen(argv[1], grant ? "r+b" : "rb");
    assert(disk && !fseek(disk, 0, SEEK_END));
    sectors = (uint64_t)ftell(disk) / FWR_SECTOR;
    fact = (struct ss_input_fact){.address = (uintptr_t)bounds, .bytes = sizeof bounds};
    storage_digest_bytes(bounds, sizeof bounds, fact.sha256);
    if (!strcmp(mode, "unbound")) fact.sha256[31] ^= 1;
    /* A station that associates takes its networks from the card. */
    profile.network_reserved[0] = BOARD_RADIO_STAGE_SERVE;
    host_rtos_run(legacy ? run : card_config, (void *)mode, 3, 100000);
    assert(!fclose(disk));
    return 0;
}
