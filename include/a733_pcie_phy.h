#ifndef SUNSTONE_A733_PCIE_PHY_H
#define SUNSTONE_A733_PCIE_PHY_H
/* The COMB1 PHY's PCIe sequence with the internal 100 MHz reference (vendor sunxi-cadence-combophy.c,
 * sunxi_cadence_phy_pcie_internal_100m_init), in drivers/pci/a733_pcie_phy_table.c. A writer writes every entry of
 * a733_pcie_phy_sequence in order, waits for the PHY PLL lock (bit 0 of 0x06c02900), then writes a733_pcie_phy_finish.
 * Each entry replaces the bits of mask with value in the register of the given width (2 or 4 bytes); an entry whose mask
 * covers the whole width is a plain write. */
#include <stdint.h>
struct a733_pcie_phy_step { uintptr_t address; unsigned width; uint32_t mask, value; };
#define A733_PCIE_PHY_LOCK UINT32_C(0x06c02900)
extern const struct a733_pcie_phy_step a733_pcie_phy_sequence[], a733_pcie_phy_finish[];
extern const unsigned a733_pcie_phy_sequence_count, a733_pcie_phy_finish_count;
#endif
