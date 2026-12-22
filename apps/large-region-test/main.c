/* large-region-test: a 512 MiB file read from the volume into 1 GiB of memory taken with ss_memory_acquire. It reads
 * /input/read-test (512 MiB, the stream of tools/region_test_file.py) with ss_file_read and times the read, then reads
 * the memory with the 128-byte vector loads of apps/dram-bandwidth/kernel.c and times the passes with the 24 MHz counter.
 * It also times the task switch between two application tasks and between an application task and an untagged one;
 * every task runs in the kernel's table, so the two figures measure the same switch. When the file is absent or the read
 * fails, it reports that and returns normally. The host checks the data by the fold of the full passes (host.py), which
 * the file's stream determines.
 *
 * The bandwidth is a figure only at the top operating points of the speed bin, which the OS raises at boot
 * (ss_clock_ready); the result records the counter and the clock record is the host's. */
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "FreeRTOS.h"
#include "task.h"

#include "sd-read.h"
void large_region_main(void);
void large_region_init(void);
#define INPUT "/input/read-test"
#define MEMORY_BYTES (UINT64_C(1) << 30)
#define READ_BYTES (8u << 20)     /* one ss_file_read; the supervision record is stored between them */

#define MIB (UINT64_C(1) << 20)
#define CONTROL_BYTES (40 * MIB)
#define CONTROL_PASSES 10u        /* two warm-up passes, then eight timed passes, as apps/dram-bandwidth */
#define FULL_PASSES 3u
#define SWITCH_ROUNDS 20000u
#define TAG_DONE UINT64_C(0x4c52544f4e45)     /* "LRTONE" */
#define TAG_NOT_READY UINT64_C(0x4c52544e4f54)/* "LRTNOT": state and error say which step failed */
enum { STATE_READ = 2, STATE_FAILED = 3 };

/* Identical to bw_read of apps/dram-bandwidth/kernel.c. */
__attribute__((noinline)) static uint64_t bw_read(const uint64_t *p, size_t bytes)
{
    uint64_t lo, hi;
    const uint64_t *end = p + bytes / 8;
    __asm__ volatile(
        ".arch_extension simd\n"
        "movi v16.16b,#0\n movi v17.16b,#0\n movi v18.16b,#0\n movi v19.16b,#0\n"
        "1:\n"
        "ld1 {v0.16b-v3.16b},[%[p]],#64\n"
        "ld1 {v4.16b-v7.16b},[%[p]],#64\n"
        "eor v16.16b,v16.16b,v0.16b\n eor v17.16b,v17.16b,v1.16b\n"
        "eor v18.16b,v18.16b,v2.16b\n eor v19.16b,v19.16b,v3.16b\n"
        "eor v16.16b,v16.16b,v4.16b\n eor v17.16b,v17.16b,v5.16b\n"
        "eor v18.16b,v18.16b,v6.16b\n eor v19.16b,v19.16b,v7.16b\n"
        "cmp %[p],%[end]\n b.lo 1b\n"
        "eor v16.16b,v16.16b,v17.16b\n eor v18.16b,v18.16b,v19.16b\n eor v16.16b,v16.16b,v18.16b\n"
        "mov %[lo],v16.d[0]\n mov %[hi],v16.d[1]\n"
        : [p] "+r"(p), [lo] "=r"(lo), [hi] "=r"(hi)
        : [end] "r"(end)
        : "v0","v1","v2","v3","v4","v5","v6","v7","v16","v17","v18","v19","cc","memory");
    return lo ^ hi;
}

static StaticTask_t peer_state;
SS_LINKED_TASKS(workers, peer_state);
static StackType_t peer_stack[512];
static TaskHandle_t main_handle, peer_handle;
static void peer(void *unused)
{
    (void)unused;
    for (;;) { (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY); xTaskNotifyGive(main_handle); }
}
static uint64_t round_trips(void)
{
    uint64_t start = ss_counter_ticks();
    for (unsigned i = 0; i < SWITCH_ROUNDS; ++i) { xTaskNotifyGive(peer_handle); (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY); }
    return ss_counter_ticks() - start;
}

/* The result, little-endian, 512 bytes. */
struct large_region_test_result {
    uint64_t tag, state, error, file_bytes, load_us;   /* state STATE_READ or STATE_FAILED; error the step's status */
    uint64_t switch_rounds, switch_same_ticks, switch_different_ticks;
    uint64_t control_ticks[CONTROL_PASSES], control_bytes;
    uint64_t full_ticks[FULL_PASSES], full_bytes;
    uint64_t fold_control, fold_full;
    uint64_t step, reserved0;             /* step: 1 stat, 2 acquire, 3 open, 4 read, 5 short file */
#ifdef SUNSTONE_LARGE_REGION_SD_COUNTERS
    uint64_t sd_magic,idle_us;
    struct ss_storage_owner_stats sd_before,sd_after;
    uint64_t sd_mode[3];                  /* timing, clock and tuning words of ss_storage_mode */
#else
    uint64_t reserved[512 / 8 - 8 - CONTROL_PASSES - 1 - FULL_PASSES - 1 - 2 - 2];
#endif
};
_Static_assert(sizeof(struct large_region_test_result) == 512, "result layout");
const uint32_t ss_result_bytes = sizeof(struct large_region_test_result);

/* The file, whole, into the memory at base. 0, or the failing step with its status in r. */
static int read_input(struct large_region_test_result *r, uint8_t *base)
{
    uint64_t size = 0;
    int directory = 0, rc;
    if ((rc = ss_file_stat(INPUT, &size, &directory)) != 0) return r->error = (uint64_t)(int64_t)rc, 1;
    if (directory || !size || size > MEMORY_BYTES) return r->error = size, 5;
    r->file_bytes = size;
    const int fd = ss_file_open(INPUT, SS_FILE_READ);
    if (fd < 0) return r->error = (uint64_t)(int64_t)fd, 3;
    const uint64_t t0 = ss_counter_ticks();
    for (uint64_t at = 0; at < size;) {
        const size_t want = size - at < READ_BYTES ? (size_t)(size - at) : READ_BYTES;
        const long got = ss_file_read(fd, at, base + at, want);
        if (got <= 0) { (void)ss_file_close(fd); return r->error = (uint64_t)(int64_t)got, 4; }
        at += (uint64_t)got;
        ss_progress();
    }
    r->load_us = (ss_counter_ticks() - t0) / 24;
    (void)ss_file_close(fd);
    return 0;
}

void large_region_init(void)
{
    ss_main_task(2, 16384, SS_CORE(6));
    ss_progress_window(2000000);
}
void large_region_main(void)
{
    static struct large_region_test_result r;
    while (!ss_clock_ready()) { ss_progress(); vTaskDelay(1); }
    uint64_t bytes_in_file;
    if (!ss_file_stat(SD_READ_INPUT, &bytes_in_file, NULL)) compare_sd_reads(bytes_in_file);
    void *taken = 0;
    const int acquired = ss_memory_acquire(MEMORY_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY, &taken);
    r.step = acquired != SS_MEMORY_OK ? (r.error = (uint64_t)(int64_t)acquired, 2) : (uint64_t)read_input(&r, taken);
    r.state = r.step ? STATE_FAILED : STATE_READ;
    if (r.step) {
        r.tag = TAG_NOT_READY;
        ss_finish(&r, sizeof r);
    }
    r.tag = TAG_DONE;
    const uint64_t *base = taken;
    const size_t bytes = MEMORY_BYTES;
    /* The task switch between two tagged tasks and between a tagged and an untagged task. */
    main_handle = xTaskGetCurrentTaskHandle();
    peer_handle = xTaskCreateStaticAffinitySet(peer, "peer", 512, NULL, 3, peer_stack, &peer_state, (UBaseType_t)1 << ss_main_core());
    ss_large_attach(peer_handle);
    (void)round_trips();
    r.switch_rounds = SWITCH_ROUNDS;
    r.switch_same_ticks = round_trips();
    vTaskSetApplicationTaskTag(peer_handle, 0);
    r.switch_different_ticks = round_trips();
    /* Control: a 40 MiB window of the region, ten passes. Full: the 1 GiB, three passes. */
    for (unsigned i = 0; i < CONTROL_PASSES; ++i) {
        uint64_t t0 = ss_counter_ticks();
        r.fold_control ^= bw_read(base, CONTROL_BYTES);
        r.control_ticks[i] = ss_counter_ticks() - t0;
        ss_progress();
    }
    r.control_bytes = CONTROL_BYTES;
    for (unsigned i = 0; i < FULL_PASSES; ++i) {
        uint64_t t0 = ss_counter_ticks();
        r.fold_full ^= bw_read(base, bytes);
        r.full_ticks[i] = ss_counter_ticks() - t0;
        ss_progress();
    }
    r.full_bytes = bytes;
#ifdef SUNSTONE_LARGE_REGION_SD_COUNTERS
    /* The SD0 owner's counters across one idle second after the read: an event-driven owner with no request wakes for
     * nothing. They exist on a card boot, where the volume is the card's and the read went through the owner; a bench
     * boot's volume is in memory, and this build then fails here (0x1e02). */
    if(!ss_storage_owner_stats(&r.sd_before))ss_fail(0x1e02);
    const uint64_t idle_begin=ss_counter_ticks()/24;
    const uint64_t until=idle_begin+1000000u;
    for(;;){
        uint64_t now=ss_counter_ticks()/24;
        if(now>=until)break;
        ss_progress();ss_wait_until(until);
    }
    r.idle_us=ss_counter_ticks()/24-idle_begin;
    if(!ss_storage_owner_stats(&r.sd_after))ss_fail(0x1e02);
    uint64_t mode[5];
    if (ss_storage_mode(mode))
        for (unsigned i = 0; i < sizeof r.sd_mode / sizeof r.sd_mode[0]; ++i) r.sd_mode[i] = mode[i];
    r.sd_magic=UINT64_C(0x53444f57414b4531); /* SDOWAKE1 */
#endif
    ss_finish(&r, sizeof r);
}
