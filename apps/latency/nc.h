/* SPDX-License-Identifier: GPL-2.0-only */
/* The non-cacheable allocation load of the latency diagnostic (docs/designs/ledger-nc.md, kernel/umem/umem.c convert_range).
 *
 * During the busy phase a task on CPU0, the service core, takes 2 MiB non-cacheable buffers one after another with
 * ss_memory_acquire(SS_MEMORY_UNCACHED), as fast as the memory service serves them. Each buffer comes from a fresh free
 * write-back chunk, so every call converts one chunk's cache policy: a clean and invalidate of its 32,768 lines, break-before-make of
 * its descriptors and a broadcast TLB invalidate. The buffers are given back after the measured phases. The question the run
 * answers is whether those conversions, which the ledger used to do with the kernel's critical section held (interrupts
 * masked, the SMP lock taken for every core), add to the worst-case wake latency of cores 1-7. */
#ifndef SUNSTONE_LATENCY_NC_H
#define SUNSTONE_LATENCY_NC_H

#include <stdint.h>

#define LATENCY_NC_MAGIC UINT64_C(0x5353414c4e433031)         /* "SSALNC01" */
#define LATENCY_NC_FOOTER_MAGIC UINT64_C(0x5353464c4e433031)  /* "SSFLNC01" */
#define LATENCY_NC_VERSION 1u
#define LATENCY_NC_CHUNK_BYTES (2u << 20)
/* The buffers the task may hold: the busy phase lasts well under a second, and each acquire takes about 0.4 ms (zeroing 2 MiB at
 * 6 GB/s, apps/nc-qualify), so the limit is reached only if the phase outlasts about 100 ms. 256 buffers are 512 MiB. */
#define LATENCY_NC_MAX_CHUNKS 256u
#define LATENCY_NC_CORE 0u
/* The failure details (ss_fail_value) of the load: 0xe00 and up. */
enum latency_nc_fail {
    LATENCY_NC_FAIL_ACQUIRE = 0xe01,   /* ss_memory_acquire refused; the value is its status */
    LATENCY_NC_FAIL_RELEASE = 0xe02,   /* ss_memory_release refused; the value is its status */
    LATENCY_NC_FAIL_STOP = 0xe03,      /* the task did not finish after the busy phase */
    LATENCY_NC_FAIL_NONE = 0xe04,      /* the busy phase ended with no buffer taken */
};
struct latency_nc_report {
    uint64_t magic, version, bytes;
    uint64_t chunk_bytes, max_chunks, core, complete;
    uint64_t started, stopped;              /* counter values: the first acquire begins, the stop is seen */
    uint64_t acquired, released, hit_limit;  /* buffers taken and given back; 1 if the limit ended the taking */
    uint64_t acquire_ticks_sum, acquire_ticks_max;
    uint64_t release_ticks_sum, release_ticks_max;
    uint64_t first_base, last_base;
};
_Static_assert(sizeof(struct latency_nc_report) <= 4096 - 64, "the section and its footer fit the 4 KiB allowance");

/* Create the task on CPU0 (from latency_workload_init). */
void latency_nc_init(void);
/* Begin taking buffers; ask the task to stop, and wait for it to give them back (1 once it has). */
void latency_nc_start(void);
void latency_nc_stop(void);
int latency_nc_done(void);
void latency_nc_setup(struct latency_nc_report *report);

#endif
