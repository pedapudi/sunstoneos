/* Host check for declared real-time cores, DSU L3 partition derivation,
 * placement masks, system-information registry rows and shell rt view. */
#include "os_obs_devices.h"
#include "obs-view.h"
#include "sunstone_obs_owner.h"
#include "ss_account.h"
#include "sunstone_cpu_observation.h"
#include "application.h"
#include "os.h"
#include "os_space.h"
#include "a733_rt_partition.h"
#include "a733_thermal.h"
#include "a733_pmic.h"
#include "app_large.h"
#include "umem.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef TEST_DECLARE_RT_CORES
const struct ss_rt_cores ss_rt_cores = {
    .mask = SS_CORE(1) | SS_CORE(6) | SS_CORE(7),
    .working_set_bytes = 0,
};
#endif

static uint64_t now = 1000;
volatile uint8_t os_space_app_init_active;
volatile uint64_t os_space_app_init_cores;
const uint64_t os_space_application_tag = 1;
void os_obs_directory_lock(void) {}
void os_obs_directory_unlock(void) {}
const char *os_obs_app_name(void) { return "rt-fixture"; }
bool os_obs_app_lifetime_ended(void) { return false; }
uint64_t ss_counter_ticks(void) { return ++now; }
uint64_t a733_counter_model_frequency(void) { return 24000000; }
size_t runtime_heap_peak(void) { return 0x1000; }
unsigned os_large_count(void) { return 0; }
struct large_slot *os_large_slot_mutable(unsigned i) { (void)i; abort(); }
const struct os_application os_applications[] = {{.name = "thermal"}};
const unsigned os_application_count = 1;
const struct os_session *os_session_admitted(void) { static struct os_session s; return &s; }
const struct ss_grant *ss_grant(void) { static struct ss_grant g; return &g; }
void os_cpu_obs_publish(void) {}
int os_hio_obs_start(void) { return 1; }
int os_i2c_obs_start(void) { return 1; }
int os_serial_obs_start(void) { return 1; }
int os_rtc_obs_start(void) { return 1; }
int os_g2d_obs_start(void) { return 1; }
int ss_cpu_observations(unsigned core, struct ss_cpu_observation *out)
{
    *out = (struct ss_cpu_observation){
        .core = core,
        .midr = core >= 6 ? 0x410fd0b0u : 0x410fd050u,
        .flags = SS_CPU_OBS_IDENTITY,
    };
    return 1;
}
int ss_account_cpu(unsigned core, struct ss_account_cpu *out)
{
    *out = (struct ss_account_cpu){.ticks = now, .idle_ticks = 10, .irq_ticks = 1, .task_id = 1, .task_time = core == 0};
    return 0;
}

static ss_obs_id lookup_in_rt(const char *path)
{
    struct ss_obs_cursor cursor = {0};
    char name[64];
    struct ss_obs_entry entry = {.path = {.data = name, .capacity = sizeof(name)}};
    int rc;
    while ((rc = ss_obs_next(&cursor, "rt", &entry)) == 1)
        if (!strcmp(path, name)) return entry.id;
    assert(rc == 0);
    return 0;
}

static struct ss_obs_cell read_field(const char *path, const char *name)
{
    ss_obs_id id = lookup_in_rt(path);
    assert(id != 0);
    struct ss_obs_reader reader = {0};
    assert(ss_obs_open(id, &reader) == 0);
    struct ss_obs_buf schema = {0}, sample = {0};
    assert(ss_obs_schema(&reader, &schema) == -ENOSPC);
    assert(ss_obs_read(&reader, &sample) == -ENOSPC);
    schema.data = malloc(schema.capacity = schema.needed);
    sample.data = malloc(sample.capacity = sample.needed);
    assert(schema.data && sample.data);
    assert(ss_obs_schema(&reader, &schema) == 0);
    assert(ss_obs_read(&reader, &sample) == 0);
    const struct ss_obs_schema_info *s = schema.data;
    const struct ss_obs_row *row = sample.data;
    size_t i = 0;
    while (i < s->count && strcmp(ss_obs_text(s, ss_obs_fields(s)[i].name), name)) ++i;
    assert(i < s->count);
    struct ss_obs_cell cell = ss_obs_cells(row)[i];
    free(schema.data);
    free(sample.data);
    ss_obs_close(&reader);
    return cell;
}

static void check_plan_math(void)
{
    struct a733_rt_plan p;

    /* Undeclared / zero declaration leaves L3 unpartitioned and masks unchanged. */
    assert(a733_rt_plan_compute(NULL, 0x01u, 0x00u, 0x3eu, &p) == A733_RT_PLAN_OK);
    assert(!p.active && p.rt_groups == 0 && p.rt_ways == 0 && p.bulk_ways == 16);
    assert(p.clusterpartcr == 0 && p.effective_service_mask == 0x01u && p.effective_app_mask == 0x3eu);
    assert(p.bulk_mask == 0xfeu);

    const struct ss_rt_cores zero_decl = {0, 0};
    assert(a733_rt_plan_compute(&zero_decl, 0x01u, 0x00u, 0x3eu, &p) == A733_RT_PLAN_OK);
    assert(!p.active && p.clusterpartcr == 0);

    /* Standard A733 declaration: core 1 (quiet A55) + cores 6,7 (quiet A76). */
    const struct ss_rt_cores std_decl = {.mask = SS_CORE(1) | SS_CORE(6) | SS_CORE(7), .working_set_bytes = 0};
    assert(a733_rt_plan_compute(&std_decl, 0x01u, 0x00u, 0x3eu, &p) == A733_RT_PLAN_OK);
    assert(p.active == 1);
    assert(p.rt_mask == 0xc2u);
    assert(p.quiet_mask == 0xc3u);
    assert(p.effective_service_mask == 0x01u);
    assert(p.effective_app_mask == 0x3cu);
    assert(p.bulk_mask == 0x3cu);
    /* Wake footprint: (97 shared I-lines + 4 quiet cores * 65 D-lines) * 64 B = 22,848 B -> 1 way group (256 KiB). */
    assert(p.wake_footprint_bytes == (97u + 4u * 65u) * 64u);
    assert(p.rt_groups == 1 && p.rt_ways == 4 && p.bulk_ways == 12);
    assert(p.clusterpartcr == 0x1eu);
    const uint8_t want_sid[8] = {1, 1, 0, 0, 0, 0, 1, 1};
    assert(memcmp(p.threadsid, want_sid, sizeof(want_sid)) == 0);

    /* Scaling to 2 way groups (0x3c) and 3 way groups (0x78) via working_set_bytes. */
    const struct ss_rt_cores two_groups = {.mask = 0xc2u, .working_set_bytes = 256u * 1024u};
    assert(a733_rt_plan_compute(&two_groups, 0x01u, 0x00u, 0x3eu, &p) == A733_RT_PLAN_OK);
    assert(p.rt_groups == 2 && p.rt_ways == 8 && p.bulk_ways == 8 && p.clusterpartcr == 0x3cu);

    const struct ss_rt_cores three_groups = {.mask = 0xc2u, .working_set_bytes = 512u * 1024u};
    assert(a733_rt_plan_compute(&three_groups, 0x01u, 0x00u, 0x3eu, &p) == A733_RT_PLAN_OK);
    assert(p.rt_groups == 3 && p.rt_ways == 12 && p.bulk_ways == 4 && p.clusterpartcr == 0x78u);

    /* Spread service mask (0x1f): declaring cores 1 and 2 excludes them from effective_service_mask. */
    const struct ss_rt_cores spread_decl = {.mask = SS_CORE(1) | SS_CORE(2)};
    assert(a733_rt_plan_compute(&spread_decl, 0x1fu, 0x00u, 0x20u, &p) == A733_RT_PLAN_OK);
    assert(p.effective_service_mask == 0x19u);
    assert(p.effective_app_mask == 0x20u);
    assert(p.quiet_mask == 0x1fu);
    assert(p.bulk_mask == 0xe0u);

    /* Dedicated network core 5: bulk excludes core 5 and RT cores. */
    assert(a733_rt_plan_compute(&std_decl, 0x01u, 0x20u, 0x1eu, &p) == A733_RT_PLAN_OK);
    assert(p.effective_app_mask == 0x1cu && p.bulk_mask == 0x1cu);

    /* Refusal cases. */
    const struct ss_rt_cores bad_hi = {.mask = 0x102u};
    assert(a733_rt_plan_compute(&bad_hi, 0x01u, 0x00u, 0x3eu, &p) == A733_RT_PLAN_ERR_BAD_MASK);
    const struct ss_rt_cores ws_no_mask = {.mask = 0u, .working_set_bytes = 4096u};
    assert(a733_rt_plan_compute(&ws_no_mask, 0x01u, 0x00u, 0x3eu, &p) == A733_RT_PLAN_ERR_BAD_MASK);
    const struct ss_rt_cores core0 = {.mask = SS_CORE(0) | SS_CORE(1)};
    assert(a733_rt_plan_compute(&core0, 0x01u, 0x00u, 0x3eu, &p) == A733_RT_PLAN_ERR_SERVICE_CORE);
    const struct ss_rt_cores dedicated = {.mask = SS_CORE(5)};
    assert(a733_rt_plan_compute(&dedicated, 0x01u, 0x20u, 0x1eu, &p) == A733_RT_PLAN_ERR_DEDICATED_CORE);
    const struct ss_rt_cores no_a55 = {.mask = 0x3eu};
    assert(a733_rt_plan_compute(&no_a55, 0x01u, 0x00u, 0x3eu, &p) == A733_RT_PLAN_ERR_NO_BULK_A55);
    const struct ss_rt_cores too_big = {.mask = 0xc2u, .working_set_bytes = 768u * 1024u};
    assert(a733_rt_plan_compute(&too_big, 0x01u, 0x00u, 0x3eu, &p) == A733_RT_PLAN_ERR_L3_OVERFLOW);
    const struct ss_rt_cores huge = {.mask = 0xc2u, .working_set_bytes = UINT32_MAX};
    assert(a733_rt_plan_compute(&huge, 0x01u, 0x00u, 0x3eu, &p) == A733_RT_PLAN_ERR_L3_OVERFLOW);
}

static void check_shell_rt_view(bool expect_active)
{
    struct os_obs_view *v = os_obs_view_open("rt", NULL);
    assert(v != NULL);
    os_obs_view_begin(v);
    char all[4096] = {0};
    size_t used = 0;
    const char *line = NULL;
    size_t bytes = 0;
    int rc;
    while ((rc = os_obs_view_next(v, &line, &bytes)) == 1) {
        if (!line) continue;
        assert(used + bytes + 1 < sizeof(all));
        memcpy(all + used, line, bytes);
        used += bytes;
        all[used] = '\0';
    }
    assert(rc == 0);
    os_obs_view_close(v);

    assert(strstr(all, "rt/partition ") != NULL);
    assert(strstr(all, "rt/class/quiet-a55 ") != NULL);
    assert(strstr(all, "rt/class/quiet-a76 ") != NULL);
    assert(strstr(all, "rt/class/streaming-a55 ") != NULL);
    assert(strstr(all, "rt/class/streaming-a76 ") != NULL);
    assert(strstr(all, "rt/class/service ") != NULL);
    if (expect_active) {
        assert(strstr(all, "active=true") != NULL);
        assert(strstr(all, "clusterpartcr=30") != NULL);
        assert(strstr(all, "wake_mean_ns=4900 ns") != NULL);
        assert(strstr(all, "wake_max_ns=7200 ns") != NULL);
        assert(strstr(all, "wake_mean_ns=3800 ns") != NULL);
        assert(strstr(all, "wake_max_ns=6400 ns") != NULL);
        assert(strstr(all, "wake_mean_ns=19400 ns") != NULL);
        assert(strstr(all, "wake_max_ns=24500 ns") != NULL);
        assert(strstr(all, "wake_max_ns=20600 ns") != NULL);
    } else {
        assert(strstr(all, "active=false") != NULL);
        assert(strstr(all, "clusterpartcr=0") != NULL);
        assert(strstr(all, "wake_mean_ns=30000 ns") != NULL);
        assert(strstr(all, "wake_max_ns=37000 ns") != NULL);
        assert(strstr(all, "wake_max_ns=21200 ns") != NULL);
        assert(strstr(all, "wake_max_ns=244800 ns") != NULL);
    }
}

int main(void)
{
    check_plan_math();
    assert(os_obs_devices_start());
    const uint64_t app_space = 1;

#ifdef TEST_DECLARE_RT_CORES
    assert(a733_rt_effective_rt_mask() == 0xc2u);
    assert(a733_rt_effective_service_mask() == 0x01u);
    assert(a733_rt_effective_app_mask() == 0x3cu);
    assert(a733_rt_effective_bulk_mask() == 0x3cu);
    assert(os_space_affinity(NULL) == 0x01u);
    assert(os_space_affinity(&app_space) == 0x3cu);
    /* Driver on core 1 (RT) is relocated to highest non-RT A55 core (core 5); cores 4 and 5 stay put. */
    assert(a733_rt_driver_affinity(1u) == (1u << 5));
    assert(a733_rt_driver_affinity(4u) == (1u << 4));
    assert(a733_rt_driver_affinity(5u) == (1u << 5));

    assert(read_field("rt/partition", "active").value == 1);
    assert(read_field("rt/partition", "rt_cores").value == 0xc2u);
    assert(read_field("rt/partition", "quiet_cores").value == 0xc3u);
    assert(read_field("rt/partition", "bulk_cores").value == 0x3cu);
    assert(read_field("rt/partition", "l3_way_groups_rt").value == 1);
    assert(read_field("rt/partition", "l3_ways_rt").value == 4);
    assert(read_field("rt/partition", "l3_ways_bulk").value == 12);
    assert(read_field("rt/partition", "clusterpartcr").value == 0x1eu);
    assert(read_field("rt/partition", "wake_footprint_bytes").value == (97u + 4u * 65u) * 64u);
    assert(read_field("rt/partition", "working_set_bytes").value == 0);

    assert(read_field("rt/class/quiet-a55", "cores").value == 0x02u);
    assert(read_field("rt/class/quiet-a55", "l3_partitioned").value == 1);
    assert(read_field("rt/class/quiet-a55", "l3_scheme").value == 1);
    assert(read_field("rt/class/quiet-a55", "l3_ways").value == 4);
    assert(read_field("rt/class/quiet-a55", "wake_mean_ns").value == 4900);
    assert(read_field("rt/class/quiet-a55", "wake_max_ns").value == 7200);
    assert(read_field("rt/class/quiet-a55", "wake_lines").value == 162);

    assert(read_field("rt/class/quiet-a76", "cores").value == 0xc0u);
    assert(read_field("rt/class/quiet-a76", "wake_mean_ns").value == 3800);
    assert(read_field("rt/class/quiet-a76", "wake_max_ns").value == 6400);

    assert(read_field("rt/class/streaming-a55", "cores").value == 0x3cu);
    assert(read_field("rt/class/streaming-a55", "l3_scheme").value == 0);
    assert(read_field("rt/class/streaming-a55", "l3_ways").value == 12);
    assert(read_field("rt/class/streaming-a55", "wake_mean_ns").value == 19400);
    assert(read_field("rt/class/streaming-a55", "wake_max_ns").value == 24500);

    assert(read_field("rt/class/streaming-a76", "cores").value == 0x00u);
    assert(!read_field("rt/class/streaming-a76", "wake_mean_ns").present);
    assert(!read_field("rt/class/streaming-a76", "wake_max_ns").present);

    assert(read_field("rt/class/service", "cores").value == 0x01u);
    assert(read_field("rt/class/service", "l3_scheme").value == 1);
    assert(read_field("rt/class/service", "l3_ways").value == 4);
    assert(read_field("rt/class/service", "wake_mean_ns").value == 10300);
    assert(read_field("rt/class/service", "wake_max_ns").value == 20600);

    check_shell_rt_view(true);
    puts("PASS rt-cores host (declared 0xc2)");
#else
    assert(a733_rt_effective_rt_mask() == 0u);
    assert(a733_rt_effective_service_mask() == 0x01u);
    assert(a733_rt_effective_app_mask() == 0x3eu);
    assert(a733_rt_effective_bulk_mask() == 0xfeu);
    assert(os_space_affinity(NULL) == 0x01u);
    assert(os_space_affinity(&app_space) == 0x3eu);
    assert(a733_rt_driver_affinity(1u) == (1u << 1));
    assert(a733_rt_driver_affinity(4u) == (1u << 4));
    assert(a733_rt_driver_affinity(5u) == (1u << 5));

    assert(read_field("rt/partition", "active").value == 0);
    assert(read_field("rt/partition", "rt_cores").value == 0);
    assert(read_field("rt/partition", "l3_ways_bulk").value == 16);
    assert(read_field("rt/partition", "clusterpartcr").value == 0);

    assert(read_field("rt/class/quiet-a55", "cores").value == 0);
    assert(read_field("rt/class/quiet-a55", "l3_partitioned").value == 0);
    assert(!read_field("rt/class/quiet-a55", "wake_mean_ns").present);
    assert(!read_field("rt/class/quiet-a55", "wake_max_ns").present);
    assert(!read_field("rt/class/quiet-a76", "wake_mean_ns").present);
    assert(read_field("rt/class/streaming-a55", "wake_mean_ns").value == 30000);
    assert(read_field("rt/class/streaming-a55", "wake_max_ns").value == 37000);
    assert(read_field("rt/class/streaming-a76", "wake_mean_ns").value == 17000);
    assert(read_field("rt/class/streaming-a76", "wake_max_ns").value == 21200);
    assert(read_field("rt/class/service", "wake_mean_ns").value == 137000);
    assert(read_field("rt/class/service", "wake_max_ns").value == 244800);

    check_shell_rt_view(false);
    puts("PASS rt-cores host (undeclared baseline)");
#endif
    return 0;
}
