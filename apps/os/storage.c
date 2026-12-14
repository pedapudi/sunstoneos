/* The storage service (docs/sd-card.md, "The storage service"): the card's FAT32 data partition, mounted when the OS
 * starts, whatever the radio, SSH or network is doing. An image links it when its application lists
 * sunstone-a733-os-storage in LIBRARIES; the image is then write-capable (SUNSTONE_A733_OS_SD_WRITE).
 *
 * The write bounds are the session's first input. The runner admits that input as the card's bounds for every
 * write-capable image (tools/storage_bounds.py admit), so in such an image it is the session's storage authority, not
 * the application's data. The service checks it against the sealed session's input fact before the SD0 owner verifies
 * it against the card (apps/os/sd_owner.c). Bounds that the owner refuses leave the volume mounted read-only.
 *
 * One worker task owns the mounted volume and every file and directory descriptor. SSH, the shell, the Wi-Fi and
 * Bluetooth settings and the application reach the volume through its queue; none of them mounts, unmounts or closes
 * it. The worker's first work is the startup pass: open the card, mount the volume (a dirty volume is recovered here,
 * once, by this owner), read the board name and the Wi-Fi networks. The application's finish retires the service
 * (apps/os/application.c ss_finish): the queue drains, every descriptor closes and the volume is unmounted clean.
 *
 * A writable file needs one of the declared flush buffers. The first declaration (ss_storage_files, or SSH's on behalf
 * of its client) sizes them; before it, the volume serves metadata, the startup pass and no descriptors.
 *
 * A client may leave a request running when it goes away (an SSH channel that disconnects). Its copied operands and
 * its reserved close record then outlive it. */
#include "storage.h"
#include "quiesce.h"
#include "sd_hw.h"
#include "sunstone_log.h"
#include "sunstone_board_name.h"
#include "ssh_files.h"
#include "os-task.h"
#include "application.h"
#include "a733_smp_placement.h"
#include "a733_rt_partition.h"
#include "a733_storage_digest.h"
#include "sunstone_notify.h"
#include "sunstone_task_capacity.h"
#include "sunstone_storage.h"
#include "sunstone_session.h"
#include "sunstone_deadline.h"
#include "sd-file-region.h"
#include "event_groups.h"
#include <sunstone_stack_callbacks.h>
#include <stdatomic.h>
#include <errno.h>
#include <string.h>
#ifdef SUNSTONE_A733_OS_RADIO_SCAN
#include "wifi-card.h"
#include "../board/application.h"
const struct board_radio_profile *os_radio_profile(void);          /* apps/os/os.h */
#endif

void *sunstone_net_memory(size_t bytes);
void sunstone_net_memory_release(void *memory);
const struct ss_input_fact *os_session_inputs(unsigned *count);   /* apps/os/os.h */

_Static_assert(SS_FILE_READ == SSH_FS_READ && SS_FILE_WRITE == SSH_FS_WRITE && SS_FILE_CREATE == SSH_FS_CREATE &&
               SS_FILE_TRUNCATE == SSH_FS_TRUNCATE && SS_FILE_EXCLUSIVE == SSH_FS_EXCLUSIVE &&
               SS_FILE_APPEND == SSH_FS_APPEND, "the application's open flags are the volume adapter's");

/* delivered_wifi: the data is the session's delivered Wi-Fi record, which the worker reads itself (replace_job). */
struct replace_request { const char *path, *temp; const void *data; size_t bytes; bool delivered_wifi; };
struct declare_request { unsigned files; size_t each; };
struct exclusive_request { int (*run)(struct ssh_files *, void *); void *context; };

struct job {
    struct job *next;
    const struct declare_request *declare;
    const struct exclusive_request *exclusive;
    const struct replace_request *replace;
    struct ssh_file_request request;
    struct job *handle;          /* reserved close for a successful open */
    TaskHandle_t waiter;
    unsigned notify_index;
    bool done, canceled, owns_extent, settings;
    long result;
};

static void release_job(struct job *j)
{
    if (j->owns_extent) sunstone_net_memory_release(j);
    else vPortFree(j);
}

/* The startup pass's outcome: STARTING until the worker publishes MOUNTED or ABSENT, RETIRED after the finish. */
enum { STARTING, MOUNTED, ABSENT, RETIRED };
static _Atomic unsigned state;
static int mount_status;                 /* -(step << 8 | -status) of the step that left the volume ABSENT */
#define READY_BIT ((EventBits_t)1)
static StaticEventGroup_t ready_storage;
static EventGroupHandle_t ready_group;
static _Atomic(TaskHandle_t) main_waiting;

static struct ssh_files *mount;
static unsigned file_limit;
static TaskHandle_t worker, retire_waiter;
static StaticTask_t tcb;
SS_LINKED_TASKS(storage, tcb);
static struct job *head, *tail, *handles;
static bool admitting, retiring, clean, writable;
static uint8_t name_line[SS_BOARD_NAME_READ_BYTES];
static size_t name_bytes;

static bool opens(enum ssh_file_op op) { return op == SSH_FILE_OPEN || op == SSH_FILE_OPENDIR; }
static bool closes(enum ssh_file_op op) { return op == SSH_FILE_CLOSE || op == SSH_FILE_CLOSEDIR; }

/* Queue and handle-list links are protected by the task critical section. No volume operation or allocation
 * takes place in it. A close is queued after previously accepted reads and writes on the same descriptor. */
static void enqueue(struct job *j)
{
    j->next = NULL;
    if (tail) tail->next = j;
    else head = j;
    tail = j;
}

static struct job *take_handle(int fd, bool directory)
{
    enum ssh_file_op op = directory ? SSH_FILE_CLOSEDIR : SSH_FILE_CLOSE;
    struct job **p = &handles;
    while (*p && ((*p)->request.fd != fd || (*p)->request.op != op)) p = &(*p)->next;
    struct job *j = *p;
    if (j) *p = j->next;
    return j;
}

static long execute(struct ssh_file_request *r)
{
    const struct ssh_fs *f = &mount->fs;
    void *ctx = f->ctx;
    if (!writable) {
        switch (r->op) {
        case SSH_FILE_OPEN: if (r->flags != SSH_FS_READ) return -EROFS; break;
        case SSH_FILE_WRITE: case SSH_FILE_REMOVE: case SSH_FILE_MKDIR: case SSH_FILE_RMDIR:
        case SSH_FILE_RENAME: return -EROFS;
        default: break;
        }
    }
    switch (r->op) {
    case SSH_FILE_OPEN:
        /* The worker serializes ss_open and ss_close. Each writable descriptor
         * therefore has one of the registered flush buffers. A login reads its
         * private FAT cursor without consuming a regular-file descriptor. */
        if (mount->volume->open_files >= file_limit) return -EMFILE;
        return SS_STACK_CALL(ssh_volume_ops.open, f->open)(ctx, r->path, r->flags);
    case SSH_FILE_READ: return SS_STACK_CALL(ssh_volume_ops.read, f->read)(ctx, r->fd, r->offset, r->data, r->bytes);
    case SSH_FILE_WRITE: return SS_STACK_CALL(ssh_volume_ops.write, f->write)(ctx, r->fd, r->offset, r->data, r->bytes);
    case SSH_FILE_STAT: return SS_STACK_CALL(ssh_volume_ops.stat, f->stat)(ctx, r->path, &r->st);
    case SSH_FILE_FSTAT: return SS_STACK_CALL(ssh_volume_ops.fstat, f->fstat)(ctx, r->fd, &r->st);
    case SSH_FILE_CLOSE: return SS_STACK_CALL(ssh_volume_ops.close, f->close)(ctx, r->fd);
    case SSH_FILE_OPENDIR: return SS_STACK_CALL(ssh_volume_ops.opendir, f->opendir)(ctx, r->path);
    case SSH_FILE_READDIR: return SS_STACK_CALL(ssh_volume_ops.readdir, f->readdir)(ctx, r->fd, r->data, r->bytes, &r->st);
    case SSH_FILE_CLOSEDIR: return SS_STACK_CALL(ssh_volume_ops.closedir, f->closedir)(ctx, r->fd);
    case SSH_FILE_REMOVE: return SS_STACK_CALL(ssh_volume_ops.remove, f->remove)(ctx, r->path);
    case SSH_FILE_MKDIR: return SS_STACK_CALL(ssh_volume_ops.mkdir, f->mkdir)(ctx, r->path);
    case SSH_FILE_RMDIR: return SS_STACK_CALL(ssh_volume_ops.rmdir, f->rmdir)(ctx, r->path);
    case SSH_FILE_RENAME: return SS_STACK_CALL(ssh_volume_ops.rename, f->rename)(ctx, r->path, r->path2);
    case SSH_FILE_SYNC: return ss_fsync(mount->volume, r->fd);
    }
    return -EINVAL;
}

/* The served root is the volume root. Reject non-canonical operands even when the caller bypasses the
 * shell resolver (for example, an interpreter hook). FAT exposes the parent entry inside subdirectories. */
static bool rooted(const char *path)
{
    if (!path || *path++ != '/') return false;
    if (!*path) return true;
    for (;;) {
        const char *begin = path;
        while (*path && *path != '/') ++path;
        size_t n = (size_t)(path - begin);
        if (!n || (begin[0] == '.' && (n == 1 || (n == 2 && begin[1] == '.')))) return false;
        if (!*path) return true;
        ++path;
    }
}

static int replace_file(const struct replace_request *r)
{
    if (!writable) return -EROFS;
    if (mount->volume->open_files >= file_limit) return -EMFILE;
    const struct ssh_fs *fs = &mount->fs;
    int fd = SS_STACK_CALL(ssh_volume_ops.open, fs->open)(fs->ctx, r->temp,
        SSH_FS_WRITE | SSH_FS_CREATE | SSH_FS_TRUNCATE);
    if (fd < 0) return fd;
    long written = SS_STACK_CALL(ssh_volume_ops.write, fs->write)(fs->ctx, fd, 0, r->data, r->bytes);
    int rc = SS_STACK_CALL(ssh_volume_ops.close, fs->close)(fs->ctx, fd);
    if (rc < 0) clean = false;
    if (written < 0) rc = (int)written;
    else if ((size_t)written != r->bytes) rc = -EIO;
    if (!rc) rc = SS_STACK_CALL(ssh_volume_ops.rename, fs->rename)(fs->ctx, r->temp, r->path);
    if (rc < 0)
        (void)SS_STACK_CALL(ssh_volume_ops.remove, fs->remove)(fs->ctx, r->temp);
    return rc;
}

/* The session's delivered Wi-Fi record as a card network file (`wifi save`). Only an EL1 task can read the record's span,
 * so the worker, which runs at EL1, encodes it into its own stack and wipes that copy; the record never enters the
 * caller's memory. A refusal (no delivered record) comes before the temporary file exists. The written bytes then
 * pass through the volume's buffers as every card network file's do. */
static int replace_job(const struct replace_request *r)
{
#ifdef SUNSTONE_A733_OS_RADIO_SCAN
    if (r->delivered_wifi) {
        uint8_t record[OS_WIFI_CARD_BYTES];
        int rc = os_wifi_delivered_card_record(record);
        if (!rc) rc = replace_file(&(struct replace_request){ r->path, r->temp, record, sizeof record, false });
        volatile uint8_t *p = record;
        for (size_t i = 0; i < sizeof record; ++i) p[i] = 0;
        return rc;
    }
#endif
    return r->delivered_wifi ? -ENOENT : replace_file(r);
}

/* The FAT buffers live for the mount. The data pool stays registered until the card owner acknowledges
 * its release; an uncertain controller retains it through the end of the image. */
static struct {
    struct ssh_files files;
    struct ss_fs fs;
    struct fwr_volume volume;
    struct fwr_config config;
    uint8_t *pool;
    size_t pool_bytes, each;
    bool registered, mounted;
} card;

/* The first declaration sizes the flush buffers: files writable descriptors of each bytes, one registered region. A
 * later declaration that fits inside it is satisfied by it. */
static long declare(const struct declare_request *d)
{
    if (!d->files || !d->each || d->each % FWR_SECTOR || d->each > SIZE_MAX / d->files) return -EINVAL;
    if (file_limit) return d->files <= file_limit && d->each <= card.each ? 0 : -EBUSY;
    if (writable) {
        uint8_t *pool = sunstone_net_memory((size_t)d->files * d->each);
        if (!pool) return -ENOMEM;
        if (!os_sd_file_region(pool, (size_t)d->files * d->each)) {
            sunstone_net_memory_release(pool);
            return -EIO;
        }
        card.pool = pool;
        card.pool_bytes = (size_t)d->files * d->each;
        card.registered = true;
    }
    if (ss_fs_init_files(&card.fs, &card.volume, card.pool, d->each, writable ? d->files : 0)) return -EINVAL;
    card.each = d->each;
    file_limit = d->files;
    return 0;
}

static int validate(const struct ssh_file_request *r, bool borrowed)
{
    if (!r || (unsigned)r->op > SSH_FILE_SYNC) return -EINVAL;
    switch (r->op) {
    case SSH_FILE_RENAME: if (!rooted(r->path2)) return -EINVAL; /* fall through */
    case SSH_FILE_OPEN: case SSH_FILE_OPENDIR: case SSH_FILE_REMOVE: case SSH_FILE_STAT:
    case SSH_FILE_MKDIR: case SSH_FILE_RMDIR: return rooted(r->path) ? 0 : -EINVAL;
    case SSH_FILE_READ: case SSH_FILE_WRITE: case SSH_FILE_READDIR:
        if (r->bytes && !r->data && (r->op == SSH_FILE_WRITE || borrowed)) return -EINVAL;
        break;
    default: break;
    }
    return r->fd < 0 ? -EBADF : 0;
}

static int post(const struct ssh_file_request *r, bool borrowed, bool settings, struct job **out)
{
    int rc = validate(r, borrowed);
    if (rc) return rc;
    TaskHandle_t waiter = xTaskGetCurrentTaskHandle();
    unsigned index = borrowed ? SS_NOTIFY_REQUEST_WAIT : SS_NOTIFY_OWN;
    if (closes(r->op)) {
        /* The close record was allocated before open. Closing a file, including a writer's final flush,
         * must still work after the allocator runs out of room. */
        taskENTER_CRITICAL();
        struct job *j = admitting ? take_handle(r->fd, r->op == SSH_FILE_CLOSEDIR) : NULL;
        if (j) {
            *j = (struct job){ .request = *r, .waiter = waiter, .notify_index = index };
            enqueue(j);
        } else rc = admitting ? -EBADF : -ENODEV;
        taskEXIT_CRITICAL();
        if (rc) return rc;
        *out = j;
        xTaskNotifyGive(worker);
        return 0;
    }
    size_t data = borrowed ? 0 : r->bytes;
    size_t a = !borrowed && r->path ? strlen(r->path) + 1 : 0;
    size_t b = !borrowed && r->path2 ? strlen(r->path2) + 1 : 0;
    if (a > SIZE_MAX - sizeof(struct job) || b > SIZE_MAX - sizeof(struct job) - a ||
        data > SIZE_MAX - sizeof(struct job) - a - b) return -ENOMEM;
    /* Copied paths and stream buffers share a kernel-owned extent with their ticket. Synchronous calls
     * borrow their operands, so only their small ticket needs space on the RTOS heap. */
    bool staged = a || b || data;
    struct job *j = staged ? sunstone_net_memory(sizeof *j + a + b + data) : pvPortMalloc(sizeof *j);
    if (!j) return -ENOMEM;
    *j = (struct job){ .request = *r, .waiter = waiter, .notify_index = index, .owns_extent = staged, .settings = settings };
    if (opens(r->op)) {
        j->handle = pvPortMalloc(sizeof *j->handle);
        if (!j->handle) { release_job(j); return -ENOMEM; }
        *j->handle = (struct job){ .request.op = r->op == SSH_FILE_OPEN ? SSH_FILE_CLOSE : SSH_FILE_CLOSEDIR,
                                   .canceled = true };
    }
    char *p = (char *)(j + 1);
    if (a) { j->request.path = memcpy(p, r->path, a); p += a; }
    if (b) { j->request.path2 = memcpy(p, r->path2, b); p += b; }
    if (!borrowed) {
        j->request.data = p;
        if (r->op == SSH_FILE_WRITE && data) memcpy(p, r->data, data);
    }
    taskENTER_CRITICAL();
    if (!admitting) rc = -ENODEV;
    else enqueue(j);
    taskEXIT_CRITICAL();
    if (rc) {
        if (j->handle) vPortFree(j->handle);
        release_job(j);
        return rc;
    }
    *out = j;
    xTaskNotifyGive(worker);
    return 0;
}

static int submit(void *unused, const struct ssh_file_request *r, void **ticket)
{
    (void)unused;
    struct job *j;
    if (!ticket) return -EINVAL;
    int rc = post(r, false, false, &j);
    if (!rc) *ticket = j;
    return rc;
}

static int poll(void *unused, void *ticket, struct ssh_file_request *out, long *result)
{
    (void)unused;
    struct job *j = ticket;
    taskENTER_CRITICAL();
    bool done = j->done;
    bool online = admitting;
    taskEXIT_CRITICAL();
    if (!done) return 0;
    *result = opens(j->request.op) && !online ? -ENODEV : j->result;
    size_t bytes = 0;
    if (*result > 0 && j->request.op == SSH_FILE_READ) bytes = (size_t)*result;
    if (*result == 1 && j->request.op == SSH_FILE_READDIR) bytes = strlen(j->request.data) + 1;
    if (bytes && (!out || !out->data || bytes > out->bytes)) *result = -ENOBUFS;
    else if (bytes && out->data != j->request.data) memcpy(out->data, j->request.data, bytes);
    if (out) out->st = j->request.st;
    release_job(j);
    return 1;
}

static void abandon_locked(int fd, bool directory)
{
    struct job *h = take_handle(fd, directory);
    if (h) enqueue(h);
}

static void abandon(void *unused, int fd, bool directory)
{
    (void)unused;
    taskENTER_CRITICAL();
    abandon_locked(fd, directory);
    taskEXIT_CRITICAL();
    xTaskNotifyGive(worker);
}

static void cancel(void *unused, void *ticket)
{
    (void)unused;
    struct job *j = ticket;
    taskENTER_CRITICAL();
    bool done = j->done;
    j->canceled = true;
    if (done && opens(j->request.op) && j->result >= 0)
        abandon_locked((int)j->result, j->request.op == SSH_FILE_OPENDIR);
    taskEXIT_CRITICAL();
    if (done) release_job(j);
    xTaskNotifyGive(worker);
}

/* The waiter learns of the result through its notification index; the application's main task waits in its OS wait,
 * which the same wake ends (call_borrowed). */
static void wake(TaskHandle_t waiter, unsigned index)
{
    xTaskNotifyGiveIndexed(waiter, index);
    if (waiter == os_application_main_task()) os_application_wake_task(waiter);
}

static void serve(struct job *j)
{
    taskENTER_CRITICAL();
    bool skip = j->canceled && !closes(j->request.op);
    taskEXIT_CRITICAL();
    long result;
    mount->settings_access = j->settings;
    if (j->declare) result = declare(j->declare);
    else if (j->exclusive)
        result = SS_STACK_CALL(storage_exclusive.run, j->exclusive->run)(mount, j->exclusive->context);
    else if (j->replace) result = replace_job(j->replace);
    else result = skip ? -ECANCELED : execute(&j->request);
    mount->settings_access = false;
    struct job *unused = j->handle;
    taskENTER_CRITICAL();
    if (unused && result >= 0) {
        unused->request.fd = (int)result;
        if (j->canceled) enqueue(unused);
        else { unused->next = handles; handles = unused; }
        unused = NULL;
    }
    j->handle = NULL;
    bool discard = j->canceled;
    if (closes(j->request.op) && result < 0) clean = false;
    /* Once done is set the waiter may release the job: keep what the wake needs. */
    const TaskHandle_t waiter = j->waiter;
    const unsigned index = j->notify_index;
    j->done = true;
    j->result = result;
    taskEXIT_CRITICAL();
    if (!discard) wake(waiter, index);
    if (unused) vPortFree(unused);
    if (discard) release_job(j);
}

static void *zalloc(void *ctx, size_t bytes)
{
    (void)ctx;
    void *p = sunstone_net_memory(bytes);
    if (p) memset(p, 0, bytes);
    return p;
}
static void release(void *ctx, void *p, size_t bytes)
{
    (void)ctx;
    if (!p) return;
    volatile uint8_t *v = p;
    for (size_t i = 0; i < bytes; ++i) v[i] = 0;   /* login keys and listings leave nothing behind */
    sunstone_net_memory_release(p);
}
/* The adapter's directory listings and login keys come from the kernel-owned allocator. */
static const struct ssh_env environment = { .alloc = zalloc, .release = release };

static void wipe(void *p, size_t bytes)
{
    volatile uint8_t *v = p;
    while (bytes--) *v++ = 0;
}

/* Unmount and release the buffers. A volume with a descriptor still open (a failed close) stays dirty, and the next
 * mount recovers it. */
static int release_card(void)
{
    bool ok = true;
    if (card.mounted) {
        ssh_files_forget_keys(&card.files);
        if (writable && fwr_unmount(&card.volume) != FWR_OK) ok = false;
        card.mounted = false;
    }
    if (card.registered && os_sd_release_file_region(card.pool, card.pool_bytes)) card.registered = false;
    if (!card.registered && card.pool) sunstone_net_memory_release(card.pool);
    struct fwr_config *c = &card.config;
    if (c->cluster_buffer) release(NULL, c->cluster_buffer, c->cluster_buffer_bytes);
    if (c->fat_window) release(NULL, c->fat_window, 2u * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR);
    if (c->recovery_bitmap) release(NULL, c->recovery_bitmap, c->recovery_bitmap_bytes);
    *c = (struct fwr_config){0};
    if (!card.registered) card.pool = NULL;
    return ok && !card.registered;
}

static int mount_failed(unsigned step, int status)
{
    (void)release_card();
    return -(int)(step << 8 | ((unsigned)-status & 255u));
}

/* The session's first input, checked against its fact in the sealed session: the bytes the runner admitted. */
static int session_bounds(const uint8_t **blob, size_t *bytes)
{
    unsigned inputs = 0;
    const struct ss_input_fact *in = os_session_inputs(&inputs);
    if (!in || !inputs || !in[0].bytes) return 0;
    const uint8_t *p = (const uint8_t *)(uintptr_t)in[0].address;
    uint8_t hash[32];
    storage_digest_bytes(p, (size_t)in[0].bytes, hash);
    if (memcmp(hash, in[0].sha256, sizeof hash)) return 0;
    *blob = p;
    *bytes = (size_t)in[0].bytes;
    return 1;
}

/* Open the card under the session's bounds, or for reading when the owner refuses them, and mount the volume.
 * Steps: 1 memory, 3 device, 4 probe, 5 mount, 6 file table, 7 private directories, 9 no session bounds, 10 card. */
static int mount_card(void)
{
    const uint8_t *blob;
    size_t bytes;
    if (!session_bounds(&blob, &bytes)) return -(9 << 8);
    if (!os_sd_writes_enable(blob, bytes) && !os_sd_reads_open()) return -(10 << 8);
    writable = os_sd_file_writable();
    struct fwr_config *c = &card.config;
    if (!os_sd_file_device(&c->device)) return mount_failed(3, 0);
    uint8_t sector[FWR_SECTOR];
    int rc = fwr_probe(&c->device, sector, &c->base, &c->sectors, &c->cluster_buffer_bytes, &c->recovery_bitmap_bytes);
    if (rc) return mount_failed(4, rc);
    c->cluster_buffer = zalloc(NULL, c->cluster_buffer_bytes);
    c->fat_window = zalloc(NULL, 2u * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR);
    if (writable) c->recovery_bitmap = zalloc(NULL, c->recovery_bitmap_bytes);
    if (!c->cluster_buffer || !c->fat_window || (writable && !c->recovery_bitmap))
        return mount_failed(1, 0);
    SS_STACK_TARGET(fwr_config.now, 0);
    if ((rc = fwr_mount(&card.volume, c))) return mount_failed(5, rc);
    card.mounted = true;
    os_log_milestone("card mounted");
    if (ss_fs_init_files(&card.fs, &card.volume, NULL, FWR_SECTOR, 0)) return mount_failed(6, FWR_INVALID);
    SS_STACK_TABLE(ssh_env.alloc, environment, alloc);
    SS_STACK_TABLE(ssh_env.release, environment, release);
    ssh_files_init(&card.files, &card.fs, &environment);
    if ((rc = ssh_files_find_identity(&card.files)) < 0) return mount_failed(7, rc);
    if (fwr_read(&card.volume, SS_BOARD_NAME_PATH, 0, name_line, sizeof name_line, &name_bytes) != FWR_OK) name_bytes = 0;
    return 1;
}

#ifdef SUNSTONE_A733_OS_RADIO_SCAN
/* The Wi-Fi networks under /sunstone/wifi, for the radio owner, which waits for this pass while it is loading
 * (apps/board/radio.c). A record holds a secret: it is read into this stack, and the volume's cluster buffer, through
 * which the read passed, is wiped. */
static void wifi_networks(void)
{
    if (!os_wifi_card_loading()) return;
    struct ss_dir dir;
    if (card.mounted && !ss_opendir(&card.fs, "/sunstone/wifi", &dir)) {
        static const char prefix[] = "/sunstone/wifi/";
        char path[sizeof prefix + OS_WIFI_NAME_BYTES];
        char *name = path + sizeof prefix - 1;
        struct ss_stat st;
        memcpy(path, prefix, sizeof prefix - 1);
        uint8_t record[OS_WIFI_CARD_BYTES];
        int rc;
        while ((rc = ss_readdir(&card.fs, &dir, name, OS_WIFI_NAME_BYTES, &st)) != 0) {
            if (rc == -ENAMETOOLONG) continue;
            if (rc < 0) break;
            if (st.is_directory || st.size != sizeof record || !os_wifi_name_valid(name)) continue;
            size_t got = 0;
            if (fwr_read(&card.volume, path, 0, record, sizeof record, &got) == FWR_OK && got == sizeof record)
                (void)os_wifi_card_load(name, record);
            wipe(record, sizeof record);
        }
        wipe(card.config.cluster_buffer, card.config.cluster_buffer_bytes);
        /* A record's sector also passed through the SD owner's read bounce buffer (apps/os/large_sd.c sd_read): read
         * the volume's boot sector through it so no record stays there. */
        uint8_t sector[FWR_SECTOR];
        const struct fwr_device *d = &card.config.device;
        (void)SS_STACK_CALL(fwr_device.read, d->read)(d->context, card.config.base, 1, sector);
    }
    os_wifi_card_loaded();
    if (board.handles[5]) xTaskNotifyGive(board.handles[5]);   /* the radio owner, waiting for the networks */
}
#endif

static void publish(unsigned outcome)
{
    atomic_store_explicit(&state, outcome, memory_order_release);
    (void)xEventGroupSetBits(ready_group, READY_BIT);
    TaskHandle_t m = atomic_load(&main_waiting);
    if (m) os_application_wake_task(m);
}

static void storage_worker(void *unused)
{
    (void)unused;
    mount_status = mount_card();
    if (mount_status == 1) {
        mount = &card.files;
        taskENTER_CRITICAL();
        admitting = clean = true;
        taskEXIT_CRITICAL();
    }
#ifdef SUNSTONE_A733_OS_RADIO_SCAN
    wifi_networks();
#endif
    publish(mount_status == 1 ? MOUNTED : ABSENT);
    for (;;) {
        taskENTER_CRITICAL();
        struct job *j = head;
        bool retired = false;
        if (j) {
            head = j->next;
            if (!head) tail = NULL;
        } else if (retiring) {
            j = handles;
            if (j) handles = j->next;
            else retired = true;
        }
        taskEXIT_CRITICAL();
        if (j) { serve(j); continue; }
        if (retired) {
            if (mount && !release_card()) clean = false;
            mount = NULL;
            taskENTER_CRITICAL();
            retiring = false;
            TaskHandle_t waiter = retire_waiter;
            atomic_store_explicit(&state, RETIRED, memory_order_release);
            taskEXIT_CRITICAL();
            if (waiter) os_application_wake_task(waiter);
        }
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

/* --- OS start ----------------------------------------------------------------------------------------------------- */
/* The worker drives the SD0 owner's requests and the volume's buffers from the kernel's table. */
int os_storage_task_privileged(void (*entry)(void *), void *context) { return !context && entry == storage_worker; }
int os_storage_pins(struct a733_pin_handoff *pins) { return pins != NULL; }
static enum os_quiesce_result storage_quiesce_step(struct os_quiesce *);
static struct os_quiesce storage_quiesce;
int os_storage_start(void)
{
    ready_group = xEventGroupCreateStatic(&ready_storage);
    if (!ready_group) return 0;
    SS_STACK_TARGET(os_quiesce.step, storage_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    if (!os_quiesce_register(&storage_quiesce)) return 0;
#ifdef SUNSTONE_A733_OS_RADIO_SCAN
    /* A station that associates and holds no uploaded credential takes its networks from this pass. The stage is the
     * station's (board_radio_stage): without the radio device the station stays off and reads nothing. */
    const struct board_radio_profile *profile = os_radio_profile();
    if (profile && board_radio_stage_associates(board_radio_stage(profile))) (void)os_wifi_card_begin();
#endif
    worker = os_guarded_task_create_affinity(storage_worker, "storage", 48u * 1024u / sizeof(StackType_t), NULL,
        tskIDLE_PRIORITY + 2, &tcb, a733_rt_effective_service_mask());
    return worker != NULL;
}

/* --- clients ------------------------------------------------------------------------------------------------------ */
static int started(void *unused)
{
    (void)unused;
    return atomic_load_explicit(&state, memory_order_acquire) != STARTING;
}
/* Wait for the startup pass. The application's main task waits in its OS wait, which publish ends; any other task on
 * the event bit, which stays set. */
static unsigned wait_started(void)
{
    if (!started(NULL)) {
        TaskHandle_t self = xTaskGetCurrentTaskHandle();
        if (self == os_application_main_task()) {
            atomic_store(&main_waiting, self);
            while (!started(NULL))
                if (os_application_wait_ready(UINT64_MAX, started, NULL) ==
                    SUNSTONE_DEADLINE_ERROR) break;
            atomic_store(&main_waiting, NULL);
        } else (void)xEventGroupWaitBits(ready_group, READY_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    }
    return atomic_load_explicit(&state, memory_order_acquire);
}

static int job_done(void *context)
{
    struct job *j = context;
    taskENTER_CRITICAL();
    bool done = j->done;
    taskEXIT_CRITICAL();
    return done;
}

/* The caller keeps the request and its operands on the stack until the owner replies. */
static int call_borrowed(struct job *j)
{
    if (wait_started() != MOUNTED) return -ENODEV;
    j->waiter = xTaskGetCurrentTaskHandle();
    j->notify_index = SS_NOTIFY_REQUEST_WAIT;
    taskENTER_CRITICAL();
    bool online = admitting;
    if (online) enqueue(j);
    taskEXIT_CRITICAL();
    if (!online) return -ENODEV;
    xTaskNotifyGive(worker);
    const bool main_task = j->waiter == os_application_main_task();
    while (!job_done(j)) {
        if (main_task) (void)os_application_wait_ready(UINT64_MAX, job_done, j);
        else (void)ulTaskNotifyTakeIndexed(SS_NOTIFY_REQUEST_WAIT, pdTRUE, portMAX_DELAY);
    }
    return (int)j->result;
}

int os_storage_mounted(void)
{
    const unsigned s = wait_started();
    if (s == MOUNTED) return writable ? 2 : 1;
    return s == ABSENT ? mount_status : -ENODEV;
}

int os_storage_declare(unsigned files, size_t each)
{
    const struct declare_request d = { files, each };
    struct job j = { .declare = &d };
    return call_borrowed(&j);
}

int os_storage_exclusive(int (*run)(struct ssh_files *, void *), void *context)
{
    const struct exclusive_request e = { run, context };
    struct job j = { .exclusive = &e, .settings = true };
    return call_borrowed(&j);
}

size_t os_storage_board_name(uint8_t line[SS_BOARD_NAME_READ_BYTES])
{
    if (wait_started() != MOUNTED) return 0;
    memcpy(line, name_line, name_bytes);
    return name_bytes;
}

int os_storage_file_replace(const char *path, const char *temp, const void *data, size_t bytes)
{
    if (!rooted(path) || !rooted(temp) || !strcmp(path, temp) || (!data && bytes)) return -EINVAL;
    const struct replace_request replace = { path, temp, data, bytes, false };
    struct job j = { .replace = &replace, .settings = true };
    return call_borrowed(&j);
}

int os_storage_wifi_save(const char *path, const char *temp)
{
    if (!rooted(path) || !rooted(temp) || !strcmp(path, temp)) return -EINVAL;
    const struct replace_request replace = { path, temp, NULL, 0, true };
    struct job j = { .replace = &replace, .settings = true };
    return call_borrowed(&j);
}

static long file_call(struct ssh_file_request *r, bool settings)
{
    if (wait_started() != MOUNTED) return -ENODEV;
    struct job *j;
    int rc = post(r, true, settings, &j);
    if (rc) return rc;
    long result;
    const bool main_task = xTaskGetCurrentTaskHandle() == os_application_main_task();
    while (!poll(NULL, j, r, &result)) {
        if (main_task) (void)os_application_wait_ready(UINT64_MAX, job_done, j);
        else (void)ulTaskNotifyTakeIndexed(SS_NOTIFY_REQUEST_WAIT, pdTRUE, portMAX_DELAY);
    }
    return result;
}

long os_storage_file_call(struct ssh_file_request *r) { return file_call(r, false); }
long os_storage_settings_file_call(struct ssh_file_request *r) { return file_call(r, true); }

static const struct ssh_file_ops async = { NULL, submit, poll, cancel, abandon };
const struct ssh_file_ops *os_storage_file_queue(void)
{
    SS_STACK_TABLE(ssh_file_ops.submit, async, submit);
    SS_STACK_TABLE(ssh_file_ops.poll, async, poll);
    SS_STACK_TABLE(ssh_file_ops.cancel, async, cancel);
    SS_STACK_TABLE(ssh_file_ops.abandon, async, abandon);
    return wait_started() == MOUNTED ? &async : NULL;
}

/* Blocking calls lend their buffers to the worker until the completion notification. SFTP uses offsets;
 * sequential stream callers may pass UINT64_MAX. */
static int sync_open(void *c, const char *p, unsigned flags)
{ (void)c; return (int)os_storage_file_call(&(struct ssh_file_request){.op=SSH_FILE_OPEN,.path=p,.flags=flags}); }
static long sync_read(void *c, int fd, uint64_t off, void *buf, size_t n)
{ (void)c; return os_storage_file_call(&(struct ssh_file_request){.op=SSH_FILE_READ,.fd=fd,.offset=off,.data=buf,.bytes=n}); }
static long sync_write(void *c, int fd, uint64_t off, const void *buf, size_t n)
{ (void)c; return os_storage_file_call(&(struct ssh_file_request){.op=SSH_FILE_WRITE,.fd=fd,.offset=off,.data=(void *)buf,.bytes=n}); }
static int sync_close(void *c, int fd)
{ (void)c; return (int)os_storage_file_call(&(struct ssh_file_request){.op=SSH_FILE_CLOSE,.fd=fd}); }
static int sync_stat(void *c, const char *p, struct ssh_fs_stat *st)
{
    (void)c;
    struct ssh_file_request r = {.op=SSH_FILE_STAT,.path=p};
    int rc = (int)os_storage_file_call(&r);
    if (!rc) *st = r.st;
    return rc;
}
static int sync_fstat(void *c, int fd, struct ssh_fs_stat *st)
{
    (void)c;
    struct ssh_file_request r = {.op=SSH_FILE_FSTAT,.fd=fd};
    int rc = (int)os_storage_file_call(&r);
    if (!rc) *st = r.st;
    return rc;
}
static int sync_opendir(void *c, const char *p)
{ (void)c; return (int)os_storage_file_call(&(struct ssh_file_request){.op=SSH_FILE_OPENDIR,.path=p}); }
static int sync_readdir(void *c, int fd, char *buf, size_t n, struct ssh_fs_stat *st)
{
    (void)c;
    struct ssh_file_request r = {.op=SSH_FILE_READDIR,.fd=fd,.data=buf,.bytes=n};
    int rc = (int)os_storage_file_call(&r);
    if (rc == 1) *st = r.st;
    return rc;
}
static int sync_closedir(void *c, int fd)
{ (void)c; return (int)os_storage_file_call(&(struct ssh_file_request){.op=SSH_FILE_CLOSEDIR,.fd=fd}); }
static int sync_remove(void *c, const char *p)
{ (void)c; return (int)os_storage_file_call(&(struct ssh_file_request){.op=SSH_FILE_REMOVE,.path=p}); }
static int sync_mkdir(void *c, const char *p)
{ (void)c; return (int)os_storage_file_call(&(struct ssh_file_request){.op=SSH_FILE_MKDIR,.path=p}); }
static int sync_rmdir(void *c, const char *p)
{ (void)c; return (int)os_storage_file_call(&(struct ssh_file_request){.op=SSH_FILE_RMDIR,.path=p}); }
static int sync_rename(void *c, const char *a, const char *b)
{ (void)c; return (int)os_storage_file_call(&(struct ssh_file_request){.op=SSH_FILE_RENAME,.path=a,.path2=b}); }

const struct ssh_fs *os_storage_file_system(void)
{
    static const struct ssh_fs fs = { sync_open, sync_read, sync_write, sync_close, sync_stat, sync_fstat,
        sync_opendir, sync_readdir, sync_closedir, sync_remove, sync_mkdir, sync_rmdir, sync_rename, NULL };
    SS_STACK_TABLE(ssh_fs.open, fs, open);
    SS_STACK_TABLE(ssh_fs.read, fs, read);
    SS_STACK_TABLE(ssh_fs.write, fs, write);
    SS_STACK_TABLE(ssh_fs.close, fs, close);
    SS_STACK_TABLE(ssh_fs.stat, fs, stat);
    SS_STACK_TABLE(ssh_fs.fstat, fs, fstat);
    SS_STACK_TABLE(ssh_fs.opendir, fs, opendir);
    SS_STACK_TABLE(ssh_fs.readdir, fs, readdir);
    SS_STACK_TABLE(ssh_fs.closedir, fs, closedir);
    SS_STACK_TABLE(ssh_fs.remove, fs, remove);
    SS_STACK_TABLE(ssh_fs.mkdir, fs, mkdir);
    SS_STACK_TABLE(ssh_fs.rmdir, fs, rmdir);
    SS_STACK_TABLE(ssh_fs.rename, fs, rename);
    return os_storage_file_queue() ? &fs : NULL;
}

/* The application's finish: close admission, drain the accepted requests, close every remaining descriptor and
 * unmount (the worker does each step); os_storage_retired then holds. */
void os_storage_retire(void)
{
    if (wait_started() != MOUNTED) return;
    taskENTER_CRITICAL();
    if (admitting) {
        admitting = false;
        retiring = true;
        retire_waiter = xTaskGetCurrentTaskHandle();
    }
    taskEXIT_CRITICAL();
    xTaskNotifyGive(worker);
}
int os_storage_retired(void) { return atomic_load_explicit(&state, memory_order_acquire) != MOUNTED; }

/* A stop's storage step (apps/os/cpu-return.c), in the QUEUES class after the application's, so the volume is unmounted
 * before the SD0 owner closes the card in DEVICES (apps/os/sd_owner.c): the same retirement as the application's finish,
 * asked without waiting. Its bound counts the writes left: each queued job's flush buffer, the declared buffers (the
 * dirty data a close can still flush), and per declared file a directory entry, a FAT run and its second FAT copy, plus
 * the unmount's FSInfo and clean flag; each write is one SD0 write command, bounded by OS_SD_WRITE_US (sd_hw.h, from the
 * SD specification's busy bound, not a measured p99). */
static uint64_t retire_bound(void)
{
    const uint64_t chunk = (uint64_t)OS_SD_SECTORS * 512u;
    uint64_t jobs = 0;
    taskENTER_CRITICAL();
    for (const struct job *j = head; j; j = j->next) ++jobs;
    taskEXIT_CRITICAL();
    const uint64_t each = card.each ? (card.each + chunk - 1) / chunk : 0;
    const uint64_t writes = jobs * (each ? each : 1) + (card.pool_bytes + chunk - 1) / chunk + 3u * file_limit + 2u;
    return writes * OS_SD_WRITE_US;
}
/* Weak: the host checks link no resident stop. */
extern int os_stop_resident(void) __attribute__((weak));
static enum os_quiesce_result storage_quiesce_step(struct os_quiesce *q)
{
    /* The returning lifetime keeps its order (power-plan D1): the application's finish unmounts, and a failure return
     * leaves the volume to the SD0 owner's close as before. */
    if (!os_stop_resident || !os_stop_resident()) return OS_QUIESCE_DONE;
    const unsigned s = atomic_load_explicit(&state, memory_order_acquire);
    if (s == STARTING) return OS_QUIESCE_PENDING;
    if (s != MOUNTED) return OS_QUIESCE_DONE;
    if (!q->bound_us) q->bound_us = retire_bound();
    taskENTER_CRITICAL();
    if (admitting) { admitting = false; retiring = true; }
    taskEXIT_CRITICAL();
    xTaskNotifyGive(worker);
    return OS_QUIESCE_PENDING;
}
static struct os_quiesce storage_quiesce = {.owner = OS_QUIESCE_STORAGE_SERVICE, .order = OS_QUIESCE_QUEUES,
    .step = storage_quiesce_step};
int os_storage_clean(void) { return clean; }

/* --- the application kit (include/sunstone_storage.h) ------------------------------------------------------------- */
int ss_storage_mounted(void) { return os_storage_mounted(); }
int ss_storage_files(unsigned files, size_t each) { return os_storage_declare(files, each); }
int ss_file_open(const char *path, unsigned flags) { return sync_open(NULL, path, flags); }
long ss_file_read(int fd, uint64_t offset, void *data, size_t bytes) { return sync_read(NULL, fd, offset, data, bytes); }
long ss_file_write(int fd, uint64_t offset, const void *data, size_t bytes) { return sync_write(NULL, fd, offset, data, bytes); }
int ss_file_close(int fd) { return sync_close(NULL, fd); }
int ss_file_stat(const char *path, uint64_t *size, int *directory)
{
    struct ssh_fs_stat st;
    int rc = sync_stat(NULL, path, &st);
    if (!rc) {
        if (size) *size = st.size;
        if (directory) *directory = st.directory;
    }
    return rc;
}
int ss_file_mkdir(const char *path) { return sync_mkdir(NULL, path); }
int ss_file_remove(const char *path) { return sync_remove(NULL, path); }
int ss_file_rename(const char *from, const char *to) { return sync_rename(NULL, from, to); }
