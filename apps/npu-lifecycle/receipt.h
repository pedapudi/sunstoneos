#ifndef NPU_LIFECYCLE_RECEIPT_H
#define NPU_LIFECYCLE_RECEIPT_H
#include <stdint.h>
#define NPU_LIFECYCLE_MAGIC UINT64_C(0x454c435946494c4e) /* "NLIFYCLE" little-endian */
#define NPU_LIFECYCLE_BYTES 1024u
#define NPU_LIFECYCLE_CYCLES 20u
/* One cycle: the NPU starts (the first cycle's start is the first run's, every later one a restart inside the first run of the
 * cycle), runs both graphs, closes and stops locally. Times are counter ticks (24 MHz). */
struct npu_lifecycle_cycle {
    uint32_t first;          /* the graph run first: the one the slot kept from the cycle before */
    uint32_t run_ticks[2];   /* by graph: from the first ss_npu_run call to its completion */
    uint32_t close_ticks;    /* from the first ss_npu_close call to its 1: the CLOSE and the local stop */
    uint32_t wrong_bytes[2]; /* by graph: output bytes that differ from the reference */
    uint32_t main_units;     /* matrix products the main task ran while it waited for the NPU in this cycle */
    uint32_t reserved;
};
/* The existing per-request bound also covers the performance command and its readback. */
#define REQUEST_LIMIT_US 5000000u
struct accel_perf_sample {
    uint32_t owner_us, wall_us;
    uint16_t mhz, mv;
    uint8_t number, stopped, mode, read_ok;
};
/* 0 requests readback, 1 high and 2 low. A null sample hands commands back
 * to USB. Return 1 on success, otherwise the failure detail for STAGE_RATE. */
int accel_perf_sample(unsigned mode, struct accel_perf_sample *sample, void (*work)(void));
struct npu_lifecycle_receipt {
    uint64_t magic, version, bytes, cycles, runs, matched;
    uint64_t model[2], input_bytes[2], output_bytes[2];  /* by graph: the index the OS gave and the tensor sizes */
    uint64_t start, stop;                                 /* counter ticks: the workers' start and the last stop */
    uint64_t clock_before[2], clock_after[2];             /* ss_clock_info: cpu_l_mhz | cpu_b_mhz << 16 | dsu_mhz << 32, and transitions */
    uint64_t throttled, ack_mask;                         /* ss_throttled() at the end, and the cores whose loads stopped */
    uint64_t units[8], digest[8];                         /* by core: checked matrix products and their digest */
    uint64_t gemm_failures, gemm_first;                   /* products that did not check, and the first: core << 32 | cell */
    struct npu_lifecycle_cycle cycle[NPU_LIFECYCLE_CYCLES];
    struct accel_perf_sample rates[5]; /* live, stopped, live, stopped, live */
};
_Static_assert(sizeof(struct npu_lifecycle_cycle) == 32, "cycle record");
_Static_assert(sizeof(struct npu_lifecycle_receipt) == NPU_LIFECYCLE_BYTES, "lifecycle receipt");
#endif
