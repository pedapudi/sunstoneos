/* The file interface over the SDK's file service (ssh_files.h). The service's rules carry through: a file open for
 * writing takes bytes only at its end, a rename stays within one directory and replaces its target, and a file has a
 * size and a type but no times. */
#include "ssh_files.h"
#include <sunstone_stack_callbacks.h>

#include <errno.h>
#include <string.h>

struct ssh_files_dir {
    struct ssh_files_dir *next;
    int id;
    struct ss_dir position;
};

static struct ssh_files *of(void *ctx) { return ctx; }

enum path_use { PATH_READ, PATH_WRITE, PATH_REPLACE };

/* Compare the resolved directory rather than its spelling so a FAT short name or different case cannot
 * bypass the identity boundary. All paths reaching this adapter already have their dot components resolved. */
static int path_access(struct ssh_files *f, const char *path, enum path_use use)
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
    const enum path_use use = flags & (SSH_FS_WRITE | SSH_FS_CREATE | SSH_FS_TRUNCATE) ? PATH_WRITE : PATH_READ;
    const int access = path_access(of(ctx), path, use);
    if (access < 0) return access;
    int o = (flags & SSH_FS_WRITE) ? ((flags & SSH_FS_READ) ? SS_O_RDWR : SS_O_WRONLY) : SS_O_RDONLY;
    if (flags & SSH_FS_CREATE) o |= SS_O_CREAT;
    if (flags & SSH_FS_TRUNCATE) o |= SS_O_TRUNC;
    if (flags & SSH_FS_EXCLUSIVE) o |= SS_O_EXCL;
    if (flags & SSH_FS_APPEND) o |= SS_O_APPEND;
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
    int64_t end = ss_lseek(of(ctx)->volume, fd, 0, SS_SEEK_CUR);   /* a writable descriptor stays at its end */
    if (end < 0) return (long)end;
    if (offset != UINT64_MAX && (uint64_t)end != offset) return -ENOTSUP;
    return (long)ss_write(of(ctx)->volume, fd, data, n);
}

static int files_close(void *ctx, int fd) { return ss_close(of(ctx)->volume, fd); }

static void to_stat(const struct ss_stat *s, struct ssh_fs_stat *st)
{
    *st = (struct ssh_fs_stat){ .size = s->size, .directory = s->is_directory != 0 };
}

static int files_stat(void *ctx, const char *path, struct ssh_fs_stat *st)
{
    const int access = path_access(of(ctx), path, PATH_READ);
    if (access < 0) return access;
    struct ss_stat s;
    int rc = ss_stat(of(ctx)->volume, path, &s);
    if (!rc) to_stat(&s, st);
    return rc;
}

static int files_fstat(void *ctx, int fd, struct ssh_fs_stat *st)
{
    struct ss_stat s;
    int rc = ss_fstat(of(ctx)->volume, fd, &s);
    if (!rc) to_stat(&s, st);
    return rc;
}

static struct ssh_files_dir **find_dir(struct ssh_files *f, int id)
{
    struct ssh_files_dir **p = &f->dirs;
    while (*p && (*p)->id != id) p = &(*p)->next;
    return p;
}

static int files_opendir(void *ctx, const char *path)
{
    struct ssh_files *f = of(ctx);
    const int access = path_access(f, path, PATH_READ);
    if (access < 0) return access;
    struct ssh_files_dir *d = SS_STACK_CALL(ssh_env.alloc, f->env->alloc)(f->env->ctx, sizeof *d);
    if (!d) return -ENOMEM;
    int rc = ss_opendir(f->volume, path, &d->position);
    if (rc < 0) { SS_STACK_CALL(ssh_env.release, f->env->release)(f->env->ctx, d, sizeof *d); return rc; }
    do d->id = (int)(f->next_dir++ & 0x7fffffffu); while (*find_dir(f, d->id));
    d->next = f->dirs;
    f->dirs = d;
    return d->id;
}

static int files_readdir(void *ctx, int dir, char *name, size_t cap, struct ssh_fs_stat *st)
{
    struct ssh_files_dir *d = *find_dir(of(ctx), dir);
    if (!d) return -EBADF;
    struct ss_stat s;
    int rc = ss_readdir(of(ctx)->volume, &d->position, name, cap, &s);
    if (rc == 1) to_stat(&s, st);
    return rc;
}

static int files_closedir(void *ctx, int dir)
{
    struct ssh_files *f = of(ctx);
    struct ssh_files_dir **p = find_dir(f, dir), *d = *p;
    if (!d) return -EBADF;
    *p = d->next;
    SS_STACK_CALL(ssh_env.release, f->env->release)(f->env->ctx, d, sizeof *d);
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
    struct ssh_files *f = of(ctx);
    rc = ss_mkdir(f->volume, path);
    if (!rc && !f->config_dir) {
        struct ss_dir config;
        if (!ss_opendir(f->volume, "/sunstone", &config)) f->config_dir = config.position.first;
    }
    return rc;
}

static int files_rmdir(void *ctx, const char *path)
{
    int rc = path_access(of(ctx), path, PATH_WRITE);
    return rc < 0 ? rc : ss_rmdir(of(ctx)->volume, path);
}

static int files_rename(void *ctx, const char *from, const char *to)
{
    int rc = path_access(of(ctx), from, PATH_WRITE);
    if (!rc) rc = path_access(of(ctx), to, PATH_REPLACE);
    return rc < 0 ? rc : ss_rename(of(ctx)->volume, from, to);
}

void ssh_files_init(struct ssh_files *f, struct ss_fs *volume, const struct ssh_env *env)
{
    *f = (struct ssh_files){
        .fs = {
            .open = SS_STACK_BIND(ssh_volume_ops.open, files_open),
            .read = SS_STACK_BIND(ssh_volume_ops.read, files_read),
            .write = SS_STACK_BIND(ssh_volume_ops.write, files_write),
            .close = SS_STACK_BIND(ssh_volume_ops.close, files_close),
            .stat = SS_STACK_BIND(ssh_volume_ops.stat, files_stat),
            .fstat = SS_STACK_BIND(ssh_volume_ops.fstat, files_fstat),
            .opendir = SS_STACK_BIND(ssh_volume_ops.opendir, files_opendir),
            .readdir = SS_STACK_BIND(ssh_volume_ops.readdir, files_readdir),
            .closedir = SS_STACK_BIND(ssh_volume_ops.closedir, files_closedir),
            .remove = SS_STACK_BIND(ssh_volume_ops.remove, files_remove),
            .mkdir = SS_STACK_BIND(ssh_volume_ops.mkdir, files_mkdir),
            .rmdir = SS_STACK_BIND(ssh_volume_ops.rmdir, files_rmdir),
            .rename = SS_STACK_BIND(ssh_volume_ops.rename, files_rename),
            .ctx = f },
        .volume = volume, .env = env };
}

int ssh_files_directory(struct ssh_files *f, const char *path, uint32_t *cluster)
{
    struct ss_dir dir;
    int rc = ss_opendir(f->volume, path, &dir);
    if (rc == -ENOENT) return 0;
    if (rc < 0) return rc;
    if (dir.position.first == f->volume->volume->root) return -EINVAL;
    *cluster = dir.position.first;
    return 0;
}

int ssh_files_find_identity(struct ssh_files *f)
{
    int rc = ssh_files_directory(f, "/ssh", &f->legacy_dir);
    if (!rc) rc = ssh_files_directory(f, "/sunstone", &f->config_dir);
    if (!rc && f->config_dir) rc = ssh_files_directory(f, "/sunstone/ssh", &f->identity_dir);
    return rc;
}

void ssh_files_forget_keys(struct ssh_files *f)
{
    if (!f->login_keys) return;
    SS_STACK_CALL(ssh_env.release, f->env->release)(f->env->ctx, f->login_keys, f->login_keys_bytes);
    f->login_keys = NULL;
    f->login_keys_bytes = 0;
}
