/* Public contracts and the retirement interleavings of native registry code. */
#include "sunstone_obs_owner.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef SS_OBS_TEST_PORT_HEAP
#include "FreeRTOS.h"
#include "task.h"
_Alignas(16) uint8_t ucHeap[configTOTAL_HEAP_SIZE];
static pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;
void vTaskSuspendAll(void) { assert(!pthread_mutex_lock(&heap_lock)); }
BaseType_t xTaskResumeAll(void) { assert(!pthread_mutex_unlock(&heap_lock)); return pdFALSE; }
void vPortEnterCritical(void) { vTaskSuspendAll(); }
void vPortExitCritical(void) { (void)xTaskResumeAll(); }
void host_assert_failed(const char *file, unsigned line)
{ fprintf(stderr,"kernel assertion at %s:%u\n",file,line); abort(); }
#endif

static pthread_mutex_t directory = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local unsigned directory_locks;
void os_obs_directory_lock(void)
{
    assert(!pthread_mutex_lock(&directory));
    ++directory_locks;
}
void os_obs_directory_unlock(void) { assert(!pthread_mutex_unlock(&directory)); }
static atomic_bool failed;
bool os_obs_app_lifetime_ended(void) { return atomic_load(&failed); }
const char *os_obs_app_name(void) { return "fixture"; }

static struct ss_obs_buf buffer(struct ss_obs_reader *reader, bool schema)
{
    int (*copy)(struct ss_obs_reader *, struct ss_obs_buf *) = schema ? ss_obs_schema : ss_obs_read;
    struct ss_obs_buf b = {0};
    assert(copy(reader, &b) == -ENOSPC && b.needed);
    b.data = calloc(1, b.needed);
    assert(b.data);
    b.capacity = b.needed;
    return b;
}

static void sample_and_schema(void)
{
    struct ss_obs_cursor empty = {0};
    struct ss_obs_entry entry = {0};
    assert(ss_obs_next(&empty, NULL, &entry) == 0);

    char name[] = "state", label[] = "ready", source[] = {'A', 0, (char)0xc3, (char)0x9f};
    const char *labels[] = {"pending", label};
    const struct ss_obs_field fields[] = {
        {.name=name,.type=SS_OBS_ENUM,.meaning="lifecycle",.labels=labels,.label_count=2},
        {.name="temperature",.type=SS_OBS_I64,.unit="m°C"},
        {.name="note",.type=SS_OBS_STRING,.max_bytes=sizeof source},
        {.name="enabled",.type=SS_OBS_BOOL},
        {.name="changes",.type=SS_OBS_U64,.kind=SS_OBS_COUNTER}
    };
    const struct ss_obs_schema def = {fields, sizeof fields / sizeof *fields};
    struct ss_obs_writer w = {0}, other = {0};
    assert(!ss_app_obs_register("unit/status", &def, &w));
    assert(ss_app_obs_register("unit/status", &def, &other) == -EEXIST);
    assert(ss_app_obs_register("../bad", &def, &other) == -EINVAL);
    assert(os_obs_register(&(struct ss_obs_def){.path="app/fixture/fake",.schema=def}, &other) == -EPERM);
    memset(name, 'x', strlen(name));
    memset(label, 'x', strlen(label));
    assert(ss_obs_next(&empty, NULL, &entry) == 0);

    struct ss_obs_cursor cursor = {0};
    char path[sizeof("app/fixture/unit/status")];
    entry.path.data = path; entry.path.capacity = sizeof path - 1;
    assert(ss_obs_next(&cursor, "app", &entry) == -ENOSPC && entry.path.needed == sizeof path);
    assert(cursor.after == 0);
    entry.path.capacity = sizeof path;
    assert(ss_obs_next(&cursor, "app", &entry) == 1 && entry.id == w.id);
    assert(!strcmp(path, "app/fixture/unit/status"));
    struct ss_obs_writer later = {0};
    assert(!ss_app_obs_register("later", &def, &later));
    assert(ss_obs_next(&cursor, "app", &entry) == 0);

    struct ss_obs_reader reader = {0};
    assert(!ss_obs_open(w.id, &reader));
#ifdef SS_OBS_TEST_PORT_HEAP
    assert((uintptr_t)reader.object >= (uintptr_t)ucHeap &&
           (uintptr_t)reader.object < (uintptr_t)ucHeap + sizeof ucHeap);
#endif
    struct ss_obs_buf desc = buffer(&reader, true), values = buffer(&reader, false);
    assert(!ss_obs_schema(&reader, &desc));
    struct ss_obs_schema_info *schema = desc.data;
    const struct ss_obs_schema_info *borrowed = os_obs_reader_schema(&reader);
    assert(borrowed && borrowed != schema && !memcmp(borrowed, schema, desc.needed));
    const struct ss_obs_field_info *f = ss_obs_fields(schema);
    assert(schema->count == def.count && !strcmp(ss_obs_text(schema, f[0].name), "state"));
    assert(!strcmp(ss_obs_text(schema, f[0].meaning), "lifecycle"));
    assert(!strcmp(ss_obs_label(schema, f, 1), "ready") && !ss_obs_label(schema, f, 2));
    assert(!strcmp(ss_obs_text(schema, f[1].unit), "m°C") && f[4].kind == SS_OBS_COUNTER);
    assert(!ss_obs_read(&reader, &values));
    struct ss_obs_row *row = values.data;
    const struct ss_obs_cell *v = ss_obs_cells(row);
    assert(row->count == def.count && row->id == w.id && !row->frequency && !v[0].present);

    struct ss_obs_value inputs[] = {
        {.present=true,.as.u64=1}, {.present=true,.as.i64=-17300},
        {.present=true,.as.string={source,sizeof source}}, {.present=true,.as.boolean=true},
        {.present=true,.as.u64=UINT64_MAX}
    };
    struct ss_obs_sample sample = {.ticks=77,.frequency=24000000,.values=inputs,.count=def.count};
    assert(!ss_obs_publish(&w, &sample));
    source[0] = 'B';
    inputs[0].as.u64 = 2;
    assert(ss_obs_publish(&w, &sample) == -ERANGE);
    inputs[0].as.u64 = 0;
    inputs[2].as.string.bytes++;
    assert(ss_obs_publish(&w, &sample) == -ENOSPC);
    inputs[2].as.string = (struct ss_obs_string){"\xED\xA0\x80",3};
    assert(ss_obs_publish(&w, &sample) == -EINVAL);
    assert(!ss_obs_read(&reader, &values));
    assert(row->id == w.id && row->ticks == 77 && row->frequency == 24000000);
    assert(v[0].value == 1 && (int64_t)v[1].value == -17300 && v[2].bytes == sizeof source);
    assert(!memcmp(ss_obs_text(row, v[2].value), "A\0\xc3\x9f", sizeof source));
    assert(v[3].present && v[3].value && v[4].present && v[4].value == UINT64_MAX);

    memset(inputs, 0, sizeof inputs);
    assert(!ss_obs_publish(&w, &sample) && !ss_obs_read(&reader, &values));
    for (size_t i = 0; i < row->count; ++i) assert(!v[i].present);
    ss_obs_id retired = w.id;
    ss_obs_retire(&w);
    assert(ss_obs_read(&reader, &values) == -ENOENT && ss_obs_schema(&reader, &desc) == -ENOENT);
    assert(!os_obs_reader_schema(&reader));
    assert(!memcmp(borrowed, schema, desc.needed)); /* This reader still holds the storage. */
    assert(!ss_app_obs_register("unit/status", &def, &w) && w.id > retired);
    struct ss_obs_reader missing = {0};
    assert(ss_obs_open(retired, &missing) == -ENOENT);
    ss_obs_close(&reader);
    ss_obs_retire(&w);
    ss_obs_retire(&later);
    free(desc.data); free(values.data);
}

static void dynamic_sizes(void)
{
    struct ss_obs_reader r = {0};
    struct ss_obs_writer w = {0};
    struct ss_obs_schema invalid = {(const struct ss_obs_field *)"?",SIZE_MAX};
    assert(ss_app_obs_register("overflow", &invalid, &w) == -EOVERFLOW);
    const struct ss_obs_field too_large = {.name="s",.type=SS_OBS_STRING,.max_bytes=SIZE_MAX};
    assert(ss_app_obs_register("overflow", &(struct ss_obs_schema){&too_large,1}, &w) == -EOVERFLOW);
    const struct ss_obs_field bad_unit = {.name="s",.unit="mV\n"};
    assert(ss_app_obs_register("bad-unit", &(struct ss_obs_schema){&bad_unit,1}, &w) == -EINVAL);
#ifdef SS_OBS_TEST_PORT_HEAP
    /* The real shared heap refuses a snapshot larger than its physical span.
     * Partial registration releases its header, schema and pathname. */
    size_t before = xPortGetFreeHeapSize();
    const struct ss_obs_field cannot_fit = {.name="s",.type=SS_OBS_STRING,.max_bytes=sizeof ucHeap};
    assert(ss_app_obs_register("oversize",&(struct ss_obs_schema){&cannot_fit,1},&w) == -ENOMEM);
    assert(!w.id && xPortGetFreeHeapSize() == before);
#endif
    enum { count=137 };
    struct ss_obs_field f[count];
    struct ss_obs_value value[count];
    char names[count][sizeof("f137")];
    for (unsigned i = 0; i < count; ++i) {
        snprintf(names[i], sizeof names[i], "f%u", i);
        f[i] = (struct ss_obs_field){.name=names[i]};
        value[i] = (struct ss_obs_value){.present=(i % 2 != 0),.as.u64=i};
    }
    struct ss_obs_def d = {.path="task/", .schema={f,count}};
    assert(os_obs_register(&d, &w) == 0);
    char path[sizeof("task/18446744073709551615")], expect[sizeof path];
    struct ss_obs_entry entry = {.path={path,sizeof path,0}};
    struct ss_obs_cursor cursor = {0};
    assert(ss_obs_next(&cursor, "task", &entry) == 1);
    snprintf(expect, sizeof expect, "task/%llu", (unsigned long long)w.id);
    assert(w.id == entry.id && !strcmp(expect,path));
    assert(!ss_obs_publish(&w, &(struct ss_obs_sample){0,1,value,count}));
    assert(ss_obs_open(w.id,&r) == 0);
    struct ss_obs_buf b = buffer(&r,false);
    assert(!ss_obs_read(&r,&b));
    const struct ss_obs_cell *cells = ss_obs_cells(b.data);
    for (unsigned i = 0; i < count; ++i)
        assert(cells[i].present == value[i].present && cells[i].value == (value[i].present ? i : 0));
    ss_obs_retire(&w); ss_obs_close(&r); free(b.data);
}

static struct {
    pthread_barrier_t entered, proceed;
    atomic_bool released;
    struct ss_obs_reader reader;
    struct ss_obs_buf buf;
} live;
static int live_read(void *ctx, struct os_obs_output *out)
{
    assert(ctx == &live);
    pthread_barrier_wait(&live.entered);
    pthread_barrier_wait(&live.proceed);
    out->row->ticks = 10; out->row->frequency = 24;
    return os_obs_set(out,0,(struct ss_obs_value){.present=true,.as.u64=7});
}
static void live_release(void *ctx)
{ assert(ctx == &live && !atomic_exchange(&live.released, true)); }

static void *read_in_flight(void *ctx)
{
    (void)ctx;
    assert(ss_obs_read(&live.reader,&live.buf) == 0);
    struct ss_obs_row *r = live.buf.data;
    assert(r->ticks == 10 && r->frequency == 24 && ss_obs_cells(r)[0].value == 7);
    return NULL;
}
static void live_retirement(void)
{
    pthread_barrier_init(&live.entered, NULL, 2);
    pthread_barrier_init(&live.proceed, NULL, 2);
    const struct ss_obs_field f = {.name="events",.type=SS_OBS_U64,.kind=SS_OBS_COUNTER};
    const struct ss_obs_def d = {.path="irq/4/30",.schema={&f,1},.read=live_read,.ctx=&live,.release=live_release};
    struct ss_obs_writer w = {0};
    assert(!os_obs_register(&d,&w) && ss_obs_open(w.id,&live.reader) == 0);
    assert(os_obs_reader_context(&live.reader,live_read) == &live);
    assert(!os_obs_reader_context(&live.reader,NULL));
    live.buf = buffer(&live.reader,false);
    pthread_t t;
    assert(!pthread_create(&t,NULL,read_in_flight,NULL));
    pthread_barrier_wait(&live.entered);
    ss_obs_retire(&w);
    assert(!atomic_load(&live.released) && !os_obs_reader_context(&live.reader,live_read));
    pthread_barrier_wait(&live.proceed);
    assert(!pthread_join(t,NULL));
    assert(ss_obs_read(&live.reader,&live.buf) == -ENOENT);
    ss_obs_close(&live.reader);
    assert(atomic_load(&live.released));
    free(live.buf.data);
    pthread_barrier_destroy(&live.entered); pthread_barrier_destroy(&live.proceed);
}

/* Simulate two idle CPUs retiring different scheduler tasks while an ordinary
 * task owns the directory mutex. Revocation and pinned reads cannot sleep,
 * and each incarnation must survive until both the drain and last close. */
static void deferred_release(void *opaque)
{
    atomic_bool *released = opaque;
    assert(!atomic_exchange(released,true));
    /* The callback must run outside the directory mutex. */
    os_obs_directory_lock();
    os_obs_directory_unlock();
}

static void *defer_task(void *opaque)
{
    os_obs_defer_retire(opaque);
    return NULL;
}

static void deferred_retirement(void)
{
    struct ss_obs_writer first = {0}, second = {0}, next = {0};
    atomic_bool released_a = false, released_b = false;
    struct ss_obs_def def = {.path="task/a",.ctx=&released_a,.release=deferred_release};
    assert(!os_obs_register(&def,&first));
    struct ss_obs_reader held = {0}, stale = {0};
    const ss_obs_id old_id = first.id;
    assert(!ss_obs_open(old_id,&held));
    struct ss_obs_buf desc = buffer(&held,true);
    def.path = "task/b";
    def.ctx = &released_b;
    assert(!os_obs_register(&def,&second));
    os_obs_directory_lock();
    pthread_t a, b;
    assert(!pthread_create(&a,NULL,defer_task,&first));
    assert(!pthread_create(&b,NULL,defer_task,&second));
    assert(!pthread_join(a,NULL) && !pthread_join(b,NULL));
    assert(!first.id && !second.id);
    assert(ss_obs_schema(&held,&desc) == -ENOENT);
    assert(!atomic_load(&released_a) && !atomic_load(&released_b));
    os_obs_directory_unlock();

    /* Reuse the path while a reader still holds the old generation. Creation
     * drains before allocation, including the second row with no readers. */
    assert(!os_obs_register(&(struct ss_obs_def){.path="task/a"},&next) && next.id > old_id);
    assert(atomic_load(&released_b) && !atomic_load(&released_a));
    assert(ss_obs_open(old_id,&stale) == -ENOENT);
    char path[8];
    struct ss_obs_entry entry = {.path={path,sizeof path,0}};
    struct ss_obs_cursor cursor = {0};
    assert(ss_obs_next(&cursor,"task",&entry) == 1 && entry.id == next.id);
    assert(ss_obs_next(&cursor,"task",&entry) == 0);
    ss_obs_close(&held);
    assert(atomic_load(&released_a));
    ss_obs_retire(&next);
    os_obs_drain_retired();
    free(desc.data);
}

static void inventories(void)
{
    static const char *const tasks[] = {"task", NULL};
    static const char *const by_class[] = {"empty", "irq", "task", "irq", NULL};
    struct ss_obs_writer first, other, added;
    atomic_bool released = false;
    struct ss_obs_def def = {.path="task/probe", .ctx=&released, .release=deferred_release};
    assert(!os_obs_register(&def, &first));
    assert(!os_obs_register(&(struct ss_obs_def){.path="irq/probe"}, &other));
    struct os_obs_inventory view = {0}, stalled = {0}, grouped = {0};
    unsigned before = directory_locks;
    assert(!os_obs_inventory_refresh(&view, tasks) && view.count == 1);
    assert(directory_locks - before == 2);
    ss_obs_id first_id;
    assert(!strcmp(os_obs_reader_path(&view.readers[0], &first_id), "task/probe"));
    assert(first_id == first.id);
    assert(!os_obs_inventory_refresh(&stalled, NULL) && stalled.count == 2 && !stalled.ends);
    assert(!os_obs_inventory_refresh(&grouped, by_class) && grouped.count == 2);
    assert(!grouped.ends[0] && grouped.ends[1] == 1 && grouped.ends[2] == 2 && grouped.ends[3] == 2);
    ss_obs_id id;
    assert(os_obs_reader_path(&grouped.readers[0], &id) && id == other.id);
    assert(os_obs_reader_path(&grouped.readers[1], &id) && id == first.id);
    assert(!strcmp(os_obs_reader_path(&stalled.readers[1], NULL), "irq/probe"));
    before = directory_locks;
    assert(!os_obs_inventory_refresh(&view, tasks) && directory_locks == before);
    assert(!os_obs_inventory_refresh(&grouped, by_class) && directory_locks == before);
    static const char *const invalid[] = {"task", "task/probe", NULL};
    assert(os_obs_inventory_refresh(&grouped, invalid) == -EINVAL && grouped.count == 2);
    assert(directory_locks == before && grouped.classes == by_class);
    assert(!os_obs_register(&(struct ss_obs_def){.path="task/added"}, &added));
#ifdef SS_OBS_TEST_PORT_HEAP
    /* Saturate the real shared heap. Preserve the current view if the new
     * pointer vector cannot fit, including pins on its retired entries. */
    void **allocated = NULL, **p;
    while ((p = pvPortMalloc(sizeof *p))) {
        *p = allocated;
        allocated = p;
    }
    assert(os_obs_inventory_refresh(&view, tasks) == -ENOMEM && view.count == 1);
    ss_obs_id after_failure;
    assert(os_obs_reader_path(&view.readers[0], &after_failure) && after_failure == first_id);
    while (allocated) {
        p = *allocated;
        vPortFree(allocated);
        allocated = p;
    }
#endif
    assert(!os_obs_inventory_refresh(&view, tasks) && view.count == 2);
    os_obs_defer_retire(&first);
    assert(!os_obs_register(&(struct ss_obs_def){.path="task/probe"}, &first));
    assert(!atomic_load(&released));
    assert(ss_obs_read(&stalled.readers[0], &(struct ss_obs_buf){0}) == -ENOENT);
    assert(!os_obs_inventory_refresh(&view, tasks) && view.count == 2);
    ss_obs_id a, b;
    assert(!strcmp(os_obs_reader_path(&view.readers[0], &a), "task/added") && a == added.id);
    assert(!strcmp(os_obs_reader_path(&view.readers[1], &b), "task/probe") && b == first.id && b > a);
    assert(!atomic_load(&released));
    assert(!os_obs_reader_schema(&grouped.readers[1]));
    assert(!os_obs_inventory_refresh(&grouped, by_class) && grouped.count == 3);
    assert(!grouped.ends[0] && grouped.ends[1] == 1 && grouped.ends[2] == 3 && grouped.ends[3] == 3);
    const ss_obs_id expected[] = {other.id, added.id, first.id};
    for (size_t i = 0; i < grouped.count; ++i)
        assert(os_obs_reader_path(&grouped.readers[i], &id) && id == expected[i]);
    os_obs_inventory_close(&grouped);
    os_obs_inventory_close(&stalled);
    assert(atomic_load(&released));
    assert(!os_obs_inventory_refresh(&view, NULL) && view.count == 3);
    ss_obs_retire(&other);
    assert(!os_obs_inventory_refresh(&view, NULL) && view.count == 2);
    ss_obs_retire(&first);
    ss_obs_retire(&added);
    assert(!os_obs_inventory_refresh(&view, NULL) && view.count == 0);
    os_obs_inventory_close(&view);
}

static struct ss_obs_writer shared;
static atomic_bool done;
static pthread_barrier_t ready;
static void *read_changes(void *unused)
{
    (void)unused;
    struct ss_obs_reader r = {0};
    assert(!ss_obs_open(shared.id,&r));
    struct ss_obs_buf b = buffer(&r,false);
    pthread_barrier_wait(&ready);
    do {
        int result = ss_obs_read(&r,&b);
        if (result == -EAGAIN) continue;
        assert(!result);
        struct ss_obs_row *row = b.data;
        const struct ss_obs_cell *v = ss_obs_cells(row);
        if (row->frequency) {
            assert(v[0].present && v[0].value == row->ticks && v[1].present && v[1].value == ~row->ticks);
        }
    } while (!atomic_load(&done));
    ss_obs_close(&r);
    free(b.data);
    return NULL;
}

static void simultaneous_readers(void)
{
    struct ss_obs_field fields[] = {{.name="a"},{.name="b"}};
    struct ss_obs_schema schema = {fields,2};
    assert(!ss_app_obs_register("changing",&schema,&shared));
    pthread_barrier_init(&ready,NULL,3);
    pthread_t a, b;
    assert(!pthread_create(&a,NULL,read_changes,NULL) && !pthread_create(&b,NULL,read_changes,NULL));
    pthread_barrier_wait(&ready);
    for (uint64_t i=0; i<20000; ++i) {
        struct ss_obs_value v[] = {{.present=true,.as.u64=i},{.present=true,.as.u64=~i}};
        assert(!ss_obs_publish(&shared,&(struct ss_obs_sample){i,1,v,2}));
    }
    atomic_store(&done,true);
    assert(!pthread_join(a,NULL) && !pthread_join(b,NULL));
    pthread_barrier_destroy(&ready);

    struct ss_obs_reader r = {0}, missing = {0};
    assert(!ss_obs_open(shared.id,&r));
    struct ss_obs_buf desc = buffer(&r,true);
    /* Failure may happen while this same task owns the registry lock. A
     * pinned read and a revoked publication must both return without it. */
    os_obs_directory_lock();
    atomic_store(&failed, true);
    assert(ss_obs_schema(&r,&desc) == -ENOENT);
    assert(ss_obs_publish(&shared,&(struct ss_obs_sample){0}) == -ENOENT);
    os_obs_directory_unlock();
    assert(ss_obs_schema(&r,&desc) == -ENOENT && ss_obs_open(shared.id,&missing) == -ENOENT);
    struct ss_obs_writer fresh = {0};
    assert(ss_app_obs_register("too-late",&schema,&fresh) == -ENOENT);
    assert(ss_obs_publish(&shared,&(struct ss_obs_sample){0}) == -ENOENT);
    os_obs_app_end(); /* normal finish is idempotent after failure cleanup */
    ss_obs_retire(&shared); ss_obs_close(&r); free(desc.data);
}

int main(void)
{
    sample_and_schema(); dynamic_sizes(); live_retirement(); deferred_retirement(); inventories(); simultaneous_readers();
    puts("PASS typed registry, concurrent readers, live retirement and app shutdown");
}
