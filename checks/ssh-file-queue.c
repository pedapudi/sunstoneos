/* The real worker, FAT32 volume and host FreeRTOS scheduler. The only device here is the fixture's disk image. */
#include "host_rtos.h"
#include "os-task.h"
#include "ssh-files.h"
#include "ssh_files.h"
#include "ssh_internal.h"
#include "sd-file-region.h"
#include "sunstone_storage.h"
#include "sunstone_board_name.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static FILE *disk;
static uint64_t sectors;
/* Nine files exercise a declaration beyond the eight buffers of the legacy initializer. */
enum { FILE_SLOTS = 9, FLUSH_BYTES = 8192 };
static unsigned writes, slot_writes[FILE_SLOTS];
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
int ss_storage_device(struct fwr_device *d)
{
    *d = (struct fwr_device){.read=disk_read, .write=disk_write, .write_start=disk_start, .write_status=disk_status,
                             .sectors=sectors, .au_sectors=8, .max_write_sectors=8};
    return 1;
}
int os_sd_file_writable(void) { return grant; }
int ss_storage_region(void *base, size_t bytes)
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
struct extent_header { _Alignas(64) size_t bytes; };
void *sunstone_net_memory(size_t bytes)
{
    struct extent_header *h = aligned_alloc(64, (sizeof *h + bytes + 63u) & ~(size_t)63u);
    assert(h);
    h->bytes = bytes;
    owner_bytes += bytes;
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
static void *alloc(void *ctx, size_t bytes)
{
    if (interrupt_open) {
        void *ticket = interrupt_open;
        interrupt_open = NULL;
        host_run_now(cancel_open, ticket);
    }
    return calloc(1, bytes);
}
static void release(void *ctx, void *p, size_t bytes) { free(p); }

/* The boot milestone of a mount (apps/os/ssh-files.c): logged once the volume is mounted, never on a failed mount. */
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
    assert(!space && stack && words && affinity == 1 && entry == os_ssh_file_worker);
    return host_task_create(name, entry, arg, priority);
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

/* Provision the test volume through the same writer before remounting it with card identity. */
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
    assert(os_ssh_file_login_keys(&keys, &n) && n > 12 && !memcmp(keys, "ssh-ed25519 ", 12));
    assert(f->open(f->ctx, path, SSH_FS_READ) == -EMFILE);
    for (unsigned i = 0; i < FILE_SLOTS - 1; ++i) assert(!f->close(f->ctx, fds[i]));
}

static void run(void *unused)
{
    struct ssh_env env = {.alloc=alloc,.release=release};
    assert(!os_ssh_file_system() && !os_ssh_file_queue());
    uint8_t seed[32];
    char board_name[SS_BOARD_NAME_MAX + 1] = {0};
    assert(os_ssh_files_mount(FILE_SLOTS, SIZE_MAX & ~(size_t)(FWR_SECTOR - 1), &env, NULL, board_name) == -(6 << 8));
    assert(!card_mounted);
    assert(!owner_bytes && !registered && !pool);
    assert(os_ssh_files_mount(FILE_SLOTS, FLUSH_BYTES, &env, grant ? NULL : seed, board_name) == 1);
    assert(card_mounted == 1);
    assert(!board_name[0]);
    assert(registered == (grant ? FILE_SLOTS * FLUSH_BYTES : 0));
    assert(owner_bytes == registered);
    const struct ssh_fs *f = os_ssh_file_system();
    ops = os_ssh_file_queue();
    assert(f && ops);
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
    /* The remaining open file and directory belong to shutdown. */
    assert(os_ssh_files_unmount());
    assert(!registered && !pool && !owner_bytes && !os_ssh_file_queue());
    assert(ops->submit(ops->ctx, &r, &ticket) == -ENODEV);
    assert((writes != 0) == (grant != 0));
}

static unsigned key_draws;
static int new_seed(void *ctx, uint8_t out[32])
{
    ++key_draws;
    for (unsigned i = 0; i < 32; ++i) out[i] = (uint8_t)(i + 1);
    return 1;
}

static void card_config(void *mode)
{
    const char *phase = mode;
    char board_name[SS_BOARD_NAME_MAX + 1] = {0};
    struct ssh_env env = {.alloc=alloc,.release=release,.entropy=new_seed};
    uint8_t seed[32];
    const bool prepare = !strcmp(phase, "prepare");
    const bool damage = !strcmp(phase, "damage");
    if (prepare || damage) {
        assert(os_ssh_files_mount(FILE_SLOTS, FLUSH_BYTES, &env, NULL, board_name) == 1);
        const struct ssh_fs *f = os_ssh_file_system();
        assert(!f->mkdir(f->ctx, "/sunstone"));
        assert(!f->mkdir(f->ctx, "/sunstone/ssh"));
        if (prepare) {
            static const char temp[] = "/sunstone/.name.tmp";
            static const char label[] = "setup-fixture\n";
            assert(!os_ssh_file_replace(SS_BOARD_NAME_PATH, temp, "initial\n", 8));
            assert(!os_ssh_file_replace(SS_BOARD_NAME_PATH, temp, label, sizeof label - 1));
            struct ssh_fs_stat st;
            assert(f->stat(f->ctx, temp, &st) == -ENOENT);
            assert(os_ssh_file_replace("/sunstone/ssh", temp, "unused", 6) < 0);
            assert(f->stat(f->ctx, temp, &st) == -ENOENT);
            assert(!os_ssh_settings_file_call(&(struct ssh_file_request){
                .op=SSH_FILE_MKDIR, .path="/sunstone/wifi"}));
            const char *path = "/sunstone/wifi/fixture";
            assert(!os_ssh_file_replace(path, "/sunstone/wifi/.new", "fixture bytes", 13));
            assert(f->open(f->ctx, "/SUNSTONE/WIFI/FIXTURE", SSH_FS_READ) == -EACCES);
            assert(f->opendir(f->ctx, "/sunstone/wifi") == -EACCES);
            assert(f->remove(f->ctx, path) == -EACCES);
        }
        import_file(f, "/sunstone/ssh/authorized_keys", public_key);
        assert(!f->mkdir(f->ctx, "/ssh"));
        import_file(f, "/ssh/host_ed25519", host_key);
        if (damage) {
            int fd = f->open(f->ctx, "/sunstone/ssh/host_key", SSH_FS_WRITE|SSH_FS_CREATE|SSH_FS_TRUNCATE);
            assert(fd >= 0 && f->write(f->ctx, fd, UINT64_MAX, "?", 1) == 1 && !f->close(f->ctx, fd));
        }
    } else if (!strcmp(phase, "session")) {
        assert(os_ssh_files_mount(FILE_SLOTS, FLUSH_BYTES, &env, NULL, board_name) == 1);
        const struct ssh_fs *f = os_ssh_file_system();
        assert(!strcmp(board_name, "setup-fixture"));
        assert(os_ssh_file_replace(SS_BOARD_NAME_PATH, "/sunstone/.name.tmp", "unused", 6) == -EROFS);
        assert(f->open(f->ctx, "/sunstone/ssh/host_key", SSH_FS_READ) == -EACCES);
        assert(f->open(f->ctx, "/SUNSTONE/SSH/HOST_KEY.TMP", SSH_FS_READ) == -EACCES);
        assert(!key_draws);
        const char *path = "/sunstone/wifi/fixture";
        assert(f->open(f->ctx, path, SSH_FS_READ) == -EACCES);
        long fd = os_ssh_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_OPEN,
            .path=path, .flags=SSH_FS_READ});
        assert(fd >= 0);
        char profile[13];
        assert(os_ssh_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_READ,
            .fd=(int)fd, .data=profile, .bytes=sizeof profile}) == sizeof profile);
        assert(!memcmp(profile, "fixture bytes", sizeof profile));
        assert(!os_ssh_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_CLOSE, .fd=(int)fd}));
    } else {
        int rc = os_ssh_files_mount(FILE_SLOTS, FLUSH_BYTES, &env, seed, board_name);
        if (!strcmp(phase, "invalid")) {
            assert(rc == -(7 << 8 | EINVAL) && !key_draws && !writes);
            return;
        }
        assert(rc == 1 && key_draws == (unsigned)grant);
        assert(!strcmp(board_name, "setup-fixture"));
        for (unsigned i = 0; i < 32; ++i) assert(seed[i] == i + 1);
        const struct ssh_fs *f = os_ssh_file_system();
        const uint8_t *keys;
        size_t n;
        assert(os_ssh_file_login_keys(&keys, &n) && n > 12 && !memcmp(keys, "ssh-ed25519 ", 12));
        assert(f->open(f->ctx, "/SUNSTONE/SSH/HOST_KEY", SSH_FS_READ) == -EACCES);
        assert(f->open(f->ctx, "/SSH/host_ed25519", SSH_FS_READ) == -EACCES);
        assert(f->open(f->ctx, "/sunstone/ssh/host_key.tmp", SSH_FS_READ) == -EACCES);
        assert(f->rename(f->ctx, "/SUNSTONE", "/other") < 0);
    }
    assert(os_ssh_files_unmount() && !registered && !pool);
    assert((writes != 0) == (grant != 0));
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    host_key = argv[3];
    public_key = argv[4];
    bool legacy = !strcmp(argv[2], "rw") || !strcmp(argv[2], "ro");
    grant = !strcmp(argv[2], "rw") || !strcmp(argv[2], "prepare") ||
            !strcmp(argv[2], "create") || !strcmp(argv[2], "damage");
    disk = fopen(argv[1], grant ? "r+b" : "rb");
    assert(disk && !fseek(disk, 0, SEEK_END));
    sectors = (uint64_t)ftell(disk) / FWR_SECTOR;
    host_rtos_run(legacy ? run : card_config, argv[2], 3, 100000);
    assert(!fclose(disk));
    return 0;
}
