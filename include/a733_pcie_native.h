#ifndef SUNSTONE_A733_PCIE_NATIVE_H
#define SUNSTONE_A733_PCIE_NATIVE_H
#include "a733_pcie.h"
struct a733_platform_locks;
struct a733_pcie_native {
    struct a733_pcie_ops operations;
    struct a733_platform_locks *locks;
    struct a733_pcie *port;
    void *owner_task;
    unsigned initialized;
};
/* Bounded address/width filter; Device mappings are supplied by the native
 * boot owner. No endpoint writes, global
 * SERDES reset, shared parent changes, PCK policy or rail writes are allowed.
 */
int a733_pcie_native_address(uintptr_t,unsigned width,unsigned writing);
/* A fault's containment (a733_pcie.c block_off) may clear the port's own resets and gates at any time, a client claimed
 * or not: a 32-bit write to one of those words that only clears, and only those bits, of the word read as old. */
int a733_pcie_native_fault_write(uintptr_t,unsigned width,uint32_t old,uint32_t value);
int a733_pcie_native_init(struct a733_pcie_native *,struct a733_pcie *,
    struct a733_platform_locks *,void *owner_task);
#endif
