# The A733 boot ROM and boot0 vendor binaries

The Allwinner A733 starts from an on-chip mask boot ROM (BROM) that SunstoneOS
cannot replace. The board's microSD boot package begins with a vendor
first-stage loader, `boot0`, which SunstoneOS reuses both in a RAM wrapper for
FEL DRAM bring-up and behind a recovery gate for autonomous microSD card boot.
This document records what those binaries do so developers can rely on them,
reimplement parts, or resolve peripheral ownership without disassembling them
again. The [vendor firmware overview](README.md) pins each binary and provides
the fetch commands.

Each fact carries one of three labels (`observed`, `confirmed on a board`, or
`inferred`) and a citation `HASH@X`, as defined in the
[overview](README.md#evidence-labels-and-citations). Boot ROM citations give
ROM addresses, and `boot0` citations give load addresses (file offset plus
`0x47000`). Full inventories stay outside Git under
`~/.cache/sunstoneos/evidence/vendor-firmware-20261025/boot/`, while curated
extracts live under [`data/`](data/). No disassembly listing or binary byte
sequence appears here.

Related SunstoneOS records cover the surrounding boot path.

- [boot.md](../boot.md) describes the cold-start sequence and physical bring-up
  probes.
- [cold-entry.md](../cold-entry.md) describes the SunstoneOS EL3 payload and
  handoff capture.
- [card-boot.md](../designs/card-boot.md) describes the patched `boot0` card
  first stage and recovery gate.
- [boot-slots.md](../boot-slots.md) describes the two-slot card layout.
- [microsd-boot-package.md](../microsd-boot-package.md) describes host
  packaging of card images.
- [watchdog.md](../watchdog.md) describes the forced-FEL reset path and
  captured board ROM.

## Identity and provenance

| Binary | Role | SHA-256 | Size | Load address |
| --- | --- | --- | --- | --- |
| FIXS-BROM | Reset, media boot and FEL dispatch | `3a2a7d28…` | 69,632 B | `0x00000000` |
| NS-BROM | USB FEL device-side protocol | `95be69c9…` | 45,056 B | `0x00017000` |
| boot0 | First-stage loader | `829ea8e3…` | 245,760 B | `0x00047000` |
| boot0, 1800M variant | Same clock, PMIC and parser code; other DRAM tables and training code | `d2a9bccc…` | 245,760 B | `0x00047000` |
| Board BROM capture | FIXS-BROM read from the original board | `a8e31821…` | 69,632 B | `0x00000000` |

The two BROM images come from the published `smaeul/sunxi-blobs` dump at
revision `42aabf4f2c93158a0cd88a000f9af56ce024882a`, path `sun60iw2p1/`, decoded
from hexadecimal to binary. The manual's memory map places FIXS-BROM at
`0x00000000`–`0x00010FFF` (68 KiB), a high-security HS-BROM at
`0x00011000`–`0x00016FFF`, and NS-BROM at `0x00017000`–`0x00021FFF` (44 KiB)
(A733 User Manual V1.00, section 2). The published FIXS dump and the board
capture (`a8e31821…`) cover the same 68 KiB region. Thirteen words in their
first 1 KiB differ, while the reset and redirect code through offset `0x228`
is identical. The board therefore runs a close revision of the published ROM
(confirmed on a board, `~/.cache/sunstoneos/evidence/rom-copy-20261016-084055/`).
The board capture was read through the FEL tool's `memmove` command, which
copies ROM through SRAM, because a direct FEL read at address zero is refused
([watchdog.md](../watchdog.md#captured-board-rom-and-reset-ownership)). The
HS-BROM and the secure BROM Monitor are not in either dump.

boot0 comes from the Orange Pi build repository
`orangepi-xunlong/orangepi-build` at revision
`a95129bf30ea11886cc35f08ebb3e69695a26656`, path
`external/packages/pack-uboot/sun60iw2/bin/`. The fetch commands for every
binary here are in the [vendor firmware overview](README.md).

`boot0`'s header is an `eGON.BT0` block (observed, `829ea8e3@0x47000`–`0x47040`).

| Header offset | Field |
| --- | --- |
| `0x0` | Branch to the reset stub |
| `0x4` | Magic `eGON.BT0` |
| `0xc` | Additive 32-bit checksum, stock value `0x2fce7bb3` |
| `0x10` | Length `0x3c000` |
| `0x18` | Run address `0x47000` |
| `0x38` | 128-byte DRAM parameter block, overwritten at run time |

The `1800M` variant differs only in the DRAM parameter tables, DRAM training
code, and checksum. All 113 differing byte runs between `829ea8e3…` and
`d2a9bccc…` lie in the DRAM tables starting at `0x47374` and in the training
code, with zero differences in the clock, PMIC, or package-parser code
(observed). The source for `boot0` is not published.

## The boot ROM (BROM)

The BROM runs first on Cortex-A55 core 0 at reset. It handles two paths. Media
boot loads and verifies `boot0` from non-volatile storage, and FEL provides
the USB recovery protocol used to upload bench images (A733 User Manual V1.00,
section 3.1). Curated function and register inventories are in
[`brom-functions.json`](data/brom-functions.json),
[`brom-ns-functions.json`](data/brom-ns-functions.json),
[`brom-mmio.json`](data/brom-mmio.json), and
[`brom-tables.json`](data/brom-tables.json).

### Reset path and core selection

At the reset vector (offset `0x44`), core 0 continues into common
initialization while secondary cores read their `MPIDR` affinity and jump
through an eight-entry vector table based at `0x070501c4` in the CPUIDLE block
(observed, `a8e31821@0x44`–`0x178`). Before that dispatch, two software-redirect
checks run on core 0. When `0x070501c0` holds `0xfa50392f`, the ROM loads the
program counter from `0x070501c4`, and when the low 16 bits of `0x070501d4`
equal `0xefe8`, it loads the counter from `0x070501d8` (observed,
`a8e31821@0x164`, `0x1f0`, with literals at `0x2c0` and `0x2d4`). A board read
found all four words zero (confirmed on a board,
`rom-copy-20261016-084055/recovery-registers.json`).

### Boot-media order and selection

The ROM reads a `BOOT_MODE` bit to select between a General-Purpose ADC
(GPADC) pin selection and an eFuse selection of the boot medium (A733 User
Manual V1.00, section 3.1.3). The media walker tries controllers in a fixed
order and, on the first controller that returns a valid `boot0` header, copies
`boot0` to `0x47000` (observed, `a8e31821@0xa00`–`0xad8`). The try order and
GPADC fallback order are recorded in [`brom-tables.json`](data/brom-tables.json).
The Orange Pi Zero 3W boots from microSD controller `SMHC0`, and neither board
has eMMC or UFS populated ([handoff.md](../handoff.md)).

### FEL entry and protocol

Before trying storage, the media-boot top level samples the FEL pad by reading
bit 8 of `SYSCTRL 0x03000024` four times and entering FEL on four low samples
(observed, `a8e31821@0x10134`, reached from `0xb30`). A board read of
`0x03000024` returned `0x00000101`, meaning the sampled bit was high so the
ROM continues to storage (confirmed on a board, `rom-copy-20261016-084055/`,
and [watchdog.md](../watchdog.md)). The forced-FEL entry at offset `0x20`
zeroes shared SRAM from `0x44000` to `0xf3fff`, sets a selector, and branches
to the FEL dispatcher at `0x2514`, bypassing the pad sample (observed,
`a8e31821@0x20`–`0x40`, `0x2514`).

The USB device side runs in `NS-BROM`, which presents a DesignWare USB gadget
answering the Allwinner FEL protocol (a 16-byte request whose first halfword
selects the command). The dispatcher serves version, control read and write,
legacy execute, and windowed upload, download, and run commands, checking
every memory address against a four-entry allowlist before access (observed,
`95be69c9@0x19f40`, allowlist table at `0x21370`). The command list and
allowlist extents are in [`brom-tables.json`](data/brom-tables.json). The
identity response reports SoC `0x00001903`, protocol version 1, and scratchpad
`0x000ee800` (observed, `95be69c9@0x1a2c8`, confirmed on a board in
`~/.cache/sunstoneos/evidence/ddr-20261015-223537/`).

### SRAM, stack and the shared-SRAM routing

The FEL stack and scratchpad live inside the 512 KiB shared SRAM. The allowlist
names `0x000f0f00`–`0x000f3400` as the FEL stack region and
`0x000f3500`–`0x000f3ffc` as upper scratch, with the scratchpad at `0x000ee800`
(observed, allowlist table `95be69c9@0x21370`). The ROM's own stack sits in
this SRAM as well.

Before its boot dispatch, the ROM sets bit 1 of `SYSCTRL 0x03000008`, routing
the 512 KiB shared SRAM (`0x00074000`–`0x000f3fff`) to the CPU instead of the
NPU (inferred from the instruction sequence and reported in
[NPU backsolve](../reference-backsolve-npu.md), as the manual omits this bit).
A board read of `0x03000008` returned `2` on both boards after a FEL boot
(confirmed on a board,
`~/.cache/sunstoneos/evidence/board-session-20261025-4/port-3-1/bb9-read/` and
`board-session-20261025-3/port-3-3/`). In the vendor Linux boot chain, U-Boot
clears bit 1 to hand the SRAM to the NPU. Under SunstoneOS,
`drivers/npu/a733_npu_startup.c` clears bit 1 while NPU resets are held and
restores it to CPU ownership on local stop and fault containment.

### Registers the BROM initialises

During its clock-init routine (offset `0x21cc`), the ROM programs the `CPU-L`
and `DSU` phase-locked loops (PLLs), leaving `CPU-B` untouched. It reads a
two-bit speed grade from bits 15:14 of RTC/boot register `0x07090160`, selects
a base multiplier (25 for grade 1, 19 for grade 2, otherwise 20), and scales it
by a grade multiplier (observed, `a8e31821@0x21cc`, `0x13f4`). Routine `0x1898`
then calls the PLL writer at `0x1774` twice with that multiplier `N`, targeting
`0x08871000` (`CPU-L`) and `0x08873000` (`DSU`), the two PLL addresses in its
literal pool (`0x1f78`–`0x1fa0`). Routine `0x1af0` selects both muxes, and
`0x1960` programs a fourth PLL word at `0x08870000` on one branch. No routine
or literal touches `0x08872000` (`CPU-B`). The clock registers sit in the
`CPU_PLL_CFG` block at `0x08870000`.

| Address | Value on the board | Written by | Purpose |
| --- | --- | --- | --- |
| `0x08871000` ctrl | `0xf8802600` (N=38) | ROM, on every ROM entry | CPU-L PLL enable, N, and lock |
| `0x0887101c` mux | `0x03010000` (src 3, P=2) | ROM | CPU-L runs from its PLL ÷2 |
| `0x08873000` ctrl | `0xf8802600` (N=38) | ROM | DSU PLL |
| `0x0887301c` mux | `0x03010105` (src 3, P=2) | ROM | DSU runs from its PLL ÷2 |
| `0x08872000` ctrl | `0xf8802700` (N=39) | boot0 board setup | CPU-B PLL |
| `0x0887201c` mux | `0x03000000` (src 3, P=1) | boot0 board setup | CPU-B runs from its PLL ÷1 |

The values in the table are confirmed on a board
(`~/.cache/sunstoneos/evidence/cpu-clock-initial.json` and
`board-session-20261025-1/port-3-3` bundle 14), giving a computed `CPU-L` rate
of 26 MHz × 38 ÷ 2 = 494 MHz. Any reset or forced-FEL return re-enters the
ROM, which writes `CPU-L` and `DSU` back to these words while leaving `CPU-B`
unchanged (in `board-session-cpu-top-opp-7/port-3-3`, after an image raised all
three to their top points, the next image read `CPU-L` and `DSU` at
`0xf8802600` and `CPU-B` still at `0xf8804d00`, 2002 MHz). `CPU-B`'s boot word
comes from `boot0`'s board setup, which SunstoneOS runs once per power cycle
during cold DDR bring-up. That setup also raises `CPU-L` to
`0xf8802700`/`0x03000000` (1014 MHz) and `DSU` to `0xf8801e00`/`0x03000105`
(780 MHz). Because the DDR wrapper returns to the live FEL instance with
`bx lr` without re-entering the ROM, the wrapper restores `CPU-L` and `DSU` to
the ROM clock point before returning
([FEL clock point](../designs/dram-training-restore.md#the-wrapper-returns-cpu-l-and-the-dsu-to-the-rom-clock-point)).

The ROM also sets the progress record at `0x07090304`, resets `MBUS_CLK_REG`
(`CCU +0x588`) to 400 MHz (`0x84000000`) in routine `0x2084`, and opens module
gates including both Crypto Engine bus gates in its secondary clock setup
(observed, `a8e31821@0x264`, `0x2084`, `0x2444`, documented in
[remote-writers.md](../remote-writers.md) and
[mbus-restore.md](../designs/mbus-restore.md)). The complete recovered MMIO map
is in [`brom-mmio.json`](data/brom-mmio.json).

### Secure-boot checks and the state left for clients

The published dumps hold the normal BROM without the BROM Monitor. The manual
states that secure boot verifies `boot0` with ECDSA (256-, 384-, or 521-bit) or
RSA (2048-, 3072-, or 4096-bit) signatures and SHA-256 or SHA-512 hashes,
executed inside the absent BROM Monitor (A733 User Manual V1.00, section 3.1,
and `3a2a7d28…` holds no signature constants). The FEL dispatcher reads a SID
security word at `0x030060a0` and configures an `SMC0` secure-region default
(observed, `a8e31821@0x2a0c`, `0x24d8`). On exit, the ROM leaves five pieces
of hardware state.

- The 512 KiB shared SRAM routed to the CPU (`SYSCTRL 0x03000008` bit 1 set).
- `CPU-L` and `DSU` PLLs at the ROM rate (494 MHz) and `CPU-B` at its previous
  setting, plus `MBUS_CLK_REG` at 400 MHz after forced-FEL return.
- The Crypto Engine clocked and out of reset.
- The FEL stack and scratchpad live in SRAM for a FEL client.
- For media boot, `boot0` copied to `0x47000` and entered in AArch32.

[remote-writers.md](../remote-writers.md) records which bus masters the ROM
leaves out of reset based on the constant scan.

## boot0

`boot0` is the vendor first-stage loader. SunstoneOS calls `boot0`'s
board-setup, `init_DRAM`, and NSI interconnect routines from a RAM wrapper on
FEL boots ([boot.md](../boot.md)), runs `boot0` behind the recovery gate on
autonomous microSD card boots ([card-boot.md](../designs/card-boot.md)), and
reuses its TOC1 parser and BL31 handoff as a model for stage-2 cold entry
([cold-entry.md](../cold-entry.md)). The curated inventories are
[`boot0-functions.json`](data/boot0-functions.json),
[`boot0-mmio.json`](data/boot0-mmio.json), and
[`boot0-tables.json`](data/boot0-tables.json).

### Entry contract

The ROM enters `boot0` at `0x47000`, which branches to the reset stub at
`0x47b00`. The stub enters AArch32 supervisor mode, clears the MMU-enable,
alignment, data-cache, and instruction-cache bits of `SCTLR`, sets the stack
to `0x8d000`, clears BSS, and calls `main` at `0x5e158` (observed,
`829ea8e3@0x47b00`–`0x47b5c`). `boot0` therefore expects caches and
translation off with a usable SRAM stack, and SunstoneOS's RAM wrapper
reproduces that state before calling into the binary
([boot/a733/ddr-entry.S](../../boot/a733/ddr-entry.S)).

### Clock and PLL setup

`main` calls board setup at `0x48fac`, which reads the chip-version nibble at
`SYSCTRL 0x03000024`, selects a target rate, and calls the CPU-PLL routine at
`0x491b8` (observed, `829ea8e3@0x48fac`, `0x491b8`). That routine first sets
bit 24 of the CCU PLL control words listed in a table at `0x49484`, including
`PLL_GPU` (`0x020020e0`) and `PLL_NPU` (`0x020022a0`). Both words then read
`0x41104500` on the board where the manual gives a `0x40104500` default, and
both PLLs stay disabled (observed, `829ea8e3@0x491d4`–`0x49220`, documented in
[GPU backsolve](../reference-backsolve-gpu.md) and
[NPU backsolve](../reference-backsolve-npu.md)). It then programs the `CPU-L`,
`CPU-B`, and `DSU` PLLs unless bit 14 of `0x07090160` is set, in which case it
leaves them at the ROM setting (observed, `829ea8e3@0x49224`–`0x49242`,
literal `0x07090160` at `0x494b8`).

| Address | Value | Order | Delay | Purpose |
| --- | --- | --- | --- | --- |
| mux `…101c/201c/301c`, PLL ctrl `0x08871000/2000/3000` | park mux on 24 MHz, gate output | first | 20 µs | safe reprogramming |
| PLL ctrl | write N (bits 15:8) | next | 20 µs | set multiplier |
| PLL ctrl | set update bit 26 | next | wait clear + 3 lock reads | apply, no timeout |
| PLL ctrl | ungate output | next | 20 µs | release |
| mux `…101c/201c/301c` | select source 3 (own PLL) | last | 20 µs each | run core from PLL |

The rates and board-observed PLL words are in
[`boot0-tables.json`](data/boot0-tables.json) and match the BROM table above.

**The N=38 rate.** `CPU-L` runs at 494 MHz because its PLL word holds `N=38`
with a post-divider of 2 (`26 MHz × 38 ÷ 2 = 494 MHz`). `N=38` is computed at
run time rather than stored as a literal. BROM clock-init reads the speed grade
from bits 15:14 of `0x07090160`, selects base multiplier 19 for grade 2, and
doubles it to 38 (inferred from `a8e31821@0x21cc` and `@0x13f4`, agreeing with
board PLL word `0xf8802600`). `CPU-B` runs at 1014 MHz with `N=39` and a ÷1
post-divider. Because `0x07090160` bit 14 is clear on the board, `boot0`
reprograms all three PLLs, and every subsequent ROM entry rewrites `CPU-L` and
`DSU` back to `N=38` while leaving `CPU-B` at `boot0`'s `N=39`.

### PMIC rails over TWI

`boot0` configures the AXP8191 PMIC over Two-Wire Interface (TWI) using a
36-regulator table at `0x81e98` that stores each rail's name, voltage range,
voltage register, and enable bit (observed, `829ea8e3@0x81e98`, file offset
`0x3ae98`, tabulated in [`boot0-tables.json`](data/boot0-tables.json)). The
bus is `R_TWI` at `0x07083000`, 400 kHz, 7-bit address `0x36`. `boot0` detects
the PMIC by reading register `0x0e` and requiring `0x03` (the AXP8191 chip ID
in pinned U-Boot `pmu_axp8191.c`) without consulting the header's `power_mode`
byte (observed, `829ea8e3@0x5d940`). Every PMIC write runs through `0x4af3e`,
called only from `0x5d760` and `0x5d940`.

The cold path makes twelve writes in order (observed in disassembly, with
emulated values from `~/.cache/sunstoneos/build/card-boot-1111/boot0-pmic/`).

| # | Register | Write | Result | Caller |
| --- | --- | --- | --- | --- |
| 1 | `0x10` | read, set bit 3 | DCDC4 (GPU) enabled, voltage unchanged | board setup `0x48fac` → `0x5d940` |
| 2 | `0x13`–`0x1a` | read, set bit 7, eight writes | Bit 7 of DCDC2–DCDC9 voltage registers set, voltage field kept, bit 7 meaning unknown | same |
| 3 | `0x13` | voltage code `0x1e` | DCDC2 800 mV (840 mV code `0x22` only if header byte `0x47028` has low nibble 2, which the pinned header lacks) | board setup → `0x5d760` |
| 4 | `0x10` | read, set bit 1 | DCDC2 enabled after setting voltage | same |
| 5 | as 1 and 2 | repeated | Detect sequence runs a second time | `0x49004` → `0x5d744` |
| 6–7 | `0x18`, `0x10` | code `0x3e`, set bit 6 | DCDC7 1120 mV, enabled | DRAM supply `0x4b618`, parameter set 5 |
| 8–9 | `0x3a`, `0x22` | code `0x18`, set bit 6 | ELDO1 1100 mV (1120 mV requested, 25 mV steps), enabled | same |
| 10–11 | `0x17`, `0x10` | code `0x06`, set bit 5 | DCDC6 560 mV (`boot0` logs `DRAM_VCC 560`), enabled | same |
| 12 | `0x49` | write back `old & 0x18` | Status clear (only when the boot-key GPIO reads active) | `main` → `0x4b290` |

No write has a trailing delay, and the first TWI transaction waits 1 ms after
controller reset. `boot0` writes no CPU rail, so `DCDC3` (`CPU-B`) and `DCDC5`
(`CPU-L` and `DSU`) keep their PMIC power-on default of 800 mV (confirmed on a
board, `board-session-20261025-1/port-3-3` bundle 15, and
[CPU backsolve](../reference-backsolve-cpu.md)). The FEL DRAM wrapper calls
the same board-setup and DRAM routines and therefore performs writes 1 to 11,
while write 12 runs only from `main`. The consumers of `DCDC6`, `DCDC7`, and
`ELDO1` are unnamed in the device tree and inferred as DRAM rails from the log
line. Parameter-set word 25 bit 20 or word 22 bit 16 would select `DCDC8` and
`ELDO2` or 1200 mV instead, and set 5 sets neither.

### DRAM training

`boot0` stores up to 15 DRAM parameter sets in a table at `0x47374` and chooses
one using a GPADC channel and GPIO per `sys_config` `dram_select_para`
(observed, selector `829ea8e3@0x4b2e8`, thresholds
`[163,382,608,811,1050,1315,1569,1800]`). Three sets are populated (all
LPDDR5), and the board selects set 5 (confirmed on a board by log line
`vaild para:4  select dram para5`). `init_DRAM` at `0x49bdc` sets `PRCM`
`0x07010250` bit 0, programs mode registers, runs per-P-state training, and
scans rank and size (observed, `829ea8e3@0x49bdc`).

The loader writes the trained 128-byte parameter block back in memory. On the
board, training selects the 2040 MHz LPDDR5 set with `DRAM_VCC` at 560 mV and
four trained P-states (2040, 1165, 816, and 408 MHz), returning result code 7,
size 12,288 MiB, `para1 = 0xa11a`, `para2 = 0x30001001`, and
`dram_tpr13 = 0x10065` (confirmed on a board in
`~/.cache/sunstoneos/evidence/ddr-20261015-223537/firmware.log` and
`dram-parameters.bin`, tabulated in [`boot0-tables.json`](data/boot0-tables.json)).
SunstoneOS calls this path through its wrapper without reimplementing training
([dram.md](../dram.md), [boot.md](../boot.md)).

The trained block stays in RAM. `boot0` updates its buffer at `0x831f8` and
copies it into the monitor header without writing to the card (observed,
`829ea8e3@0x5e2c4`). The PHY at `0x0a900000` follows the Synopsys DesignWare
LPDDR4/5 PHY interface, running training firmware once per P-state in the order
1165, 816, 408, and 2040 MHz, where 2040 MHz takes 4.4 of the 5.1 s total
(inferred from `829ea8e3@0x4f47c` and `@0x59d00`, timing confirmed across 58
board logs). `dram_tpr13` bit 2 selects all four P-states when set and P-state
0 alone when clear (observed, `@0x55990`). `boot0` also reads a 2 KiB boot
parameter region from card sectors 24,496–24,499 and trains from it when valid.
With `dram_tpr10` bit 29 set (as in set 5), `boot0` saves trained `Vref` and
`MR14`/`MR15` values into words 32–51 on every boot and clears the bit
(confirmed on a board, `board-session-20261025-21`), and `dram_tpr1` bit 31
reuses them as training inputs while still running training (observed,
`@0x49ab4`, `@0x576e4`, `@0x5a08e`). See
[DRAM fast-boot design](../designs/dram-fast-boot.md).

### What boot0 parses from the boot package

The package parser at `0x5dc80` loads a TOC1 container and verifies magic
`0x89119800` and an additive checksum that treats the checksum field as
`0x5f0a6c39` during summation. It walks items by name (observed,
`829ea8e3@0x5dc80`, `@0x5dc30`, with stock names `u-boot`, `monitor`, and `scp`
in `~/.cache/sunstoneos/sources/board-boot/boot_package.cfg`). For each matched
item it copies the payload to its run address and records the pointer. It takes
the BL31 load address from payload offset `0x2c` instead of TOC `run_addr`,
overwrites that word with the DRAM size in MiB, and copies the DRAM parameter
block and header fields into the BL31 header (observed,
`829ea8e3@0x5dc80`–`0x5e0fc`, detailed in [cold-entry.md](../cold-entry.md) and
[`boot0-tables.json`](data/boot0-tables.json)).

### Handoff to BL31 and the SCP image

`main` dispatches the next stage by type, branching to BL31 (with BL31, U-Boot,
and OP-TEE base pointers), OP-TEE, U-Boot, or an RTOS (observed,
`829ea8e3@0x5e158`, `@0x6055a`–`0x605f7`). The BL31 jump requests an AArch64
warm reset passing the mutated BL31 header (DRAM size at `+0x2c`, DRAM
parameters at `+0x30`, and U-Boot and OP-TEE entry pointers at `+0x10` and
`+0x18`, modeled in [cold-entry.md](../cold-entry.md)). `boot0` copies an `scp`
item to DRAM at `0x48100000` without starting the E902 core or referencing E902
start registers (observed, [remote-writers.md](../remote-writers.md)). Its
`SMHC0` handoff call reaches a stub returning 0, leaving the SD controller,
clock, and pins in `boot0`'s transfer state ([boot-slots.md](../boot-slots.md)).

### boot0 takes the same path after a watchdog reset as after a power-up

`boot0` reads no reset-source or reset-status register and has no
standby-resume path. Its code contains no `WDT0` address (`0x0205xxxx`) and no
ROM redirect address (`0x070501c0`, `0x070501c4`, `0x070501d4`), so it never
reads, reconfigures, or disarms `WDT0`. It reads four persistent state sources
after a `WDT0` reset, none of which selects a standby resume path (observed,
`829ea8e3`).

- **RTC general-purpose words 0–7.** Routine `0x4a990` prints each nonzero word
  and tests only `GP2` (`0x07090108`). Value `0x5aa5a55a` selects FEL
  (`0x4a9b4`), and `0x5aa55aa5` performs a crashdump handshake (writing
  `0x5aa55aa6`, waiting for `0x5aa55aa7`, then entering FEL at
  `0x4a9ca`–`0x4a9e2`). Before entering FEL, `main` clears `GP2` (`0x4aa08`).
  Any other value continues normal boot.
- **The RTC clock-source control word `LOSC_CTRL` (`0x07090000`).** The
  CPU-PLL routine at `0x491b8` reads it at `0x49394`. With bit 0 clear, the
  internal RC oscillator selected, boot0 sets the crystal gain bits 3:2 and
  stores the word without the `0x16aa` key (`0x4947e`, store at `0x493de`), so
  the source stays on the RC. With bit 0 set, the 32.768 kHz crystal
  selected, a keyed store clears bits 0 and 14 (RC, automatic switch off). boot0
  then sets the gain bits, calls its delay routine `0x48d80` with argument 50,
  and stores the word with `0x16aa4001` set (crystal and automatic switch).
  This store is the only boot0 write that can change the clock WDT0 counts in
  configuration 1 (A733 User Manual V1.00, sections 8.3.6.5 and 9.1.7.1).
- **The DCXO control word `0x07090160`.** Bit 14 (read at `0x49224`) skips
  the CPU-PLL setup and bit 15 selects one of two PLL programs.
- **The PMIC.** At TWI address `0x36` boot0 requires chip ID 3 in register
  `0x0e` (`0x5d940`). It then sets bit 3 of register `0x10` and bit 7 of
  registers `0x13`–`0x1a`. Repeating these settings does not change them.

Every failure in `main` (board setup, the volume-key check, DRAM training or
the package load) reaches the message "Failed preparing the second boot" at
`0x5e1b8`. That path invalidates the branch predictor and branches to ROM
`0x20`, the forced-FEL entry (`0x5e1d0`, `0x48ec6`). boot0 has no path that
parks the CPU. Its DRAM path sets bit 0 of `0x07010250` before training in
every boot (`0x57924`) and does not branch on that word.

### Writes boot0 does not make

`boot0` makes no write to the PCK-600 power controller, the GPU register
window, `SMC0`, or the GPU clock words. It writes no DCDC4 voltage, leaving the
GPU rail at its PMIC default and `PLL_GPU0` disabled
([GPU backsolve](../reference-backsolve-gpu.md)). It leaves the shared-SRAM
routing bit set for the CPU ([NPU backsolve](../reference-backsolve-npu.md)).
After `init_DRAM`, `boot0` calls routine `0x49050` (which calls `0x48f38`) to
write six NSI interconnect registers, and SunstoneOS's RAM wrapper now calls
`0x49051` after `init_DRAM` as well. `boot0` starts no remote processor.

## SunstoneOS's use of these binaries

SunstoneOS interacts with the boot ROM and `boot0` in six ways.

- **DRAM, clock, interconnect, and PMIC bring-up.** The FEL RAM wrapper calls
  `boot0`'s board setup (`0x48fad`), `init_DRAM` (`0x49bdd`), and NSI
  interconnect routine (`0x49051`), copies the trained parameter block,
  redirects UART output to an SRAM log, and restores `CPU-L` and `DSU` to the
  ROM clock point before returning
  ([boot/a733/ddr-entry.S](../../boot/a733/ddr-entry.S),
  [tools/prepare-ddr.py](../../tools/prepare-ddr.py)). SunstoneOS does not
  reimplement LPDDR5 training ([dram.md](../dram.md)).
- **Autonomous microSD card first stage.** Card boots run the pinned `boot0`
  behind the 928-byte recovery gate (`boot/a733/card-fel-gate.S`), with the
  header branch, length, and checksum updated ([card-boot.md](../designs/card-boot.md)).
- **CPU clock decode and scaling.** `drivers/clock/a733_cpu_clock.c` decodes
  the PLL and mux words left by `boot0` and the BROM and scales `CPU-L`,
  `CPU-B`, and `DSU` to the speed bin's top operating points under thermal
  supervision ([cpu-clock.md](../cpu-clock.md), [CPU status](../status/cpu.md)).
- **Boot-package parser and BL31 handoff.** The cold-entry recorder and stage-2
  slot loader follow `boot0`'s TOC1 parser, header mutation, and warm-reset
  handoff ([cold-entry.md](../cold-entry.md), [boot-slots.md](../boot-slots.md),
  [boot/a733/cold-entry.S](../../boot/a733/cold-entry.S)).
- **Forced-FEL return.** Resident OS images end by writing `0x5aa5a55a` to
  `GP2` and issuing a system reset (`apps/os/boot.c`), which the card gate or
  `boot0` routes to ROM `0x20`. Earlier returning images branched to ROM `0x20`
  through an AArch32 warm reset ([watchdog.md](../watchdog.md), [boot.md](../boot.md)).
- **Shared-SRAM routing.** `drivers/npu/a733_npu_startup.c` clears
  `SYSCTRL 0x03000008` bit 1 to route the 512 KiB shared SRAM to the NPU while
  NPU resets are held, and sets bit 1 again on local stop and fault containment.

## Open questions the binaries cannot answer

- **Secure-boot enforcement.** Signature and hash verification live in
  `HS-BROM` and the BROM Monitor, both absent from the published dumps, so the
  exact certificate format and secure-world entry cannot be derived
  (`3a2a7d28…` holds no signature constants).
- **SYSCTRL `0x03000008` semantics.** The manual omits this register. Bit 1
  routing the shared SRAM to the CPU is inferred from BROM and U-Boot source,
  while the remaining bits and hardware transition rules remain undocumented.
- **DRAM firewall and SMC0/SMC1 programming.** `boot0` writes MEMC and SMC
  registers during training, whose fields are undocumented, so secure-region
  and QoS settings cannot be decoded ([designs/dram-controller.md](../designs/dram-controller.md)).
- **Remote-processor ownership at handoff.** `boot0` copies an SCP image
  without starting the E902. The constant scan does not prove all predecessor
  device activity or completion. `OR100` is excluded by the A733 device
  inventory rather than a startup-register survey
  ([remote-writers.md](../remote-writers.md)).
- **Bit 24 of CCU PLL words.** The manual marks bit 24 reserved, so the
  hardware effect of `boot0` setting it is unknown
  ([GPU backsolve](../reference-backsolve-gpu.md)). The table at
  `829ea8e3@0x49484` lists thirteen PLL words from `0x02002020` to
  `0x020022e0`. Both the 10-word and 13-word loop interpretations cover
  `PLL_GPU0` and `PLL_NPU`.
