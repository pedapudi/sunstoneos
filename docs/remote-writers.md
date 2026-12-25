# Remote bus masters must be excluded before a cold boot grants memory

A remote writer is any bus master outside the Arm CPU cores that can write
DRAM, including the E902 RISC-V management core, Direct Memory Access (DMA)
controllers, and peripherals with built-in DMA engines. Before the
[stage-2 loader](cold-entry.md#the-stage-2-build-continues-into-the-slot-loader)
copies a verified OS image into memory or grants memory to an application, it
must verify that none of those masters can write DRAM concurrently.

[`a733_remote_writers_excluded()`](../platform/a733/remote_writers.c) reads the
documented reset, clock, and DMA-enable registers through a caller-supplied
read callback and returns a 32-bit bitmask of masters whose exclusion could not
be proved. A return value of zero means every applicable master is excluded.
The checker never writes any register. Its interface is declared in
[`a733_remote_writers.h`](../include/a733_remote_writers.h).

**Status: implemented and host-checked against modeled register states, and
executed in stage 2 during card boots on ports 3-1 and 3-3.** Stage 2 checks
the mask before accessing the microSD card, while the memory qualification
image records the mask under its separate residual-risk contract. The generic
checker marks the Crypto Engine (CE) unproven whenever the boot ROM has
released its resets, while the cold stage-2 monitor additionally accepts the
audited nonsecure SD0 predecessor contract described below. Because OR100 is
absent from the A733 processor inventory, its historical bit 1 stays reserved
and is never set.

## The cold boot chain releases CE reset and may leave DMA0 and storage controllers out of reset

The cold boot chain runs the board Read-Only Memory (ROM), Allwinner's `boot0`,
and then the SunstoneOS cold-entry monitor with its stage-2 loader. The Table
of Contents 1 (TOC1) boot package contains only the SunstoneOS monitor and
omits U-Boot, the shipped Arm Trusted Firmware monitor, and the System Control
Processor (SCP) firmware.

- **E902.** The SCP firmware executes on the E902 RISC-V core, which the
  shipped vendor monitor starts using the four writes listed in
  [the cold-entry record](cold-entry.md#remote-processor-exclusion-needs-the-effective-a733-register-map).
  Although `boot0`'s package parser copies an `scp` item to `0x48100000`, it
  never starts the core. `boot0` contains no literal address for the E902
  configuration block, the CPUIDLE block, or the RISC-V clock and reset
  registers, and its `"arisc"` log strings have no referencing code in the
  binary.
- **Board ROM.** The captured board ROM contains no reference to E902
  registers. Its clock setup at `0x2444` (called from `0xba8`) always flows
  into `0x21cc` and `0x218c`, releasing both CE resets, opening the CE Memory
  Bus (MBUS) gate (bit 2 of `MBUS_GATE_EN_REG`), and opening both CE bus gates.
  The ROM's SPI and raw-NAND routines release DMA0 reset at `0x10d0` and assert
  it again at `0xc91c`. The ROM also touches NAND0, SMHC0, SMHC2, and UFS reset
  registers without proving their final state via literal scan alone.
- **`boot0`.** Among the masters below, `boot0` references only the SMHC0 reset
  register and reads the microSD card through SMHC0's Internal DMA Controller
  (IDMAC). Its instructions alone do not prove that IDMAC stays disabled at
  handoff.

Because literal-pool scans miss addresses computed from unrelated bases, the
runtime checker inspects every master's live hardware registers directly.

## Each master is excluded by documented reset, clock or DMA state

Section numbers refer to the pinned A733 User Manual V1.00. Every Clock Control
Unit (CCU) Bus Gating Reset (`BGR`) register sits at `0x02002000` plus the
offset below, where a reset bit reads `0` when asserted and bit `0` is the bus
clock gate.

| Master | Excluded when | Manual section |
| --- | --- | --- |
| E902 | `RISCV_BGR_REG` (`0x0701021c`) bits 0, 1 and 16 are 0; `RISCV_24M_CLK_REG` (`0x07010210`) bit 31 is 0; CPUIDLE word `0x07050008` bit 0 is 0 | 4.2.5.23, 4.2.5.24 |
| Reserved bit 1 (formerly OR100) | Not an implemented A733 processor; no register access | Manual page 3; datasheet figure 1-1, table 2-1, 3.1 |
| DMA0, DMA1 | Reset asserted (`0x704`, `0x70c` bit 16), or bus gate open, every `DMA_EN_REG` bit 0 clear and `DMA_STA_REG` bits 31 and 15:0 clear | 4.1.6.85, 4.1.6.86, 13.1.7.3, 13.1.7.6 |
| SMHC0 to SMHC3 | Reset asserted (`0xd0c`, `0xd1c`, `0xd2c`, `0xd3c` bit 16), or bus gate open and `SMHC_DMAC` bit 7 (IDMAC enable) clear | 4.1.6.129 to 4.1.6.135, 11.3.8.25, 11.3.9.26 |
| CE | Both resets asserted (`0xac4` bits 16 and 17) | 4.1.6.118 |
| NAND0 | Reset asserted (`0xc8c` bit 16) | 4.1.6.127 |
| UFS | Four resets asserted (`0xd8c` bits 16 to 19) | 4.1.6.138 |
| SPIF (SPI flash controller, which has its own descriptor DMA engine) | Reset asserted (`0xf1c` bit 16) | 4.1.6.167, 11.5.5.7 |
| USB0, USB1, USB2 | All resets asserted (`0x1304` bits 16, 20, 24; `0x130c` bits 16, 20; `0x135c` bit 16) | 4.1.6.195, 4.1.6.197, 4.1.6.202 |
| PCIE0, GMAC0 | Both resets asserted (`0x138c`, `0x141c` bits 16 and 17) | 4.1.6.207, 4.1.6.212 |
| DE0, DI, G2D, EINK | Reset asserted (`0xa04`, `0xa24`, `0xa44`, `0xa6c` bit 16) | 4.1.6.105 to 4.1.6.112 |
| VE | Encoder and decoder resets asserted (`0xa8c` bits 16 and 18) | 4.1.6.116 |
| NPU | Core, AXI and AHB resets asserted (`0xb04` bits 16 to 18) | 4.1.6.120 |
| GPU0 | Reset asserted (`0xb24` bit 16) | 4.1.6.122 |
| CSI | Reset asserted (`0x1844` bit 16) | 4.1.6.245 |
| ISP | Module clock off (`0x1860` bit 31) and ISP MBUS clock masked (`0x5e4` bit 9) | 4.1.6.246, 4.1.6.84 |

Every entry matches the manual's reset default, with DMA0/DMA1 and SMHC0–SMHC3
additionally accepting an out-of-reset engine whose DMA channels or IDMAC read
disabled and idle.

Because the manual documents no dedicated E902 core reset, the E902 rule relies
on `RISCV_BGR_REG` bit 0 gating the RISC-V subsystem bus clock across the
standby Advanced High-performance Bus (AHB) matrix. E902 maps DRAM
`0x40034000`–`0x7fffffff`, which overlaps the application area at `0x41000000`.
CPUIDLE `0x07050008` bit 0 is undocumented and set by the shipped vendor
monitor, so any set bit marks E902 unproven. The checker never reads the gated
E902 configuration block at `0x07032000` because reading a gated peripheral can
stall the bus.

Device registers are read only when CCU shows the block out of reset with its
bus gate open. A block out of reset with a closed bus gate stays unproven
because its internal registers cannot be read safely.

Because `CE_TSR` uses value `0` for channel 0 as well as idle, the CE has no
documented idle register. The generic checker therefore marks an out-of-reset
CE unproven, leaving the cold monitor to apply its predecessor contract. The
Image Signal Processor (ISP) shares the `VIDEO_IN` reset (de-asserted by
default), so its rule checks its module clock and MBUS gate.

A single snapshot is valid only when no programmable agent can restart a
stopped master afterward. Outside the Arm cores, E902 is the only programmable
control processor in the A733 inventory, so callers refuse any nonzero mask.

## Device applicability excludes OR100; CE requires predecessor accounting

Although printed page 2 of the manual depicts both E902 and OR100, page 3 notes
that not every module is present on every SoC and defers to the A733 datasheet.
The A733 datasheet (figure 1-1, ordering table 2-1 covering all three A733
variants, and section 3.1) specifies six Cortex-A55 cores, two Cortex-A76
cores, and one E902 with no OR100.

The manual's interrupt diagram and generated `sun60iw2` U-Boot headers
(revision `b791be842935b27268ae3d00e943a9075495f30a`) define
`SUNXI_CPUS_OR100_CFG_BASE` at `0x07031000`, which is absent from the A733
memory map (where E902 sits at `0x07032000`). Software therefore never probes
or writes `0x07031000`. Enum bit 1 stays reserved so older evidence masks keep
their numbering, and `A733_REMOTE_WRITERS_ALL` omits bit 1.

Because the SunstoneOS TOC1 package omits the vendor monitor, U-Boot, and SCP
firmware, the vendor ARISC startup service never runs, while the E902 runtime
checks still verify its registers.

CE ownership remains required because the ROM releases both CE resets. At
captured ROM address `0xb88`, helper `0x2a0c` reads Security ID (SID) word
`0x030060a0` and branches to uncaptured secure ROM at `0x11000` when nonzero.
The Linux A733 CE v5 driver (revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`) has no safe stop operation, its
removal helper checks only the low byte of task status, and writing zero to
task-load does not cancel work. Any valid initializer must therefore either see
both CE resets asserted or establish that no CE task was submitted since a
clean system reset. Because `boot0` loads stage 2 into DRAM before stage 2
runs, protecting stage 2's own bytes relies on the predecessor contract below.

The cached audit under `~/.cache/sunstoneos/evidence/cold-remote-followup-1026/`
preserves source hashes, excerpts, and ROM instructions.

## Ordinary nonsecure SD boot has a caller-owned entry contract

A cold firmware entry relies on its caller establishing a fresh CE and fabric
lifetime (via power-on or a whole-system reset) before the ROM and `boot0` use
DRAM. CPU-only resets, warm jumps, and preserved FEL sessions do not establish
that fresh lifetime.

The captured ROM attempts SD0 first through `0x2f4` and `0xafe4` (`r0 = 0`,
`r1 = 5`), requiring normal CPU0 entry without redirect, SID security word
`0x030060a0 == 0`, storage BOOT pin high, and a valid `eGON.BT0` header loaded
into SRAM at `0x47000` (checksummed by CPU word sums at `0x3244`). Secure-ROM
dispatch and alternate media lie outside this contract.

`boot0`'s AArch64 handoff at `0x48ee0` preserves that lifetime without
resetting peripherals, and its failure path enters forced FEL at `0x20`. Media
history bytes (`0x47028` and RTC `0x07090120`) detect profile mismatches
without attesting reset history, and `0x49a5c` polls UART commands. The source
audit of the pinned nonsecure ROM and `boot0` path closes control-flow targets
(Thumb IT blocks, callbacks, and jump tables) and confirms that DRAM pattern
tests, training-sequencer writes (at most 83 entries), and peripheral writes
submit zero CE tasks on this trusted route, conditional on caller-owned initial
quiescence.

Only the cold stage-2 monitor (`boot/a733/stage2/admission.c`) applies this CE
exception. Before reading the card, it clears only the CE bit when SID
`0x030060a0` reads zero, BOOT input `0x03000024` bit 8 reads high, SRAM
`0x47004..0x4700b` holds `"eGON.BT0"`, and the low nibble of `0x47028` reads
zero. All other writer bits remain mandatory, and neither path writes CE
registers.

`tools/prepare-microsd-boot.py` pins stock `boot0` and validates the sole
monitor in TOC1 (and any allowed DRAM restore derivative). Before `init_DRAM`,
`boot0` routine `0x49ab4` also reads 2 KiB of vendor DRAM parameters at Logical
Block Address (LBA) `0x5fb0` (byte offset `0xbf6000`), which can replace the
32 header parameter words if its magic, checksums, and SID match. The optional
card restore hook checks the resulting live parameters at `0x831f8` after
board setup and returns `STRAP = 6` to trigger full-training fallback if a
differing record is present (verified across four instruction-model cases).

Audit artifacts live under `~/.cache/sunstoneos/evidence/cold-ce-lineage-1026/`.
Stage 2 has executed this remote-writer check during runner-requested card
boots on ports 3-1 and 3-3 and an earlier-format power-on boot on port 3-3,
while autonomous cold-boot qualification with the current sparse-slot loader
remains open.

## No source defines a safe stop procedure

`a733_remote_writers_excluded()` stops nothing. Although the manual describes
DMA resets (`SMHC_CTRL` bit 2, `SMHC_DMAC` bit 0) and channel pause bits
(`DMA_PAU_REG`), it does not guarantee that those bits drain in-flight DRAM
writes. The ROM's DMA0 stop routine (`0x1090`) and reset assertion (`0xc91c`)
and reversing the vendor monitor's E902 writes similarly lack proof of memory
drain, so callers refuse rather than attempting an unproven stop.

## The stage-2 loader checks before reading the card

Stage 2 invokes the checker at Exception Level 3 (EL3) before touching SD0,
performing one aligned 32-bit Memory-Mapped I/O (MMIO) load per callback, and
refuses any nonzero mask before copying slot data. After admission, the SD
driver establishes controller ownership before enabling IDMAC.

```c
static int mmio_read(void *context, uint64_t address, uint32_t *value)
{
    (void)context;
    *value = *(volatile const uint32_t *)(uintptr_t)address;
    return 1;
}
const struct a733_remote_writers_ops ops = {mmio_read, 0};
uint32_t unproven = a733_remote_writers_excluded(&ops);
```

## Memory qualification retains its separate residual-risk contract

The memory qualification monitor samples the mask once at EL3 before EL1 entry
and stores it in its result record. Its historical exception mask allows bits
1, 4, and 12 (reserved OR100, CE, and USB0), with bit 1 always clear in new
samples. USB0 is out of reset because the ROM's FEL loader uploaded the image
using programmed I/O and stops running before the image executes. Because an
unexcluded CE or USB0 write could masquerade as a DRAM fault, memory
qualification still requires explicit acceptance of that residual risk
([memory-qualification.md](memory-qualification.md#host-side)).

## Checks

[checks/remote-writers-model.py](../checks/remote-writers-model.py) compiles
`platform/a733/remote_writers.c` with the standalone-boot flags and runs it in
Unicorn against modeled register values with the E902 configuration block
unmapped. Its 113 cases cover reset defaults, the vendor monitor's E902 start
writes (combined and individually), `boot0`'s SD controller state, every DMA
channel and status bit, every listed reset bit, read failures, and missing
callbacks, verifying zero register writes and no out-of-set reads.

The separate literal-pool survey pinning `boot0`, the captured board ROM, the
manual text, and the datasheet text by SHA-256 has no retained check script.

```sh
~/.cache/sunstoneos/venv/bin/python checks/remote-writers-model.py --output /new/directory/model
```
