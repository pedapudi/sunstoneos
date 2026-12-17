# PCIe and NVMe

**Status: implemented.**

The OS PCIe service (`apps/os/pcie.c`) prepares the root port and the COMB1 PHY, trains the link toward the vendor Gen3 target and reads the identity of the one directly attached endpoint. The OS NVMe service (`apps/os/nvme.c`) runs one namespace behind it. Both have host and model evidence (`checks/pcie-service.py`); the PHY table is compared with the vendor's executed helper (`checks/a733-pcie-reference.py`).

**Software evidence:** host, emulator, source.

**Board-qualified scope:** None.

No endpoint or NVMe device is available.

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| Root-port open, COMB1 PHY, link training and endpoint identity | host-tested | none | [OS device services](../os-device-services.md#pcie) |
| NVMe namespace behind the port | host-tested | none | [OS device services](../os-device-services.md#pcie) |
| Physical link, endpoint power, interrupts, recovery | open | none; no endpoint is available | open work 1 |

## Open work

1. Qualify the link, endpoint power, DMA visibility and confinement, interrupts, power transitions and recovery once an endpoint is available.
2. Keep the images host-only until PCIe and USB retirement, interrupt restoration and watchdog return meet the shared probe contract.
3. Cover bridges and switches, ASPM, root DMA and physical Gen3 and fallback qualification.

## Evidence

Component document: [OS device services, PCIe](../os-device-services.md#pcie).

Board results are records in `docs/evidence/pcie.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-pcie-20261101.md).

<!-- evidence-table:begin -->
No board result is recorded in `docs/evidence/pcie.jsonl`.
<!-- evidence-table:end -->
