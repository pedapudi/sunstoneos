/* The file interface over the SDK's file service (ssh_files.h). The service's rules carry through: a file open for
 * writing takes bytes only at its end, a rename stays within one directory and replaces its target, and a file has a
 * size and a type but no times. */
#include "ssh_files.h"

#include <errno.h>

struct ssh_files_dir {
    struct ssh_files_dir *next;
    int id;
    struct ss_dir position;
};

static struct ssh_files *of(void *ctx) { return ctx; }

static int files_open(void *ctx, const char *path, unsigned flags)
{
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
    struct ssh_files_dir *d = f->env->alloc(f->env->ctx, sizeof *d);
    if (!d) return -ENOMEM;
    int rc = ss_opendir(f->volume, path, &d->position);
    if (rc < 0) { f->env->release(f->env->ctx, d, sizeof *d); return rc; }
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
    f->env->release(f->env->ctx, d, sizeof *d);
    return 0;
}

/* The service's unlink also removes an empty directory; remove(3) of a directory is rmdir's work. */
static int files_remove(void *ctx, const char *path)
{
    struct ss_stat s;
    int rc = ss_stat(of(ctx)->volume, path, &s);
    if (rc) return rc;
    return s.is_directory ? -EISDIR : ss_unlink(of(ctx)->volume, path);
}

static int files_mkdir(void *ctx, const char *path) { return ss_mkdir(of(ctx)->volume, path); }
static int files_rmdir(void *ctx, const char *path) { return ss_rmdir(of(ctx)->volume, path); }
static int files_rename(void *ctx, const char *from, const char *to) { return ss_rename(of(ctx)->volume, from, to); }

void ssh_files_init(struct ssh_files *f, struct ss_fs *volume, const struct ssh_env *env)
{
    *f = (struct ssh_files){
        .fs = { files_open, files_read, files_write, files_close, files_stat, files_fstat, files_opendir,
                files_readdir, files_closedir, files_remove, files_mkdir, files_rmdir, files_rename, f },
        .volume = volume, .env = env };
}
