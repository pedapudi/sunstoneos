#ifndef SUNSTONE_DEINTERLACE_PROBE_H
#define SUNSTONE_DEINTERLACE_PROBE_H

#include "a733_deinterlace_application.h"

#define DI_PROBE_INTID 84u
#define DI_PROBE_MAGIC UINT64_C(0x3152503130334944) /* DI301PR1 */

struct di_probe_report {
    uint64_t magic, version, bytes;
    uint64_t begin_ticks, program_ticks, arm_ticks, irq_ticks, copied_ticks, retired_ticks;
    uint64_t clock_hz, finish_status, irq_count, differences;
    uint64_t guards_ok, restored, refusal;
    uint8_t frame[A733_DEINTERLACE_FRAME_BYTES];
};

enum di_probe_site {
    DI_PROBE_ROUTE = 0x840, DI_PROBE_SUPPLY, DI_PROBE_CLOCKS, DI_PROBE_POOL,
    DI_PROBE_IOMMU, DI_PROBE_PROGRAM, DI_PROBE_IRQ, DI_PROBE_COMPLETION,
    DI_PROBE_DRAIN, DI_PROBE_RESTORE
};

void di_probe_interrupt(void);
#endif
