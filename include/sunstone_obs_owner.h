#ifndef SUNSTONE_OBS_OWNER_H
#define SUNSTONE_OBS_OWNER_H
#include "sunstone_obs.h"
#ifdef __cplusplus
extern "C" {
#endif
/* The live reader is called without a directory lock; its context must live
 * until release(ctx), after retirement and the last read handle closes.
 * Registration takes ownership of ctx only on success. A live reader sets
 * ticks/frequency on out->row and fills its fields with os_obs_set.
 * It returns 0 on success or negative errno on failure. It can read atomic
 * owner state; it must not call drivers or retain the output. */
struct os_obs_output { struct ss_obs_row *row; const struct ss_obs_schema_info *schema; };
struct ss_obs_def {
    const char *path;  /* ending in '/' appends the newly assigned decimal object ID */
    struct ss_obs_schema schema;
    int (*read)(void *ctx, struct os_obs_output *out);
    void *ctx;
    void (*release)(void *ctx);
};
int os_obs_register(const struct ss_obs_def *, struct ss_obs_writer *);
/* Zero-init each independent view. A NULL class list retains global creation
 * order. A persistent immutable NULL-terminated list of class components
 * (the same names accepted by ss_obs_next) groups readers in that
 * class order, by increasing ID within each class. For a nonempty grouped
 * view, ends[i] is the exclusive end of class i; repeated classes are empty.
 * Allocation failure preserves the previous inventory. */
struct os_obs_inventory {
    struct ss_obs_reader *readers;
    size_t count;
    size_t *ends;
    const char *const *classes;
    ss_obs_id created, removed;
    bool initialized;
};
int os_obs_inventory_refresh(struct os_obs_inventory *, const char *const *classes);
void os_obs_inventory_close(struct os_obs_inventory *);
/* A reader pins immutable path and schema storage until close or inventory
 * replacement. A newly requested schema is unavailable once revoked.
 * Sample values still come from ss_obs_read and its liveness check. */
const char *os_obs_reader_path(const struct ss_obs_reader *, ss_obs_id *id);
const struct ss_obs_schema_info *os_obs_reader_schema(const struct ss_obs_reader *);

/* An OS owner may project one of its live rows (for example, just one CPU).
 * Keep the reader open until the caller finishes accessing the context. */
void *os_obs_reader_context(const struct ss_obs_reader *, int (*expected_read)(void *, struct os_obs_output *));
int os_obs_set(struct os_obs_output *, size_t field, struct ss_obs_value);
/* Scheduler cleanup cannot sleep. Revoke the OS handle after its final use;
 * a task-context directory operation unlinks the dead rows and drops their
 * references. A cold owner may explicitly drain while the directory is quiet. */
void os_obs_defer_retire(struct ss_obs_writer *);
void os_obs_drain_retired(void);
void os_obs_app_end(void);
#ifdef __cplusplus
}
#endif
#endif
