#ifndef SUNSTONE_OS_THERMAL_REPORT_H
#define SUNSTONE_OS_THERMAL_REPORT_H
#include <stddef.h>
#include <stdint.h>
/* CPU-clock qualification only. Operation 7 uses the USB response header
 * and the request's 16-bit page length. */
#define OS_THERMAL_REPORT_OP 7u
#define OS_THERMAL_REPORT_MAGIC UINT32_C(0x5448524d)
struct os_thermal_reading {
    uint64_t time_us;
    int32_t millicelsius[5];
    uint32_t age_us[5],sequence;
    uint8_t seen,stale,level,sensor;
};
/* Version 2 adds the first selected slot's scheduled time. Actual row times
 * follow 125 ms slots; host completeness bounds lateness, not adjacent gaps. */
struct os_thermal_report {
    uint32_t magic,version,bytes,rows;
    uint64_t epoch,generation,recognition_generation,begin_us,end_us;
    uint32_t overflow,cpu_critical_millicelsius,row_bytes,recognition_ok;
    uint64_t scheduled_first_us;
};
_Static_assert(sizeof(struct os_thermal_reading)==56,"thermal row geometry");
_Static_assert(sizeof(struct os_thermal_report)==80,"thermal report geometry");
/* Maximum report size, from the admitted row storage. */
size_t os_thermal_report_capacity(void);
/* First recognition only. Its header/range and rows remain immutable until
 * power removal. A zero expected generation selects that first window; later
 * requests bind its recognition generation. Pending returns 0; invalid -1. */
int os_thermal_report_copy(uint64_t expected,uint32_t offset,size_t bytes,
    uint8_t *out,size_t *copied,uint32_t *total);
#endif
