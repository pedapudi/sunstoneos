/* SunstoneOS boot and runtime log. Each reader owns its cursor and payload buffer. */
#ifndef SUNSTONE_LOG_H
#define SUNSTONE_LOG_H

#include <stddef.h>
#include <stdint.h>
#include "sunstone_cache_line.h"

#ifdef __cplusplus
extern "C" {
#endif

enum ss_log_level { SS_LOG_INFO, SS_LOG_WARNING, SS_LOG_ERROR };
enum ss_log_subsystem { SS_LOG_BOOT, SS_LOG_RADIO, SS_LOG_SSH, SS_LOG_USB };
enum ss_log_kind { SS_LOG_MESSAGE, SS_LOG_OVERWRITTEN, SS_LOG_DROPPED };

#define SS_LOG_CORES 8u /* A733 hardware core count. */
struct ss_log_position {
    uint64_t at, sequence, drops;
    uint64_t limit, drop_limit;
};
struct ss_log_cursor {
    struct ss_log_position core[SS_LOG_CORES];
    uint64_t boot_at, boot_end;
    unsigned started;
};
struct ss_log_record {
    uint64_t ticks, sequence, lost;
    size_t length;
    unsigned core, level, subsystem, kind;
};

/* Start with a zero cursor. Capture the current end on every core for this batch.
 * Returns 0 on success. Once next returns 0, batch again to follow new events. */
int ss_log_batch(struct ss_log_cursor *);
int ss_log_next(struct ss_log_cursor *, struct ss_log_record *, void *payload, size_t capacity);
/* next returns 1 for a record, 0 at the captured ends, -EAGAIN for a concurrent update.
 * -ENOSPC sets record.length to the required payload bytes without advancing the cursor.
 * Payload is length-delimited. A gap has no payload. OVERWRITTEN names the first missing
 * committed sequence and its count. DROPPED counts refused appends, which had no sequence. */
const char *ss_log_subsystem_name(unsigned subsystem);

/* A native image can declare its live retention in bytes per core. A record occupies four
 * header words and enough words for its payload. The tail between cores prevents false sharing. */
#define SS_LOG_WORDS_FOR(bytes) ((bytes) / sizeof(uint64_t) + ((bytes) % sizeof(uint64_t) != 0))
#define SS_LOG_RECORD_WORDS(bytes) (4u + SS_LOG_WORDS_FOR(bytes))
struct ss_log_storage { uint64_t *rows; size_t words, stride_words; };
extern const struct ss_log_storage ss_log_image_storage;
#define SS_LOG_STRIDE_WORDS(bytes) (((bytes) / SS_CACHE_LINE + ((bytes) % SS_CACHE_LINE != 0)) \
    * (SS_CACHE_LINE / sizeof(uint64_t)))
#define SS_LOG_STORAGE(bytes) \
    static uint64_t ss_log_image_rows[(bytes) ? SS_LOG_CORES * SS_LOG_STRIDE_WORDS(bytes) : 1u] \
        __attribute__((aligned(SS_CACHE_LINE))); \
    const struct ss_log_storage ss_log_image_storage = { ss_log_image_rows, \
        (bytes) / sizeof(uint64_t), SS_LOG_STRIDE_WORDS(bytes) }

/* The two OS tasks that consume follow notifications live for the boot. Arm a zeroed
 * waiter in the SSH task, or set consumer to SS_LOG_FOLLOW_PYTHON in the interpreter task.
 * Arm after draining a batch. A return of 0 means core 0 published since that batch.
 * A successful arm arranges an index-zero notification. Disarm on close or cancellation.
 * Remote-only publications are read at the consumer's refresh deadline. */
enum ss_log_consumer { SS_LOG_FOLLOW_SSH, SS_LOG_FOLLOW_PYTHON, SS_LOG_CONSUMERS };
struct ss_log_waiter { unsigned consumer, armed; };
int os_log_local_changed(const struct ss_log_cursor *);
int os_log_arm(struct ss_log_waiter *, const struct ss_log_cursor *);
void os_log_disarm(struct ss_log_waiter *);
void os_log_ssh(void *context, const char *line);
/* Boot milestones: "EVENT ticks=N", N the counter (CNTPCT_EL0, 24 MHz, zero at reset) at the event, so a line logged
 * after its event still dates it. _at gives the ticks; the boot form goes in the sealed boot prefix (before
 * os_log_boot_ready). The events: stage-2 handoff, application main, card mounted, Wi-Fi link up and lost, address leased, SSH
 * listening; the boot prefix's OS_LOG_READY record dates EL1 ready by its own ticks. */
void os_log_milestone(const char *event);
void os_log_milestone_at(const char *event, uint64_t ticks);
void os_log_boot_milestone(const char *event, uint64_t ticks);

#ifdef __cplusplus
}
#endif
#endif
