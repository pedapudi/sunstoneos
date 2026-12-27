/* The storage service (docs/sd-card.md, "The storage service"): the volume, a FAT32 file system mounted when the OS
 * starts, whatever the radio, SSH or network is doing. It is a core service in every image, and the application's main
 * task starts after the mount has settled (os_storage_settled).
 *
 * Where the volume is follows the boot (os_boot): a card boot mounts the FAT32 partition of the microSD card, and a
 * bench boot mounts the FAT32 image that the runner placed in DRAM, through a RAM block device under the same FAT32
 * code. A board with neither has no volume: every file call returns -ENODEV and the OS runs on.
 *
 * The card's volume is writable when the SD0 owner bound the card's write fence, which it derives from the card's own
 * partition table (apps/os/sd_owner.c, include/a733_storage_fence.h); otherwise it is mounted read-only. The bench
 * volume is always writable.
 *
 * One worker task owns the mounted volume and every file and directory descriptor. SSH, the shell, the Wi-Fi and
 * Bluetooth settings and the application reach the volume through its queue; none of them mounts, unmounts or closes
 * it. The worker's first work is the startup pass: open the device, mount the volume (a dirty volume is recovered here,
 * once, by this owner), read the device options and the Wi-Fi networks. The volume serves for as long as the OS runs: SSH
 * and the shell use it after an application has ended. Only the OS stop retires the service (storage_quiesce_step):
 * the queue drains, every descriptor closes and the volume is unmounted clean. Between bursts of writes the worker also
 * marks the volume clean when its queue drains (checkpoint_drained), since the board is normally switched off by removing power.
 *
 * Any open is served at once. A reader needs only its descriptor. A writer's flush buffer comes from the heap and grows
 * with what the file has buffered, up to SS_FILE_WRITE_BUFFER_BYTES (drivers/storage/sunstone_fs.c grow); it returns
 * when the file closes. The SD owner copies a flush from it into the controller's own DMA buffer
 * (apps/os/large_sd.c hw_write_piece), as it copies every FAT write.
 *
 * A client may leave a request running when it goes away (an SSH channel that disconnects). Its copied operands and
 * its reserved close record then outlive it. */
#include "storage.h"
#include "device-boot.h"
#include "quiesce.h"
#include "sd_hw.h"
#include "sunstone_log.h"
#include "sunstone_board_name.h"
#include "os-locale.h"
#include "volume.h"
#include "os-task.h"
#include "os_priority_order.h"
#include "application.h"
#include "a733_smp_placement.h"
#include "a733_rt_partition.h"
#include "os-services.h"
#include "a733_storage_digest.h"
#include "sunstone_notify.h"
#include "sunstone_task_capacity.h"
#include "sunstone_storage.h"
#include "sunstone_deadline.h"
#include "sd-file-region.h"
#include "event_groups.h"
#include <stdatomic.h>
#include <errno.h>
#include <string.h>
#include "wifi-card.h"
#include "board.h"
#include "os-boot.h"
#include "owner-memory.h"

struct replace_request { const char *path, *temp; const void *data; size_t bytes; };
struct exclusive_request { int (*run)(struct os_volume *, void *); void *context; };
struct read_request { struct os_storage_file_read *files; unsigned count; };

struct job {
    struct job *next;
    const struct exclusive_request *exclusive;
    const struct replace_request *replace;
    const struct read_request *read;
    struct os_file_request request;
    struct job *handle;          /* reserved close for a successful open */
    TaskHandle_t waiter;
    unsigned notify_index;
    bool done, canceled, owns_extent, settings;
    bool keep;                   /* the caller closed the file; without it the close drops a replacement */
    long result;
};

static void release_job(struct job *j)
{
    if (j->owns_extent) (void)os_owner_private_memory_release(j);
    else vPortFree(j);
}

/* The startup pass's outcome: STARTING until the worker publishes MOUNTED or ABSENT, RETIRED after the finish. */
enum { STARTING, MOUNTED, ABSENT, RETIRED };
static _Atomic unsigned state;
static int mount_status;                 /* -(step << 8 | -status) of the step that left the volume ABSENT */
#define READY_BIT ((EventBits_t)1)
static StaticEventGroup_t ready_storage;
static EventGroupHandle_t ready_group;

static struct os_volume *mount;
static TaskHandle_t worker;
static StaticTask_t tcb;
SS_LINKED_TASKS(storage, tcb);
static struct job *head, *tail, *handles;
static bool admitting, retiring, clean, writable, retirement_failed;

static bool opens(enum os_file_op op) { return op == OS_FILE_OPEN || op == OS_FILE_OPENDIR; }
static bool closes(enum os_file_op op) { return op == OS_FILE_CLOSE || op == OS_FILE_CLOSEDIR; }

/* Queue and handle-list links are protected by the task critical section. No volume operation or allocation
 * takes place in it. A close is queued after previously accepted reads and writes on the same descriptor. */
static void enqueue(struct job *j)
{
    j->next = NULL;
    if (tail) tail->next = j;
    else head = j;
    tail = j;
}

/* Open file and directory handles: each holds its reserved close job on the handle list (apps/os/pools.c). */
unsigned os_storage_open_files(void)
{
    unsigned open = 0;
    taskENTER_CRITICAL();
    for (const struct job *j = handles; j; j = j->next) ++open;
    taskEXIT_CRITICAL();
    return open;
}

static struct job *take_handle(int fd, bool directory)
{
    enum os_file_op op = directory ? OS_FILE_CLOSEDIR : OS_FILE_CLOSE;
    struct job **p = &handles;
    while (*p && ((*p)->request.fd != fd || (*p)->request.op != op)) p = &(*p)->next;
    struct job *j = *p;
    if (j) *p = j->next;
    return j;
}

static int volume_space(struct ss_volume_space *out)
{
    const struct fwr_volume *v = mount->volume->volume;
    *out = (struct ss_volume_space){ .capacity_bytes = (uint64_t)v->clusters * v->csize, .cluster_bytes = v->csize };
    if (!writable) {
        out->available_known = 1;
        return 0;
    }
    /* The count includes pending reservations until sync chains them into the FAT. A stale hint can
     * underflow during allocation or disagree with a reservation. Leave the estimate unknown in either case. */
    uint32_t available = v->free_clusters;
    if (v->incomplete || available > v->clusters) return 0;
    for (const struct fwr_file *f = v->files; f; f = f->next) {
        /* Buffered bytes can precede the first reservation or extend beyond it. */
        const uint64_t needed = (f->size + v->csize - 1) / v->csize;
        uint32_t pending = f->pending_clusters;
        if (needed > f->chained + pending) pending = (uint32_t)(needed - f->chained);
        if (pending > available) return 0;
        available -= pending;
    }
    out->available_bytes = (uint64_t)available * v->csize;
    out->available_known = 1;
    return 0;
}

static long execute(struct os_file_request *r)
{
    const struct os_file_system *f = &mount->fs;
    void *ctx = f->ctx;
    if (!writable) {
        switch (r->op) {
        case OS_FILE_OPEN: if (r->flags != SS_FILE_READ) return -EROFS; break;
        case OS_FILE_WRITE: case OS_FILE_REMOVE: case OS_FILE_MKDIR: case OS_FILE_RMDIR:
        case OS_FILE_RENAME: return -EROFS;
        default: break;
        }
    }
    switch (r->op) {
    case OS_FILE_OPEN:
        return f->open(ctx, r->path, r->flags);
    case OS_FILE_READ: return f->read(ctx, r->fd, r->offset, r->data, r->bytes);
    case OS_FILE_WRITE: return f->write(ctx, r->fd, r->offset, r->data, r->bytes);
    case OS_FILE_STAT: return f->stat(ctx, r->path, &r->st);
    case OS_FILE_FSTAT: return f->fstat(ctx, r->fd, &r->st);
    case OS_FILE_CLOSE: return f->close(ctx, r->fd);
    case OS_FILE_OPENDIR: return f->opendir(ctx, r->path);
    case OS_FILE_READDIR: return f->readdir(ctx, r->fd, r->data, r->bytes, &r->st);
    case OS_FILE_CLOSEDIR: return f->closedir(ctx, r->fd);
    case OS_FILE_REMOVE: return f->remove(ctx, r->path);
    case OS_FILE_MKDIR: return f->mkdir(ctx, r->path);
    case OS_FILE_RMDIR: return f->rmdir(ctx, r->path);
    case OS_FILE_RENAME: return f->rename(ctx, r->path, r->path2);
    case OS_FILE_SPACE: return volume_space(&r->space);
    case OS_FILE_SYNC: return ss_fsync(mount->volume, r->fd);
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

/* The end of a file opened to replace another: it takes the other's name if its caller closed it and the close kept
 * every byte, and is removed otherwise. */
static long settle_replacement(const struct job *j, long result)
{
    const struct os_file_system *fs = &mount->fs;
    const struct os_file_request *r = &j->request;
    if (!result && j->keep) result = fs->rename(fs->ctx, r->path, r->path2);
    if (result || !j->keep) (void)fs->remove(fs->ctx, r->path);
    return result;
}

static int replace_file(const struct replace_request *r)
{
    if (!writable) return -EROFS;
    const struct os_file_system *fs = &mount->fs;
    int fd = fs->open(fs->ctx, r->temp,
        SS_FILE_WRITE | SS_FILE_CREATE | SS_FILE_TRUNCATE);
    if (fd < 0) return fd;
    long written = fs->write(fs->ctx, fd, 0, r->data, r->bytes);
    int rc = fs->close(fs->ctx, fd);
    if (rc < 0) clean = false;
    if (written < 0) rc = (int)written;
    else if ((size_t)written != r->bytes) rc = -EIO;
    if (!rc) rc = fs->rename(fs->ctx, r->temp, r->path);
    if (rc < 0)
        (void)fs->remove(fs->ctx, r->temp);
    return rc;
}

/* os_storage_read_files on the worker. */
static int read_files(const struct read_request *r)
{
    const struct os_file_system *fs = &mount->fs;
    unsigned n = 0;
    for (struct os_storage_file_read *f = r->files; n < r->count; ++f, ++n) {
        struct os_file_stat st;
        if (fs->stat(fs->ctx, f->path, &st) || st.directory || !st.size || st.size > f->capacity) break;
        if (!f->data) f->data = os_owner_memory(st.size, 0, OS_MEMORY_CACHED);
        const int fd = f->data ? fs->open(fs->ctx, f->path, SS_FILE_READ) : -1;
        if (fd < 0) break;
        uint64_t done = 0;
        while (done < st.size) {
            const long got = fs->read(fs->ctx, fd, done, (uint8_t *)f->data + done, (size_t)(st.size - done));
            if (got <= 0) break;
            done += (uint64_t)got;
        }
        if (fs->close(fs->ctx, fd) < 0) clean = false;
        if (done != st.size) break;
        f->bytes = st.size;
    }
    return (int)n;
}

/* The FAT buffers live for the mount. */
static struct {
    struct os_volume files;
    struct ss_fs fs;
    struct fwr_volume volume;
    struct fwr_config config;
    bool mounted;
    /* The bench volume in DRAM (os_volume_memory); NULL when the volume is the card's. */
    uint8_t *ram;
    uint64_t ram_sectors;
} card;

static int validate(const struct os_file_request *r, bool borrowed)
{
    if (!r || (unsigned)r->op > OS_FILE_SYNC) return -EINVAL;
    switch (r->op) {
    case OS_FILE_SPACE: return 0;
    case OS_FILE_RENAME: if (!r->path2) return -EINVAL; /* fall through */
    case OS_FILE_OPEN: if (r->path2 && !rooted(r->path2)) return -EINVAL; /* fall through */
    case OS_FILE_OPENDIR: case OS_FILE_REMOVE: case OS_FILE_STAT:
    case OS_FILE_MKDIR: case OS_FILE_RMDIR: return rooted(r->path) ? 0 : -EINVAL;
    case OS_FILE_READ: case OS_FILE_WRITE: case OS_FILE_READDIR:
        if (r->bytes && !r->data && (r->op == OS_FILE_WRITE || borrowed)) return -EINVAL;
        break;
    default: break;
    }
    return r->fd < 0 ? -EBADF : 0;
}

static int post(const struct os_file_request *r, bool borrowed, bool settings, struct job **out)
{
    int rc = validate(r, borrowed);
    if (rc) return rc;
    os_owner_priority_check(OS_PRIORITY_STORAGE);
    TaskHandle_t waiter = xTaskGetCurrentTaskHandle();
    unsigned index = borrowed ? SS_NOTIFY_REQUEST_WAIT : SS_NOTIFY_OWN;
    if (closes(r->op)) {
        /* The close record was allocated before open. Closing a file, including a writer's final flush,
         * must still work after the allocator runs out of room. */
        taskENTER_CRITICAL();
        struct job *j = admitting ? take_handle(r->fd, r->op == OS_FILE_CLOSEDIR) : NULL;
        if (j) {
            /* The record keeps the paths of a replacement. */
            *j = (struct job){ .request = { .op = r->op, .fd = r->fd, .path = j->request.path, .path2 = j->request.path2 },
                               .waiter = waiter, .notify_index = index, .keep = true };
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
    struct job *j = staged ? os_owner_zalloc(NULL, sizeof *j + a + b + data) : pvPortMalloc(sizeof *j);
    if (!j) return -ENOMEM;
    *j = (struct job){ .request = *r, .waiter = waiter, .notify_index = index, .owns_extent = staged, .settings = settings };
    if (opens(r->op)) {
        const size_t from = r->path2 ? strlen(r->path) + 1 : 0, to = r->path2 ? strlen(r->path2) + 1 : 0;
        j->handle = pvPortMalloc(sizeof *j->handle + from + to);
        if (!j->handle) { release_job(j); return -ENOMEM; }
        *j->handle = (struct job){ .request.op = r->op == OS_FILE_OPEN ? OS_FILE_CLOSE : OS_FILE_CLOSEDIR,
                                   .canceled = true };
        if (from) {
            char *paths = (char *)(j->handle + 1);
            j->handle->request.path = memcpy(paths, r->path, from);
            j->handle->request.path2 = memcpy(paths + from, r->path2, to);
        }
    }
    char *p = (char *)(j + 1);
    if (a) { j->request.path = memcpy(p, r->path, a); p += a; }
    if (b) { j->request.path2 = memcpy(p, r->path2, b); p += b; }
    if (!borrowed) {
        j->request.data = p;
        if (r->op == OS_FILE_WRITE && data) memcpy(p, r->data, data);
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

static int submit(void *unused, const struct os_file_request *r, void **ticket)
{
    (void)unused;
    struct job *j;
    if (!ticket) return -EINVAL;
    int rc = post(r, false, false, &j);
    if (!rc) *ticket = j;
    return rc;
}

static int poll(void *unused, void *ticket, struct os_file_request *out, long *result)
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
    if (*result > 0 && j->request.op == OS_FILE_READ) bytes = (size_t)*result;
    if (*result == 1 && j->request.op == OS_FILE_READDIR) bytes = strlen(j->request.data) + 1;
    if (bytes && (!out || !out->data || bytes > out->bytes)) *result = -ENOBUFS;
    else if (bytes && out->data != j->request.data) memcpy(out->data, j->request.data, bytes);
    if (out && j->request.op == OS_FILE_SPACE) out->space = j->request.space;
    else if (out) out->st = j->request.st;
    release_job(j);
    return 1;
}

static bool abandon_locked(int fd, bool directory)
{
    struct job *h = take_handle(fd, directory);
    if (h) enqueue(h);
    return h != NULL;
}

static void abandon(void *unused, int fd, bool directory)
{
    (void)unused;
    taskENTER_CRITICAL();
    bool queued = abandon_locked(fd, directory);
    taskEXIT_CRITICAL();
    if (queued) xTaskNotifyGive(worker);
}

static void cancel(void *unused, void *ticket)
{
    (void)unused;
    struct job *j = ticket;
    taskENTER_CRITICAL();
    bool done = j->done;
    j->canceled = true;
    bool queued = done && opens(j->request.op) && j->result >= 0 &&
                  abandon_locked((int)j->result, j->request.op == OS_FILE_OPENDIR);
    taskEXIT_CRITICAL();
    if (done) release_job(j);
    if (queued) xTaskNotifyGive(worker);
}

static void serve(struct job *j)
{
    taskENTER_CRITICAL();
    bool skip = j->canceled && !closes(j->request.op);
    taskEXIT_CRITICAL();
    long result;
    mount->settings_access = j->settings;
    if (j->exclusive)
        result = j->exclusive->run(mount, j->exclusive->context);
    else if (j->replace) result = replace_file(j->replace);
    else if (j->read) result = read_files(j->read);
    else result = skip ? -ECANCELED : execute(&j->request);
    const bool unclosed = closes(j->request.op) && result < 0;
    if (j->request.op == OS_FILE_CLOSE && j->request.path) result = settle_replacement(j, result);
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
    if (unclosed) {
        clean = false;
        /* A forced close has no caller to receive a final flush error. */
        if (retiring && discard) retirement_failed = true;
    }
    j->result = result;
    j->done = true;
    /* Main rechecks done after registering. An earlier completion needs no saved hint.
     * Other synchronous callers and asynchronous tickets use their own indices. */
    if (!discard && j->waiter) {
        if (j->notify_index == SS_NOTIFY_REQUEST_WAIT && j->waiter == os_application_main_task())
            (void)os_application_wake_task_locked(j->waiter);
        else xTaskNotifyGiveIndexed(j->waiter, j->notify_index);
    }
    taskEXIT_CRITICAL();
    if (unused) vPortFree(unused);
    if (discard) release_job(j);
}

static void wipe(void *p, size_t bytes)
{
    volatile uint8_t *v = p;
    while (bytes--) *v++ = 0;
}

/* Only the mount's recovery uses the bitmap, of one bit for each cluster of the card. */
static void release_recovery_bitmap(void)
{
    struct fwr_config *c = &card.config;
    os_owner_wipe_release(NULL, c->recovery_bitmap, c->recovery_bitmap_bytes);
    c->recovery_bitmap = card.volume.cfg.recovery_bitmap = NULL;
}

/* Unmount and release the buffers. A volume with a descriptor still open (a failed close) stays dirty, and the next
 * mount recovers it. */
static int release_card(void)
{
    bool ok = true;
    if (card.mounted) {
        if (writable && fwr_unmount(&card.volume) != FWR_OK) ok = false;
        card.mounted = false;
    }
    struct fwr_config *c = &card.config;
    os_owner_wipe_release(NULL, c->cluster_buffer, c->cluster_buffer_bytes);
    os_owner_wipe_release(NULL, c->fat_window, 2u * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR);
    release_recovery_bitmap();
    *c = (struct fwr_config){0};
    return ok;
}

static int mount_failed(unsigned step, int status)
{
    (void)release_card();
    return -(int)(step << 8 | ((unsigned)-status & 255u));
}

/* The bench volume's block device: the FAT32 image in DRAM, sector reads and writes as copies within its range. The
 * file system's own range checks come first (fat32_rw.c dev_read and guard); these keep any other caller inside it. */
static int ram_read(void *unused, uint64_t sector, uint32_t count, uint8_t *buffer)
{
    (void)unused;
    if (!count || sector > card.ram_sectors || count > card.ram_sectors - sector) return 0;
    memcpy(buffer, card.ram + sector * FWR_SECTOR, (size_t)count * FWR_SECTOR);
    return 1;
}
static int ram_write(void *unused, uint64_t sector, uint32_t count, const uint8_t *buffer)
{
    (void)unused;
    if (!count || sector > card.ram_sectors || count > card.ram_sectors - sector) return 0;
    memcpy(card.ram + sector * FWR_SECTOR, buffer, (size_t)count * FWR_SECTOR);
    return 1;
}
/* Open the volume's device: the bench image in DRAM on a bench boot, else the card, whose SD0 owner binds its write
 * fence (apps/os/sd_owner.c). 1 open; 0 no device. */
static int open_device(struct fwr_device *d)
{
    if (os_boot()->boot_source == A733_BOOT_SOURCE_BENCH) {
        uint64_t bytes = 0;
        card.ram = os_volume_memory(&bytes);
        if (!card.ram || bytes < FWR_SECTOR) { card.ram = NULL; return 0; }
        card.ram_sectors = bytes / FWR_SECTOR;
        *d = (struct fwr_device){.read = ram_read,
            .write = ram_write, .sectors = card.ram_sectors};
        writable = true;
        return 1;
    }
    if (!os_sd_card_open()) return 0;
    writable = os_sd_file_writable();
    return os_sd_file_device(d);
}

/* Open the device and mount the volume.
 * Steps: 1 memory, 3 device, 4 probe, 5 mount, 6 file table, 7 private directories. */
static int mount_card(void)
{
    struct fwr_config *c = &card.config;
    if (!open_device(&c->device)) return mount_failed(3, 0);
    uint8_t sector[FWR_SECTOR];
    int rc = fwr_probe(&c->device, sector, &c->base, &c->sectors, &c->cluster_buffer_bytes, &c->recovery_bitmap_bytes);
    if (rc) return mount_failed(4, rc);
    c->cluster_buffer = os_owner_zalloc(NULL, c->cluster_buffer_bytes);
    c->fat_window = os_owner_zalloc(NULL, 2u * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR);
    if (writable) c->recovery_bitmap = os_owner_zalloc(NULL, c->recovery_bitmap_bytes);
    if (!c->cluster_buffer || !c->fat_window || (writable && !c->recovery_bitmap))
        return mount_failed(1, 0);
    /* The boot log dates the mount alone, which recovers a dirty volume (docs/designs/card-boot.md). */
    os_log_milestone("volume probed");
    if ((rc = fwr_mount(&card.volume, c))) return mount_failed(5, rc);
    release_recovery_bitmap();
    card.mounted = true;
    os_log_milestone("volume mounted");
    if (ss_fs_init_files(&card.fs, &card.volume, NULL, SS_FILE_WRITE_BUFFER_BYTES, 0))
        return mount_failed(6, FWR_INVALID);
    if ((rc = os_volume_init(&card.files, &card.fs, os_owner_zalloc, os_owner_wipe_release)) < 0) return mount_failed(7, rc);
    return 1;
}

/* The longest valid list plus one byte to detect truncation. A mistake discards the entire list. */
static unsigned disabled_devices(void)
{
    const char *path = card.ram ? "/input/boot.txt" : "/sunstone/boot.txt";
#define DEVICE_BYTES(id, name, bit, kind) + sizeof #name  /* name plus '=' or ',' */
    char file[sizeof "disable\r\n" OS_BOOT_DEVICES(DEVICE_BYTES)];
#undef DEVICE_BYTES
    size_t n = 0;
    int rc = fwr_read(&card.volume, path, 0, file, sizeof file, &n);
    if (rc == FWR_NOT_FOUND) return 0;
    if (rc != FWR_OK || n == sizeof file) goto invalid;
    if (n && file[n-1] == '\n') {
        --n;
        if (n && file[n-1] == '\r') --n;
    }
    file[n] = 0;
    if (strlen(file) != n || strncmp(file, "disable=", 8)) goto invalid;
    unsigned disabled = 0;
    char *name = file + 8;
    for (;;) {
        char *next = strchr(name, ',');
        if (next) *next++ = 0;
        unsigned flag = 0;
#define MATCH_DEVICE(id, key, bit, kind) if (!strcmp(name, #key)) flag = OS_DISABLE_##id;
        OS_BOOT_DEVICES(MATCH_DEVICE)
#undef MATCH_DEVICE
        if (!flag || (disabled & flag)) goto invalid;
        disabled |= flag;
        if (!next) return disabled;
        name = next;
    }
invalid:
    os_log_milestone("boot.txt ignored");
    return 0;
}

#ifndef SUNSTONE_OMIT_RADIO
/* The board's locale (apps/os/os-locale.h), for the radio's first scan. */
static void locale(void)
{
    uint8_t file[OS_LOCALE_MAX + 2];
    size_t got = 0;
    if (card.mounted && fwr_read(&card.volume, OS_LOCALE_PATH, 0, file, sizeof file, &got) == FWR_OK)
        os_locale_load(file, got);
}

/* At startup load the hint. On a join compare with the file left by earlier jobs before replacing it.
 * Read one extra byte so a longer file with the same prefix cannot pass either check. */
static int last_join(struct os_volume *unused, void *update)
{
    (void)unused;
    uint8_t file[OS_LAST_JOIN_BYTES + 1];
    size_t got = 0;
    int rc = fwr_read(&card.volume, OS_LAST_JOIN_PATH, 0, file, sizeof file, &got);
    if (rc == FWR_OK || rc == FWR_NOT_FOUND) {
        if (!update) {
            if (got == OS_LAST_JOIN_BYTES) os_last_join_load(file, got);
        } else if (got != OS_LAST_JOIN_BYTES || memcmp(file, update, OS_LAST_JOIN_BYTES)) {
            rc = replace_file(&(struct replace_request){OS_LAST_JOIN_PATH, OS_LAST_JOIN_TEMP, update, OS_LAST_JOIN_BYTES});
        }
    }
    wipe(file, sizeof file);
    return rc;
}

/* The Wi-Fi networks under /sunstone/wifi, for the radio owner, which waits for this pass while it is loading
 * (apps/os/board-radio.c). A record holds a secret: it is read into this stack, and the volume's cluster buffer, through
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
        (void)d->read(d->context, card.config.base, 1, sector);
    }
    if (card.mounted) (void)last_join(mount, NULL);
    locale();
    os_wifi_card_loaded();
    if (board.handles[BOARD_SLOT_RADIO]) xTaskNotifyGive(board.handles[BOARD_SLOT_RADIO]);   /* the radio owner, waiting for the networks */
}
#endif

static _Atomic uint64_t settled_us;
static void publish(unsigned outcome)
{
    const uint64_t now = sunstone_deadline_now_us() | 1u;
    taskENTER_CRITICAL();
    atomic_store_explicit(&settled_us, now, memory_order_release);
    atomic_store_explicit(&state, outcome, memory_order_release);
    /* Wake the application's main task only if it is already registered in its OS wait (main_entry or wait_started). */
    TaskHandle_t m = os_application_main_task();
    if (m) (void)os_application_wake_task_locked(m);
    taskEXIT_CRITICAL();
    (void)xEventGroupSetBits(ready_group, READY_BIT);
}
int os_storage_settled(void) { return atomic_load_explicit(&state, memory_order_acquire) != STARTING; }
uint64_t os_storage_settled_us(void) { return atomic_load_explicit(&settled_us, memory_order_acquire); }

/* The queue has drained. When the volume is mounted writable, its dirty flag is set and no file is open for writing
 * (v->files lists writers only; readers hold no fwr_file), the volume is marked clean: fwr_checkpoint writes FSInfo when
 * its counts changed and the clean flag in both FAT copies, at most 3 sectors, and leaves the volume dirty after a
 * failed operation (fat32_rw.c checkpoint_transaction). With a writer open the checkpoint would cost writes on every
 * drain of a stream: FSInfo and the FAT cache while the writer holds unsynced data, or the clean flag and then the dirty
 * flag again, 4 sectors, once it has synced. A drain with the flag clear reads and writes nothing.
 * Why: the board is often switched off by removing power, and a dirty volume is recovered at the next mount. Recovery
 * reads both FAT copies whole (15 MB on port 3-3's 31 GB volume, 30 MB on port 3-1's 62 GB one; estimated from read
 * speed at 0.22 to 0.45 s and 0.35 to 0.5 s, against about 5 ms for a clean mount), ahead of everything that waits for
 * the startup pass, and writes the same 3 sectors. Each burst of writes now costs 5 sectors, the 3 here and the 2 of the
 * dirty flag when the next burst begins, where before a session cost 5 in all (the dirty flag and the recovery). */
static void checkpoint_drained(void)
{
    const struct fwr_volume *v = &card.volume;
    if (!mount || !writable || !v->dirty_set || v->files) return;
    (void)fwr_checkpoint(&card.volume);         /* a failure leaves the volume dirty, which the next mount recovers */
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
    os_device_tasks_start(mount ? disabled_devices() : 0);
#ifndef SUNSTONE_OMIT_RADIO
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
            if (mount && !release_card()) {
                clean = false;
                retirement_failed = true;
            }
            mount = NULL;
            taskENTER_CRITICAL();
            retiring = false;
            atomic_store_explicit(&state, RETIRED, memory_order_release);
            taskEXIT_CRITICAL();
        } else checkpoint_drained();
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

/* --- OS start ----------------------------------------------------------------------------------------------------- */
/* The worker drives the SD0 owner's requests and the volume's buffers from the kernel's table. */
int os_storage_pins(struct a733_pin_handoff *pins) { return pins != NULL; }
static enum os_quiesce_result storage_quiesce_step(struct os_quiesce *);
static struct os_quiesce storage_quiesce;
int os_storage_start(void)
{
    ready_group = xEventGroupCreateStatic(&ready_storage);
    if (!ready_group) return 0;
    if (!os_quiesce_register(&storage_quiesce)) return 0;
#ifndef SUNSTONE_OMIT_RADIO
    /* The station takes its networks from the startup pass (wifi_networks). */
    (void)os_wifi_card_begin();
#endif
    worker = os_guarded_task_create_affinity(storage_worker, "storage", 64u * 1024u / sizeof(StackType_t), NULL,
        OS_PRIORITY_STORAGE, &tcb, a733_rt_effective_service_mask());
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
        if (xTaskGetCurrentTaskHandle() == os_application_main_task()) {
            while (!started(NULL))
                if (os_application_wait_ready(UINT64_MAX, started, NULL) ==
                    SUNSTONE_DEADLINE_ERROR) break;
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
static int call_borrowed(struct job *j, uint64_t until)
{
    if (wait_started() != MOUNTED) return -ENODEV;
    j->waiter = xTaskGetCurrentTaskHandle();
    j->notify_index = SS_NOTIFY_REQUEST_WAIT;
    /* A caller above the owner lends it its priority until the reply (include/os_priority_order.h). */
    const int lent = os_owner_lend(worker, OS_PRIORITY_STORAGE);
    taskENTER_CRITICAL();
    bool online = admitting;
    if (online) enqueue(j);
    taskEXIT_CRITICAL();
    if (!online) {
        os_owner_lend_end(lent);
        return -ENODEV;
    }
    xTaskNotifyGive(worker);
    const bool main_task = j->waiter == os_application_main_task();
    while (!job_done(j)) {
        if (!main_task) (void)ulTaskNotifyTakeIndexed(SS_NOTIFY_REQUEST_WAIT, pdTRUE, portMAX_DELAY);
        else if (until == UINT64_MAX || sunstone_deadline_now_us() < until)
            (void)os_application_wait_ready(until, job_done, j);
        else (void)os_application_wait_overdue(job_done, j);
    }
    os_owner_lend_end(lent);
    return (int)j->result;
}

int os_storage_mounted(void)
{
    const unsigned s = wait_started();
    if (s == MOUNTED) return writable ? 2 : 1;
    return s == ABSENT ? mount_status : -ENODEV;
}

int os_storage_exclusive_until(int (*run)(struct os_volume *, void *), void *context, uint64_t until)
{
    const struct exclusive_request e = { run, context };
    struct job j = { .exclusive = &e, .settings = true };
    return call_borrowed(&j, until);
}

int os_storage_exclusive(int (*run)(struct os_volume *, void *), void *context)
{
    return os_storage_exclusive_until(run, context, UINT64_MAX);
}

size_t os_storage_board_name(uint8_t line[SS_BOARD_NAME_READ_BYTES])
{
    const long fd = os_storage_settings_file_call(&(struct os_file_request){.op = OS_FILE_OPEN, .path = SS_BOARD_NAME_PATH,
        .flags = SS_FILE_READ});
    if (fd < 0) return 0;
    const long got = os_storage_settings_file_call(&(struct os_file_request){.op = OS_FILE_READ, .fd = (int)fd,
        .data = line, .bytes = SS_BOARD_NAME_READ_BYTES});
    (void)os_storage_settings_file_call(&(struct os_file_request){.op = OS_FILE_CLOSE, .fd = (int)fd});
    return got < 0 ? 0 : (size_t)got;
}

int os_storage_read_files(struct os_storage_file_read *files, unsigned count)
{
    const struct read_request read = { files, count };
    struct job j = { .read = &read, .settings = true };
    return call_borrowed(&j, UINT64_MAX);
}

int os_storage_file_replace(const char *path, const char *temp, const void *data, size_t bytes)
{
    if (!rooted(path) || !rooted(temp) || !strcmp(path, temp) || (!data && bytes)) return -EINVAL;
    const struct replace_request replace = { path, temp, data, bytes };
    struct job j = { .replace = &replace, .settings = true };
    return call_borrowed(&j, UINT64_MAX);
}

#ifndef SUNSTONE_OMIT_RADIO
/* The radio never waits for the card. The worker releases the job and its copy after serving it. */
int os_storage_save_last_join(const uint8_t file[OS_LAST_JOIN_BYTES])
{
    if (atomic_load_explicit(&state, memory_order_acquire) != MOUNTED) return -ENODEV;
    struct job *j = os_owner_zalloc(NULL, sizeof *j + sizeof(struct exclusive_request) + OS_LAST_JOIN_BYTES);
    if (!j) return -ENOMEM;
    struct exclusive_request *r = (struct exclusive_request *)(j + 1);
    *r = (struct exclusive_request){ last_join, memcpy(r + 1, file, OS_LAST_JOIN_BYTES) };
    *j = (struct job){ .exclusive = r, .owns_extent = true, .settings = true, .canceled = true };
    int rc = 0;
    taskENTER_CRITICAL();
    if (!admitting) rc = -ENODEV;
    else enqueue(j);
    taskEXIT_CRITICAL();
    if (rc) { release_job(j); return rc; }
    xTaskNotifyGive(worker);
    return 0;
}
#endif

static long file_call(struct os_file_request *r, bool settings)
{
    if (wait_started() != MOUNTED) return -ENODEV;
    struct job *j;
    /* A caller above the owner lends it its priority until the reply (include/os_priority_order.h). */
    const int lent = os_owner_lend(worker, OS_PRIORITY_STORAGE);
    int rc = post(r, true, settings, &j);
    if (rc) {
        os_owner_lend_end(lent);
        return rc;
    }
    long result;
    const bool main_task = xTaskGetCurrentTaskHandle() == os_application_main_task();
    while (!poll(NULL, j, r, &result)) {
        if (main_task) (void)os_application_wait_ready(UINT64_MAX, job_done, j);
        else (void)ulTaskNotifyTakeIndexed(SS_NOTIFY_REQUEST_WAIT, pdTRUE, portMAX_DELAY);
    }
    os_owner_lend_end(lent);
    return result;
}

long os_storage_file_call(struct os_file_request *r) { return file_call(r, false); }
long os_storage_settings_file_call(struct os_file_request *r) { return file_call(r, true); }

_Static_assert(SS_CARD_NETWORK_BYTES == OS_WIFI_CARD_BYTES, "the installer copies a whole network file");
int ss_card_network(uint8_t record[SS_CARD_NETWORK_BYTES])
{
    if (os_boot()->boot_source != A733_BOOT_SOURCE_BENCH) return -EBUSY;
    const long fd = os_storage_settings_file_call(&(struct os_file_request){.op = OS_FILE_OPEN, .path = SS_CARD_NETWORK_PATH,
        .flags = SS_FILE_READ});
    if (fd < 0) return fd == -ENOENT ? 0 : (int)fd;
    const long got = os_storage_settings_file_call(&(struct os_file_request){.op = OS_FILE_READ, .fd = (int)fd,
        .data = record, .bytes = SS_CARD_NETWORK_BYTES});
    (void)os_storage_settings_file_call(&(struct os_file_request){.op = OS_FILE_CLOSE, .fd = (int)fd});
    if (got == SS_CARD_NETWORK_BYTES && os_wifi_record_valid(record)) return 1;
    wipe(record, SS_CARD_NETWORK_BYTES);
    return got < 0 ? (int)got : -EINVAL;
}

static const struct os_file_ops async = { NULL, submit, poll, cancel, abandon };
const struct os_file_ops *os_storage_file_queue(void)
{
    return wait_started() == MOUNTED ? &async : NULL;
}

/* Blocking calls lend their buffers to the worker until the completion notification. SFTP uses offsets;
 * sequential stream callers may pass UINT64_MAX. */
static int sync_open(void *c, const char *p, unsigned flags)
{ (void)c; return (int)os_storage_file_call(&(struct os_file_request){.op=OS_FILE_OPEN,.path=p,.flags=flags}); }
static long sync_read(void *c, int fd, uint64_t off, void *buf, size_t n)
{ (void)c; return os_storage_file_call(&(struct os_file_request){.op=OS_FILE_READ,.fd=fd,.offset=off,.data=buf,.bytes=n}); }
static long sync_write(void *c, int fd, uint64_t off, const void *buf, size_t n)
{ (void)c; return os_storage_file_call(&(struct os_file_request){.op=OS_FILE_WRITE,.fd=fd,.offset=off,.data=(void *)buf,.bytes=n}); }
static int sync_close(void *c, int fd)
{ (void)c; return (int)os_storage_file_call(&(struct os_file_request){.op=OS_FILE_CLOSE,.fd=fd}); }
static int sync_stat(void *c, const char *p, struct os_file_stat *st)
{
    (void)c;
    struct os_file_request r = {.op=OS_FILE_STAT,.path=p};
    int rc = (int)os_storage_file_call(&r);
    if (!rc) *st = r.st;
    return rc;
}
static int sync_fstat(void *c, int fd, struct os_file_stat *st)
{
    (void)c;
    struct os_file_request r = {.op=OS_FILE_FSTAT,.fd=fd};
    int rc = (int)os_storage_file_call(&r);
    if (!rc) *st = r.st;
    return rc;
}
static int sync_opendir(void *c, const char *p)
{ (void)c; return (int)os_storage_file_call(&(struct os_file_request){.op=OS_FILE_OPENDIR,.path=p}); }
static int sync_readdir(void *c, int fd, char *buf, size_t n, struct os_file_stat *st)
{
    (void)c;
    struct os_file_request r = {.op=OS_FILE_READDIR,.fd=fd,.data=buf,.bytes=n};
    int rc = (int)os_storage_file_call(&r);
    if (rc == 1) *st = r.st;
    return rc;
}
static int sync_closedir(void *c, int fd)
{ (void)c; return (int)os_storage_file_call(&(struct os_file_request){.op=OS_FILE_CLOSEDIR,.fd=fd}); }
static int sync_remove(void *c, const char *p)
{ (void)c; return (int)os_storage_file_call(&(struct os_file_request){.op=OS_FILE_REMOVE,.path=p}); }
static int sync_mkdir(void *c, const char *p)
{ (void)c; return (int)os_storage_file_call(&(struct os_file_request){.op=OS_FILE_MKDIR,.path=p}); }
static int sync_rmdir(void *c, const char *p)
{ (void)c; return (int)os_storage_file_call(&(struct os_file_request){.op=OS_FILE_RMDIR,.path=p}); }
static int sync_rename(void *c, const char *a, const char *b)
{ (void)c; return (int)os_storage_file_call(&(struct os_file_request){.op=OS_FILE_RENAME,.path=a,.path2=b}); }

const struct os_file_system *os_storage_file_system(void)
{
    static const struct os_file_system fs = { sync_open, sync_read, sync_write, sync_close, sync_stat, sync_fstat,
        sync_opendir, sync_readdir, sync_closedir, sync_remove, sync_mkdir, sync_rmdir, sync_rename, NULL };
    return os_storage_file_queue() ? &fs : NULL;
}

/* A stop's storage step (apps/os/cpu-return.c), in the QUEUES class after the application's, so the volume is unmounted
 * before the SD0 owner closes the card in DEVICES (apps/os/sd_owner.c): admission closes, the accepted requests drain,
 * every descriptor closes and the volume unmounts, asked without waiting. Its bound counts the writes left: each queued
 * job's flush buffer, each open file's buffer (the dirty data its close can still flush), a directory entry, a FAT run
 * and its second FAT copy, those three again to remove a replacement, plus the unmount's FSInfo and clean flag; each write is one SD0 write command, bounded by
 * OS_SD_WRITE_US (sd_hw.h, from the SD specification's busy bound, not a measured p99). */
static uint64_t retire_bound(void)
{
    const uint64_t chunk = (uint64_t)OS_SD_SECTORS * 512u;
    uint64_t jobs = 0;
    taskENTER_CRITICAL();
    for (const struct job *j = head; j; j = j->next) ++jobs;
    taskEXIT_CRITICAL();
    const uint64_t each = (SS_FILE_WRITE_BUFFER_BYTES + chunk - 1) / chunk;
    const uint64_t files = mount ? mount->volume->open_files : 0;
    /* A queued job may fill a writer's buffer to its largest size, so each counts one full buffer; the open files hold
     * what they have grown to, which is at most that many bytes each. */
    const uint64_t held = mount ? mount->volume->writer_bytes / chunk + files : 0;
    const uint64_t writes = jobs * each + held + 6u * files + 2u;
    return writes * OS_SD_WRITE_US;
}
/* Weak: the host checks link no stop. */
extern int os_stop_resident(void) __attribute__((weak));
static enum os_quiesce_result storage_quiesce_step(struct os_quiesce *q)
{
    /* A commanded stop unmounts the volume; the application's finish leaves it serving. */
    if (!os_stop_resident || !os_stop_resident()) return OS_QUIESCE_DONE;
    const unsigned s = atomic_load_explicit(&state, memory_order_acquire);
    if (s == STARTING) return OS_QUIESCE_PENDING;
    if (s == RETIRED && retirement_failed) return OS_QUIESCE_FAULT;
    if (s != MOUNTED) return OS_QUIESCE_DONE;
    taskENTER_CRITICAL();
    if (admitting) { admitting = false; retiring = true; }
    taskEXIT_CRITICAL();
    if (!q->bound_us) q->bound_us = retire_bound();   /* after admission closed: no job can join those it counts */
    xTaskNotifyGive(worker);
    return OS_QUIESCE_PENDING;
}
static struct os_quiesce storage_quiesce = {.owner = OS_QUIESCE_STORAGE_SERVICE, .order = OS_QUIESCE_QUEUES,
    .step = storage_quiesce_step};
int os_storage_clean(void) { return clean; }

/* --- the application kit (include/sunstone_storage.h) ------------------------------------------------------------- */
int ss_storage_mounted(void) { return os_storage_mounted(); }

int ss_storage_space(struct ss_volume_space *out)
{
    if (!out) return -EINVAL;
    struct job j = { .request.op = OS_FILE_SPACE };
    int rc = call_borrowed(&j, UINT64_MAX);
    if (!rc) *out = j.request.space;
    return rc;
}

int ss_file_open(const char *path, unsigned flags) { return sync_open(NULL, path, flags); }
long ss_file_read(int fd, uint64_t offset, void *data, size_t bytes) { return sync_read(NULL, fd, offset, data, bytes); }
long ss_file_write(int fd, uint64_t offset, const void *data, size_t bytes) { return sync_write(NULL, fd, offset, data, bytes); }
int ss_file_close(int fd) { return sync_close(NULL, fd); }
static void copy_metadata(const struct os_file_stat *st, uint64_t *size, int *directory)
{
    if (size) *size = st->size;
    if (directory) *directory = st->directory;
}
int ss_file_stat(const char *path, uint64_t *size, int *directory)
{
    struct os_file_stat st;
    int rc = sync_stat(NULL, path, &st);
    if (!rc) copy_metadata(&st, size, directory);
    return rc;
}
int ss_file_fstat(int fd, uint64_t *size, int *directory)
{
    struct os_file_stat st;
    int rc = sync_fstat(NULL, fd, &st);
    if (!rc) copy_metadata(&st, size, directory);
    return rc;
}
int ss_file_sync(int fd) { return (int)os_storage_file_call(&(struct os_file_request){.op = OS_FILE_SYNC, .fd = fd}); }
int ss_dir_open(const char *path) { return sync_opendir(NULL, path); }
int ss_dir_read(int dir, char *name, size_t cap, uint64_t *size, int *directory)
{
    struct os_file_stat st;
    int rc = sync_readdir(NULL, dir, name, cap, &st);
    if (rc == 1) copy_metadata(&st, size, directory);
    return rc;
}
int ss_dir_close(int dir) { return sync_closedir(NULL, dir); }
int ss_file_mkdir(const char *path) { return sync_mkdir(NULL, path); }
int ss_file_remove(const char *path) { return sync_remove(NULL, path); }
int ss_file_rmdir(const char *path) { return sync_rmdir(NULL, path); }
int ss_file_rename(const char *from, const char *to) { return sync_rename(NULL, from, to); }
