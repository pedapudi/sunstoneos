#ifndef SUNSTONE_OS_PCIE_H
#define SUNSTONE_OS_PCIE_H
/* What the NVMe service (apps/os/nvme.c) uses of the PCIe port (apps/os/pcie.c). Both run their calls on the port's one
 * owner task; everything below runs on that task only. */
#include "device-owner.h"
#include <stdint.h>

extern struct os_owner os_pcie_owner;
/* During registration, include any in-flight NVMe call in the owner's stop bound. */
void os_nvme_register_stop(void);
/* The NVMe service's calls on the port's owner, numbered after the port's own; pcie.c's dispatch hands them to
 * os_nvme_dispatch (apps/os/nvme.c) by a direct call. */
enum { OS_NVME_CALLS=16, OS_NVME_OPEN=OS_NVME_CALLS, OS_NVME_IO, OS_NVME_FLUSH, OS_NVME_CLOSE };
int os_nvme_dispatch(unsigned call, void *arg);
/* Bring the port up (ss_pcie_open): 1 a device answered, 0 nothing attached, -1 fault. */
int os_pcie_port_open(void);
/* 1 when the port is open with a device. */
int os_pcie_port_up(void);
/* ss_pcie_close without the NVMe stop. */
int os_pcie_port_close(void);
/* Configuration space of function 0 of the attached device: an aligned dword, and the 16-bit command register. */
uint32_t os_pcie_config_read(unsigned offset);
void os_pcie_config_write(unsigned offset, uint32_t value);
void os_pcie_command(uint16_t value);
/* Size memory BAR index of function 0 and place it in the port's memory window (decode stays off): its CPU address and
 * size, 1 placed. A 64-bit BAR takes index and index + 1. */
int os_pcie_bar(unsigned index, uintptr_t *base, uint32_t *bytes);
/* Deliver the function's INTx assertions to the owner (os_owner_wait wakes), or stop delivering them; 1 done. */
int os_pcie_intx(int on);
/* Wait, with no interrupt to end the wait, until (register & mask) == value or the time until: 1 met. */
int os_pcie_settled(uintptr_t address, uint32_t mask, uint32_t value, uint64_t until);
/* The NVMe service's side: its stop, which ss_pcie_close runs first (1 stopped or not open); whether it holds the
 * drive (ss_pcie_open refuses then). */
int os_nvme_stop(void);
int os_nvme_running(void);
#endif
