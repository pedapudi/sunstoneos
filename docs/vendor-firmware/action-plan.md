# Eighteen SunstoneOS actions derived from the vendor-binary analysis

This document tracks the eighteen SunstoneOS engineering actions derived from
analyzing the Allwinner A733 vendor binaries and the three reference backsolves.
Twelve actions have landed in the OS and are verified on the host or board.
Six actions remain open or partially complete, and firmware replacement stays
deferred under [Deferred work: replacing opaque firmware](#deferred-work-replacing-opaque-firmware).

[`AGENTS.md`](../../AGENTS.md) sets two rules that govern this list. Hardware
changes need a comparison with primary sources. Reuse that comparison for
later predictions while the sequence and assumptions hold. Replacing opaque firmware waits until
complete hardware support and performance tuning are finished.

## Sources

Four vendor-binary documents record each binary's behavior with blob offsets,
and three reference backsolves compare vendor sequences with SunstoneOS step
by step. Curated JSON inventories live under [`data/`](data/).

| Document | Covers |
| --- | --- |
| [Boot ROM and boot0](boot-rom-and-boot0.md) | ROM reset, FEL, shared-SRAM routing, CPU PLLs, PMIC rails, DRAM training, boot-package handoff |
| [TF-A monitor](tf-a-monitor.md) | Vendor EL3 firmware (BL31), cold-boot security writes, PSCI, GIC, errata, SMC services, SCP start |
| [SCP firmware](scp-firmware.md) | E902 firmware, suspend, resume, power-off, wake sources, DRAM self-refresh |
| [GPU and NPU binaries](gpu-and-npu-binaries.md) | GPU firmware container and host interface, NPU libraries, driver commands, feature database |
| [CPU backsolve](../reference-backsolve-cpu.md), [GPU backsolve](../reference-backsolve-gpu.md), [NPU backsolve](../reference-backsolve-npu.md) | Vendor sequences compared with SunstoneOS, with divergences ranked |

## How the actions are ranked

Each action carries a category, value, risk, and current status.

- **correctness.** SunstoneOS omits or alters a step that the hardware requires.
- **performance.** The vendor runs a higher clock or setting that the reference
  shows is within specification.
- **power.** The vendor gates a clock or power domain that SunstoneOS leaves
  running.
- **robustness.** A step bounds or records a hardware or software failure.
- **feature.** An interface supports a planned capability.

**Value** names what fails without the change or what the change gains.
**Risk** reflects the chance that a wrong write stalls a board and forces a
physical power cycle. Verification combines host models or instruction checks
with board predictions recorded in `docs/evidence/`.

## Ranked actions

| Rank | Action | Category | Value | Risk | Status |
| ---: | --- | --- | --- | --- | --- |
| 1 | Make BL31's cold-boot security writes in the production EL3 monitor | correctness | high | low | Done (board-verified) |
| 2 | Route the shared SRAM to the NPU in the production NPU path | correctness | high | low | Done (board-verified) |
| 3 | Raise CPU-L and CPU-B clocks above boot defaults | performance | high | low | Done (board-verified) |
| 4 | Read the vendor-written state on both boards in one read-only row | robustness | medium | very low | Partially done (CPUIDLE policy and PRCM auto-gating words open) |
| 5 | Add the vendor's secure configuration to the GPU firmware start | feature | high | low | Done (board-verified) |
| 6 | Run the NPU at 852 MHz at the inherited 800 mV | performance | high | medium | Done (board-verified) |
| 7 | Work around GIC-600 erratum 2384374 in images that route SPIs | correctness | medium | low | Open |
| 8 | Enable the generic-timer event stream | robustness | medium | low | Open |
| 9 | Run boot0's interconnect setup after DRAM initialization | performance | medium | low | Done (implemented in wrapper) |
| 10 | Scale the DSU clock with the CPU clusters | performance | medium | medium | Done (board-verified) |
| 11 | Complete NPU jobs by interrupt and suspend its internal clock when idle | performance, power | medium | low | Done (board-verified) |
| 12 | Find the writer that sets MBUS to 400 MHz and restore 600 MHz | performance | medium | none | Done (board-verified) |
| 13 | Wait at least 1 ms after each CPU rail write | robustness | medium | none | Done (host-checked) |
| 14 | Measure the Cortex-A76 load-pass-store control | performance | low | low | Done (board-verified) |
| 15 | Write the CPUIDLE policy words only if they differ from the vendor value | robustness | low | low | Open |
| 16 | Let the redistributor power down after the last core sleeps | power | low | low | Open |
| 17 | Correct six statements that the analysis contradicts | robustness | low | none | Partially done |
| 18 | List the NPU models that need loader-generated transposes | feature | low | none | Open |

### 1. Make BL31's cold-boot security writes in the production EL3 monitor

**Status.** Done (board-verified).

**Finding.** Vendor BL31 runs `sunxi_security_setup` at every cold boot and
resume ([TF-A monitor](tf-a-monitor.md#cold-boot-register-writes), writes 9 to
17). It marks the peripheral security controller (SPC) ports, always-on
peripherals, SRAM areas, and clock controller security switches Nonsecure, and
opens all channels of both DMA controllers to Nonsecure software.

**Implementation.** [`include/a733_el3_security.h`](../../include/a733_el3_security.h)
implements `a733_el3_security_setup()` and executes writes 9 to 17 in BL31
order before entering EL1 from every EL3 entry (`platform/a733/monitor.c`,
`apps/storage-read-single-core/monitor.c`, and `apps/os/boot.c`). The DMA0 and
DMA1 security writes run only when each controller's bus gate and reset are
already open (`CCU +0x704` and `+0x70c` bits 0 and 16). BL31's TIMER0 writes
(18 to 20) are omitted because SunstoneOS does not use TIMER0. QEMU builds
(`MONITOR_QEMU`) skip these writes. See
[gpu-vendor-default.md](../designs/gpu-vendor-default.md).

### 2. Route the shared SRAM to the NPU in the production NPU path

**Status.** Done (board-verified).

**Finding.** The boot ROM routes the 512 KiB shared SRAM
(`0x00074000`–`0x000f3fff`) to the CPU by setting bit 1 of
`SYSCTRL 0x03000008`, and U-Boot clears it to hand the SRAM to the NPU
([NPU backsolve](../reference-backsolve-npu.md#boot-firmware)).

**Implementation.** [`drivers/npu/a733_npu_startup.c`](../../drivers/npu/a733_npu_startup.c)
powers domain 4 ON before opening local clocks, clears `SYSCTRL 0x03000008`
bit 1 with readback while NPU resets remain held, adopts or retunes an already
running `PLL_NPU`, and restores bit 1 to CPU ownership on local stop and fault
containment. Multiple NPU startups, synchronous stop and restart cycles, and
resident inference are board-verified ([NPU status](../status/npu.md)).

### 3. Raise CPU-L and CPU-B clocks above boot defaults

**Status.** Done (board-verified).

**Finding.** After FEL return, the boot ROM leaves CPU-L at 494 MHz and CPU-B
at 1014 MHz while the PMIC supplies 800 mV on DCDC3 and DCDC5
([boot0](boot-rom-and-boot0.md#clock-and-pll-setup)).

**Implementation.** [`drivers/clock/a733_cpu_clock.c`](../../drivers/clock/a733_cpu_clock.c)
and [`apps/os/cpu.c`](../../apps/os/cpu.c) raise CPU-L and CPU-B to the
supported speed bin's top operating points under thermal supervision. Board
runs on speed bin 4 verified CPU-L at 1794 MHz and CPU-B at 2002 MHz
([CPU status](../status/cpu.md), [cpu-top-opp.jsonl](../evidence/cpu-top-opp.jsonl)).

### 4. Read the vendor-written state on both boards in one read-only row

**Status.** Partially done.

**Finding.** Several open items depend on observing inherited hardware values
on both boards in Secure FEL state before writing them.

**Current state.** Both boards report speed bin 4 (`0x496` at `0x0300624c`),
and security words (`0x02003f00`, `0x07010290`, `0x020540e0`) and MBUS rates
have been observed on the boards. The older `prepare-board-bundles.py` tool is
retired. Reading the nine CPUIDLE policy words (`0x07051000`,
`0x07052000`–`0x07059000`) and the three `R_PRCM` auto-gating words
(`0x07010338`, `0x0701033c`, `0x07010360`) in one read-only capture remains
open for action 15.

### 5. Add the vendor's secure configuration to the GPU firmware start

**Status.** Done (board-verified).

**Finding.** Before `RGXStart`, the vendor GPU driver writes `SMC0 0x0a0000b0`
= 2 and GPU wrapper `drm_ctrl 0x01880014` = 0 from Nonsecure EL1
(`sunxi_platform.c:964`–`979`,
[GPU backsolve](../reference-backsolve-gpu.md#6-firmware-start-follows-the-secure-configuration)).

**Implementation.** `secure_configuration()` in
[`platform/a733/gpu_backend.c`](../../platform/a733/gpu_backend.c) performs
both writes with readbacks during `publish()` before firmware startup steps
run. Firmware startup, compute dispatches, recorded-frame replay, and native
Mesa Vulkan graphics are board-verified ([GPU status](../status/gpu.md)).

### 6. Run the NPU at 852 MHz at the inherited 800 mV

**Status.** Done (board-verified).

**Finding.** The vendor operating-point table lists 852 MHz at 800 mV for
admitted speed bins including bin 4 (`sun60iw2p1-cpu-vf.dtsi:2069`–`2091`),
avoiding any voltage raise on DCDC2.

**Implementation.** [`drivers/npu/a733_npu_startup.c`](../../drivers/npu/a733_npu_startup.c)
admits 852 MHz (`N=71`, `P0=2`, 24 MHz × 71 ÷ 2) for speed bins `0x04`, `0x12`,
and `0x05` at 800 mV, defaults to 852 MHz on those bins, and supports live
switching between 492 MHz and 852 MHz after local stop
([NPU status](../status/npu.md)).

### 7. Work around GIC-600 erratum 2384374 in images that route SPIs

**Status.** Open.

**Finding.** The A733 GIC-600 is revision r1p6, which falls inside erratum
2384374's affected range. Upstream TF-A toggles `GICR_CTLR.DPG` at power-down,
while vendor BL31 predates that workaround
([TF-A monitor](tf-a-monitor.md#new-insights-for-sunstoneos), item 9). When
Shared Peripheral Interrupts (SPIs) are routed and software masks interrupts
through `ICC_PMR_EL1`, a higher-priority SPI can wait without bound
([CPU backsolve](../reference-backsolve-cpu.md#divergences-ranked-by-their-chance-of-stopping-a-core),
item 6).

**Current state.** Absent from `platform/a733/cpu_continue.c` and the FreeRTOS
port, which masks with `ICC_PMR_EL1`.

**Planned change.** Toggle the three DPG bits after clearing group enables and
before setting `ProcessorSleep` (`gic-x00.c:183`–`196`), and add one of the
erratum remedies for PMR masking (a periodic DPG toggle or masking through
`GICD_ICENABLER`). Verify ordering in the redistributor host model before any
board SPI latency check.

### 8. Enable the generic-timer event stream

**Status.** Open.

**Finding.** Linux enables a 10 kHz event stream so every `WFE` instruction
wakes within roughly 100 µs even if a wake event was lost while interrupts were
masked ([CPU backsolve](../reference-backsolve-cpu.md#divergences-ranked-by-their-chance-of-stopping-a-core),
item 5).

**Current state.** Absent. [`apps/os/continue.S`](../../apps/os/continue.S)
writes `CNTKCTL_EL1 = 3`, enabling EL0 counter access without `EVNTEN`.

**Planned change.** Write `CNTKCTL_EL1 = 0xa7` (EL0 counter access, `EVNTEN`,
and `EVNTI = 10` for an event every 2¹¹ ticks, or 85 µs at 24 MHz). Verify on
host instruction checks and an eight-core workload run.

### 9. Run boot0's interconnect setup after DRAM initialization

**Status.** Done (implemented in wrapper).

**Finding.** `boot0`'s `main` calls routine `0x49050` after `init_DRAM` to
write six NSI interconnect words through `0x48f38`, and the SCP writes the same
six words plus three others on resume ([SCP firmware](scp-firmware.md#resume),
step 9).

| Address | SCP value | Written by boot0 |
| --- | --- | --- |
| `0x02023a14` | `0x3f` | yes |
| `0x02023c14` | `0x7f` | yes |
| `0x02023e14` | `0xf` | no |
| `0x02024014`, `0x02024214` | `0xf1` | yes |
| `0x0202446c`, `0x0202466c` | `0x40a05` | yes |
| `0x0202200c`, `0x0202220c` | `1` | no |

**Implementation.** [`boot/a733/ddr-entry.S`](../../boot/a733/ddr-entry.S) now
calls `0x49051` right after `init_DRAM` during cold FEL DRAM bring-up. The
meaning of the port 29 to 35 registers (`0x02023a14`–`0x0202466c`) remains
undocumented in the manual.

### 10. Scale the DSU clock with the CPU clusters

**Status.** Done (board-verified).

**Finding.** The vendor `dsufreq` rule lowers the DynamIQ Shared Unit (DSU)
clock before a cluster drop and raises it after a cluster raise, scaling L3 and
snoop bandwidth above the 494 MHz ROM default.

**Implementation.** [`drivers/clock/a733_cpu_clock.c`](../../drivers/clock/a733_cpu_clock.c)
and [`apps/os/cpu.c`](../../apps/os/cpu.c) scale the DSU with the CPU clusters
under the vendor ordering rule. Board runs on bin 4 verified DSU operation at
1274 MHz ([CPU status](../status/cpu.md), [cpu-top-opp.jsonl](../evidence/cpu-top-opp.jsonl)).

### 11. Complete NPU jobs by interrupt and suspend its internal clock when idle

**Status.** Done (board-verified).

**Finding.** The vendor NPU driver completes jobs through GIC interrupt 97 and
gates the internal NPU clock during idle periods
([NPU backsolve](../reference-backsolve-npu.md#job-completion-and-shutdown)).

**Implementation.** The native NPU owner completes jobs on GIC IRQ 97, and the
resident queue gates the internal clock during idle gaps (verified at a 10 ms
threshold with 7 µs worst-case ungate latency in [NPU status](../status/npu.md)).

### 12. Find the writer that sets MBUS to 400 MHz and restore 600 MHz

**Status.** Done (board-verified).

**Finding.** `boot0` sets `MBUS_CLK_REG` (`CCU +0x588`) to `0x81000000`
(600 MHz from `PERI0_600M`), while every forced-FEL return runs the boot ROM's
secondary clock routine (`a8e31821@0x2084`), which resets MBUS to `0x84000000`
(400 MHz from `PERI0_400M`).

**Implementation.** [`include/a733_el3_mbus.h`](../../include/a733_el3_mbus.h)
runs `a733_el3_mbus_restore()` at every EL3 entry after confirming that GPU,
NPU, DMA0, and CE are idle. It copies the 340-byte position-independent window
[`boot/a733/mbus-window.S`](../../boot/a733/mbus-window.S) to SRAM A2
(`0x5f000`) and repeats the ROM's six-step switch using source 1 (600 MHz).
Board verification is recorded in [mbus-restore.md](../designs/mbus-restore.md)
and [mbus-restore.jsonl](../evidence/mbus-restore.jsonl).

### 13. Wait at least 1 ms after each CPU rail write

**Status.** Done (host-checked).

**Finding.** The vendor regulator driver rounds every voltage settle delay up
to whole milliseconds (`axp2101-regulator.c:383`–`409`).

**Implementation.** [`drivers/clock/a733_cpu_clock.c`](../../drivers/clock/a733_cpu_clock.c)
waits `|ΔV| ÷ 250 µV/µs` rounded up to whole milliseconds, so every raise up to
250 mV waits at least 1 ms ([CPU clocks](../cpu-clock.md)).

### 14. Measure the Cortex-A76 load-pass-store control

**Status.** Done (board-verified).

**Finding.** Setting `CPUACTLR2_EL1` bit 16 on Cortex-A76 disables
store-to-load forwarding as a static CVE-2018-3639 mitigation. Upstream TF-A
and vendor BL31 leave it clear on r4p1 because the core implements `FEAT_SSBS`
([TF-A monitor](tf-a-monitor.md#cpu-errata-and-implementation-defined-registers)).

**Implementation.** [`platform/a733/cpu_coherence.c`](../../platform/a733/cpu_coherence.c)
clears inherited `CPUACTLR2_EL1` bit 16 on Cortex-A76, and `apps/os/continue.S`
requires `FEAT_SSBS` on every core ([Security status](../status/security.md)).
Board measurements are in [scheduler.jsonl](../evidence/scheduler.jsonl) and
host enforcement is in `checks/a733-cpu-coherence.py`.

### 15. Write the CPUIDLE policy words only if they differ from the vendor value

**Status.** Open.

**Finding.** BL31 clears bits 3:0 of the nine words at
`0x07051000` and `0x07052000`–`0x07059000` during PSCI setup. Their layout as
PPU policy registers is inferred
([TF-A monitor](tf-a-monitor.md#new-insights-for-sunstoneos), item 1).

**Current state.** Never written by SunstoneOS. Core power-off works with the
inherited values, and stage 2 checks static OFF (`boot/a733/stage2/cpu.c`).

**Planned change.** Record the inherited values on both boards (action 4) and
write them in CPU startup only if a board value differs from the vendor value.

### 16. Let the redistributor power down after the last core sleeps

**Status.** Open.

**Finding.** Upstream TF-A writes `GICR_PWRR.RDPD = 1` after the sleep
handshake (`gic-x00.c:88`–`107`). Because one redistributor block serves all
eight cores, the block powers down only when every core sets `RDPD`.

**Current state.** Never written in `platform/a733/cpu_continue.c`.

**Planned change.** Write `RDPD = 1` after `ChildrenAsleep` in power-down
paths once power measurements exist to verify the effect.

### 17. Correct six statements that the analysis contradicts

**Status.** Partially done.

Six statements identified during the binary analysis required updates across
code and documentation.

- `drivers/npu/a733_npu_startup.c` now powers domain 4 before local clock open
  and documents the vendor order (done).
- [Watchdog](../watchdog.md) tracks that the vendor stack never arms the CPUS
  watchdog because its writes omit the `0x16aa` key
  ([SCP firmware](scp-firmware.md#the-watchdog-setup-has-no-effect)).
- [Hardware matrix](../hardware.md) always-on processor notes should reflect
  that system suspend needs DRAM PHY retention (13,532 registers and 32 KiB of
  PHY memory) and that the vendor E902 firmware polls without `wfi`.
- [NPU backsolve](../reference-backsolve-npu.md#boot-firmware) item 4 leaves
  the domain-ON loop's caller unnamed, whereas the SCP analysis identifies it
  as the resume path (so it never runs at cold boot).
- The same backsolve's "Sources and their gaps" states that `libNBGlinker.so`
  imports no register read, whereas it reads the four identity registers for
  capture headers (the conclusion that the libraries add no register sequence
  still holds).
- [GPU MIPS](../gpu-mips.md) should note that the open firmware lists BRN
  44079 and 63553 (and omits 71317), so no BRN 71317 workaround belongs in the
  open firmware path.

### 18. List the NPU models that need loader-generated transposes

**Status.** Open.

**Finding.** The A733 NPU has no tensor-processor core. `libVIPhal.so`
generates 192-byte neural-core transpose descriptors at run time for copies
split into 64 KiB and 128 KiB pieces
([GPU and NPU binaries](gpu-and-npu-binaries.md#models-are-command-templates-that-the-loader-completes)).

**Current state.** `drivers/npu/nbg_assembly.c` accepts compiled transpose
steps in the directory format and has no runtime transpose generator.

**Planned change.** Run `tools/inspect-nbg.py` and `nbinfo` across the twelve
SDK models and the mimus models to list any model that reaches the runtime
transpose path, and implement a generator only if a needed model requires it.

## Remaining open actions and dependencies

| Action | Files in scope | Dependency |
| --- | --- | --- |
| 4 (CPUIDLE and PRCM readback) | Board FEL read script or diagnostic | One read-only capture on both boards |
| 7 (GIC-600 erratum 2384374) | `platform/a733/cpu_continue.c`, FreeRTOS SMP port | Host redistributor model before board SPI latency check |
| 8 (Timer event stream) | `apps/os/continue.S` | Host instruction check and eight-core workload run |
| 15 (CPUIDLE policy words) | `platform/a733/cpu_start.c` | Action 4 readback |
| 16 (Redistributor RDPD) | `platform/a733/cpu_continue.c` | Power-down measurement |
| 17 (Remaining doc corrections) | `docs/watchdog.md`, `docs/hardware.md`, `docs/gpu-mips.md`, `docs/reference-backsolve-npu.md` | Documentation pass |
| 18 (Runtime transpose inventory) | `tools/inspect-nbg.py`, `drivers/npu/nbg_assembly.c` | Host model inspection |

## Findings that need no change

- **PMIC voltage writes preserve bit 7.** `boot0` sets bit 7 of the DCDC
  selectors, and the PMIC driver writes only the 7-bit selector field
  (`drivers/power/a733_pmic.c`).
- **Inherited PLL bit 24 is preserved.** `boot0` sets bit 24 on CCU PLL words,
  and the NPU and GPU sequencers preserve it.
- **Cortex-A76 power-down DSB is present.** Vendor BL31 omits erratum 2743102,
  while SunstoneOS follows upstream TF-A.
- **CPU_ON register sequence matches.** `platform/a733/cpu_start.c` reproduces
  BL31 steps 1 to 8 with bounded polls.
- **Idle matches the vendor.** Vendor core power-down suspend writes no CPUIDLE
  word, so its cores idle in `WFI` just as SunstoneOS cores do.
- **Interconnect priorities.** The vendor device tree assigns NSI priorities
  only to the display engine (2), IOMMU ports (3), ISP and CSI (2), and other
  media masters (1), with no reference-grounded CPU, GPU, or NPU priority.
- **DRAM timing.** SunstoneOS runs `boot0`'s own training, which selects
  parameter set 5 at 2040 MHz.
- **NPU identity check.** SunstoneOS requires both product `0x1000003b` and
  revision `0x9202`, matching both boards.
- **NPU completion event number.** Vendor code uses event 4 while SunstoneOS
  uses event 0, and both are internally self-consistent.
- **Thermal management.** Neither BL31 nor the SCP reads a thermal sensor, so
  SunstoneOS owns its thermal policy directly.
- **System off and reset.** BL31 forwards both to the SCP and contains no reset
  register of its own. SunstoneOS uses its WDT0 reset path with S_WDG and PMIC
  register `0x55` bit 6 fallbacks (`apps/os/boot.c`).

## Interfaces SunstoneOS will need later

- **SCP message protocol.** Channel 3 of both message boxes with a header word,
  count word, and types `0x11`, `0x22`, `0x24`–`0x26`, `0x60`–`0x62`, and
  `0x64` ([`scp-messages.json`](data/scp-messages.json)). Needed only if
  SunstoneOS runs the vendor SCP for suspend or power-off.
- **E902 start.** BL31's nine-step loader writes the device-tree address to
  `GP_DATA_REG3`, copies the image to SRAM A2, sets `RISCV_BGR = 0x10003`, sets
  the start address, sets the CPUIDLE bit, and opens the 24 MHz gate.
  `GP_DATA_REG3` does not overlap SunstoneOS's FEL flag in `GP_DATA_REG2`.
- **PMIC power-off and restart.** AXP8191 register `0x55` bit 7 (power-off) and
  bit 6 (restart). `apps/os/boot.c` already uses bit 6 as a last-resort restart
  fallback when WDT0 and S_WDG fail to reset the board. Power-off via bit 7
  needs a board check before use.
- **eFuse keys.** BL31 reads named keys (`chipid`, `npu_status`) through the
  SID read control at `0x03006040`. SunstoneOS already reads the speed-bin word
  directly. eFuse programming is irreversible and out of scope.
- **Wake sources.** The SCP routes the RTC alarm, GPIO banks L and M, USB
  standby, and IR receive. Any future SunstoneOS suspend design needs the same
  routing and must restore the 24 MHz system counter from the RTC.

## Deferred work: replacing opaque firmware

[`AGENTS.md`](../../AGENTS.md) defers opaque-firmware replacement until
hardware support and performance tuning are complete.

### SCP firmware on the E902

The vendor SCP firmware implements system suspend and resume, power-off and
reset through the PMIC, wake-source routing, and DRAM self-refresh with PHY
retention. SunstoneOS does not run it and currently has no system suspend.

- **Run the vendor blob unchanged.** Feasible because the start sequence and
  message protocol are documented. The blob conflicts with SunstoneOS owners of
  CPUS bus clocks (setting `APBS0` to a source the PMIC provider refuses),
  `S_TWI0`, `S_UART0`, `S_TIMER0`/`S_TIMER1`, and the message boxes, and it
  polls without `wfi`. It is the lowest-effort path if system suspend becomes
  required.
- **Write a small SunstoneOS E902 service.** Feasible for power-off, restart,
  and wake routing using `S_TWI0`, a message box, and wake interrupts, allowing
  the E902 to idle in `wfi` under SunstoneOS resource ownership.
- **Reimplement full system suspend.** Low feasibility because the DRAM
  controller re-initialization and the 13,532 PHY register lists exist only in
  the blob and the DRAM controller registers are undocumented.

### Boot0's board setup and DRAM initialization

SunstoneOS calls `boot0`'s board setup, `init_DRAM`, and interconnect routine
from its RAM wrapper and runs `boot0` behind the recovery gate during card boot.

- **Board setup.** Reimplementing CPU PLLs, PLL bit 24, DCDC2 voltage, and pad
  writes is feasible because every write is mapped, though the gain is small
  while `init_DRAM` still executes from `boot0`.
- **LPDDR5 training.** Low feasibility because the controller and PHY are
  undocumented, `boot0` carries three populated parameter sets and trains four
  P-states (2040, 1165, 816, and 408 MHz), and no A733 DRAM source is published.

### NPU network compiler

SunstoneOS runs no vendor NPU binary on the board because its loader,
relocation, and command assembly are native C code. Models are compiled on the
host by the vendor's ACUITY 6.30.22 container ([NPU compiler](../npu-compiler.md)).

- **Open compiler.** Mesa's `etnaviv` NPU support generates neural-network
  descriptors for other Vivante cores, while support for this core
  (`VIP9000NANODI_PLUS`, product `0x1000003b`, eight neural cores, 512 KiB
  SRAM) is not established. An open compiler would need SRAM tiling, weight
  layouts, quantization, and transpose generation verified against the vendor
  compiler. The [source-built toolkit](../../tools/npu/README.md) is active under
  [issue 12](https://github.com/pedapudi/sunstoneos/issues/12). The pinned container
  remains a comparison tool and supplies the full model compiler.

### GPU firmware

`LICENSE.powervr` forbids disassembly, so the GPU firmware cannot be analyzed
and no replacement can be derived from it. SunstoneOS loads Imagination's
redistributable binary through the open driver's host interface. No open
replacement candidate exists.

### Boot ROM and BL31

The boot ROM is mask ROM and cannot be replaced. SunstoneOS already replaces
BL31 with its own EL3 monitor, including BL31's cold-boot security writes and
MBUS restoration.

## Open questions that limit these actions

- The function of the NSI interconnect registers at ports 29 to 35 (action 9).
- The exact bit layout of the nine CPUIDLE policy words (`0x07051000`–`0x07059000`)
  and `CLUSTERPWRDN_EL1`, whose DSU manual is not cached (action 15).
- Which peripherals sit behind SPC port 14 bit 10 and port 15 (action 1).
- Which subset of the three GPU vendor-state steps (BL31 security writes,
  DCDC4 at 960 mV, GPU PLL at 1008 MHz) is strictly necessary to read the GPU
  core identity.
