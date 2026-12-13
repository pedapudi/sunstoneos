/* One worker owns the mounted volume and every file and directory descriptor. The shell may leave a request
 * running when a channel disconnects. Its copied operands and its reserved close record then outlive the channel. */
#include "ssh-files.h"
#include "sunstone_log.h"
#include "sunstone_board_name.h"
#include "ssh_files.h"
#include "os-task.h"
#include "a733_smp_placement.h"
#include "a733_rt_partition.h"
#include "sunstone_notify.h"
#include "sunstone_task_capacity.h"
#include "sunstone_storage.h"
#include "sd-file-region.h"
#include <sunstone_stack_callbacks.h>
#include <errno.h>
#include <string.h>

void *sunstone_net_memory(size_t bytes);
void sunstone_net_memory_release(void *memory);

struct login_request { const uint8_t **data; size_t *bytes; };
struct replace_request { const char *path, *temp; const void *data; size_t bytes; };

struct job {
    struct job *next;
    struct login_request *login; /* synchronous authentication lookup, private to the SSH task */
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

static struct ssh_files *mount;
static unsigned file_limit;
static TaskHandle_t worker, stop_waiter;
static StaticTask_t tcb;
SS_LINKED_TASKS(ssh_files, tcb);
static struct job *head, *tail, *handles;
static bool admitting, clean, writable;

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

static void serve(struct job *j)
{
    taskENTER_CRITICAL();
    bool skip = j->canceled && !closes(j->request.op);
    taskEXIT_CRITICAL();
    long result;
    mount->settings_access = j->settings;
    if (j->login) result = ssh_files_login_keys(mount, j->login->data, j->login->bytes);
    else if (j->replace) result = replace_file(j->replace);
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
    j->done = true;
    j->result = result;
    if (!discard) xTaskNotifyGiveIndexed(j->waiter, j->notify_index);
    taskEXIT_CRITICAL();
    if (unused) vPortFree(unused);
    if (discard) release_job(j);
}

void os_ssh_file_worker(void *unused)
{
    (void)unused;
    for (;;) {
        taskENTER_CRITICAL();
        struct job *j = head;
        if (j) {
            head = j->next;
            if (!head) tail = NULL;
        } else if (stop_waiter) {
            j = handles;
            if (j) handles = j->next;
            else {
                TaskHandle_t waiter = stop_waiter;
                mount = NULL;
                stop_waiter = NULL;
                xTaskNotifyGiveIndexed(waiter, SS_NOTIFY_REQUEST_WAIT);
            }
        }
        taskEXIT_CRITICAL();
        if (j) serve(j);
        else (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

static int start(struct ssh_files *files, unsigned limit)
{
    if (!files || worker) return 0;
    mount = files;
    file_limit = limit;
    worker = os_guarded_task_create_affinity(os_ssh_file_worker, "os-ssh-files",
        48u * 1024u / sizeof(StackType_t), NULL, tskIDLE_PRIORITY + 2, &tcb, a733_rt_effective_service_mask());
    if (!worker) { mount = NULL; return 0; }
    taskENTER_CRITICAL();
    admitting = clean = true;
    taskEXIT_CRITICAL();
    return 1;
}

static int stop(void)
{
    taskENTER_CRITICAL();
    bool open = admitting;
    if (open) {
        admitting = false;
        stop_waiter = xTaskGetCurrentTaskHandle();
    }
    taskEXIT_CRITICAL();
    if (!open) return 1;
    xTaskNotifyGive(worker);
    for (;;) {
        taskENTER_CRITICAL();
        bool stopped = !mount;
        taskEXIT_CRITICAL();
        if (stopped) return clean;
        (void)ulTaskNotifyTakeIndexed(SS_NOTIFY_REQUEST_WAIT, pdTRUE, portMAX_DELAY);
    }
}

/* The caller keeps the request and its operands on the stack until the owner replies. */
static int call_borrowed(struct job *j)
{
    j->waiter = xTaskGetCurrentTaskHandle();
    j->notify_index = SS_NOTIFY_REQUEST_WAIT;
    taskENTER_CRITICAL();
    bool online = admitting;
    if (online) enqueue(j);
    taskEXIT_CRITICAL();
    if (!online) return -ENODEV;
    xTaskNotifyGive(worker);
    for (;;) {
        taskENTER_CRITICAL();
        bool done = j->done;
        taskEXIT_CRITICAL();
        if (done) return (int)j->result;
        (void)ulTaskNotifyTakeIndexed(SS_NOTIFY_REQUEST_WAIT, pdTRUE, portMAX_DELAY);
    }
}

int os_ssh_file_login_keys(const uint8_t **data, size_t *bytes)
{
    struct login_request login = { data, bytes };
    struct job j = { .login = &login };
    return call_borrowed(&j) == 1;
}

int os_ssh_file_replace(const char *path, const char *temp, const void *data, size_t bytes)
{
    if (!rooted(path) || !rooted(temp) || !strcmp(path, temp) || (!data && bytes)) return -EINVAL;
    const struct replace_request replace = { path, temp, data, bytes };
    struct job j = { .replace = &replace, .settings = true };
    return call_borrowed(&j);
}

static long file_call(struct ssh_file_request *r, bool settings)
{
    struct job *j;
    int rc = post(r, true, settings, &j);
    if (rc) return rc;
    long result;
    while (!poll(NULL, j, r, &result))
        (void)ulTaskNotifyTakeIndexed(SS_NOTIFY_REQUEST_WAIT, pdTRUE, portMAX_DELAY);
    return result;
}

long os_ssh_file_call(struct ssh_file_request *r) { return file_call(r, false); }
long os_ssh_settings_file_call(struct ssh_file_request *r) { return file_call(r, true); }

static const struct ssh_file_ops async = { NULL, submit, poll, cancel, abandon };
const struct ssh_file_ops *os_ssh_file_queue(void)
{
    taskENTER_CRITICAL();
    bool online = admitting;
    taskEXIT_CRITICAL();
    SS_STACK_TABLE(ssh_file_ops.submit, async, submit);
    SS_STACK_TABLE(ssh_file_ops.poll, async, poll);
    SS_STACK_TABLE(ssh_file_ops.cancel, async, cancel);
    SS_STACK_TABLE(ssh_file_ops.abandon, async, abandon);
    return online ? &async : NULL;
}

/* Blocking calls lend their buffers to the worker until the completion notification. SFTP uses offsets;
 * sequential stream callers may pass UINT64_MAX. */
static int sync_open(void *c, const char *p, unsigned flags)
{ (void)c; return (int)os_ssh_file_call(&(struct ssh_file_request){.op=SSH_FILE_OPEN,.path=p,.flags=flags}); }
static long sync_read(void *c, int fd, uint64_t off, void *buf, size_t n)
{ (void)c; return os_ssh_file_call(&(struct ssh_file_request){.op=SSH_FILE_READ,.fd=fd,.offset=off,.data=buf,.bytes=n}); }
static long sync_write(void *c, int fd, uint64_t off, const void *buf, size_t n)
{ (void)c; return os_ssh_file_call(&(struct ssh_file_request){.op=SSH_FILE_WRITE,.fd=fd,.offset=off,.data=(void *)buf,.bytes=n}); }
static int sync_close(void *c, int fd)
{ (void)c; return (int)os_ssh_file_call(&(struct ssh_file_request){.op=SSH_FILE_CLOSE,.fd=fd}); }
static int sync_stat(void *c, const char *p, struct ssh_fs_stat *st)
{
    (void)c;
    struct ssh_file_request r = {.op=SSH_FILE_STAT,.path=p};
    int rc = (int)os_ssh_file_call(&r);
    if (!rc) *st = r.st;
    return rc;
}
static int sync_fstat(void *c, int fd, struct ssh_fs_stat *st)
{
    (void)c;
    struct ssh_file_request r = {.op=SSH_FILE_FSTAT,.fd=fd};
    int rc = (int)os_ssh_file_call(&r);
    if (!rc) *st = r.st;
    return rc;
}
static int sync_opendir(void *c, const char *p)
{ (void)c; return (int)os_ssh_file_call(&(struct ssh_file_request){.op=SSH_FILE_OPENDIR,.path=p}); }
static int sync_readdir(void *c, int fd, char *buf, size_t n, struct ssh_fs_stat *st)
{
    (void)c;
    struct ssh_file_request r = {.op=SSH_FILE_READDIR,.fd=fd,.data=buf,.bytes=n};
    int rc = (int)os_ssh_file_call(&r);
    if (rc == 1) *st = r.st;
    return rc;
}
static int sync_closedir(void *c, int fd)
{ (void)c; return (int)os_ssh_file_call(&(struct ssh_file_request){.op=SSH_FILE_CLOSEDIR,.fd=fd}); }
static int sync_remove(void *c, const char *p)
{ (void)c; return (int)os_ssh_file_call(&(struct ssh_file_request){.op=SSH_FILE_REMOVE,.path=p}); }
static int sync_mkdir(void *c, const char *p)
{ (void)c; return (int)os_ssh_file_call(&(struct ssh_file_request){.op=SSH_FILE_MKDIR,.path=p}); }
static int sync_rmdir(void *c, const char *p)
{ (void)c; return (int)os_ssh_file_call(&(struct ssh_file_request){.op=SSH_FILE_RMDIR,.path=p}); }
static int sync_rename(void *c, const char *a, const char *b)
{ (void)c; return (int)os_ssh_file_call(&(struct ssh_file_request){.op=SSH_FILE_RENAME,.path=a,.path2=b}); }

const struct ssh_fs *os_ssh_file_system(void)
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
    return os_ssh_file_queue() ? &fs : NULL;
}

/* The FAT buffers live for the mount. The data pool stays registered until the card owner acknowledges
 * its release; an uncertain controller retains it through the end of the image. */
static struct {
    struct ssh_files files;
    struct ss_fs fs;
    struct fwr_volume volume;
    struct fwr_config config;
    const struct ssh_env *env;
    uint8_t *pool;
    size_t pool_bytes;
    bool registered, mounted;
} card;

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
    if (c->cluster_buffer) SS_STACK_CALL(ssh_env.release, card.env->release)(card.env->ctx, c->cluster_buffer, c->cluster_buffer_bytes);
    if (c->fat_window) SS_STACK_CALL(ssh_env.release, card.env->release)(card.env->ctx, c->fat_window, 2u * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR);
    if (c->recovery_bitmap) SS_STACK_CALL(ssh_env.release, card.env->release)(card.env->ctx, c->recovery_bitmap, c->recovery_bitmap_bytes);
    *c = (struct fwr_config){0};
    if (!card.registered) card.pool = NULL;
    return ok && !card.registered;
}

int os_ssh_files_unmount(void)
{
    int clean_files = stop();
    int released = release_card();
    return clean_files && released;
}

static int mount_failed(unsigned step, int status)
{
    (void)release_card();
    return -(int)(step << 8 | ((unsigned)-status & 255u));
}

int os_ssh_files_mount(unsigned files, size_t each, const struct ssh_env *env, uint8_t *host_seed, char *name)
{
    if (worker || card.pool || !env || !files || !each ||
        each % FWR_SECTOR || each > SIZE_MAX / files) return -(6 << 8);
    struct fwr_config *c = &card.config;
    card.env = env;
    writable = os_sd_file_writable();
    if (!ss_storage_device(&c->device)) return mount_failed(3, 0);
    uint8_t sector[FWR_SECTOR];
    int rc = fwr_probe(&c->device, sector, &c->base, &c->sectors, &c->cluster_buffer_bytes, &c->recovery_bitmap_bytes);
    if (rc) return mount_failed(4, rc);
    card.pool_bytes = writable ? files * each : 0;
    if (writable) {
        card.pool = sunstone_net_memory(card.pool_bytes);
        if (!card.pool) return mount_failed(1, 0);
    }
    c->cluster_buffer = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, c->cluster_buffer_bytes);
    c->fat_window = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, 2u * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR);
    if (writable) c->recovery_bitmap = SS_STACK_CALL(ssh_env.alloc, env->alloc)(env->ctx, c->recovery_bitmap_bytes);
    if (!c->cluster_buffer || !c->fat_window || (writable && !c->recovery_bitmap))
        return mount_failed(1, 0);
    SS_STACK_TARGET(fwr_config.now, 0);
    if ((rc = fwr_mount(&card.volume, c))) return mount_failed(5, rc);
    card.mounted = true;
    os_log_milestone("card mounted");
    uint8_t line[SS_BOARD_NAME_READ_BYTES];
    size_t bytes;
    if (fwr_read(&card.volume, SS_BOARD_NAME_PATH, 0, line, sizeof line, &bytes) == FWR_OK)
        (void)os_board_name_parse(name, line, bytes);
    if (ss_fs_init_files(&card.fs, &card.volume, card.pool, each, writable ? files : 0)) return mount_failed(6, FWR_INVALID);
    if (writable) {
        if (!ss_storage_region(card.pool, card.pool_bytes)) return mount_failed(2, 0);
        card.registered = true;
    }
    ssh_files_init(&card.files, &card.fs, env);
    if ((rc = ssh_files_find_identity(&card.files)) < 0) return mount_failed(7, rc);
    if (host_seed && (rc = ssh_files_identity(&card.files, host_seed, writable)) < 0) return mount_failed(7, rc);
    return start(&card.files, files) ? 1 : mount_failed(8, -ENOMEM);
}
