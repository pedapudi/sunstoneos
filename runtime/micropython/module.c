#include "port.h"
#include "py/objint.h"
#include "py/runtime.h"
#include "sunstone_obs.h"
#include "sunstone_log.h"
#include <errno.h>
#include <string.h>

static void checked(int rc) { if (rc < 0) mp_raise_OSError(-rc); }
static mp_obj_t string(const char *s) { return mp_obj_new_str(s,strlen(s)); }
static mp_obj_t integer(uint64_t x) { return mp_obj_new_int_from_ull(x); }
static uint64_t as_id(mp_obj_t value)
{
    if (!mp_obj_is_int(value)) mp_raise_TypeError(MP_ERROR_TEXT("expected integer ID"));
    uint64_t id;
    mp_obj_int_to_bytes(value,sizeof id,(byte *)&id,false,false,true);
    return id;
}

struct iterator {
    mp_obj_base_t base;
    mp_obj_t cls;
    struct ss_obs_cursor cursor;
};
static int next_entry(struct ss_obs_cursor *c, const char *cls, struct ss_obs_entry *e)
{
    int rc;
    while ((rc=ss_obs_next(c,cls,e))==-ENOSPC) {
        e->path.data=m_new(char,e->path.needed);
        e->path.capacity=e->path.needed;
    }
    checked(rc);
    return rc;
}
static mp_obj_t iter_next(mp_obj_t obj)
{
    struct iterator *it=MP_OBJ_TO_PTR(obj);
    struct ss_obs_entry e={0};
    if (!next_entry(&it->cursor,mp_obj_str_get_str(it->cls),&e)) return MP_OBJ_STOP_ITERATION;
    mp_obj_t pair[]={string(e.path.data),integer(e.id)};
    return mp_obj_new_tuple(2,pair);
}
static MP_DEFINE_CONST_OBJ_TYPE(iter_type,MP_QSTR_iterator,MP_TYPE_FLAG_ITER_IS_ITERNEXT,iter,iter_next);

static mp_obj_t module_iter(mp_obj_t cls)
{
    (void)mp_obj_str_get_str(cls);
    struct iterator *it=mp_obj_malloc(struct iterator,&iter_type);
    it->cls=cls;
    it->cursor=(struct ss_obs_cursor){0};
    return MP_OBJ_FROM_PTR(it);
}
static MP_DEFINE_CONST_FUN_OBJ_1(iter_fn,module_iter);

/* A writer was replacing the data. It finishes within microseconds unless this task preempted it, so sleep, not spin. */
static void writer_busy(void)
{
    ss_python_poll();
    mp_handle_pending(true);
    ss_python_io->wait(ss_python_io->now_us()+50);
}
static void *snapshot(ss_obs_id id, bool schema)
{
    struct ss_obs_buf buf={0};
    for (;;) {
        struct ss_obs_reader reader={0};
        checked(ss_obs_open(id,&reader));
        int rc=schema ? ss_obs_schema(&reader,&buf) : ss_obs_read(&reader,&buf);
        ss_obs_close(&reader);
        if (rc==-EAGAIN) { writer_busy(); continue; }
        if (rc!=-ENOSPC) { checked(rc); return buf.data; }
        buf.data=m_new(byte,buf.needed);
        buf.capacity=buf.needed;
    }
}

static mp_obj_t module_schema(mp_obj_t value)
{
    const struct ss_obs_schema_info *s=snapshot(as_id(value),true);
    const struct ss_obs_field_info *fields=ss_obs_fields(s);
    static const char *const names[]={"u64","i64","bool","enum","string"};
    mp_obj_t result=mp_obj_new_dict(s->count);
    for (size_t i=0;i<s->count;++i) {
        const struct ss_obs_field_info *f=fields+i;
        mp_obj_t d=mp_obj_new_dict(3);
        mp_obj_dict_store(d,MP_OBJ_NEW_QSTR(MP_QSTR_type),string(names[f->type]));
        mp_obj_dict_store(d,MP_OBJ_NEW_QSTR(MP_QSTR_unit),string(ss_obs_text(s,f->unit)));
        mp_obj_t labels=mp_obj_new_list(0,NULL);
        for (size_t j=0;j<f->label_count;++j) mp_obj_list_append(labels,string(ss_obs_label(s,f,j)));
        mp_obj_dict_store(d,MP_OBJ_NEW_QSTR(MP_QSTR_labels),labels);
        mp_obj_dict_store(result,string(ss_obs_text(s,f->name)),d);
    }
    return result;
}
static MP_DEFINE_CONST_FUN_OBJ_1(schema_fn,module_schema);

static mp_obj_t read_id(ss_obs_id id)
{
    const struct ss_obs_schema_info *s=snapshot(id,true);
    const struct ss_obs_row *r=snapshot(id,false);
    const struct ss_obs_field_info *fields=ss_obs_fields(s);
    const struct ss_obs_cell *cells=ss_obs_cells(r);
    mp_obj_t d=mp_obj_new_dict(r->count);
    for (size_t i=0;i<r->count;++i) {
        if (!cells[i].present) continue;
        mp_obj_t v;
        switch (fields[i].type) {
        case SS_OBS_BOOL: v=mp_obj_new_bool(cells[i].value); break;
        case SS_OBS_STRING: v=mp_obj_new_str(ss_obs_text(r,cells[i].value),cells[i].bytes); break;
        case SS_OBS_I64: v=mp_obj_new_int_from_ll((int64_t)cells[i].value); break;
        default: v=integer(cells[i].value); break;
        }
        mp_obj_dict_store(d,string(ss_obs_text(s,fields[i].name)),v);
    }
    mp_obj_t pair[]={integer(r->ticks),d};
    return mp_obj_new_tuple(2,pair);
}
static mp_obj_t module_read(mp_obj_t value) { return read_id(as_id(value)); }
static MP_DEFINE_CONST_FUN_OBJ_1(read_fn,module_read);
static mp_obj_t module_get(mp_obj_t value)
{
    size_t n;
    const char *path=mp_obj_str_get_data(value,&n);
    struct ss_obs_cursor cursor={0};
    struct ss_obs_entry entry={0};
    while (next_entry(&cursor,NULL,&entry)) {
        if (strlen(entry.path.data)==n && !memcmp(entry.path.data,path,n)) return read_id(entry.id);
    }
    mp_raise_OSError(ENOENT);
}
static MP_DEFINE_CONST_FUN_OBJ_1(get_fn,module_get);

struct log_iter {
    mp_obj_base_t base;
    struct ss_log_cursor cursor;
    uint64_t refresh;
    bool follow;
};
static mp_obj_t log_next(mp_obj_t obj)
{
    struct log_iter *it=MP_OBJ_TO_PTR(obj);
    struct ss_log_record r;
    byte *buf=NULL;
    size_t size=0;
    for (;;) {
        int rc=ss_log_next(&it->cursor,&r,buf,size);
        if (rc==-ENOSPC) {
            size=r.length;
            buf=m_new(byte,size);
            continue;
        }
        if (rc==-EAGAIN) { writer_busy(); continue; }
        checked(rc);
        if (rc) break;
        if (!it->follow) return MP_OBJ_STOP_ITERATION;
        ss_python_poll();
        mp_handle_pending(true);
        uint64_t now=ss_python_io->now_us();
        uint64_t until=it->refresh>UINT64_MAX-now ? UINT64_MAX : now+it->refresh;
        struct ss_log_waiter w={.consumer=SS_LOG_FOLLOW_PYTHON};
        if (os_log_arm(&w,&it->cursor)) ss_python_io->wait(until);
        os_log_disarm(&w);
        ss_python_poll();
        mp_handle_pending(true);
        checked(ss_log_batch(&it->cursor));
    }
    mp_obj_t d=mp_obj_new_dict(8);
#define PUT(k,v) mp_obj_dict_store(d,MP_OBJ_NEW_QSTR(MP_QSTR_##k),(v))
    PUT(ticks,integer(r.ticks)); PUT(sequence,integer(r.sequence)); PUT(core,integer(r.core));
    PUT(level,integer(r.level)); PUT(subsystem,string(ss_log_subsystem_name(r.subsystem)));
    PUT(kind,string(r.kind==SS_LOG_MESSAGE ? "message" : r.kind==SS_LOG_OVERWRITTEN ? "overwritten" : "dropped"));
    if (r.kind==SS_LOG_MESSAGE) PUT(message,mp_obj_new_bytes(buf,r.length));
    else PUT(lost,integer(r.lost));
    return d;
}
static MP_DEFINE_CONST_OBJ_TYPE(log_type,MP_QSTR_log_iterator,MP_TYPE_FLAG_ITER_IS_ITERNEXT,iter,log_next);
static mp_obj_t module_logs(size_t n,const mp_obj_t *args,mp_map_t *kwargs)
{
    static const mp_arg_t opts[]={
        {MP_QSTR_follow,MP_ARG_BOOL,{.u_bool=false}},
        {MP_QSTR_refresh_us,MP_ARG_INT,{.u_int=1000000}}, /* Default remote follow cadence. */
    };
    mp_arg_val_t a[2];
    mp_arg_parse_all(n,args,kwargs,2,opts,a);
    if (a[1].u_int<=0) mp_raise_ValueError(MP_ERROR_TEXT("positive refresh_us required"));
    struct log_iter *it=mp_obj_malloc(struct log_iter,&log_type);
    it->cursor=(struct ss_log_cursor){0};
    it->follow=a[0].u_bool;
    it->refresh=a[1].u_int;
    checked(ss_log_batch(&it->cursor));
    return MP_OBJ_FROM_PTR(it);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(logs_fn,0,module_logs);
static const mp_rom_map_elem_t globals[]={
    {MP_ROM_QSTR(MP_QSTR___name__),MP_ROM_QSTR(MP_QSTR_sunstone)},
    {MP_ROM_QSTR(MP_QSTR_iter),MP_ROM_PTR(&iter_fn)},
    {MP_ROM_QSTR(MP_QSTR_get),MP_ROM_PTR(&get_fn)},
    {MP_ROM_QSTR(MP_QSTR_read),MP_ROM_PTR(&read_fn)},
    {MP_ROM_QSTR(MP_QSTR_schema),MP_ROM_PTR(&schema_fn)},
    {MP_ROM_QSTR(MP_QSTR_logs),MP_ROM_PTR(&logs_fn)}
};
static MP_DEFINE_CONST_DICT(module_globals,globals);
const mp_obj_module_t ss_python_module={.base={&mp_type_module},.globals=(mp_obj_dict_t *)&module_globals};
MP_REGISTER_MODULE(MP_QSTR_sunstone,ss_python_module);
