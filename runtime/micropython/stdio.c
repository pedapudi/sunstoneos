#include "port.h"
#include "py/mphal.h"
#include "py/runtime.h"
#include "py/stream.h"
#include <errno.h>

/* Readline supplies a column count. The VM integer printer streams its full
 * decimal representation directly to the terminal. */
void mp_hal_move_cursor_back(unsigned columns)
{
    if (columns <= 4) mp_hal_stdout_tx_strn("\b\b\b\b",columns);
    else mp_printf(&mp_plat_print,"\x1b[%uD",columns);
}

void mp_hal_erase_line_from_cursor(unsigned columns)
{
    (void)columns;
    mp_hal_stdout_tx_strn("\x1b[K",3);
}

/* Upstream's UART stdio blocks for exactly size bytes and converts CR to LF.
 * A pipe has short reads and an EOF. The raw prompt itself uses the character HAL. */
struct channel_file {
    mp_obj_base_t base;
    bool output;
};
static mp_uint_t channel_read(mp_obj_t o,void *buf,mp_uint_t n,int *err)
{
    if (((struct channel_file *)MP_OBJ_TO_PTR(o))->output) { *err=EBADF; return MP_STREAM_ERROR; }
    mp_uint_t used=0;
    while (used<n && (!used || ss_python_io->poll(MP_STREAM_POLL_RD))) {
        int c=ss_python_io->input();
        if (c<0) break;
        ((byte *)buf)[used++]=c;
    }
    return used;
}
static mp_uint_t channel_write(mp_obj_t o,const void *buf,mp_uint_t n,int *err)
{
    if (!((struct channel_file *)MP_OBJ_TO_PTR(o))->output) { *err=EBADF; return MP_STREAM_ERROR; }
    return mp_hal_stdout_tx_strn(buf,n);
}
static mp_uint_t channel_ioctl(mp_obj_t o,mp_uint_t request,uintptr_t arg,int *err)
{
    bool output=((struct channel_file *)MP_OBJ_TO_PTR(o))->output;
    if (request==MP_STREAM_POLL) return ss_python_io->poll(arg & (output ? MP_STREAM_POLL_WR : MP_STREAM_POLL_RD));
    if (request==MP_STREAM_CLOSE || request==MP_STREAM_FLUSH) return 0;
    *err=EINVAL;
    return MP_STREAM_ERROR;
}
static const mp_rom_map_elem_t methods[]={
    {MP_ROM_QSTR(MP_QSTR_read),MP_ROM_PTR(&mp_stream_read_obj)},
    {MP_ROM_QSTR(MP_QSTR_readinto),MP_ROM_PTR(&mp_stream_readinto_obj)},
    {MP_ROM_QSTR(MP_QSTR_readline),MP_ROM_PTR(&mp_stream_unbuffered_readline_obj)},
    {MP_ROM_QSTR(MP_QSTR_write),MP_ROM_PTR(&mp_stream_write_obj)},
    {MP_ROM_QSTR(MP_QSTR_flush),MP_ROM_PTR(&mp_stream_flush_obj)},
};
static MP_DEFINE_CONST_DICT(method_dict,methods);
static const mp_stream_p_t stream={.read=channel_read,.write=channel_write,.ioctl=channel_ioctl,.is_text=true};
static MP_DEFINE_CONST_OBJ_TYPE(channel_type,MP_QSTR_TextIOWrapper,MP_TYPE_FLAG_ITER_IS_STREAM,
    protocol,&stream,locals_dict,&method_dict);
const struct channel_file mp_sys_stdin_obj={{&channel_type},false};
const struct channel_file mp_sys_stdout_obj={{&channel_type},true};
const struct channel_file mp_sys_stderr_obj={{&channel_type},true};
