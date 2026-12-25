# A733 hardware facts probe

Drivers assert hardware register values and host models restate them. When
both share a wrong assumption (such as Non-secure priority scaling on PPI 27,
`ICC_PMR_EL1` readback or NPU SPI 97 binding), bugs only surface on hardware.
[docs/hardware/a733-facts.json](a733-facts.json) is the single measured record
of what A733 hardware presents in each register view, read directly by host
models and checks. For the resulting values, see
[docs/hardware/a733-facts.md](a733-facts.md).

<a id="what-the-probe-measures"></a>

## Each fact carries its view

Each entry in `a733-facts.json` records one decoded register field.

| Member | Meaning |
| --- | --- |
| `name`, `source` | Dotted fact identifier (such as `gic.dist.spi97.priority`) and register/field location |
| `view` | `el`, `security` and `interface` (probe runs at Non-secure EL1 with `GICD_CTLR.DS = 0` and `SCR_EL3.FIQ = 1` from source) |
| `core` | Reading core index (`0` for shared registers, `all` or `null` where applicable) |
| `status` | `measured`, `observed`, `raz-in-view` (zero because view hides the field), `from-source`, `derived` or `unmeasured` |
| `value`, `written` | Measured value and, for readback tests, the value written |
| `queue_entry`, `image_sha256`, `port` | Provenance of the board measurement |
| `image_dependent` | Present when the register reflects image boot setup (`rule`, `source_fact`, `source_ref`, `note`). `checks/hw-facts.py` rejects disagreements with the rule. |

Because Non-secure EL1 hides Secure GIC fields (`GICD_IGROUPR`,
`GICD_IGRPMODR`, `GICR_IGROUPR0`, `GICR_IGRPMODR0` and any unrouted Secure
interrupt), the decoder marks hidden zero fields `raz-in-view` instead of
`measured`. Tables captured on the QEMU virtual board carry platform
`qemu-os-board`, and `tools/hw_facts.py` refuses to merge them into the A733
facts file.

## The probe image and binary layout

`apps/hw-facts` runs as an OS application configured with
`SUNSTONE_A733_CPU_TOPOLOGY=ON`, `SUNSTONE_A733_HW_FACTS=ON` and
`SUNSTONE_APPLICATION=hw-facts`. Every core calls `hwf_capture()`
([platform/a733/hw_facts.c](../../platform/a733/hw_facts.c)) from
`ss_cpu_observe_boot()` at EL1 before the scheduler starts. The application
waits for all eight cores and returns the 9,504-byte little-endian table via
`ss_finish()` ([include/a733_hw_facts.h](../../include/a733_hw_facts.h)).

| Offset | Content |
| --- | --- |
| `0` | 64-byte header (magic `A733HWF1`, version 1, byte size, platform ID, core count, slot counts, offsets, `done_mask`) |
| `64` | 158 shared 16-byte slots written by core 0 |
| `2592` | Eight per-core blocks of 54 16-byte slots |

`tools/hw_facts.py gen` generates `include/a733_hw_facts_table.inc`, and both
the C header and Python decoder derive slot counts and offsets from that single
catalogue (verified by `checks/hw-facts.py`).

### Scope of reads and allowed writes

| Scope | Registers captured |
| --- | --- |
| Per core (CPU) | `MPIDR_EL1`, `MIDR_EL1`, `REVIDR_EL1`, `CNTFRQ_EL0`, `CTR_EL0`, `CLIDR_EL1`, `DCZID_EL0`, `CCSIDR_EL1` (`CSSELR_EL1` 0–7), `ID_AA64{PFR0/1,DFR0/1,AFR0,ISAR0/1/2,MMFR0/1/2/3,ZFR0}` |
| Per core (GIC CPUIF & GICR) | `ICC_CTLR_EL1`, `ICC_PMR_EL1` (entry, after `0xff`, after API mask), `ICC_RPR_EL1`, `ICC_SRE_EL1`, `ICC_IGRPEN1_EL1`, `ICC_BPR1_EL1`, `GICR_TYPER`, `GICR_WAKER`, `GICR_IIDR`, local SGI/PPI bank and all 32 priority bytes |
| Core 0 (GICD & SPIs) | `GICD_CTLR`, `GICD_TYPER`, `GICD_IIDR`, `GICD_TYPER2`, `GICD_PIDR2` and state/route/priority for 24 board SPIs (`56`–`61`, `67`, `69`–`71`, `80`, `81`, `95`, `97`, `143`, `149`, `153`, `161`, `185`, `187`, `200`, `201`, `228`, `242`) |
| Core 0 (device words) | NPU admission words (`0x070101ac`, `0x020025c0`, `0x020025e0`, and PPU `0x07064000`/`0x07064008` only when all three gates are open), DRAM0 clock/PLL_DDR/CPU path select (`0x08000200`) and both AXI2HIF bridges (`0x0a030000`, `0x0a040000`, only when DRAM0 clock, gate, reset and path select are open, [concurrent-accel.md](../designs/concurrent-accel.md#the-axi2hif-limiter-in-the-vendor-driver)) |

The probe alters no clock, rail, reset or power domain. Its only writes are
values every OS boot already writes, each restored immediately (`CSSELR_EL1`
0–7, `ICC_PMR_EL1` `0xff` and `0xb0`, and core-0 `GICR_IPRIORITYR` for PPI 27
and PPI 30 with `0xb0`). Under `SUNSTONE_A733_HW_FACTS`, `apps/os/image-tables.c`
routes INTIDs 71, 97, 143 and 95 at stored priority `0xd8` with disabled stubs.
Group 0 CPU-interface registers and `PMCR_EL0` are never touched, enforced by
disassembly in `checks/hw-facts.py`. PMIC rail voltages (requiring TWI writes)
remain outside the probe and enter `a733-facts.json` as `runner.rail.*`.

## Build, run and decode

Configure and build with `tools/configure.py` ([build.md](../build.md)).

```sh
build="$HOME/.cache/sunstoneos/build/hw-facts"
python3 tools/configure.py "$PWD" "$build" \
  -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=hw-facts \
  -DSUNSTONE_A733_CPU_TOPOLOGY=ON -DSUNSTONE_A733_HW_FACTS=ON
cmake --build "$build" --target sunstone-a733-os-hw-facts -j 12
```

After a board run, decode `output.bin` and merge measured facts into the JSON
file (skipped slots keep existing entries, and repeated merges are idempotent).

```sh
python3 tools/hw_facts.py decode output.bin --merge docs/hardware/a733-facts.json \
  --queue-entry ENTRY_ID --image-sha256 SHA256 --port 3-3
```

Record the run with `tools/evidence.py add ENTRY_ID --subsystem hardware-facts ...`.

## Key board observations

Two port 3-1 runs populated `a733-facts.json`, namely `1793590887901610846-fc9d445f`
(baseline table, image `33c230ec...2928`) and `1794744873056408964-85d3ad7d`
(image `d25c8278...6b7a`, after reschedule SGI bands were added). Both confirmed
the shifted Non-secure priority rule (`0xd8` stored reads `0xb0` on INTID 97,
writing `0xd8` at EL1 reads `0xd0` while writing `0xb0` reads `0xb0` on PPI 27
and PPI 30, and unmasked `ICC_PMR_EL1` reads `0xf0`). Nine facts are tracked as
`image_dependent` (SGIs 0–3 priorities `0xb0`/`0xe0`/`0xd0`/`0xc0`,
`GICR_ISENABLER0 = 0xf`, PPI 27/30 write readbacks and CCU fabric gates
`0x020025c0`/`0x020025e0`, where only NPU gate bits 6 and 18 are fixed).
`1793590176547518274-e819ce89` confirmed `ICC_IGRPEN0_EL1` traps to EL3
(ESR class `0x18`). Runner seeds (`runner.mmio.*` and `runner.rail.*`, covering
DCDC3 and DCDC5 at 800 mV, DCXO at 26 MHz and speed bin 4) come from
`1793587317962103239-5bbfc48d`.

## Inventory of asserted values and adoption status

The 28-row inventory tracks every hardware value asserted in code or restated
in host models. Rows 1–4 and 10 cover the three original board mismatches.

| # | Hardware value | Code site | Host model site | Facts entry |
| --- | --- | --- | --- | --- |
| 1 | PPI 27 Non-secure priority readback | `apps/os/platform.c`, `apps/npu-finite/deadline.c` | `platform/qemu-os/platform.c` | `gic.redist.intid27.priority[_after_write]` |
| 2 | PPI 30 priority byte | `apps/os/platform.c` | `platform/qemu-os/platform.c` | `gic.redist.intid30.priority[_after_write]` |
| 3 | `ICC_PMR_EL1` unmasked readback (`0xf0`) | `platform/a733/platform.c`, `apps/os/cpu-return.c` | `GicModel` (`tools/hw_facts.py`) | `gic.cpuif.icc_pmr_el1.readback_after_write_ff` |
| 4 | `ICC_PMR_EL1` API mask readback (`0xb0`) | `patches/freertos-smp-c.patch` | `GicModel` | `...readback_after_write_api_mask` |
| 5 | Secure PMR bit 7 after EL3 `0xff` write | `apps/os/continue.S` | none | `gic.cpuif.icc_pmr_el1.inherited` |
| 6 | `ICC_CTLR_EL1` PRIbits (4, 5 bits) and IDbits | `apps/os/continue.S` | none | `gic.cpuif.icc_ctlr_el1.{pribits,idbits}` |
| 7 | Idle `ICC_RPR_EL1` (`0xff`) | `patches/freertos-smp-c.patch` | removed (`a733-facts-probe.jsonl`) | `gic.cpuif.icc_rpr_el1.idle` |
| 8 | `GICD_CTLR` ARE_S/ARE_NS and disabled groups | `platform/a733-smp-cached/irq_table.c` | `checks/a733-irq-table.c` | `gic.dist.gicd_ctlr.*` |
| 9 | `GICD_TYPER` ITLinesNumber | `platform/a733-smp-cached/irq_table.c` | `checks/a733-irq-table.c` | `gic.dist.gicd_typer.itlinesnumber` |
| 10 | INTID 97 bind clauses 3–9 | `platform/a733/npu_irq.c` | none | `gic.dist.spi97.*` |
| 11 | INTID 187 config and priority `0xb0` | `apps/os/host_irq.c` | `checks/usb-host-irq.c` | `gic.dist.spi187.*` |
| 12 | INTID 71 and 143 routes (`0xd8`) | `apps/os/image-tables.c`, `thermal.c`, `audio.c` | `checks/a733-irq-table.c` | `gic.dist.spi71.*`, `spi143.*` |
| 13 | Remaining 20 board SPIs | Per-driver IRQ owners | Per-driver checks | `gic.dist.spiN.*` |
| 14 | SGIs 0–3 priorities and group | `platform/a733-smp-cached/continue.c` | `checks/hw-facts.py` | `gic.redist.intid0..3.priority` |
| 15 | `GICR_TYPER`, `GICR_WAKER` | `platform/a733-smp-cached/continue.c` | none | `gic.redist.{gicr_typer,gicr_waker}` |
| 16 | Local SGI/PPI enable/group/pending/active | `platform/a733-smp-cached/continue.c` | none | `gic.redist.sgi_ppi.*` |
| 17 | `CNTFRQ_EL0 = 24 MHz` | `counter_clock.c`, `start.S` | `platform/qemu-os/platform.c` | `cpu.cntfrq_el0` |
| 18 | `MPIDR_EL1` Aff1 core index | `platform/a733/cpu_start.c` | none | `cpu.mpidr_el1.*` |
| 19 | `MIDR_EL1` A55/A76 part numbers | `cpu_coherence.c`, `cpu_entry.c` | removed (`a733-facts-probe.jsonl`) | `cpu.midr_el1.*` |
| 20 | `REVIDR_EL1` | `platform/a733/cpu_entry.c` | none | `cpu.revidr_el1` |
| 21 | `CTR_EL0`, `CLIDR_EL1`, `CCSIDR_EL1` | `cache.S`, `cpu_observation.c`, `topology.c` | none | `cpu.{ctr_el0,clidr_el1}`, `cache.ccsidr_el1.selN` |
| 22 | `ID_AA64ISAR0_EL1` (LSE), `MMFR2.CCIDX` | `platform/a733/cpu_observation.c` | none | `cpu.id_aa64isar0_el1.atomic`, `mmfr2.ccidx` |
| 23 | `ID_AA64MMFR0_EL1` PARange, granules | `arch/aarch64`, `memory.c` | none | `cpu.id_aa64mmfr0_el1.*` |
| 24 | `ID_AA64PFR0_EL1` ELs, GIC, FP/SIMD | Cached boot and FreeRTOS port | none | `cpu.id_aa64pfr0_el1.*` |
| 25 | `PMCR_EL0.N` | `cpu_pmu.c`, `apps/os/continue.S` | `checks/cpu-pmu.py` | outside probe (no EL1 read on board) |
| 26 | Five NPU admission words | `tools/board_images.py`, `a733_power_domains.c` | `checks/board-npu-on-admission.py` | `mmio.*`, `runner.mmio.*` |
| 27 | PMIC rails, DCXO 26 MHz, voltage bin | `tools/board_state.py`, `a733_pmic.c` | `platform/qemu-os/mmio.c`, `checks/a733-pmic.c` | `runner.rail.*` |
| 28 | TWI idle state (`0xf8`, `0x40`) | `a733_pmic.c`, `a733_twi.c` | `platform/qemu-os/mmio.c` | outside probe (no TWI writes) |

**Implemented.** `tools/hw_facts.py` supplies `Facts` and `GicModel`, and
`checks/hw-facts.py` validates C/Python layout parity, synthetic tables, JSON
integrity, `GicModel` consistency and raw priority-literal scans.
`checks/qemu-os-boot.py` also builds and decodes `hw-facts` on the virtual
board. Historical results of deleted host checks live in
[a733-facts-probe.jsonl](../evidence/a733-facts-probe.jsonl).

**Remaining adoption.** Replace remaining hardcoded `0xf0`/`0xff` and
Non-secure priority literals in drivers (`platform.c`, `cpu-return.c`,
`host_irq.c`, `npu_irq.c`, `deadline.c`), seed `platform/qemu-os` registers
from the table where QEMU permits, read NPU gate masks in
`tools/board_images.py` from `a733-facts.json` and cross-check `irq_table.c`
against the measured Secure/Non-secure views.
