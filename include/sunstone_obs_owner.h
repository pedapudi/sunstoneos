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
