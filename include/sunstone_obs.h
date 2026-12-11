#ifndef SUNSTONE_OBS_H
#define SUNSTONE_OBS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t ss_obs_id;
enum ss_obs_type { SS_OBS_U64, SS_OBS_I64, SS_OBS_BOOL, SS_OBS_ENUM, SS_OBS_STRING };
enum ss_obs_kind { SS_OBS_GAUGE, SS_OBS_COUNTER, SS_OBS_MAXIMUM };
struct ss_obs_field {
    const char *name;
    enum ss_obs_type type;
    const char *unit;                  /* NULL or "" for a unitless field */
    enum ss_obs_kind kind;
    const char *meaning;
    size_t max_bytes;                  /* capacity of a UTF-8 string */
    const char *const *labels;         /* enum ordinal indexes labels */
    size_t label_count;
};
struct ss_obs_schema { const struct ss_obs_field *fields; size_t count; };
struct ss_obs_string { const char *data; size_t bytes; };
struct ss_obs_value {
    bool present;
    union { uint64_t u64; int64_t i64; bool boolean; struct ss_obs_string string; } as;
};
struct ss_obs_sample {
    uint64_t ticks, frequency;
    const struct ss_obs_value *values; /* one per field in schema order */
    size_t count;
};

/* Handles start zeroed, are single-owner, and must not be copied while open. */
struct ss_obs_object;
struct ss_obs_reader { struct ss_obs_object *object; };
struct ss_obs_writer { struct ss_obs_object *object; ss_obs_id id; };
struct ss_obs_cursor { ss_obs_id after, last; };
struct ss_obs_buf { void *data; size_t capacity, needed; };
struct ss_obs_entry { ss_obs_id id; struct ss_obs_buf path; };

/* Binary copies use native layout. Supply malloc-aligned storage. Offsets are bytes
 * from the start of the returned buffer. Names and labels end in NUL. */
struct ss_obs_field_info {
    size_t name, unit, meaning, max_bytes, labels, label_count, string_offset;
    enum ss_obs_type type;
    enum ss_obs_kind kind;
};
struct ss_obs_schema_info { size_t count; /* followed by count ss_obs_field_info */ };
struct ss_obs_cell { uint64_t value; size_t bytes; bool present; };
struct ss_obs_row { ss_obs_id id; uint64_t ticks, frequency; size_t count; /* followed by count ss_obs_cell */ };
static inline const struct ss_obs_field_info *ss_obs_fields(const struct ss_obs_schema_info *schema)
{ return (const struct ss_obs_field_info *)(schema + 1); }
static inline const struct ss_obs_cell *ss_obs_cells(const struct ss_obs_row *row)
{ return (const struct ss_obs_cell *)(row + 1); }
static inline const char *ss_obs_text(const void *record, size_t offset)
{ return (const char *)record + offset; }
static inline const char *ss_obs_label(const struct ss_obs_schema_info *s,
                                      const struct ss_obs_field_info *f, size_t ordinal)
{
    if (ordinal >= f->label_count) return NULL;
    const size_t *labels = (const size_t *)((const char *)s + f->labels);
    return ss_obs_text(s, labels[ordinal]);
}

/* next returns 1 entry, 0 end or negative errno. NULL class selects all objects.
 * open/schema/read/publish/register return 0 on success or negative errno.
 * A short buffer sets needed and returns -ENOSPC. An unpublished row has all
 * fields absent. A contended read returns -EAGAIN; a retired ID returns -ENOENT.
 * On any read error discard the output buffer. String cells carry a byte offset
 * in value and a length in bytes. Signed integer cells use two's complement. */
int ss_obs_next(struct ss_obs_cursor *, const char *class_name, struct ss_obs_entry *);
int ss_obs_open(ss_obs_id, struct ss_obs_reader *);
int ss_obs_schema(struct ss_obs_reader *, struct ss_obs_buf *);
int ss_obs_read(struct ss_obs_reader *, struct ss_obs_buf *);
void ss_obs_close(struct ss_obs_reader *);

/* The linked application's name supplies the app/<name>/ namespace. Schema,
 * path and values are copied. Each writer serializes its own publications. */
int ss_app_obs_register(const char *instance, const struct ss_obs_schema *, struct ss_obs_writer *);
int ss_obs_publish(struct ss_obs_writer *, const struct ss_obs_sample *);
void ss_obs_retire(struct ss_obs_writer *);
#ifdef __cplusplus
}
#endif
#endif
