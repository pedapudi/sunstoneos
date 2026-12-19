/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_A733_POWER_DOMAINS_NATIVE_H
#define SUNSTONE_A733_POWER_DOMAINS_NATIVE_H
#include "a733_power_domains.h"
/* Device accessors and the service-task wake for the power-domain owner.
 * Reads cover the policy, status and delay-row words of PPU domains 1, 2, 3, 4
 * and 5, CCU 0x5c0, 0x5e0, 0xb20 and 0xb24 and R_CCU 0x1ac; writes cover only the
 * policy and delay-row words and only from the service task. Every access is
 * a733_mmio_*_dsb_sy_both. Init verifies once that each window is an
 * identity Device-nGnRnE mapping; a failed check refuses every access. */
struct a733_power_domains_native {
    struct a733_power_domain_ops operations;
    void *task; /* the service task, also the PMIC provider task */
    unsigned task_priority;
    unsigned initialized, mapped; /* both set by init and never changed */
};
/* Before the scheduler, with the created service task. It runs the mapping
 * check, so the page tables must already map the windows. */
int a733_power_domains_native_init(struct a733_power_domains_native *,void *task);
/* Pure allowlist, shared with checks/power-domains-tree.py. */
static inline int a733_power_domains_native_address(uintptr_t a,unsigned writing)
{
    if(a&3)return 0;
    /* The PPU blocks of the domains the service admits (a733_power_domains.c profiles): 0 (VI) to 5, and 10 (VO1). */
    if(a>=UINT32_C(0x07060000) && a<UINT32_C(0x0706b000)) {
        const uintptr_t block=(a-UINT32_C(0x07060000))>>12,offset=a&UINT32_C(0xfff);
        if(block!=0 && block!=1 && block!=2 && block!=3 && block!=4 && block!=5 && block!=10)return 0;
        return offset==0 || offset==0x170 || offset==0x174 || offset==0xc00 || offset==0xc04 ||
            offset==0xc10 || (!writing && offset==8);
    }
    return !writing && (a==UINT32_C(0x020025c0) || a==UINT32_C(0x020025e0) || a==UINT32_C(0x02002b20) ||
        a==UINT32_C(0x02002b24) || a==UINT32_C(0x070101ac));
}
#endif
