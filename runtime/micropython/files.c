#include "port.h"
#include "py/builtin.h"
#include "py/lexer.h"
#include "py/runtime.h"
#include "py/stream.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct descriptor {
    struct descriptor *next;
    uint64_t offset;
    int fd;
    bool append;
};
static struct descriptor *files;
struct file {
    mp_obj_base_t base;
    struct descriptor *handle;
};

static const struct os_file_system *volume(void)
{
    if (!ss_python_io->fs) mp_raise_OSError(ENODEV);
    return ss_python_io->fs;
}

static const char *rooted(const char *path, size_t n)
{
    if (!n || memchr(path, 0, n)) mp_raise_OSError(EINVAL);
    vstr_t out;
    vstr_init(&out, 0);
    if (*path != '/') vstr_add_str(&out, ss_python_io->cwd);
    if (out.len == 1 && out.buf[0] == '/') out.len = 0;
    for (size_t i = 0; i < n;) {
        while (i < n && path[i] == '/') ++i;
        size_t start = i;
        while (i < n && path[i] != '/') ++i;
        size_t len = i - start;
        if (!len || (len == 1 && path[start] == '.')) continue;
        if (len == 2 && path[start] == '.' && path[start+1] == '.') {
            while (out.len && out.buf[out.len-1] != '/') --out.len;
            if (out.len) --out.len;
        } else {
            vstr_add_byte(&out, '/');
            vstr_add_strn(&out, path + start, len);
        }
    }
    if (!out.len) vstr_add_byte(&out, '/');
    return vstr_null_terminated_str(&out);
}

static int release(struct descriptor *h)
{
    struct descriptor **link = &files;
    while (*link != h) link = &(*link)->next;
    *link = h->next;
    int rc = volume()->close(volume()->ctx, h->fd);
    free(h);
    return rc;
}
void ss_python_close_files(void)
{
    while (files) release(files);
}

static struct descriptor *acquire(const char *path, unsigned flags)
{
    const struct os_file_system *fs = volume();
    struct descriptor *h = calloc(1, sizeof *h);
    if (!h) mp_raise_OSError(ENOMEM);
    int fd = fs->open(fs->ctx, path, flags);
    if (fd < 0) {
        free(h);
        mp_raise_OSError(-fd);
    }
    h->fd = fd;
    h->append = (flags & SS_FILE_APPEND) != 0;
    h->next = files;
    files = h;
    return h;
}

static mp_uint_t file_io(mp_obj_t obj, void *buf, mp_uint_t n, int *err, bool write)
{
    const struct os_file_system *fs = volume();
    struct descriptor *h = ((struct file *)MP_OBJ_TO_PTR(obj))->handle;
    long rc = -EBADF;
    if (h) {
        rc = write ? fs->write(fs->ctx, h->fd, h->append ? UINT64_MAX : h->offset, buf, n)
                   : fs->read(fs->ctx, h->fd, h->offset, buf, n);
    }
    if (rc < 0) {
        *err = -rc;
        return MP_STREAM_ERROR;
    }
    if (write && h->append) {
        struct os_file_stat st;
        int status = fs->fstat(fs->ctx, h->fd, &st);
        if (status < 0) { *err = -status; return MP_STREAM_ERROR; }
        h->offset = st.size;
    } else h->offset += rc;
    return rc;
}
static mp_uint_t file_read(mp_obj_t o, void *b, mp_uint_t n, int *e) { return file_io(o,b,n,e,false); }
static mp_uint_t file_write(mp_obj_t o,const void *b,mp_uint_t n,int *e) { return file_io(o,(void *)b,n,e,true); }

static mp_uint_t file_ioctl(mp_obj_t o, mp_uint_t op, uintptr_t arg, int *err)
{
    struct file *f = MP_OBJ_TO_PTR(o);
    struct descriptor *h = f->handle;
    int rc = -EINVAL;
    if (op == MP_STREAM_CLOSE) {
        f->handle = NULL;
        rc = h ? release(h) : 0;
    } else if (!h) rc = -EBADF;
    else if (op == MP_STREAM_FLUSH) rc = 0; /* Worker writes synchronously. */
    else if (op == MP_STREAM_SEEK) {
        struct mp_stream_seek_t *s = (void *)arg;
        uint64_t base = 0;
        rc = 0;
        if (s->whence == 1) base = h->offset;
        else if (s->whence == 2) {
            struct os_file_stat st;
            rc = volume()->fstat(volume()->ctx, h->fd, &st);
            if (rc == 0) base = st.size;
        } else if (s->whence != 0) rc = -EINVAL;
        int64_t pos;
        if (!rc && (base > INT64_MAX || __builtin_add_overflow((int64_t)base, s->offset, &pos) || pos < 0))
            rc = -EINVAL;
        if (!rc) h->offset = s->offset = pos;
    }
    if (rc >= 0) return rc;
    *err = -rc;
    return MP_STREAM_ERROR;
}

#define METHOD(name,fn) {MP_ROM_QSTR(MP_QSTR_##name),MP_ROM_PTR(&fn)}
static const mp_rom_map_elem_t methods[] = {
    METHOD(read,mp_stream_read_obj), METHOD(readinto,mp_stream_readinto_obj),
    METHOD(readline,mp_stream_unbuffered_readline_obj), METHOD(write,mp_stream_write_obj),
    METHOD(flush,mp_stream_flush_obj), METHOD(close,mp_stream_close_obj),
    METHOD(seek,mp_stream_seek_obj), METHOD(tell,mp_stream_tell_obj),
    METHOD(__enter__,mp_identity_obj), METHOD(__exit__,mp_stream___exit___obj), METHOD(__del__,mp_stream_close_obj)
};
static MP_DEFINE_CONST_DICT(file_methods, methods);
static const mp_stream_p_t binary_io = {.read=file_read,.write=file_write,.ioctl=file_ioctl};
static const mp_stream_p_t text_io = {.read=file_read,.write=file_write,.ioctl=file_ioctl,.is_text=true};
static MP_DEFINE_CONST_OBJ_TYPE(binary_file,MP_QSTR_FileIO,MP_TYPE_FLAG_ITER_IS_STREAM,
    protocol,&binary_io,locals_dict,&file_methods);
static MP_DEFINE_CONST_OBJ_TYPE(text_file,MP_QSTR_TextIOWrapper,MP_TYPE_FLAG_ITER_IS_STREAM,
    protocol,&text_io,locals_dict,&file_methods);

mp_obj_t mp_builtin_open(size_t n, const mp_obj_t *args, mp_map_t *kwargs)
{
    static const mp_arg_t opts[] = {
        {MP_QSTR_file, MP_ARG_REQUIRED|MP_ARG_OBJ,{.u_obj=MP_OBJ_NULL}},
        {MP_QSTR_mode, MP_ARG_OBJ,{.u_obj=MP_OBJ_NEW_QSTR(MP_QSTR_r)}},
    };
    mp_arg_val_t a[2];
    mp_arg_parse_all(n,args,kwargs,2,opts,a);
    size_t size;
    const char *name = mp_obj_str_get_data(a[0].u_obj,&size);
    const char *path = rooted(name,size);
    const char *mode = mp_obj_str_get_data(a[1].u_obj,&size);
    unsigned flags=0, access=0, plus=0, format=0;
    bool binary=false;
    for (size_t i=0; i<size; ++i) {
        switch(mode[i]) {
        case 'r': flags|=SS_FILE_READ; ++access; break;
        case 'w': flags|=SS_FILE_WRITE|SS_FILE_CREATE|SS_FILE_TRUNCATE; ++access; break;
        case 'a': flags|=SS_FILE_WRITE|SS_FILE_CREATE|SS_FILE_APPEND; ++access; break;
        case 'x': flags|=SS_FILE_WRITE|SS_FILE_CREATE|SS_FILE_EXCLUSIVE; ++access; break;
        case '+': flags|=SS_FILE_WRITE|SS_FILE_READ; ++plus; break;
        case 'b': binary=true; ++format; break;
        case 't': ++format; break;
        default: mp_raise_ValueError(MP_ERROR_TEXT("invalid file mode"));
        }
    }
    if (access!=1 || format>1 || plus>1) mp_raise_ValueError(MP_ERROR_TEXT("invalid file mode"));
    struct file *f=mp_obj_malloc_with_finaliser(struct file,binary ? &binary_file : &text_file);
    f->handle = NULL;
    f->handle=acquire(path,flags);
    if (f->handle->append) {
        struct os_file_stat st;
        int rc=volume()->fstat(volume()->ctx,f->handle->fd,&st);
        if (rc<0) { release(f->handle); f->handle=NULL; mp_raise_OSError(-rc); }
        f->handle->offset=st.size;
    }
    return MP_OBJ_FROM_PTR(f);
}
MP_DEFINE_CONST_FUN_OBJ_KW(mp_builtin_open_obj,1,mp_builtin_open);

mp_import_stat_t mp_import_stat(const char *path)
{
    if (!ss_python_io->fs) return MP_IMPORT_STAT_NO_EXIST;
    struct os_file_stat st;
    int rc = volume()->stat(volume()->ctx, rooted(path,strlen(path)), &st);
    if (rc == -ENOENT || rc == -ENOTDIR) return MP_IMPORT_STAT_NO_EXIST;
    if (rc < 0) mp_raise_OSError(-rc);
    return st.directory ? MP_IMPORT_STAT_DIR : MP_IMPORT_STAT_FILE;
}

struct source_reader {
    struct descriptor *file;
    size_t used, size;
    unsigned char buf[512]; /* One SD sector per refill. */
};
static mp_uint_t source_byte(void *data)
{
    struct source_reader *s=data;
    if (s->used==s->size) {
        ss_python_poll();
        long rc=volume()->read(volume()->ctx,s->file->fd,s->file->offset,s->buf,sizeof s->buf);
        if (rc<0) mp_raise_OSError(-rc);
        if (!rc) return MP_READER_EOF;
        s->file->offset+=rc;
        s->used=0;
        s->size=rc;
    }
    return s->buf[s->used++];
}
static void source_close(void *data)
{
    struct source_reader *s=data;
    release(s->file);
}
mp_lexer_t *mp_lexer_new_from_file(qstr name)
{
    const char *path=rooted(qstr_str(name),qstr_len(name));
    struct source_reader *s=m_new0(struct source_reader,1);
    s->file=acquire(path,SS_FILE_READ);
    return mp_lexer_new(name,(mp_reader_t){s,source_byte,source_close});
}
