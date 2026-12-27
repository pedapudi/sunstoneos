# PCIe and NVMe

The common OS image includes optional PCIe and NVMe services. With an empty
connector on 3-3, PCIe passed the DC1SW2 supply check, reached PHY lock
and returned to FEL after a link timeout. Physical endpoint and NVMe operation remain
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
requests at the controller's transfer limit or the 513 pages addressable
by the first page pointer and one PRP list. Read, write and flush block
the calling task. Read and write take a fourth argument,
a pointer to a separate `uint32_t` count of confirmed blocks. Reads leave
the buffer beyond that count untouched.
A failed write may have changed more blocks than the count indicates.
Use `ss_nvme_flush` to commit volatile write caches. See the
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

Each queued request carries the generation of its open namespace. The
owner rejects it after a close or reopen, even when the new drive reports
identical geometry. The wait includes 8 s for each I/O
command, rounding the number of commands up from the block count, plus
shutdown time. Reopen includes closing the old namespace. Until Identify supplies the new controller’s shutdown
latency, the wait allows the full 32-bit range in microseconds.
[Owner and wait calculation](../../apps/os/nvme.c)

## Open work

1. Verify that restoring the inherited GPIO configuration at pin release keeps
   an attached endpoint quiescent. Exercise shutdown failures through the native
   owner before relying on a returning test with a live endpoint.
2. Check the supervisor and bench watchdog budgets on hardware, including
   split transfers, failed startup and the controller's reported Runtime D3
   Entry Latency (`RTD3E`).
3. Once a carrier and endpoint are available, measure the rail and `PERST#`
   timing, then read up to 8 blocks from LBA 0 of namespace 1 and compare the
   64-bit FNV-1a digest against an independent host read. Supply the
   `/input/nvme-read` marker file to [apps/pcie-check/main.c](../../apps/pcie-check/main.c)
   for that read. Without `/input/nvme-read`, the probe only enumerates PCIe
   and never enables endpoint bus mastering. Record negotiated speed and any
   fallback, `INTx` completion, DMA visibility, normal and faulted shutdown,
   concurrent USB continuity, and return to FEL. Run NVMe write tests only on a
   drive explicitly designated as scratch storage by the owner. The block API
   checks namespace bounds and carries no scratch-device gate. Bench read
   authority and microSD write authority grant no permission for NVMe writes
   ([storage authorization](../goal.md#preserve-recovery-and-storage)).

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
- The earlier empty-connector run `1797256041174670136-b2d50fa6` returned
  normally but failed its prediction. Lock took 753 µs against an estimate
  of tens of microseconds, and the report was 232 bytes against 176 expected.
- The [legacy port models](../evidence/pcie-design.jsonl) and
  [legacy NVMe emulation](../evidence/pcie-nvme.jsonl) record retired drivers
  and images.

[Run records](../evidence/pcie.jsonl)
