/* Shell rendering of typed registry snapshots. Clients only retain copies. */
#include "obs-view.h"
#include "obs-text.h"
#include "sunstone_obs_owner.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

struct selection {
    const char *command;
    const char *const *classes;
    bool rates;
};
#define CLASSES(...) (const char *const []){__VA_ARGS__, NULL}
static const struct selection selections[] = {
    {"info", NULL, false},
    {"ps", CLASSES("task"), false},
    {"top", CLASSES("cpu", "task", "irq"), true},
    {"free", CLASSES("mem"), false},
    {"lsdev", CLASSES("device", "accel"), false},
    {"lsusb", CLASSES("usb"), false},
    {"sensors", CLASSES("thermal"), false},
    {"clocks", CLASSES("clock"), false},
    {"rails", CLASSES("rail"), false},
    {"rt", CLASSES("rt"), false},
    {"irqs", CLASSES("irq"), false},
    {"accel", CLASSES("accel"), true},
    {"net", CLASSES("net", "socket"), false},
    {"bt", CLASSES("bt"), false},
};
#undef CLASSES

static const struct selection *selection_for(const char *name)
{
    for (size_t i = 0; i < sizeof selections / sizeof *selections; ++i)
        if (!strcmp(name, selections[i].command)) return &selections[i];
    return NULL;
}

struct observation {
    ss_obs_id id;
    uint64_t ticks, frequency, duration, count;
    size_t group;
    bool has_duration, has_count, occupancy;
};
struct observations {
    struct observation *v;
    size_t len, capacity;
};
typedef int next_row_fn(struct os_obs_view *, const char *, const char **, size_t *);
static next_row_fn cursor_row, inventory_row;

/* What the net summary keeps of the socket rows: a count per TCP state (named by the schema's labels), the UDP sockets,
 * and the ports that listen. */
#define TALLY_STATES 16u
#define TALLY_PORTS 8u
struct tally {
    unsigned counts[TALLY_STATES], udp, ports, extra_ports;
    char names[TALLY_STATES][16];
    uint16_t port[TALLY_PORTS];
};

struct os_obs_view {
    next_row_fn *next_row;
    struct ss_obs_cursor cursor;
    struct ss_obs_entry entry;
    const struct selection *sel;
    char *filter;
    struct os_obs_inventory inventory;
    size_t index;
    int refresh_error;
    struct ss_obs_buf row;
    size_t group, previous_index;
    struct observations previous, current;
    struct text text;
    struct os_obs_scan scan;
    uint64_t now_us;
    bool begun, baseline, matched, sampled, done, timed, summary;
    struct tally tally;
};

static int resize_copy(struct ss_obs_buf *b)
{
    if (b->needed <= b->capacity) return -EINVAL;
    void *p = realloc(b->data, b->needed);
    if (!p) return -ENOMEM;
    b->data = p;
    b->capacity = b->needed;
    return 0;
}

static int next_entry(struct ss_obs_cursor *cur, const char *class_name, struct ss_obs_entry *e)
{
    int r = ss_obs_next(cur, class_name, e);
    if (r != -ENOSPC) return r;
    r = resize_copy(&e->path);
    return r ? r : ss_obs_next(cur, class_name, e);
}

static int read_record(struct ss_obs_reader *reader, struct ss_obs_buf *buf)
{
    int r = ss_obs_read(reader, buf);
    if (r != -ENOSPC) return r;
    r = resize_copy(buf);
    return r ? r : ss_obs_read(reader, buf);
}

struct os_obs_view *os_obs_view_open(const char *command, const char *filter)
{
    const struct selection *sel = selection_for(command);
    if (!sel) return NULL;
    struct os_obs_view *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    v->sel = sel;
    v->next_row = sel->rates ? inventory_row
                            : cursor_row;
    if (filter) {
        size_t n = strlen(filter) + 1;
        v->filter = malloc(n);
        if (!v->filter) { free(v); return NULL; }
        memcpy(v->filter, filter, n);
    }
    return v;
}

void os_obs_view_summarize(struct os_obs_view *v)
{
    if (!v->begun) v->summary = true;
}

void os_obs_view_use_cursor(struct os_obs_view *v)
{
    if (!v->begun) v->next_row = cursor_row;
}

void os_obs_view_begin(struct os_obs_view *v)
{
    bool retry = v->begun && !v->done;
    if (v->next_row == inventory_row) {
        struct observations *into = retry ? &v->current : &v->previous;
        v->refresh_error = os_obs_inventory_refresh(&v->inventory, v->sel->classes);
        if (v->refresh_error) return;
        /* A full scan already knows how many rows it can sample. A filtered
         * scan uses its last match count and grows only for matching rows. */
        size_t last_count = retry ? v->previous.len : v->current.len;
        size_t needed = v->filter ? last_count : v->inventory.count;
        if (needed > into->capacity) {
            struct observation *p = grow(into->v, needed, sizeof *p, &into->capacity);
            if (!p) { v->refresh_error = -ENOMEM; return; }
            into->v = p;
        }
    }
    /* Retry an interrupted scan in its own buffer, preserving its baseline. */
    if (!retry) {
        struct observations reuse = v->previous;
        v->previous = v->current;
        v->current = reuse;
        v->baseline = v->sel->rates && !v->begun;
    } else {
        v->text.error = 0;
    }
    v->current.len = 0;
    v->previous_index = 0;
    v->group = 0;
    v->index = 0;
    v->cursor = (struct ss_obs_cursor){0};
    v->scan = (struct os_obs_scan){0};
    v->begun = true;
    v->matched = v->sampled = v->done = false;
}

const struct os_obs_scan *os_obs_view_scan(const struct os_obs_view *v) { return &v->scan; }

void os_obs_view_now(struct os_obs_view *v, uint64_t now_us)
{
    v->now_us = now_us;
    v->timed = true;
}

void os_obs_view_close(struct os_obs_view *v)
{
    if (!v) return;
    free(v->filter);
    free(v->text.s);
    free(v->previous.v);
    free(v->current.v);
    free(v->entry.path.data);
    os_obs_inventory_close(&v->inventory);
    free(v->row.data);
    free(v);
}

static bool counter(const struct ss_obs_schema_info *s, const struct ss_obs_row *r,
                    const char *name, uint64_t *value)
{
    const struct ss_obs_field_info *f = ss_obs_fields(s);
    const struct ss_obs_cell *cells = ss_obs_cells(r);
    for (size_t i = 0; i < s->count; ++i) {
        if (f[i].type != SS_OBS_U64 || !cells[i].present || strcmp(ss_obs_text(s, f[i].name), name)) continue;
        *value = cells[i].value;
        return true;
    }
    return false;
}

/* The cell named name, whatever its type; false when the field is absent from the row. */
static bool cell(const struct ss_obs_schema_info *s, const struct ss_obs_row *r, const char *name,
                 const struct ss_obs_field_info **info, uint64_t *value)
{
    const struct ss_obs_field_info *f = ss_obs_fields(s);
    const struct ss_obs_cell *cells = ss_obs_cells(r);
    for (size_t i = 0; i < s->count; ++i) {
        if (!cells[i].present || strcmp(ss_obs_text(s, f[i].name), name)) continue;
        *info = f + i;
        *value = cells[i].value;
        return true;
    }
    return false;
}

static void tally_add(struct tally *t, const struct ss_obs_schema_info *s, const struct ss_obs_row *r)
{
    const struct ss_obs_field_info *info;
    uint64_t protocol, state, port;
    if (cell(s, r, "protocol", &info, &protocol)) {
        const char *label = ss_obs_label(s, info, (size_t)protocol);
        if (label && !strcmp(label, "udp")) { ++t->udp; return; }
    }
    if (!cell(s, r, "state", &info, &state) || state >= TALLY_STATES) return;
    const char *label = ss_obs_label(s, info, (size_t)state);
    if (!label) return;
    if (!t->counts[state]++) {
        strncpy(t->names[state], label, sizeof t->names[state] - 1);
    }
    if (label && !strcmp(label, "listen") && cell(s, r, "port", &info, &port) && port) {
        if (t->ports < TALLY_PORTS) t->port[t->ports++] = (uint16_t)port;
        else ++t->extra_ports;
    }
}

static void tally_text(struct text *t, const struct tally *k)
{
    unsigned total = k->udp;
    for (size_t i = 0; i < TALLY_STATES; ++i) total += k->counts[i];
    word(t, "  sockets    ");
    number(t, total);
    const char *separator = total ? ": " : "";
    for (size_t i = 0; i < TALLY_STATES; ++i) {
        if (!k->counts[i]) continue;
        word(t, separator);
        number(t, k->counts[i]);
        word(t, " ");
        word(t, k->names[i]);
        separator = ", ";
    }
    if (k->udp) { word(t, separator); number(t, k->udp); word(t, " udp"); }
    word(t, "\n");
    if (k->ports) {
        word(t, "  listening  tcp ");
        for (unsigned i = 0; i < k->ports; ++i) {
            if (i) word(t, ", ");
            number(t, k->port[i]);
        }
        if (k->extra_ports) { word(t, " and "); number(t, k->extra_ports); word(t, " more"); }
        word(t, "\n");
    }
    word(t, "  each one   net -a\n");
}

static void field(struct text *t, const struct ss_obs_schema_info *s, const struct ss_obs_row *r, size_t i)
{
    const struct ss_obs_field_info *f = ss_obs_fields(s) + i;
    const struct ss_obs_cell *c = ss_obs_cells(r) + i;
    const char *unit = ss_obs_text(s, f->unit);
    word(t, " ");
    word(t, ss_obs_text(s, f->name));
    word(t, "=");
    if (!c->present) { word(t, "unavailable"); return; }
    switch (f->type) {
    case SS_OBS_STRING:
        printable(t, ss_obs_text(r, (size_t)c->value), c->bytes, true);
        break;
    case SS_OBS_BOOL:
        word(t, c->value ? "true" : "false");
        break;
    case SS_OBS_ENUM: {
        const char *label = ss_obs_label(s, f, (size_t)c->value);
        if (label) printable(t, label, strlen(label), false);
        else number(t, c->value);
        break;
    }
    case SS_OBS_I64:
        if ((int64_t)c->value < 0) {
            word(t, "-");
            number(t, 0 - c->value);
        } else number(t, c->value);
        break;
    case SS_OBS_U64:
        number(t, c->value);
        break;
    }
    if (*unit) { word(t, " "); printable(t, unit, strlen(unit), false); }
}

/* Durations fit in 64 bits. For very long intervals the scaled numerator
 * can exceed a word. Compare products to avoid a runtime 128-bit division. */
static unsigned permille(uint64_t part, uint64_t whole)
{
    if (part <= UINT64_MAX / 1000) return (unsigned)(part * 1000 / whole);
    __uint128_t scaled = (__uint128_t)part * 1000;
    unsigned lo = 0, hi = 1001;
    while (hi - lo > 1) {
        unsigned mid = (lo + hi) / 2;
        if ((__uint128_t)whole * mid <= scaled) lo = mid;
        else hi = mid;
    }
    return lo;
}

/* Each group is enumerated in increasing ID order. Walking its previous scan
 * beside this one discards retired IDs without matching names or reusing stale
 * baselines. Both arrays are proportional to live observations. */
static int rate(struct os_obs_view *v, const char *group, const struct ss_obs_schema_info *s,
                const struct ss_obs_row *r, bool *visible)
{
    struct observation curr = {.id = r->id, .ticks = r->ticks, .frequency = r->frequency, .group = v->group};
    bool cpu = !strcmp(group, "cpu"), irq = !strcmp(group, "irq"), accel = !strcmp(group, "accel");
    const char *key = cpu ? "idle_ticks" : irq ? "outer_ticks" : accel ? "busy_ticks" : "run_ticks";
    curr.has_duration = counter(s, r, key, &curr.duration);
    curr.occupancy = accel && !curr.has_duration && counter(s, r, "occupancy_ticks", &curr.duration);
    curr.has_duration |= curr.occupancy;
    curr.has_count = irq && counter(s, r, "count", &curr.count);
    if (v->current.len == SIZE_MAX) return -EOVERFLOW;
    struct observation *p = grow(v->current.v, v->current.len + 1, sizeof *p, &v->current.capacity);
    if (!p) return -ENOMEM;
    v->current.v = p;
    p[v->current.len++] = curr;
    if (v->baseline) { *visible = false; return 0; }

    const struct observation *prev = NULL;
    while (v->previous_index < v->previous.len) {
        const struct observation *candidate = v->previous.v + v->previous_index;
        if (candidate->group > curr.group || (candidate->group == curr.group && candidate->id > curr.id)) break;
        ++v->previous_index;
        if (candidate->group == curr.group && candidate->id == curr.id) { prev = candidate; break; }
    }
    bool same = prev && prev->frequency && prev->frequency == curr.frequency && curr.ticks > prev->ticks;
    if (irq && same && curr.has_count && prev->has_count && curr.count == prev->count) {
        *visible = false;
        return 0;
    }
    if (irq && same && curr.has_count && prev->has_count && curr.count >= prev->count) {
        word(&v->text, " interval_count=");
        number(&v->text, curr.count - prev->count);
    }
    word(&v->text, curr.occupancy ? " occupancy=" : accel || cpu ? " busy=" : " cpu=");
    if (same && curr.occupancy == prev->occupancy && curr.has_duration && prev->has_duration && curr.duration >= prev->duration) {
        uint64_t elapsed = curr.ticks - prev->ticks, d = curr.duration - prev->duration;
        if (d <= elapsed) {
            if (cpu) d = elapsed - d;
            uint64_t tenths = permille(d, elapsed);
            number(&v->text, tenths / 10);
            word(&v->text, ".");
            number(&v->text, tenths % 10);
            word(&v->text, "%");
            return 0;
        }
    }
    word(&v->text, "unavailable");
    return 0;
}

static void count_row(struct os_obs_view *v, const char *path, const struct ss_obs_schema_info *schema,
                      const struct ss_obs_row *r)
{
    if (!v->sampled || r->ticks < v->scan.first_ticks) v->scan.first_ticks = r->ticks;
    if (!v->sampled || r->ticks > v->scan.last_ticks) v->scan.last_ticks = r->ticks;
    v->sampled = true;
    if (!strncmp(path, "task/", 5)) ++v->scan.task_rows;
    if (!strncmp(path, "irq/", 4)) ++v->scan.irq_rows;
    if (!strncmp(path, "cpu/", 4)) {
        ++v->scan.cpu_rows;
        char *end;
        unsigned long core = strtoul(path + 4, &end, 10);
        if (end != path + 4 && !*end && core < sizeof(unsigned) * CHAR_BIT) {
            v->scan.cpu_mask |= 1u << core;
            if (core == 0) {
                v->scan.cpu0_sample_ticks = r->ticks;
                v->scan.cpu0_idle_valid = counter(schema, r, "idle_ticks", &v->scan.cpu0_idle_ticks);
            }
        }
    }
}

static bool matches(const char *path, const char *filter)
{
    if (!filter) return true;
    size_t n = strlen(filter);
    return !strncmp(path, filter, n) && (!path[n] || path[n] == '/' || (n && filter[n-1] == '/'));
}

static int read_row(struct os_obs_view *v, struct ss_obs_reader *reader, const char *group,
                    ss_obs_id id, const char *path, const char **line, size_t *bytes)
{
    const struct ss_obs_schema_info *s = os_obs_reader_schema(reader);
    if (!s) return 1;
    int rc = read_record(reader, &v->row);
    if (rc == -ENOENT) return 1;
    if (rc && rc != -EAGAIN) return rc;
    v->matched = true;
    if (v->summary) {
        /* The net command's summary: rows are counted, not shown. */
        if (rc != -EAGAIN && !strncmp(path, "socket/", 7)) tally_add(&v->tally, s, v->row.data);
        return 1;
    }
    v->text.len = 0;
    if (!v->baseline) printable(&v->text, path, strlen(path), false);
    if (rc == -EAGAIN) {
        if (v->baseline) return 1;
        word(&v->text, " sample=busy");
    } else {
        const struct ss_obs_row *r = v->row.data;
        if (s->count != r->count || r->id != id) return -EIO;
        count_row(v, path, s, r);
        if (v->sel->rates) {
            bool visible = true;
            rc = rate(v, group, s, r, &visible);
            if (rc || !visible) return rc ? rc : 1;
        }
        for (size_t i = 0; i < s->count; ++i) field(&v->text, s, r, i);
        if (v->timed && !strncmp(path, "thermal/", 8)) {
            uint64_t deadline;
            if (counter(s, r, "fresh_until_us", &deadline))
                word(&v->text, v->now_us > deadline ? " expired=true" : " expired=false");
        }
        word(&v->text, " sample_ticks=");
        number(&v->text, r->ticks);
    }
    word(&v->text, "\n");
    if (v->text.error) return v->text.error;
    *line = v->text.s;
    *bytes = v->text.len;
    return 1;
}

/* One-shot commands only pin the record they are about to sample. */
static int cursor_row(struct os_obs_view *v, const char *group, const char **line, size_t *bytes)
{
    int rc = next_entry(&v->cursor, group, &v->entry);
    if (rc == -ENOSPC) return 1; /* First candidate retired while its path buffer grew. */
    if (rc != 1) return rc;
    const char *path = v->entry.path.data;
    if (!matches(path, v->filter)) return 1;
    struct ss_obs_reader reader = {0};
    rc = ss_obs_open(v->entry.id, &reader);
    if (rc) return rc == -ENOENT ? 1 : rc;
    rc = read_row(v, &reader, group, v->entry.id, path, line, bytes);
    ss_obs_close(&reader);
    return rc;
}

/* Periodic commands hold one inventory across samples. Within each requested
 * class they consume the same creation order as an individual cursor. */
static int inventory_row(struct os_obs_view *v, const char *group, const char **line, size_t *bytes)
{
    if (!v->inventory.count || v->index == v->inventory.ends[v->group]) return 0;
    struct ss_obs_reader *reader = &v->inventory.readers[v->index++];
    ss_obs_id id;
    const char *path = os_obs_reader_path(reader, &id);
    if (!matches(path, v->filter)) return 1;
    return read_row(v, reader, group, id, path, line, bytes);
}

int os_obs_view_next(struct os_obs_view *v, const char **line, size_t *bytes)
{
    *line = NULL;
    *bytes = 0;
    if (v->refresh_error) return v->refresh_error;
    if (!v->begun) return -EINVAL;
    if (v->done) return 0;
    const char *group = v->sel->classes ? v->sel->classes[v->group] : NULL;
    int rc = v->next_row(v, group, line, bytes);
    if (rc) return rc;
    if (group && v->sel->classes[++v->group]) {
        v->cursor = (struct ss_obs_cursor){0};
        return 1;
    }
    v->done = true;
    if (v->summary) {
        v->text.len = 0;
        tally_text(&v->text, &v->tally);
        if (v->text.error) return v->text.error;
        *line = v->text.s;
        *bytes = v->text.len;
        return 1;
    }
    if (v->filter && !v->matched) return -ENOENT;
    if (!v->matched && !v->baseline) {
        *line = "no objects\n";
        *bytes = strlen(*line);
        return 1;
    }
    return 0;
}

bool os_ssh_info_complete(void *ctx, const char *command, const char *prefix,
                          void (*emit)(void *, const char *), void *emit_ctx)
{
    (void)ctx;
    const struct selection *sel = selection_for(command);
    if (!sel) return false;
    struct ss_obs_entry e = {0};
    size_t group = 0, n = strlen(prefix);
    do {
        struct ss_obs_cursor cur = {0};
        const char *class_name = sel->classes ? sel->classes[group] : NULL;
        while (next_entry(&cur, class_name, &e) == 1)
            if (!strncmp(e.path.data, prefix, n)) emit(emit_ctx, e.path.data);
    } while (sel->classes && sel->classes[++group]);
    free(e.path.data);
    return true;
}
