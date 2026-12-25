# DMA address widths and the path above 4 GiB

**Status** — Address limits are implemented across the unified memory ledger (`kernel/umem/umem.c`), Direct Memory Access controller 0 (DMA0), the system input/output memory management unit (IOMMU), the Graphics Processing Unit (GPU), the Neural Processing Unit (NPU), Secure Digital (SD) storage, the camera, Non-Volatile Memory Express (NVMe) and the Extensible Host Controller Interface (xHCI). Board runs on port 3-1 verified transfers above 4 GiB with physical bit 32, bit 33 and both bits set for DMA0 data, the IOMMU (via G2D), SD0, GPU data and the NPU ([measured widths](designs/unified-memory.md#each-device-has-one-measured-width)). xHCI, Peripheral Component Interconnect Express (PCIe) and Crypto Engine (CE) transfers above 4 GiB remain unqualified on hardware.

The board's 12 GiB of LPDDR5 DRAM occupies physical `0x4000_0000`–`0x3_4000_0000` (3 GiB below 4 GiB and 9 GiB above it), so DRAM addresses use physical bits 32 and 33. Different hardware masters support different physical address widths because of their descriptor fields, page-table formats or bus bridges.

## Each master refuses addresses it cannot reach

Every owner checks buffer bounds at admission, before writing any hardware register, page-table entry or descriptor. The OS maintains no runtime bounce-buffer router for general transfers. In the unified ledger (`kernel/umem/umem.c`), `device_width[]` encodes each master's physical limit and constrains placement to the minimum width across the requested devices.

In the table below, **direct** means the device addresses physical DRAM without the system IOMMU, **IOMMU** means the system IOMMU translates device virtual addresses (IOVAs) into physical DRAM addresses, and **refuse** means the owner rejects buffers past the bound. Widths come from the pinned board kernel (`2ac08e8c`), `sun60iw2p1.dtsi` and A733 User Manual V1.00.

| Master | Width and addressing rule | Where enforced |
| --- | --- | --- |
| DMA0 data (I2S, SPI, UART, RAM copy) | Direct below 2^35. Descriptor parameter bits 13:11 and 17:15 carry source and destination bits 34:32 | `A733_DMA0_DATA_LIMIT` in `drivers/dma/a733_dma.c`, `apps/os/dma.c` and `kernel/umem/umem.c` |
| DMA0 descriptors | Refuse at or above `0xfffff800` (the end-of-chain link marker). The board kernel's `SET_DESC_HIGH_ADDR` (`sunxi-dma.c:142`) packs bits 33:32 into the low two link bits, which is unverified on hardware and unused | `A733_DMA0_DESCRIPTOR_LIMIT` in `drivers/dma/a733_dma.c` and `apps/os/dma.c` |
| DMA1 | Unimplemented | — |
| Crypto Engine (CE) | Direct below 2^40 (5-byte addresses in task descriptors) | `drivers/crypto/a733_ce.c` and `kernel/umem/umem.c` |
| GPU data and tables | Direct through the GPU MMU below 2^36. Firmware objects stay below 4 GiB until separately qualified | `platform/a733/gpu_vm_memory.c` (`PA_LIMIT`) and `kernel/umem/umem.c` |
| NPU | Direct through the NPU MMU below 2^40. Page tables share one 4 GiB physical window, and commands use 32-bit device addresses | `drivers/npu/a733_npu_memory.c`, `a733_npu_controller.c` and `kernel/umem/umem.c` |
| Display engine 0, G2D, deinterlacer, video decoders and encoder, CSI, ISP | IOMMU. Device IOVAs stay below 4 GiB, and backing physical addresses stay below 2^34 (bits 9:8 of directory and leaf entries hold physical bits 33:32) | `A733_IOMMU_IOVA_LIMIT` and `A733_IOMMU_PHYSICAL_LIMIT` in `drivers/iommu/a733_iommu_owner.c` and `kernel/umem/umem.c` |
| SD0 (SMHC IDMAC) | Direct below 2^34 (descriptors store the 32-bit word address shifted right by 2) | `kernel/umem/umem.c` and `apps/os/large_sd.c` |
| xHCI (USB3) | Direct below 2^64 when `HCCPARAMS1.AC64` is 1 (IOMMU bank 0 bypass reaches all DRAM), or below 4 GiB otherwise. Currently bounded below 4 GiB because `AC64` is unread on hardware | `DMA_ADDRESS_32BIT_LIMIT` in `drivers/usb/a733_xhci.c` and `kernel/umem/umem.c` |
| PCIe endpoint DMA (NVMe) | Below 4 GiB because the root port's inbound address width is unpublished | Non-cacheable allocation below 4 GiB in `apps/os/nvme.c` and `kernel/umem/umem.c` |
| USB0 (MUSB) | Programmed I/O (PIO) with no DMA | — |
| EHCI/OHCI | Disabled | — |

## Named limits

[`include/dma_address_width.h`](../include/dma_address_width.h) defines each limit as an exclusive upper bound (`address + bytes <= limit`).

| Name | Value | Meaning |
| --- | --- | --- |
| `A733_DMA0_DATA_LIMIT` | 2^35 | DMA0 data and FIFO addresses |
| `A733_DMA0_DESCRIPTOR_LIMIT` | `0xfffff800` | DMA0 linked descriptors and end-of-chain link marker |
| `A733_IOMMU_PHYSICAL_LIMIT` | 2^34 | Physical addresses of IOMMU spans and page tables |
| `A733_IOMMU_IOVA_LIMIT` | 4 GiB | Device addresses assigned to IOMMU masters |
| `DMA_ADDRESS_32BIT_LIMIT` | 4 GiB | Masters restricted to 32-bit bus addresses |

The IOMMU's 34-bit hardware IOVA space stays private to `drivers/iommu/a733_iommu_owner.c`, where directory indices use IOVA bits 33:22.

## Data path and failure handling above 4 GiB

Buffers above 4 GiB use the same Normal write-back inner-shareable attributes and virtual-address cache maintenance as buffers below 4 GiB, with zero extra copies. IOMMU page tables can sit anywhere below 2^34 because the directory base register stores `physical >> 14`. Each 4 KiB page of a mapped IOMMU span costs one 32-bit leaf word regardless of physical address. Narrow masters (DMA0 descriptors, NVMe, xHCI) allocate directly below 4 GiB.

- **Admission refusal.** An owner that rejects an out-of-range buffer returns an error before any hardware access, retains nothing and stays usable.
- **IOMMU fault.** A hardware fault on a high mapping follows the retention rules in [iommu.md](iommu.md).

## Guard-matrix board qualification

To confirm that a master honors upper physical address bits without dropping or misplacing them, each untested direct or IOMMU master requires three guarded transfers, testing bit 32 only (`0x1_8000_0000`), bit 33 only (`0x2_8000_0000`) and both bits (`0x3_2000_0000`). Guard patterns sit at every other DRAM address sharing the same low 32 bits (for example, `0x2_2000_0000` and `0x1_2000_0000` guard `0x3_2000_0000`) so a truncated address corrupts a guard. Because dropping both bits of a both-bits address lands below `0x4000_0000` in the MMIO window, the both-bits transfer runs only after both single-bit cases pass, and only with the master reading the high buffer into a guarded low buffer after confirming the low alias has no side effect. For xHCI, qualification also requires reading `HCCPARAMS1.AC64` with an attached device.

## Evidence

Inspect formatted tables with `tools/evidence.py table SUBSYSTEM`. Board runs above 4 GiB are listed in [unified-memory.md](designs/unified-memory.md#each-device-has-one-measured-width) and [unified-memory.jsonl](evidence/unified-memory.jsonl). Historical host instruction and code-size measurements for width checks live in [dma-address-width.jsonl](evidence/dma-address-width.jsonl) and [dma-high-memory.jsonl](evidence/dma-high-memory.jsonl).
