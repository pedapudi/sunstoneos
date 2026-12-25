# Design — DMA address-width rules and the path above 4 GiB

**Status** — Implemented and board-verified above 4 GiB for DMA0 data, the system IOMMU (via G2D), SD0, GPU data and the NPU. xHCI, PCIe and Crypto Engine remain unqualified above 4 GiB.

[docs/dma-address-width.md](../dma-address-width.md) is the authoritative specification for per-master limits, `include/dma_address_width.h` constants and guard-matrix qualification. Each device owner validates buffer bounds at admission before any hardware access, and `device_width[]` in `kernel/umem/umem.c` applies the same bounds during ledger placement without runtime bounce buffers.

Board runs above 4 GiB are recorded in [unified-memory.md](unified-memory.md#each-device-has-one-measured-width) and [unified-memory.jsonl](../evidence/unified-memory.jsonl). Historical host emulation measurements (`dma-address-width-host-emulation`) are kept in [dma-address-width.jsonl](../evidence/dma-address-width.jsonl).
