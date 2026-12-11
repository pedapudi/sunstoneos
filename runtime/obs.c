/* Registry entries own their schema and snapshots. Only the directory and
 * acquiring a reference need the task mutex. A reader with a reference copies
 * atomic words under the sole publisher's sequence count. */
#include "sunstone_stack_callbacks.h"
#include "sunstone_obs_owner.h"
#include "os_obs_memory.h"
#include <errno.h>
#include <stdatomic.h>
#include <string.h>

extern void os_obs_directory_lock(void);
extern void os_obs_directory_unlock(void);
extern const char *os_obs_app_name(void);
extern bool os_obs_app_lifetime_ended(void);

struct ss_obs_object {
    struct ss_obs_writer *publisher;
    struct ss_obs_object *retired_next;
    ss_obs_id id;
    char *path;
    bool application;
    atomic_bool live;
    atomic_size_t references;
    struct ss_obs_schema_info *schema;
    size_t schema_bytes, row_bytes;
    _Atomic uint64_t sequence;
    _Atomic uint64_t *words;
    struct ss_obs_row *scratch;     /* accessed only by the publisher */
    int (*read)(void *, struct os_obs_output *);
    void *ctx;
    void (*release)(void *);
};

static struct {
    struct ss_obs_object **entries;      /* sorted by monotonically assigned id */
    size_t count, capacity;
    /* Membership counters only advance and are bounded by issued IDs.
     * The directory mutex serializes writers, including batch removal. */
    _Atomic ss_obs_id last, removed;
    atomic_bool app_ended, deferred;
} directory;

/* Synchronous failure can interrupt the allocator or the directory itself.
 * The failure path already publishes its terminal state atomically. An open
 * reader observes it immediately, and the next task-context directory access
 * removes the retired entries from the index. */
static bool app_ended(void)
{
    return atomic_load_explicit(&directory.app_ended, memory_order_acquire) || os_obs_app_lifetime_ended();
}

static void reap_failed_app(void)
{
    if (!atomic_load_explicit(&directory.app_ended, memory_order_acquire) && os_obs_app_lifetime_ended())
        os_obs_app_end();
}

static bool add_bytes(size_t *size, size_t count, size_t element)
{
    if (count > (SIZE_MAX - *size) / element) return false;
    *size += count * element;
    return true;
}

static bool valid_component(const char *s, size_t n)
{
    if (!n || (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.')) return false;
    for (size_t i = 0; i < n; ++i) {
        const unsigned c = (unsigned char)s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return false;
    }
    return true;
}

static bool valid_path(const char *p, bool auto_id)
{
    if (!p || !*p) return false;
    for (;;) {
        size_t n = strcspn(p, "/");
        if (!valid_component(p, n)) return false;
        if (!p[n]) return true;
        p += n + 1;
        if (!*p) return auto_id;
    }
}

static bool valid_utf8(const char *text, size_t bytes)
{
    if (!text && bytes) return false;
    const unsigned char *s = (const unsigned char *)text;
    for (size_t i = 0; i < bytes;) {
        unsigned first = s[i++];
        if (first < 0x80) continue;
        if (first < 0xc2 || first > 0xf4) return false;
        unsigned tail = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if (tail > bytes - i) return false;
        unsigned second = s[i];
        if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
            (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90)) return false;
        while (tail--)
            if ((s[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

/* Unit symbols can contain UTF-8 (µV, m°C) and spaces, but control
 * characters do not name a unit and must not reach a terminal label. */
static bool valid_unit(const char *unit)
{
    if (!unit) return true;
    for (const unsigned char *p = (const unsigned char *)unit; *p; ++p)
        if (*p < 0x20 || *p == 0x7f) return false;
    return true;
}

static size_t copy_text(struct ss_obs_schema_info *s, size_t *offset, const char *text)
{
    size_t start = *offset;
    if (!text) text = "";
    size_t n = strlen(text) + 1;
    memcpy((char *)s + start, text, n);
    *offset += n;
    return start;
}

static bool add_text(size_t *bytes, const char *s)
{
    if (!s) return add_bytes(bytes, 1, 1);
    size_t n = strlen(s);
    return valid_utf8(s, n) && add_bytes(bytes, n, 1) && add_bytes(bytes, 1, 1);
}

/* The schema header, field metadata and label offsets precede the strings.
 * The sample has one slot per field, followed by its declared string storage.
 * Both layouts are derived once while registration still owns all inputs. */
static int make_schema(struct ss_obs_object *o, const struct ss_obs_schema *def)
{
    size_t fields_end = sizeof(struct ss_obs_schema_info);
    size_t labels_bytes = 0, text_bytes = 0, row_bytes = sizeof(struct ss_obs_row);
    if (def->count && !def->fields) return -EINVAL;
    if (!add_bytes(&fields_end, def->count, sizeof(struct ss_obs_field_info)) ||
        !add_bytes(&row_bytes, def->count, sizeof(struct ss_obs_cell))) return -EOVERFLOW;
    size_t strings_start = row_bytes;
    for (size_t i = 0; i < def->count; ++i) {
        const struct ss_obs_field *f = &def->fields[i];
        if (!f->name || !valid_component(f->name, strlen(f->name)) || !valid_unit(f->unit) ||
            (unsigned)f->type > SS_OBS_STRING || (unsigned)f->kind > SS_OBS_MAXIMUM ||
            (f->type != SS_OBS_STRING && f->max_bytes) ||
            ((f->type == SS_OBS_ENUM) != (f->label_count != 0)) ||
            (f->label_count && !f->labels)) return -EINVAL;
        for (size_t j = 0; j < i; ++j)
            if (!strcmp(f->name, def->fields[j].name)) return -EINVAL;
        if (!add_bytes(&labels_bytes, f->label_count, sizeof(size_t))) return -EOVERFLOW;
        if (!add_text(&text_bytes, f->name) || !add_text(&text_bytes, f->unit) ||
            !add_text(&text_bytes, f->meaning)) return -EINVAL;
        for (size_t j = 0; j < f->label_count; ++j) {
            const char *label = f->labels[j];
            if (!label || !*label || !add_text(&text_bytes, label)) return -EINVAL;
            for (size_t k = 0; k < j; ++k)
                if (!strcmp(f->labels[k], label)) return -EINVAL;
        }
        if (f->type == SS_OBS_STRING &&
            (!add_bytes(&row_bytes, f->max_bytes, 1) || !add_bytes(&row_bytes, 1, 1))) return -EOVERFLOW;
    }
    size_t bytes = fields_end;
    if (!add_bytes(&bytes, labels_bytes, 1) || !add_bytes(&bytes, text_bytes, 1) ||
        !add_bytes(&row_bytes, (0u - row_bytes) % sizeof(uint64_t), 1)) return -EOVERFLOW;
    struct ss_obs_schema_info *s = os_obs_alloc(bytes);
    if (!s) return -ENOMEM;
    o->schema = s;
    o->schema_bytes = bytes;
    o->row_bytes = row_bytes;
    s->count = def->count;
    struct ss_obs_field_info *fields = (struct ss_obs_field_info *)(s + 1);
    size_t labels = fields_end, text = fields_end + labels_bytes, position = strings_start;
    for (size_t i = 0; i < def->count; ++i) {
        const struct ss_obs_field *f = &def->fields[i];
        fields[i] = (struct ss_obs_field_info){
            .name = copy_text(s, &text, f->name), .unit = copy_text(s, &text, f->unit),
            .meaning = copy_text(s, &text, f->meaning), .type = f->type, .kind = f->kind,
            .max_bytes = f->max_bytes, .labels = labels, .label_count = f->label_count,
            .string_offset = f->type == SS_OBS_STRING ? position : 0
        };
        size_t *indices = (size_t *)((char *)s + labels);
        for (size_t j = 0; j < f->label_count; ++j) indices[j] = copy_text(s, &text, f->labels[j]);
        labels += f->label_count * sizeof(size_t);
        if (f->type == SS_OBS_STRING) position += f->max_bytes + 1;
    }
    return 0;
}

static void destroy(struct ss_obs_object *o)
{
    if (o->release) SS_STACK_CALL(ss_obs_def.release, o->release)(o->ctx);
    os_obs_free(o->scratch);
    os_obs_free(o->words);
    os_obs_free(o->schema);
    os_obs_free(o->path);
    os_obs_free(o);
}

static void put(struct ss_obs_object *o)
{
    if (atomic_fetch_sub_explicit(&o->references, 1, memory_order_acq_rel) == 1) destroy(o);
}

/* Compact the sorted directory once per batch. The directory owns each
 * removed reference until put() outside its mutex: a release callback may
 * itself allocate or access the registry. */
static void collect(bool end_app)
{
    struct ss_obs_object *retired = NULL;
    os_obs_directory_lock();
    if (end_app) atomic_store_explicit(&directory.app_ended, true, memory_order_release);
    size_t keep = 0;
    for (size_t i = 0; i < directory.count; ++i) {
        struct ss_obs_object *o = directory.entries[i];
        if (end_app && o->application)
            atomic_store_explicit(&o->live, false, memory_order_release);
        if (atomic_load_explicit(&o->live, memory_order_acquire)) {
            directory.entries[keep++] = o;
            continue;
        }
        o->retired_next = retired;
        retired = o;
    }
    if (keep != directory.count) {
        uint64_t removed = atomic_load_explicit(&directory.removed, memory_order_relaxed);
        atomic_store_explicit(&directory.removed, removed + (directory.count - keep), memory_order_release);
        directory.count = keep;
    }
    os_obs_directory_unlock();
    while (retired) {
        struct ss_obs_object *next = retired->retired_next;
        put(retired);
        retired = next;
    }
}

void os_obs_defer_retire(struct ss_obs_writer *writer)
{
    if (!writer || !writer->object || writer->object->publisher != writer) return;
    struct ss_obs_object *o = writer->object;
    /* Dropping the live bit can allow a collector already in flight to free
     * the object and even the writer if its owner's context contains it. */
    *writer = (struct ss_obs_writer){0};
    atomic_store_explicit(&o->live, false, memory_order_release);
    /* Concurrent writers form one release sequence. An acquiring drain sees
     * every revocation preceding its exchange, including another CPU's. */
    atomic_exchange_explicit(&directory.deferred, true, memory_order_release);
}

void os_obs_drain_retired(void)
{
    if (atomic_load_explicit(&directory.deferred, memory_order_acquire) &&
        atomic_exchange_explicit(&directory.deferred, false, memory_order_acquire))
        collect(false);
}

static size_t lower_bound(ss_obs_id id)
{
    size_t lo = 0, hi = directory.count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (directory.entries[mid]->id < id) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static struct ss_obs_object *lookup(ss_obs_id id)
{
    size_t i = lower_bound(id);
    if (i == directory.count || directory.entries[i]->id != id) return NULL;
    struct ss_obs_object *o = directory.entries[i];
    return atomic_load_explicit(&o->live, memory_order_acquire) ? o : NULL;
}

/* Return with the directory locked on success. Allocate space before acquiring
 * the lock; only copying the current pointers needs serialization. */
static int insertion_lock(void)
{
    for (;;) {
        os_obs_directory_lock();
        if (directory.count < directory.capacity) return 0;
        size_t old = directory.capacity;
        os_obs_directory_unlock();
        if (old > SIZE_MAX / sizeof(*directory.entries) / 2) return -EOVERFLOW;
        size_t cap = old ? old * 2 : 1;
        struct ss_obs_object **entries = os_obs_alloc(cap * sizeof(*entries));
        if (!entries) return -ENOMEM;
        os_obs_directory_lock();
        if (directory.capacity == old) {
            struct ss_obs_object **previous = directory.entries;
            if (directory.count) memcpy(entries, previous, directory.count * sizeof(*entries));
            directory.entries = entries;
            directory.capacity = cap;
            os_obs_directory_unlock();
            os_obs_free(previous);
        } else {
            os_obs_directory_unlock();
            os_obs_free(entries);
        }
    }
}

static void decimal_id(char *out, uint64_t id)
{
    char digits[sizeof("18446744073709551615") - 1];
    size_t n = 0;
    do {
        digits[n++] = (char)('0' + id % 10);
        id /= 10;
    } while (id);
    while (n) *out++ = digits[--n];
    *out = '\0';
}

static int register_object(const struct ss_obs_def *def, bool application, struct ss_obs_writer *writer)
{
    if (!writer || writer->id || !def || !valid_path(def->path, true) || !strchr(def->path, '/')) return -EINVAL;
    os_obs_drain_retired();
    struct ss_obs_object *o = os_obs_calloc(1, sizeof(*o));
    if (!o) return -ENOMEM;
    int error = make_schema(o, &def->schema);
    if (error) goto fail;
    size_t n = strlen(def->path), bytes = n;
    bool auto_id = def->path[n - 1] == '/';
    if (!add_bytes(&bytes, auto_id ? sizeof("18446744073709551615") : 1, 1)) {
        error = -EOVERFLOW;
        goto fail;
    }
    o->path = os_obs_alloc(bytes);
    if (!o->path) { error = -ENOMEM; goto fail; }
    memcpy(o->path, def->path, n + 1);
    o->read = def->read;
    if (!o->read) {
        size_t words = o->row_bytes / sizeof(uint64_t);
        _Static_assert(sizeof(*o->words) == sizeof(uint64_t), "atomic snapshot word geometry");
        o->words = os_obs_alloc(o->row_bytes);
        o->scratch = os_obs_calloc(1, o->row_bytes);
        if (!o->words || !o->scratch) { error = -ENOMEM; goto fail; }
        for (size_t i = 0; i < words; ++i) atomic_init(&o->words[i], 0);
    }
    o->application = application;
    o->publisher = writer;
    atomic_init(&o->sequence, 0);
    atomic_init(&o->references, 1);
    atomic_init(&o->live, true);
    error = insertion_lock();
    if (error) goto fail;
    ss_obs_id last = atomic_load_explicit(&directory.last, memory_order_relaxed);
    if (application && app_ended()) error = -ENOENT;
    else if (last == UINT64_MAX) error = -EOVERFLOW;
    else {
        o->id = last + 1;
        if (auto_id) decimal_id(o->path + n, o->id);
        for (size_t i = 0; i < directory.count; ++i)
            if (!strcmp(directory.entries[i]->path, o->path) &&
                atomic_load_explicit(&directory.entries[i]->live, memory_order_acquire)) { error = -EEXIST; break; }
    }
    if (!error) {
        o->ctx = def->ctx;
        o->release = def->release;
        directory.entries[directory.count++] = o;
        atomic_store_explicit(&directory.last, o->id, memory_order_release);
        *writer = (struct ss_obs_writer){ .id = o->id, .object = application ? NULL : o };
    }
    os_obs_directory_unlock();
    if (!error) return 0;
fail:
    destroy(o);
    return error;
}

int os_obs_register(const struct ss_obs_def *def, struct ss_obs_writer *writer)
{
    if (def && def->path && !strncmp(def->path, "app/", 4)) return -EPERM;
    return register_object(def, false, writer);
}

int ss_app_obs_register(const char *instance, const struct ss_obs_schema *schema, struct ss_obs_writer *writer)
{
    const char *app = os_obs_app_name();
    if (!app || app_ended()) return -ENOENT;
    if (!valid_component(app, strlen(app)) || !schema || !valid_path(instance, false)) return -EINVAL;
    size_t bytes = sizeof("app//");
    if (!add_bytes(&bytes, strlen(app), 1) || !add_bytes(&bytes, strlen(instance), 1)) return -EOVERFLOW;
    char *path = os_obs_alloc(bytes);
    if (!path) return -ENOMEM;
    strcpy(path, "app/");
    strcat(path, app);
    strcat(path, "/");
    strcat(path, instance);
    struct ss_obs_def def = { .path = path, .schema = *schema,
                              .read = SS_STACK_BIND(ss_obs_def.read, 0),
                              .release = SS_STACK_BIND(ss_obs_def.release, 0) };
    int error = register_object(&def, true, writer);
    os_obs_free(path);
    return error;
}

static bool in_class(const char *path, const char *name, size_t n)
{ return !name || (!strncmp(path, name, n) && path[n] == '/'); }

static bool selected(const struct ss_obs_object *o, const char *const *classes)
{
    if (!atomic_load_explicit(&o->live, memory_order_acquire)) return false;
    if (!classes) return true;
    for (; *classes; ++classes)
        if (in_class(o->path, *classes, strlen(*classes))) return true;
    return false;
}

const char *os_obs_reader_path(const struct ss_obs_reader *reader, ss_obs_id *id)
{
    if (!reader || !reader->object) return NULL;
    if (id) *id = reader->object->id;
    return reader->object->path;
}

static void capture_class(struct os_obs_inventory *inv, const char *name)
{
    size_t n = name ? strlen(name) : 0;
    for (size_t i = 0; i < directory.count; ++i) {
        struct ss_obs_object *o = directory.entries[i];
        if (!in_class(o->path, name, n) || !atomic_load_explicit(&o->live, memory_order_acquire)) continue;
        atomic_fetch_add_explicit(&o->references, 1, memory_order_relaxed);
        inv->readers[inv->count++].object = o;
    }
}

void os_obs_inventory_close(struct os_obs_inventory *inv)
{
    if (!inv) return;
    for (size_t i = 0; i < inv->count; ++i) ss_obs_close(&inv->readers[i]);
    os_obs_free(inv->readers);
    *inv = (struct os_obs_inventory){0};
}

int os_obs_inventory_refresh(struct os_obs_inventory *inv, const char *const *classes)
{
    if (!inv) return -EINVAL;
    reap_failed_app();
    os_obs_drain_retired();
    if (inv->initialized && inv->classes == classes &&
        inv->created == atomic_load_explicit(&directory.last, memory_order_acquire) &&
        inv->removed == atomic_load_explicit(&directory.removed, memory_order_acquire)) return 0;

    /* Reserve outside the mutex. During the final locked pass a live entry
     * can only disappear through idle revocation. An already-pinned reader
     * still tests liveness at sampling time. No producer waits for a view. */
    struct os_obs_inventory next = {.classes=classes, .initialized=true};
    size_t class_count = 0, capacity = 0;
    if (classes) {
        while (classes[class_count]) {
            const char *name = classes[class_count];
            if (!valid_component(name, strlen(name))) return -EINVAL;
            ++class_count;
        }
    }
    ss_obs_id sized_through = 0;
    for (;;) {
        os_obs_directory_lock();
        ss_obs_id last = atomic_load_explicit(&directory.last, memory_order_relaxed);
        if (next.readers && last == sized_through) break;
        size_t needed = 0;
        for (size_t i = 0; i < directory.count; ++i)
            if (selected(directory.entries[i], classes)) ++needed;
        if (needed <= capacity) break;
        sized_through = last;
        os_obs_directory_unlock();
        os_obs_free(next.readers);
        size_t bytes = 0;
        if (!add_bytes(&bytes, needed, sizeof *next.readers) ||
            !add_bytes(&bytes, class_count, sizeof *next.ends)) return -EOVERFLOW;
        next.readers = os_obs_alloc(bytes);
        if (!next.readers) return -ENOMEM;
        capacity = needed;
        _Static_assert(_Alignof(struct ss_obs_reader) >= _Alignof(size_t), "class end alignment");
        next.ends = classes ? (size_t *)(next.readers + capacity) : NULL;
    }
    if (!classes) {
        capture_class(&next, NULL);
    } else if (next.readers) {
        for (size_t group = 0; group < class_count; ++group) {
            size_t first = 0;
            while (first < group && strcmp(classes[first], classes[group])) ++first;
            if (first == group) capture_class(&next, classes[group]);
            next.ends[group] = next.count;
        }
    }
    next.created = atomic_load_explicit(&directory.last, memory_order_relaxed);
    next.removed = atomic_load_explicit(&directory.removed, memory_order_relaxed);
    os_obs_directory_unlock();
    os_obs_inventory_close(inv);
    *inv = next;
    return 0;
}

int ss_obs_next(struct ss_obs_cursor *cursor, const char *class_name, struct ss_obs_entry *entry)
{
    if (!cursor || !entry) return -EINVAL;
    size_t n = class_name ? strlen(class_name) : 0;
    if (class_name && !valid_component(class_name, n)) return -EINVAL;
    if (cursor->after == UINT64_MAX) return 0;
    reap_failed_app();
    os_obs_drain_retired();
    os_obs_directory_lock();
    if (!cursor->last) cursor->last = atomic_load_explicit(&directory.last, memory_order_relaxed);
    int result = 0;
    for (size_t i = lower_bound(cursor->after + 1); i < directory.count; ++i) {
        struct ss_obs_object *o = directory.entries[i];
        if (o->id > cursor->last) break;
        if (!in_class(o->path, class_name, n) || !atomic_load_explicit(&o->live, memory_order_acquire)) continue;
        entry->path.needed = strlen(o->path) + 1;
        if (!entry->path.data || entry->path.capacity < entry->path.needed) {
            result = -ENOSPC;
            break;
        }
        memcpy(entry->path.data, o->path, entry->path.needed);
        entry->id = o->id;
        cursor->after = o->id;
        result = 1;
        break;
    }
    if (!result) cursor->after = UINT64_MAX;
    os_obs_directory_unlock();
    return result;
}

int ss_obs_open(ss_obs_id id, struct ss_obs_reader *reader)
{
    if (!reader || reader->object) return -EINVAL;
    reap_failed_app();
    os_obs_drain_retired();
    os_obs_directory_lock();
    struct ss_obs_object *o = lookup(id);
    if (o) {
        atomic_fetch_add_explicit(&o->references, 1, memory_order_relaxed);
        reader->object = o;
    }
    os_obs_directory_unlock();
    return o ? 0 : -ENOENT;
}

static bool readable(const struct ss_obs_object *o)
{
    return atomic_load_explicit(&o->live, memory_order_acquire) && (!o->application || !app_ended());
}

const struct ss_obs_schema_info *os_obs_reader_schema(const struct ss_obs_reader *reader)
{
    const struct ss_obs_object *o = reader ? reader->object : NULL;
    return o && readable(o) ? o->schema : NULL;
}

static int check_buffer(const struct ss_obs_reader *reader, struct ss_obs_buf *buf, size_t bytes, size_t alignment)
{
    if (!reader || !reader->object || !buf) return -EINVAL;
    if (!readable(reader->object)) return -ENOENT;
    buf->needed = bytes;
    if (!buf->data || buf->capacity < bytes) return -ENOSPC;
    return (uintptr_t)buf->data % alignment ? -EINVAL : 0;
}

int ss_obs_schema(struct ss_obs_reader *reader, struct ss_obs_buf *buf)
{
    if (!reader || !reader->object) return -EINVAL;
    struct ss_obs_object *o = reader->object;
    int error = check_buffer(reader, buf, o->schema_bytes, _Alignof(struct ss_obs_field_info));
    if (error) return error;
    memcpy(buf->data, o->schema, o->schema_bytes);
    return 0;
}

void *os_obs_reader_context(const struct ss_obs_reader *reader, int (*expected_read)(void *, struct os_obs_output *))
{
    if (!reader || !reader->object || !expected_read) return NULL;
    struct ss_obs_object *o = reader->object;
    if (o->read != expected_read || !atomic_load_explicit(&o->live, memory_order_acquire)) return NULL;
    return o->ctx;
}

int os_obs_set(struct os_obs_output *out, size_t index, struct ss_obs_value value)
{
    if (!out || !out->row || !out->schema || index >= out->schema->count) return -EINVAL;
    const struct ss_obs_field_info *f = &ss_obs_fields(out->schema)[index];
    struct ss_obs_cell cell = { .present = value.present };
    if (value.present) {
        switch (f->type) {
        case SS_OBS_BOOL: cell.value = value.as.boolean; break;
        case SS_OBS_I64: cell.value = (uint64_t)value.as.i64; break;
        case SS_OBS_ENUM:
            if (value.as.u64 >= f->label_count) return -ERANGE;
            /* fall through */
        case SS_OBS_U64: cell.value = value.as.u64; break;
        case SS_OBS_STRING: {
            struct ss_obs_string str = value.as.string;
            if (str.bytes > f->max_bytes) return -ENOSPC;
            if (!valid_utf8(str.data, str.bytes)) return -EINVAL;
            char *to = (char *)out->row + f->string_offset;
            if (str.bytes) memcpy(to, str.data, str.bytes);
            to[str.bytes] = '\0';
            cell.value = f->string_offset;
            cell.bytes = str.bytes;
            break;
        }
        }
    }
    ((struct ss_obs_cell *)(out->row + 1))[index] = cell;
    return 0;
}

static int publish(struct ss_obs_object *o, const struct ss_obs_sample *sample)
{
    if (o->read) return -EPERM;
    if (sample->count != o->schema->count || (sample->count && !sample->values) || !sample->frequency)
        return -EINVAL;
    /* Stage the whole sample. A bad final field leaves the previous generation
     * readable, and a preempted string validator does not hold the sequence odd. */
    struct ss_obs_row *row = o->scratch;
    memset(row, 0, o->row_bytes);
    *row = (struct ss_obs_row){o->id, sample->ticks, sample->frequency, sample->count};
    struct os_obs_output out = {row, o->schema};
    for (size_t i = 0; i < sample->count; ++i) {
        int error = os_obs_set(&out, i, sample->values[i]);
        if (error) return error;
    }
    uint64_t seq = atomic_load_explicit(&o->sequence, memory_order_relaxed);
    atomic_store_explicit(&o->sequence, seq + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    for (size_t i = 0; i < o->row_bytes / sizeof(uint64_t); ++i) {
        uint64_t v;
        memcpy(&v, (const char *)row + i * sizeof(v), sizeof(v));
        atomic_store_explicit(&o->words[i], v, memory_order_relaxed);
    }
    atomic_store_explicit(&o->sequence, seq + 2, memory_order_release);
    return 0;
}

int ss_obs_publish(struct ss_obs_writer *writer, const struct ss_obs_sample *sample)
{
    if (!writer || !sample || !writer->id) return -EINVAL;
    struct ss_obs_object *o = writer->object;
    if (o) {
        if (o->publisher != writer || o->application || o->id != writer->id) return -EPERM;
        return publish(o, sample);
    }
    /* Application shutdown can revoke a writer while another application task
     * publishes. Pin by ID for this one call; no pointer in its handle outlives
     * the application. OS producers serialize retirement with their final write. */
    if (app_ended()) return -ENOENT;
    os_obs_directory_lock();
    o = lookup(writer->id);
    int error = !o ? -ENOENT : o->publisher != writer || !o->application ? -EPERM : 0;
    if (!error) atomic_fetch_add_explicit(&o->references, 1, memory_order_relaxed);
    os_obs_directory_unlock();
    if (error) return error;
    error = publish(o, sample);
    put(o);
    return error;
}

int ss_obs_read(struct ss_obs_reader *reader, struct ss_obs_buf *buf)
{
    if (!reader || !reader->object) return -EINVAL;
    struct ss_obs_object *o = reader->object;
    int error = check_buffer(reader, buf, o->row_bytes, _Alignof(struct ss_obs_row));
    if (error) return error;
    struct ss_obs_row *row = buf->data;
    if (o->read) {
        memset(row, 0, o->row_bytes);
        row->id = o->id;
        row->count = o->schema->count;
        struct os_obs_output out = {row, o->schema};
        return SS_STACK_CALL(ss_obs_def.read, o->read)(o->ctx, &out);
    }
    uint64_t seq = atomic_load_explicit(&o->sequence, memory_order_acquire);
    if (seq & 1) return -EAGAIN;
    for (size_t i = 0; i < o->row_bytes / sizeof(uint64_t); ++i) {
        uint64_t word = atomic_load_explicit(&o->words[i], memory_order_relaxed);
        memcpy((char *)row + i * sizeof(word), &word, sizeof(word));
    }
    atomic_thread_fence(memory_order_acquire);
    if (seq != atomic_load_explicit(&o->sequence, memory_order_relaxed)) return -EAGAIN;
    /* Immutable identity and schema count also identify a never-published row. */
    row->id = o->id;
    row->count = o->schema->count;
    return 0;
}

void ss_obs_close(struct ss_obs_reader *reader)
{
    if (reader && reader->object) {
        struct ss_obs_object *o = reader->object;
        reader->object = NULL;
        put(o);
    }
}

void ss_obs_retire(struct ss_obs_writer *writer)
{
    if (!writer || !writer->id) return;
    os_obs_directory_lock();
    size_t i = lower_bound(writer->id);
    struct ss_obs_object *retired = NULL;
    if (i < directory.count && directory.entries[i]->id == writer->id &&
        directory.entries[i]->publisher == writer) {
        retired = directory.entries[i];
        atomic_store_explicit(&retired->live, false, memory_order_release);
        --directory.count;
        uint64_t removed = atomic_load_explicit(&directory.removed, memory_order_relaxed);
        atomic_store_explicit(&directory.removed, removed + 1, memory_order_release);
        memmove(directory.entries + i, directory.entries + i + 1, (directory.count - i) * sizeof(*directory.entries));
    }
    *writer = (struct ss_obs_writer){0};
    os_obs_directory_unlock();
    if (retired) put(retired);
}

void os_obs_app_end(void)
{
    collect(true);
}
