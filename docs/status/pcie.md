# PCIe and NVMe

The Peripheral Component Interconnect Express (PCIe) and Non-Volatile Memory
Express (NVMe) services are implemented as optional services in the common OS
image and start on first open. On port 3-3 with an empty connector, the current
service passed the `DC1SW2` supply check, reached Physical Layer (PHY)
Phase-Locked Loop (PLL) lock, timed out cleanly after 1 s without a link, and
returned to FEL. Physical endpoint enumeration and NVMe drive operation remain
unqualified because no carrier and endpoint have been attached.

## The OS exposes one directly attached device

The [PCIe API](../../include/sunstone_pcie.h) (`ss_pcie_open`, `ss_pcie_info`,
`ss_pcie_config_read`, and `ss_pcie_close`) drives root port `PCIE0` over one
`COMB1` PHY lane routed to the board's 16-pin Flexible Printed Circuit (FPC)
connector. `ss_pcie_open` targets Gen3 (8 GT/s) and records the negotiated link
speed (1, 2, or 3 for 2.5, 5, or 8 GT/s) and lane width in
`struct ss_pcie_info`. It returns `1` when an endpoint answers, `0` when the
link stays down for 1 s after `PERST#` release and cleanup succeeds (an empty
connector and a device that fails to train produce the same `0` result), and
`-1` when startup, readiness, or cleanup fails or when NVMe already holds the
port open. `ss_pcie_config_read` reads aligned 32-bit configuration words
(offsets 0 through 4,092) for function 0 and, on a multifunction device
(`header_type & 0x80`), functions 1 through 7. PCI bridges, switches,
root-port DMA, and endpoint power management have no service path.

The [NVMe API](../../include/sunstone_nvme.h) (`ss_nvme_open`, `ss_nvme_info`,
`ss_nvme_read`, `ss_nvme_write`, `ss_nvme_flush`, and `ss_nvme_close`) runs on
the same owner task (`os-pcie`). `ss_nvme_open(namespace_id)` opens the port if
needed, verifies PCI class `0x010802` on function 0, assigns Base Address
Register 0 (BAR0) within the 96 MiB outbound memory window (`0x22000000`
through `0x27ffffff`), and uses legacy `INTx` interrupts (routed through the
root port's SII block on GIC SPI 152, interrupt ID 184) for completion
notification. The controller must support the NVM command set, 4 KiB minimum
pages (`CAP.MPSMIN == 0`), and queues of at least 2 entries (`CAP.MQES >= 1`).
The target namespace must use a logical block size of at least 512 bytes with
zero metadata bytes per block.

The owner runs one command at a time (queue depth 1 on 2-entry queues), copying
between the caller's buffer and a non-cacheable bounce buffer. Each call splits
transfers larger than `info.max_blocks` into sequential commands bounded by the
smaller of the controller's Maximum Data Transfer Size (`MDTS`), the 513 pages
addressable by `PRP1` plus one 512-entry Physical Region Page (PRP) list page,
and the 65,536-block 16-bit `NLB` field limit. `ss_nvme_read`, `ss_nvme_write`,
and `ss_nvme_flush` block the calling task until completion. Both `ss_nvme_read`
and `ss_nvme_write` require four arguments (`lba`, `blocks`, `data`, and a
non-overlapping `uint32_t *completed_blocks`). `*completed_blocks` reports the
number of consecutive blocks finished by successful commands starting at `lba`
(zero on refusal). Reads leave the caller's buffer beyond `*completed_blocks`
untouched, whereas a failed write command may have modified blocks past
`*completed_blocks`. Call `ss_nvme_flush` to commit volatile write caches. See
the [PCIe and NVMe service design](../os-device-services.md#pcie) for the full
bring-up sequence.

Resource ownership coordinates PCIe with the rest of the SoC.

- **Clocks and power domain.** PCIe leases `PCIE0` and `COMB1` exclusively and
  shares the 24 MHz oscillator, reference, `PERI0` (400 and 600 MHz branches),
  SERDES fabric gates, `SERDES_COMMON`, and power domain 7 (`PCK7`, shared with
  the USB2 host). If the common 100 MHz SERDES clock and reset are not yet set
  (for example after a FEL boot), the port briefly acquires `SERDES_COMMON` and
  `COMB0` exclusively to initialize them and then returns to a shared lease.
  See the
  [USB host clock and reset sequence](../../drivers/usb/a733_usb2_platform.c).
- **Supply and slot control pins.** Before driving the slot, the port verifies
  `DC1SW2` (the VCC-PD supply) enabled at 3.3 V and holds it shared. It then
  drives `PD22` (`PERST#`, active low) and `PD23` (`PCIE_PWREN_H`, carrier slot
  power enable, active high), holding `PERST#` low for 100 ms after both slot
  power-on and PHY PLL lock. The connector's 5 V pins are unswitched on the
  board. Carrier power sequencing and concurrent USB2 host operation still need
  board evidence.
- **DMA memory.** The owner allocates the 6 control pages (admin submission and
  completion queues, I/O submission and completion queues, Identify page, and
  PRP list) and the bounce buffer from non-cacheable device memory below 4 GiB.
  Because `PCIE0` has no configured inbound translation or Input-Output Memory
  Management Unit (IOMMU), the drive accesses identity physical addresses, and
  this 4 GiB allocator bound governs all DMA addresses supplied to the device.
  Physical address reach and post-DMA memory retirement remain unverified on
  hardware.

Failure handling retains hardware ownership conservatively. If link drop,
controller reset, or any lease release fails during shutdown, the
[PCIe owner](../../apps/os/pcie.c) keeps all remaining leases until reboot,
rejects queued opens, and reports failure on subsequent closes. The
[NVMe owner](../../apps/os/nvme.c) keeps both the control and bounce-buffer
allocations reserved until reboot whenever `os_pcie_port_close` fails, even if
the failure occurred after `PERST#` assertion during lease release.

During NVMe startup, the driver enables only PCI memory decoding (`PCI_MEMORY`)
to read `CAP` and `VS` (and `CRTO.CRWMT` on NVMe 2.0 and newer controllers). It
budgets up to 127.5 s (`255 * 500 ms`) per ready transition and rejects
controllers advertising a longer ready-with-media timeout (`CRTO.CRWMT`) before
enabling DMA. Only after programming the admin queues does it write
`PCI_MEMORY | PCI_MASTER` and verify the full 16-bit command register readback.
Host models exercise refused PCI command writes, missing readbacks, and ready
timeout limits using modeled registers and simulated time.

Each queued request carries the generation of its open namespace. The
owner rejects it after a close or reopen, even when the new drive reports
identical geometry. A split transfer gets one I/O allowance per command,
rounded up from the block count, plus shutdown time. Reopen includes closing
the old namespace. Until Identify supplies the new controller’s shutdown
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
   ([storage authorization](../goal.md)).

## Evidence

- [PCIe/NVMe host check](../../checks/pcie-service.py) compiles and runs the
  current `apps/os/pcie.c` and `apps/os/nvme.c` sources under AddressSanitizer
  and UndefinedBehaviorSanitizer with modeled registers, interrupt delivery,
  simulated time, owner calls, and memory. It verifies link and configuration
  readiness, rail refusals, split reads and writes with 512-byte and 4 KiB
  blocks, flush, command and shutdown timeouts, and the `completed_blocks`
  count when a second command fails. The [model](../../checks/pcie-service.c)
  injects failures during interrupt disable, endpoint and controller reset, and
  each lease release, verifying lease and allocation retention across queued
  opens and repeated closes. FreeRTOS scheduler and GIC delivery behavior still
  require native hardware validation.
  [PHY reference comparison](../../checks/a733-pcie-reference.py)
- Run `1797926480718474396-ec97b147` on port 3-3 used revision `8172b6dde` with
  no endpoint attached. The PHY PLL locked in 1,523 µs, `ss_pcie_open` took
  1.105 s including the 1 s link timeout and returned `0`, `ss_pcie_close`
  returned `1` with zero fault, NVMe fields remained zero, and the runner
  verified native retirement and fresh FEL. No rail waveform was measured.
- Run `1797256041174670136-b2d50fa6` on port 3-3 used image revision
  `7ca112914` with no endpoint attached under the earlier rail check. It
  reported open status 0, close status 1, PLL lock at 753 µs, native
  retirement, and normal return.
- The [legacy port models](../evidence/pcie-design.jsonl) and
  [legacy NVMe emulation](../evidence/pcie-nvme.jsonl) record retired drivers
  and images.

[Run records](../evidence/pcie.jsonl)
