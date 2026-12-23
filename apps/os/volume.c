/* Blocking file operations and access policy for the mounted FAT32 volume. */
#include "volume.h"

#include <errno.h>
#include <string.h>

struct os_volume_dir {
    struct os_volume_dir *next;
    int id;
    struct ss_dir cursor;
};

static struct os_volume *of(void *ctx) { return ctx; }

enum path_use { PATH_READ, PATH_WRITE, PATH_REPLACE };

/* Compare the resolved directory rather than its spelling so a FAT short name or different case cannot
 * bypass the identity boundary. All paths reaching this adapter already have their dot components resolved. */
static int path_access(struct os_volume *f, const char *path, enum path_use use)
{
    if (f->settings_access || (!f->config_dir && !f->legacy_dir) || !path[1]) return 0;
    char prefix[2u * (FWR_NAME_MAX + 1u) + 1u];
    const char *part = path + 1, *name;
    for (;;) {
        size_t len = strcspn(part, "/");
        size_t end = (size_t)(part - path) + len;
        if (len > FWR_NAME_MAX || end >= sizeof prefix) return -ENAMETOOLONG;
        memcpy(prefix, path, end);
        prefix[end] = 0;
        struct ss_dir dir;
        int rc = ss_opendir(f->volume, prefix, &dir);
        if (rc == -ENOENT || rc == -ENOTDIR) return 0;
        if (rc < 0) return rc;
        if (part == path + 1 && f->config_dir && dir.position.first == f->config_dir) {
            if (!path[end]) return use == PATH_READ ? 0 : -EACCES;
            part = path + end + 1;
            continue;
        }
        if (part != path + 1) {
            /* Check resolved directory identities so short aliases cannot expose secrets. */
            static const char *const private_dirs[] = {"/sunstone/wifi", "/sunstone/bt"};
            for (unsigned i = 0; i < sizeof private_dirs / sizeof private_dirs[0]; ++i) {
                struct ss_dir private;
                rc = ss_opendir(f->volume, private_dirs[i], &private);
                if (!rc && dir.position.first == private.position.first) return -EACCES;
                if (rc < 0 && rc != -ENOENT && rc != -ENOTDIR) return rc;
            }
        }
        if (dir.position.first == f->legacy_dir) {
            if (f->identity_dir || strcmp(prefix, "/ssh")) return -EACCES;
            name = path + end;
            if (use == PATH_READ && !strcmp(name, "/host_ed25519.pub")) return 0;
        } else if (dir.position.first == f->identity_dir) {
            if (strcmp(prefix, "/sunstone/ssh")) return -EACCES;
            name = path + end;
        } else return 0;
        break;
    }

    if (use != PATH_WRITE && !strcmp(name, "/authorized_keys")) return 0;
    static const char temporary[] = "/authorized_keys.part-";
    if (!strncmp(name, temporary, sizeof temporary - 1u)) {
        const char *suffix = name + sizeof temporary - 1u;
        if (*suffix >= '0' && *suffix <= '9') {
            while (*suffix >= '0' && *suffix <= '9') ++suffix;
            if (!*suffix) return 0;
        }
    }
    return -EACCES;
}

static int files_open(void *ctx, const char *path, unsigned flags)
{
    const enum path_use use = flags & (SS_FILE_WRITE | SS_FILE_CREATE | SS_FILE_TRUNCATE) ? PATH_WRITE : PATH_READ;
    const int access = path_access(of(ctx), path, use);
    if (access < 0) return access;
    int o = (flags & SS_FILE_WRITE) ? ((flags & SS_FILE_READ) ? SS_O_RDWR : SS_O_WRONLY) : SS_O_RDONLY;
    if (flags & SS_FILE_CREATE) o |= SS_O_CREAT;
    if (flags & SS_FILE_TRUNCATE) o |= SS_O_TRUNC;
    if (flags & SS_FILE_EXCLUSIVE) o |= SS_O_EXCL;
    if (flags & SS_FILE_APPEND) o |= SS_O_APPEND;
    return ss_open(of(ctx)->volume, path, o);
}

static long files_read(void *ctx, int fd, uint64_t offset, void *data, size_t n)
{
    if (offset != UINT64_MAX) {
        if (offset > INT64_MAX) return -EINVAL;
        int64_t at = ss_lseek(of(ctx)->volume, fd, (int64_t)offset, SS_SEEK_SET);
        if (at < 0) return (long)at;
    }
    return (long)ss_read(of(ctx)->volume, fd, data, n);
}

static long files_write(void *ctx, int fd, uint64_t offset, const void *data, size_t n)
{
    if (offset != UINT64_MAX) {
        if (offset > UINT32_MAX) return -ENOTSUP;
        int64_t at = ss_lseek(of(ctx)->volume, fd, (int64_t)offset, SS_SEEK_SET);
        if (at < 0) return at == -ESPIPE ? -ENOTSUP : (long)at;
    }
    return (long)ss_write(of(ctx)->volume, fd, data, n);
}

static int files_close(void *ctx, int fd) { return ss_close(of(ctx)->volume, fd); }

static void to_stat(const struct ss_stat *s, struct os_file_stat *st)
{
    *st = (struct os_file_stat){ .size = s->size, .directory = s->is_directory != 0 };
}

static int files_stat(void *ctx, const char *path, struct os_file_stat *st)
{
    const int access = path_access(of(ctx), path, PATH_READ);
    if (access < 0) return access;
    struct ss_stat s;
    int rc = ss_stat(of(ctx)->volume, path, &s);
    if (!rc) to_stat(&s, st);
    return rc;
}

static int files_fstat(void *ctx, int fd, struct os_file_stat *st)
{
    struct ss_stat s;
    int rc = ss_fstat(of(ctx)->volume, fd, &s);
    if (!rc) to_stat(&s, st);
    return rc;
}

static struct os_volume_dir **find_dir(struct os_volume *f, int id)
{
    struct os_volume_dir **p = &f->dirs;
    while (*p && (*p)->id != id) p = &(*p)->next;
    return p;
}

static int files_opendir(void *ctx, const char *path)
{
    struct os_volume *f = of(ctx);
    const int access = path_access(f, path, PATH_READ);
    if (access < 0) return access;
    struct os_volume_dir *d = f->alloc(NULL, sizeof *d);
    if (!d) return -ENOMEM;
    int rc = ss_opendir(f->volume, path, &d->cursor);
    if (rc < 0) { f->release(NULL, d, sizeof *d); return rc; }
    do d->id = (int)(f->next_dir++ & 0x7fffffffu); while (*find_dir(f, d->id));
    d->next = f->dirs;
    f->dirs = d;
    return d->id;
}

static int files_readdir(void *ctx, int dir, char *name, size_t cap, struct os_file_stat *st)
{
    struct os_volume_dir *d = *find_dir(of(ctx), dir);
    if (!d) return -EBADF;
    struct ss_stat s;
    int rc = ss_readdir(of(ctx)->volume, &d->cursor, name, cap, &s);
    if (rc == 1) to_stat(&s, st);
    return rc;
}

static int files_closedir(void *ctx, int dir)
{
    struct os_volume *f = of(ctx);
    struct os_volume_dir **p = find_dir(f, dir), *d = *p;
    if (!d) return -EBADF;
    *p = d->next;
    f->release(NULL, d, sizeof *d);
    return 0;
}

/* The service's unlink also removes an empty directory; remove(3) of a directory is rmdir's work. */
static int files_remove(void *ctx, const char *path)
{
    struct ss_stat s;
    int rc = path_access(of(ctx), path, PATH_WRITE);
    if (!rc) rc = ss_stat(of(ctx)->volume, path, &s);
    if (rc) return rc;
    return s.is_directory ? -EISDIR : ss_unlink(of(ctx)->volume, path);
}

static int files_mkdir(void *ctx, const char *path)
{
    int rc = path_access(of(ctx), path, PATH_WRITE);
    if (rc < 0) return rc;
    struct os_volume *f = of(ctx);
    rc = ss_mkdir(f->volume, path);
    if (!rc && !f->config_dir) {
        struct ss_dir config;
        if (!ss_opendir(f->volume, "/sunstone", &config)) f->config_dir = config.position.first;
    }
    return rc;
}

static int files_rmdir(void *ctx, const char *path)
{
    struct os_volume *f = of(ctx);
    uint32_t cluster = 0;
    int rc = path_access(f, path, PATH_WRITE);
    if (!rc) rc = os_volume_directory(f, path, &cluster);
    if (rc < 0) return rc;
    if (!cluster) return -ENOENT;
    for (struct os_volume_dir *d = f->dirs; d; d = d->next)
        if (d->cursor.position.first == cluster) return -EBUSY;
    return ss_unlink(f->volume, path);
}

static int files_rename(void *ctx, const char *from, const char *to)
{
    int rc = path_access(of(ctx), from, PATH_WRITE);
    if (!rc) rc = path_access(of(ctx), to, PATH_REPLACE);
    return rc < 0 ? rc : ss_rename(of(ctx)->volume, from, to);
}

int os_volume_directory(struct os_volume *f, const char *path, uint32_t *cluster)
{
    struct ss_dir dir;
    int rc = ss_opendir(f->volume, path, &dir);
    if (rc == -ENOENT) return 0;
    if (rc < 0) return rc;
    if (dir.position.first == f->volume->volume->root) return -EINVAL;
    *cluster = dir.position.first;
    return 0;
}

int os_volume_init(struct os_volume *f, struct ss_fs *volume, void *(*alloc)(void *, size_t),
                   void (*release)(void *, void *, size_t))
{
    *f = (struct os_volume){
        .fs = {
            .open = files_open,
            .read = files_read,
            .write = files_write,
            .close = files_close,
            .stat = files_stat,
            .fstat = files_fstat,
            .opendir = files_opendir,
            .readdir = files_readdir,
            .closedir = files_closedir,
            .remove = files_remove,
            .mkdir = files_mkdir,
            .rmdir = files_rmdir,
            .rename = files_rename,
            .ctx = f },
        .volume = volume, .alloc = alloc, .release = release };
    int rc = os_volume_directory(f, "/ssh", &f->legacy_dir);
    if (!rc) rc = os_volume_directory(f, "/sunstone", &f->config_dir);
    if (!rc && f->config_dir) rc = os_volume_directory(f, "/sunstone/ssh", &f->identity_dir);
    return rc;
}
