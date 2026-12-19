/* QEMU OS test application for declared real-time cores, default placement
 * masks, system-information registry rows (rt/partition, rt/class/*) and the
 * priorities of application tasks. */
#include "sunstone_app.h"
#include "sunstone_obs.h"
#include "sunstone_task_capacity.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

void rt_cores_test_main(void);
/* The result is nineteen words, more than the 48 bytes of the fixed record. */
const uint32_t ss_result_bytes = 19 * 8;

#ifdef TEST_RT_CORES_MASK
const struct ss_rt_cores ss_rt_cores = { .mask = TEST_RT_CORES_MASK };
#endif

static StaticTask_t child_tcb;
SS_LINKED_TASKS(rt_child, child_tcb);
static StackType_t child_stack[512];

static void child_entry(void *unused)
{
    (void)unused;
    for (;;) vTaskDelay(1000);
}

static uint64_t read_obs_field(const char *path, const char *name, uint64_t absent_value)
{
    struct ss_obs_cursor cursor = {0};
    char name_buf[64];
    struct ss_obs_entry entry = {.path = {.data = name_buf, .capacity = sizeof(name_buf)}};
    ss_obs_id id = 0;
    int rc;
    while ((rc = ss_obs_next(&cursor, "rt", &entry)) == 1) {
        if (!strcmp(name_buf, path)) {
            id = entry.id;
            break;
        }
    }
    if (!id) ss_fail(0xd10);

    struct ss_obs_reader reader = {0};
    if (ss_obs_open(id, &reader) != 0) ss_fail(0xd11);

    static _Alignas(8) uint8_t schema_mem[2048];
    static _Alignas(8) uint8_t row_mem[1024];
    struct ss_obs_buf schema = {.data = schema_mem, .capacity = sizeof(schema_mem)};
    struct ss_obs_buf row_buf = {.data = row_mem, .capacity = sizeof(row_mem)};
    if (ss_obs_schema(&reader, &schema) != 0) ss_fail(0xd12);
    if (ss_obs_read(&reader, &row_buf) != 0) ss_fail(0xd13);

    const struct ss_obs_schema_info *s = schema.data;
    const struct ss_obs_row *r = row_buf.data;
    const struct ss_obs_field_info *fields = ss_obs_fields(s);
    const struct ss_obs_cell *cells = ss_obs_cells(r);
    uint64_t value = absent_value;
    int found = 0;
    for (size_t i = 0; i < s->count; ++i) {
        if (!strcmp(ss_obs_text(s, fields[i].name), name)) {
            found = 1;
            if (cells[i].present) value = cells[i].value;
            break;
        }
    }
    ss_obs_close(&reader);
    if (!found) ss_fail(0xd14);
    return value;
}

/* An application task runs at the priority it asks for, above the OS's own levels too: the child, created at the top
 * level, keeps it, and keeps it when it moves to the lowest core of its mask. The main task, placed without
 * ss_main_task, runs at the default level 1. One byte each, lowest first. (The OS image does not offer vTaskPrioritySet
 * to applications.) */
static uint64_t priorities(TaskHandle_t child)
{
    const uint64_t created = uxTaskPriorityGet(child);
    const UBaseType_t cores = vTaskCoreAffinityGet(child);
    vTaskCoreAffinitySet(child, cores & -cores);
    const uint64_t moved = uxTaskPriorityGet(child);
    return created | moved << 8 | (uint64_t)uxTaskPriorityGet(NULL) << 16;
}

void rt_cores_test_main(void)
{
    TaskHandle_t child = xTaskCreateStatic(child_entry, "rt-child", 512, NULL, configMAX_PRIORITIES - 1, child_stack,
                                           &child_tcb);
    if (!child) ss_fail(0xd01);
    const uint64_t child_cores = vTaskCoreAffinityGet(child);

    const uint64_t task_priorities = priorities(child);
    const uint64_t out[19] = {
        UINT64_C(0x5254434f52455331), /* "RTCORES1" */
        ss_rt_core_mask(),
        ss_bulk_core_mask(),
        (uint64_t)vTaskCoreAffinityGet(NULL),
        child_cores,
        read_obs_field("rt/partition", "active", 99),
        read_obs_field("rt/partition", "rt_cores", 99),
        read_obs_field("rt/partition", "quiet_cores", 99),
        read_obs_field("rt/partition", "bulk_cores", 99),
        read_obs_field("rt/partition", "l3_ways_rt", 99),
        read_obs_field("rt/partition", "l3_ways_bulk", 99),
        read_obs_field("rt/partition", "clusterpartcr", 99),
        read_obs_field("rt/class/quiet-a55", "wake_mean_ns", 0),
        read_obs_field("rt/class/quiet-a55", "wake_max_ns", 0),
        read_obs_field("rt/class/quiet-a76", "wake_mean_ns", 0),
        read_obs_field("rt/class/quiet-a76", "wake_max_ns", 0),
        read_obs_field("rt/class/streaming-a55", "wake_mean_ns", 0),
        read_obs_field("rt/class/service", "wake_max_ns", 0),
        task_priorities,
    };
    ss_finish(out, sizeof(out));
}
