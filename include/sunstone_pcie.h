#ifndef SUNSTONE_PCIE_H
#define SUNSTONE_PCIE_H
/* The PCIe root port (PCIE0 on the COMB1 PHY lane) and the device directly behind it. On the Orange Pi Zero 3W the port
 * reaches the sixteen-pin FPC connector (schematic v1.2 sheet 16): one lane, the 100 MHz reference clock from the SoC, and
 * PERST# on PD22. The connector carries 5 V unswitched. For a carrier with switched slot power, the port drives
 * PCIE_PWREN_H (PD23) high before training and low after asserting PERST# during shutdown. Pin release restores
 * the inherited configuration.
 *
 * An application opens the port to find out whether a device is attached: the open brings the port up from reset, holds
 * the device in PERST# while the PHY starts, releases it, trains the link and reads the device's identity. A board with
 * nothing on the connector gets 0 if cleanup succeeds. Each call blocks until the OS finishes the register work.
 * include/sunstone_nvme.h drives an NVMe drive behind the port. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Bring the port up and train the link. Returns 1 if a device answers or 0 if the link stays down for 1 s after
 * PERST# release (PCIe Base Specification, section 6.6.1) and cleanup succeeds. Startup, readiness or cleanup failure
 * returns -1 (see ss_pcie_info). Reopening restarts the port and device unless NVMe has the drive open, in which
 * case the call returns -1. */
int ss_pcie_open(void);
/* The port and its device. speed and width are the negotiated link (speed 1, 2 or 3: 2.5, 5 or 8 GT/s; the port asks
 * for 3, the controller's max-link-speed in the vendor device tree); class_revision is configuration dword 0x08 (class
 * code in bits 31:8, 0x010802 for an NVMe controller). The times are from PERST# release (link_up_us, ready_us) and from
 * the start of the PHY sequence (pll_lock_us). fault is the first failed step (0 none; enum in apps/os/pcie.c). 1 filled. */
struct ss_pcie_info {
    uint32_t attached;
    uint16_t vendor, device;
    uint32_t class_revision;
    uint8_t header_type, speed, width, target_speed;
    uint32_t pll_lock_us, link_up_us, ready_us;
    uint32_t fault, fault_detail;
};
int ss_pcie_info(struct ss_pcie_info *);
/* One aligned dword of the attached device's configuration space: function 0 to 7 (above 0 only on a multi-function
 * device), offset 0 to 4092. -1 when the port is not open with a device, or the function or offset is out of range. */
int ss_pcie_config_read(unsigned function, unsigned offset, uint32_t *value);
/* Close an open NVMe drive (include/sunstone_nvme.h), stop the link, assert endpoint and port resets and release
 * the pin, clock and rail leases. Returns 1 on success or -1 on failure. A failed port reset or lease release
 * leaves the port unavailable until reboot. */
int ss_pcie_close(void);

#ifdef __cplusplus
}
#endif
#endif
