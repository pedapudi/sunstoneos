# A733 hardware facts

This reference lists the architectural and GICv3 values that SunstoneOS drivers
and host models rely on. Every value cites an entry in
[a733-facts.json](a733-facts.json), a source line or an Arm specification.
"From source" values are programmed by SunstoneOS EL3 code. "Measured" values
come from the hardware-facts probe on queue entry
`1793590887901610846-fc9d445f` (port 3-1) and `1794744873056408964-85d3ad7d`.
See [the probe guide](a733-facts-probe.md) for table layout, commands and
decoding rules.

## Security state

- The OS runs at Non-secure EL1. The EL3 monitor writes `SCR_EL3 = 0x535`
  (`NS`, `FIQ`, `HCE` and `RW` set, `apps/os/continue.S:96-98`, facts
  `monitor.scr_el3`, `.ns`, `.fiq`, from source). EL2 is unused.
- The GIC-600 keeps two security states. Boot stops if `GICD_CTLR.DS` is set
  (`apps/os/boot.c:240`, `monitor.gicd_ctlr.ds`) and enables affinity routing
  for both states plus Group 0 and Non-secure Group 1 (`apps/os/boot.c:245-252`).
- Because `SCR_EL3.FIQ = 1`, Group 0 belongs to EL3 and any Non-secure EL1
  access to Group 0 CPU-interface registers traps to EL3 (Arm IHI 0069G,
  `ICC_IGRPEN0_EL1`, Linux `irq-gic-v3.c` `gic_has_group0`).

## Priority views

Because the GIC has two security states and five implemented priority bits
(`ICC_CTLR_EL1.PRIbits = 4`), EL3 programs priorities in the Secure (stored)
view while Non-secure EL1 sees a 1-bit left-shifted view (Arm IHI 0069G section
4.8.1, Linux `irq-gic-v3.c:95-115`).

- Reading a stored priority `s` at Non-secure EL1 returns `(s << 1) & 0xff`.
- Writing a Non-secure priority `v` at Non-secure EL1 stores
  `((v >> 1) | 0x80) & 0xf8`.

`ICC_PMR_EL1`, distributor priorities and redistributor priorities all obey
this rule. Use `include/a733_gic_priority.h` in C or `ns_view()` and
`stored_from_ns()` in `tools/hw_facts.py`. `checks/hw-facts.py` rejects raw
priority literal comparisons.

| Case | Stored (Secure) | Non-secure EL1 view | Source |
| --- | --- | --- | --- |
| Routed SPIs (for example INTID 97, 71, 143, 95) | `0xd8` | `0xb0` | measured `gic.dist.spi97.priority`, from source `config.spi97.stored_priority` |
| Unmasked write of `ICC_PMR_EL1` (`0xff`) | `0xf8` | `0xf0` | measured `gic.cpuif.icc_pmr_el1.readback_after_write_ff` |
| FreeRTOS API mask written as `0xb0` | `0xd8` | `0xb0` | measured `...readback_after_write_api_mask` |

An interrupt handler may call FreeRTOS `FromISR` APIs only when its stored
priority is numerically at least `0xd8` (matching the API mask `0xb0`).

## Interrupts the OS uses

| INTID | Use | Group | Stored priority | Non-secure view | Route | Trigger |
| --- | --- | --- | --- | --- | --- | --- |
| `0`–`3` | Reschedule SGIs (`kernel/scheduler/bands.h`) | Non-secure 1 (`cpu_continue.c:115`) | `0xd8`, `0xf0`, `0xe8`, `0xe0` (`continue.c:134`) | `0xb0`, `0xe0`, `0xd0`, `0xc0` | Per core | Edge |
| `27` | Shared virtual timer (`CNTV`) | Non-secure 1 (`continue.c:150-151`) | `0xd8` via EL1 write `0xb0` (`apps/os/platform.c:126`) | `0xb0` (`config.intid27.stored_priority_written_ns`) | CPU0 (shared deadline timer, [scheduler status](../status/scheduler.md)) | Level |
| `30` | Scheduler physical timer (`CNTP`) | Non-secure 1 (`cpu_continue.c:115`) | `0xd8` via EL1 write `0xb0` (`apps/os/platform.c:118`) | `0xb0` | Local one-shot per core by default (CPU0 global tick on periodic control builds) | Level |
| `97` | NPU | Non-secure 1 (`irq_table.c`) | `0xd8` (`apps/os/image-tables.c`) | `0xb0` (measured) | Core 1 (`OS_NPU_CORE`, `apps/os/npu.h`) | Level |
| `187` | USB2 host | Non-secure 1 | `0xd8` (`apps/os/image-tables.c`) | `0xb0` (derived `config.spi187.ns_view_priority`) | Core 0 | Level |
| `71`, `143`, `95` | Thermal, DMA0, GPU | Non-secure 1 | `0xd8` (`apps/os/image-tables.c`) | `0xb0` | Core 0 (service core) | Level |

Every routed SPI in `apps/os/image-tables.c` stores at least `0xd8`
(`A733_IRQ_TABLE_MIN_PRIORITY` in `platform/a733-smp-cached/irq_table.h`).

## CPU identity (every core read at EL1)

| Cores | `MIDR_EL1` | `CTR_EL0` | L1 I and D, L2, L3 | `ID_AA64ISAR0` atomics |
| --- | --- | --- | --- | --- |
| `0`–`5`, Cortex-A55 | `0x412fd050` | `0x84448004` | 32 KiB each, 128 KiB, 1 MiB shared | `2` (LSE) |
| `6`–`7`, Cortex-A76 | `0x414fd0b1` | `0x9444c004` | 64 KiB each, 256 KiB, 1 MiB shared | `2` (LSE) |

Every core reports `MPIDR_EL1 = 0x81000000 | (core << 8)`, `REVIDR_EL1 = 0`,
`CNTFRQ_EL0 = 24000000` and `CLIDR_EL1 = 0xc3000123` (facts `cpu.midr_el1`,
`cpu.mpidr_el1`, `cpu.revidr_el1`, `cpu.cntfrq_el0`, `cpu.ctr_el0`,
`cache.ccsidr_el1.selN`). Non-secure EL1 reads `MIDR_EL1` and `MPIDR_EL1` via
`VPIDR_EL2` and `VMPIDR_EL2`, initialized by `apps/os/continue.S:124-127`.

## What traps or reads as zero at Non-secure EL1

- **Traps to EL3.** `ICC_IGRPEN0_EL1` (measured on `1793590176547518274-e819ce89`,
  fact `gic.cpuif.icc_igrpen0_el1.read_traps_to_el3`) and the other Group 0
  CPU-interface registers (`ICC_BPR0_EL1`, `ICC_AP0Rn_EL1`, `ICC_IAR0_EL1`,
  `ICC_EOIR0_EL1`, `ICC_HPPIR0_EL1`). `checks/hw-facts.py` disassembles the
  probe to confirm none are accessed.
- **Non-secure `GICD_CTLR` view.** Reads `0x12` (`EnableGrp1A` and `ARE_NS`).
  `DS`, `ARE_S`, `EnableGrp0` and `EnableGrp1S` are hidden (Arm IHI 0069G,
  "Non-secure access when `GICD_CTLR.DS == 0`").
- **Read-as-zero, write-ignored (`raz-in-view`).** `GICD_IGROUPR`,
  `GICD_IGRPMODR`, `GICR_IGROUPR0`, `GICR_IGRPMODR0` and every field of a
  Secure interrupt read zero at Non-secure EL1. SGIs 4–15 read priority 0
  because boot only writes priorities for SGIs 0–3.
