#ifndef SUNSTONE_OS_CPU_RETURN_STEP_H
#define SUNSTONE_OS_CPU_RETURN_STEP_H
#include <stdint.h>
/* One bound shared by all registered owners, for both return modes. */
static inline int os_cpu_return_expired(uint64_t now_us,uint64_t since_us,uint64_t limit_us)
{return now_us-since_us>=limit_us;}
/* bounded(): the check that the board is live, which only board.fatal ends (the OS has no end time). The EL3 stop detail
 * tells a stop apart from the record's first failure: 0x744 for board.fatal without a device record, and 0x800 | the source
 * line of the NPU service's first failure (os_npu_first_failure) when the NPU recorded one. 0 means live. (0x736 named the
 * session deadline of older images; tools/a733-crumbs.py still decodes it.) */
#define OS_BOUNDED_FATAL 0x744u
#define OS_BOUNDED_FATAL_NPU 0x800u
static inline unsigned os_cpu_return_bounded_detail(int fatal,unsigned npu_line)
{
    if(fatal)return npu_line?OS_BOUNDED_FATAL_NPU|(npu_line&0x3ffu):OS_BOUNDED_FATAL;
    return 0;
}
#endif
