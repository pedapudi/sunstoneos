/* SPDX-License-Identifier: GPL-2.0-only */
/* Only the lifecycle images link this adapter. The performance owner has one
 * command producer. Reserve it before USB starts, then hand it back permanently
 * if the application finds no rate input. Reports never post a command. */
#include "boot.h"
#include "os.h"
#include "perf.h"
#include "accel-rates.h"
#include "sunstone_app.h"
#include <stdatomic.h>
#include <string.h>

#ifdef SUNSTONE_GPU_LIFECYCLE_RATES
#define DEVICE A733_PERF_GPU
static int ready(void) { return os_gpu_perf_ready() && os_gpu_perf_epoch() == 1; }
static int point_ok(const struct os_perf_block *p, unsigned stopped, unsigned blocks)
{
    (void)blocks;
    return stopped == A733_PERF_BIT(A733_PERF_NPU) &&
        ((p->mhz == 1008 && p->mv == 960) || (p->mhz == 600 && p->mv == 800));
}
#else
#define DEVICE A733_PERF_NPU
static int ready(void) { return 1; }
static int point_ok(const struct os_perf_block *p, unsigned stopped, unsigned blocks)
{
    return stopped == (A733_PERF_BIT(A733_PERF_GPU) | blocks) &&
        p->mv == 800 && (p->mhz == 852 || p->mhz == 492);
}
#endif

static atomic_uint usb_commands;
void __real_os_perf_usb(unsigned, uint32_t, uint64_t, uint8_t *);
void __wrap_os_perf_usb(unsigned, uint32_t, uint64_t, uint8_t *);
void __wrap_os_perf_usb(unsigned command, uint32_t selection, uint64_t epoch, uint8_t *out)
{
    if (command == OS_PERF_REPORT || atomic_load_explicit(&usb_commands, memory_order_acquire)) {
        __real_os_perf_usb(command, selection, epoch, out);
        return;
    }
    struct os_perf_report r;
    __real_os_perf_usb(OS_PERF_REPORT, 0, 0, (uint8_t *)&r);
    r.answer = OS_PERF_ANSWER_BUSY;
    memcpy(out, &r, sizeof(r));
}

int accel_perf_sample(unsigned mode, struct accel_perf_sample *sample, void (*work)(void))
{
    if (!sample) {
        atomic_store_explicit(&usb_commands, 1, memory_order_release);
        return 1;
    }
    const struct os_boot *boot = os_boot();
    if (boot->boot_source != A733_BOOT_SOURCE_BENCH || !os_perf_enabled() || !ready() || ss_throttled() ||
        atomic_load_explicit(&usb_commands, memory_order_acquire) || mode > A733_PERF_LOW) return 2;
    const unsigned command = mode ? OS_PERF_SWITCH : OS_PERF_READ;
    const unsigned blocks = mode ? A733_PERF_BIT(DEVICE) : 0;
    struct os_perf_report r;
    const uint64_t start = ss_counter_ticks();
    __real_os_perf_usb(command, mode << 8 | blocks, boot->epoch, (uint8_t *)&r);
    if (r.answer != OS_PERF_ANSWER_ACCEPTED || !r.number || r.number > UINT8_MAX) return 3;
    const uint32_t number = r.number;
    uint64_t us;
    do {
        work();
        __real_os_perf_usb(OS_PERF_REPORT, 0, 0, (uint8_t *)&r);
        us = (ss_counter_ticks() - start + 23) / 24;
        if (us >= REQUEST_LIMIT_US) return 4;
        /* A terminal fault can precede acceptance by the owner. No
         * matching completion will follow, even for a posted request. */
        if (r.answer == OS_PERF_ANSWER_REPORT && r.state && r.result == A733_PERF_RESULT_STOPPED &&
            r.reason == A733_PERF_STEP_FAILED) return 0x10 | r.reason;
        /* Until the thermal task takes the mailbox a stable report can still
         * describe the previous command. Never resubmit while waiting. */
    } while (r.answer == OS_PERF_ANSWER_BUSY || r.state || r.completed != number);
    const struct os_perf_block *device = &r.block[DEVICE];
    if (r.answer != OS_PERF_ANSWER_REPORT || r.epoch != boot->epoch || r.generation != boot->generation ||
        r.accepted != number || r.command != command || r.mode_requested != mode || r.blocks != blocks) return 5;
    if (r.result != A733_PERF_RESULT_DONE || r.reason != A733_PERF_OK) return 0x10 | r.reason;
    if (r.bin != 0x0400 || r.read_ok != A733_PERF_ALL || r.owned != A733_PERF_ALL || r.block[A733_PERF_CPU_L].mhz != 1794 ||
        r.block[A733_PERF_CPU_B].mhz != 2002 || r.block[A733_PERF_DSU].mhz != 1274 ||
        !point_ok(device, r.stopped, blocks) || !ready() || ss_throttled()) return 6;
    *sample = (struct accel_perf_sample){r.elapsed_us, (uint32_t)us, device->mhz, device->mv,
                                         number, r.stopped, r.mode_requested, r.read_ok};
    return 1;
}
