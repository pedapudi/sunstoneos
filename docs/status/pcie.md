# PCIe and NVMe

The PCIe and NVMe services are implemented in the common OS image. The current
service passed the DC1SW2 supply check, reached PHY lock and returned to FEL
after a link timeout on 3-3. Physical endpoint and NVMe operation remain
unqualified.

## The OS exposes one directly attached device

The [PCIe API](../../include/sunstone_pcie.h) opens PCIE0 on one COMB1 lane at
the sixteen-pin FPC connector. Open targets Gen3 at 8 GT/s and reports negotiated
speed and width. It returns zero when the link stays down through the training
deadline and cleanup succeeds. An attached device can also fail to train.
Open returns −1 if cleanup fails.
The API reads configuration dwords for function 0 and, on a multifunction device,
functions 1 through 7. Bridges, switches, root-port DMA and endpoint power
management have no service path.

The [NVMe API](../../include/sunstone_nvme.h) runs on the same owner task. It
opens one namespace on function 0, assigns BAR0 in the 96 MiB outbound window
and uses legacy INTx for completion notification. The controller must support
the NVM command set and 4 KiB pages. The namespace must use a block format
without metadata. The owner runs one command at a time. It copies between
the application's buffer and a non-cacheable bounce buffer, splitting
requests at the controller's MDTS
limit or the 513 pages addressable by one PRP list. Read, write and flush block
the calling task. Rebuild read and write callers with a fourth argument,
a pointer to a separate `uint32_t` count of confirmed blocks. Reads leave
the buffer beyond that count untouched.
A failed write may have changed more blocks than the count indicates. See the
[PCIe and NVMe service design](../os-device-services.md#pcie).

PCIe leases PCIE0 and COMB1 exclusively and shares stable SERDES clocks and
power domain 7 with the USB host. It reserves the shared SERDES reset and COMB0
exclusively if it needs to initialize the common clock. The port verifies
DC1SW2 at 3.3 V before driving PD22 (PERST#) and PD23 (carrier power enable).
The connector's 5 V is unswitched. Carrier power sequencing and concurrent USB
host operation still need board evidence. See the [USB host clock and reset
sequence](../../drivers/usb/a733_usb2_platform.c).

The owner allocates the queues, PRP list, Identify page and bounce buffer
below 4 GiB. NVMe uses identity physical addresses. The driver programs no
inbound translation or IOMMU confinement, so the allocation limit governs the
addresses the driver supplies. Physical address reach and retirement after
DMA remain unverified.

If reset or lease release fails during shutdown, the [PCIe owner](../../apps/os/pcie.c)
keeps the remaining leases until reboot. It rejects queued opens and reports
failure on subsequent closes. The [NVMe owner](../../apps/os/nvme.c) keeps
both allocations reserved even when only the rail lease remains.

The NVMe driver reads controller capabilities with only memory decoding
enabled. It verifies bus mastering after programming the admin queues.
The host model accepts a 127.5 s ready interval and refuses longer advertised
times before requesting DMA permission. It also exercises refused PCI command
writes and missing readbacks. These checks use modeled registers and time.

## Open work

1. Verify that restoring the inherited GPIO configuration at pin release
   keeps the endpoint quiescent. Exercise shutdown failures through the
   native owner before relying on a returning test with an endpoint.
2. Account for shutdown during reopen and failure, including RTD3E. Check the
   supervisor and bench watchdog against the complete operation. A split
   transfer has one command's extra time in the caller budget. For predictable
   blocking use a single command of at most `max_blocks` until the service
   accounts for each command.
3. When a carrier and endpoint are available, measure the rail and reset
   sequence, then compare a read of up to
   eight blocks from namespace 1 with an independent digest. Supply the
   `/input/nvme-read` marker for that read. The default probe only enumerates. Record
   negotiated speed and fallback, INTx completion, DMA visibility, normal
   and failed shutdown, USB continuity, and return to FEL. Use a device the
   owner designates as scratch for any write testing. The block API checks
   namespace bounds and has no scratch-device gate. Bench read authority and
   microSD write authority grant no NVMe writes. [Storage authorization](../goal.md)

## Evidence

- [PCIe/NVMe host check](../../checks/pcie-service.py) runs the current driver
  sources with modeled registers, interrupt delivery, time, owner calls and
  memory. It covers link and configuration readiness, rail refusals, split
  reads and writes with 512-byte and 4 KiB blocks, flush, and command and
  shutdown timeouts. It checks the completed block count when the second
  command fails. The [model](../../checks/pcie-service.c) injects failures
  during interrupt disable, endpoint and controller reset, and each lease
  release. It checks lease and allocation retention across queued opens
  and repeated closes. Scheduler and GIC behavior need native validation.
  [PHY reference comparison](../../checks/a733-pcie-reference.py)
- Run `1797926480718474396-ec97b147` on 3-3 used revision `8172b6dde`.
  The PHY locked in 1,523 µs. Open took 1.105 s including the link timeout.
  The owner closed without a fault, the NVMe fields stayed zero and the
  runner verified retirement and fresh FEL. No rail waveform was measured.
- Run `1797256041174670136-b2d50fa6` on port 3-3 used image revision
  `7ca112914` with no endpoint. Its output reports open status 0, close
  status 1 and PLL lock observed at 753 µs. The runner validated native
  retirement and normal return. This run used the earlier rail check.
- The [legacy port models](../evidence/pcie-design.jsonl) and
  [legacy NVMe emulation](../evidence/pcie-nvme.jsonl) cover retired drivers
  and images.

<!-- evidence-table:begin -->
2 records in `docs/evidence/pcie.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1797256041174670136-b2d50fa6` | 2026-12-14 | 3-3 | `288c8192ee24` | returned | failed | run_total 35.022 s, pll_lock 753 µs, open_status 0, attached 0, close_status 1 |
| `1797926480718474396-ec97b147` | 2026-12-22 | 3-3 | `97b67bde53a3` | returned | passed | run_total 18.964 s, pll_lock 1523 µs, open 1105.12 ms, open_status 0, close_status 1, attached 0 |
<!-- evidence-table:end -->
