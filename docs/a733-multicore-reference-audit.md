# Multicore startup must satisfy both firmware and kernel contracts

The card loader or FEL launcher hands control to SunstoneOS at EL3,
the highest privilege level. [Cached startup](a733-smp-cached.md)
handles firmware initialization and prepares the environment expected
by the AArch64 kernel at EL1. The [multicore records](evidence/a733-smp-supervised.jsonl)
include results from the retired returning probes.

## Linux delegates power-on to firmware

The pinned upstream Linux v6.17
[PSCI implementation](https://github.com/torvalds/linux/blob/e5f0a698b34ed76002dc5cff3804a61c80233a7a/arch/arm64/kernel/psci.c)
(Power State Coordination Interface) calls firmware `CPU_ON` with the target
affinity and entry address, leaving SoC power sequencing to EL3. The pinned
Orange Pi board-kernel
[device tree](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi)
assigns affinities `0x000` through `0x700`, matching SunstoneOS's `MPIDR_EL1`
Aff1 core index. Linux's
[AArch64 boot contract](https://github.com/torvalds/linux/blob/e5f0a698b34ed76002dc5cff3804a61c80233a7a/Documentation/arch/arm64/booting.rst)
requires consistent timers, a coherent memory domain, initialized
exception-level controls and enabled GIC system-register access before EL1
entry. Because SunstoneOS runs no separate EL3 firmware, [cpu-start.md](cpu-start.md)
and [cpu-continue.md](cpu-continue.md) implement those steps directly.

## EL3 must initialize the priority mask before Non-secure delivery

Under Arm IHI 0069G section 4.8.1, when `SCR_EL3.FIQ = 1`, a Secure priority
mask (`ICC_PMR_EL1`) below `0x80` causes Non-secure reads of `ICC_PMR_EL1` to
return zero and Non-secure writes to be ignored. Under section 4.8.4,
Non-secure priority views shift the stored Secure priority left by one bit,
exposing half the priority levels (`0xf8` stored reads `0xf0` at Non-secure
EL1, [GIC priority views](hardware/a733-facts.md#priority-views)).

`apps/os/continue.S` therefore writes `0xff` to `ICC_PMR_EL1` at EL3 and
verifies bit 7 before switching to Non-secure EL1, matching Trusted Firmware-A
`gicv3_cpuif_enable`. The FreeRTOS IRQ handler writes `ICC_EOIR1_EL1` with
`ICC_CTLR_EL1.EOImode = 0` (combined priority drop and deactivation) before
task selection. Under GIC-600 errata notice SDEN-892601 version 12.0, erratum
2384374 affects Shared and Locality-specific Peripheral Interrupts (SPIs and
LPIs), while erratum 1014611 can defer a same-priority SGI or PPI until the
active one is deactivated, which combined deactivation avoids.

## EL0 lock waits require permission to execute WFE

Current [application tasks run at EL1](memory-protection.md).
The EL0 trap described here matters for the earlier unprivileged setup.
The FreeRTOS SMP lock (`vPortRecursiveLock`) executes `SEVL` and `WFE` under
contention, and idle tasks execute `WFI`. Under Arm
[DDI0616A.a](https://documentation-service.arm.com/static/62015c6c965f7d118e3f5f4c)
(section E3.2, pages 391–392), leaving `SCTLR_EL1.nTWE` (bit 18) or `nTWI`
(bit 16) clear allows blocking EL0 `WFE` or `WFI` instructions to trap to EL1
with exception class `0x01`, halting the kernel. `apps/os/continue.S` sets both
`nTWE` and `nTWI` before entering EL1.

## Power, wake and interrupt delivery have separate requirements

| Boundary | Reference specification | SunstoneOS implementation and remaining gap |
| --- | --- | --- |
| CPU release | Program entry address and AArch64 mode, complete PPU power-on, then release secondary. | Implemented in `cpu_start.c` and `cpu_entry.S` on all seven secondaries. |
| Redistributor power | GIC-600 manual ([section 3.6.1](https://documentation-service.arm.com/static/5e7ddddacbfe76649ba53034)) and TF-A [gic-x00.c](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/drivers/arm/gic/v3/gic-x00.c) require the `GICR_PWRR` handshake before local register access. | Executed physically for already-powered frames on all seven secondaries. Transition from powered-off remains open. |
| Redistributor wake | Clear `GICR_WAKER.ProcessorSleep` and wait for `ChildrenAsleep` to clear before ordinary CPU-interface writes. | Implemented in `cpu_continue.c` and executed on all eight cores. |
| System-register access | Enable `ICC_SRE_EL3`, `ICC_SRE_EL2` and `ICC_SRE_EL1`. Arm [IHI 0069G](https://documentation-service.arm.com/static/601412d54ccc190e5e681269) section 11.1 and the [software overview](https://documentation-service.arm.com/static/5f1068720daa596235e7f6ef) section 4.2.1 exempt SRE writes while sleeping. | Implemented in `apps/os/continue.S`. Linux [irq-gic-v3.c](https://github.com/torvalds/linux/blob/e5f0a698b34ed76002dc5cff3804a61c80233a7a/drivers/irqchip/irq-gic-v3.c) enables SRE before wake while TF-A wakes first. Both orders are legal. |
| Local group bits | Arm IHI 0069G section 12.11.12 specifies unimplemented PPI bits in `GICR_IGROUPR0` as read-as-zero and write-ignored. | A733 reads `0xfff0ffff` after writing `0xffffffff`. `cpu_continue.c` verifies required SGI and timer PPI 29/30 bits with mask `0x6000ffff`. |
| Shutdown | Disable CPU-interface groups, synchronize, sleep the redistributor and power down. | Resident OS stops quiesce owners and park secondaries in EL1 before system reset ([CPU status](status/cpu.md)). |

## Publication must cover the executable physical address space

Arm's [TrustZone guide](https://developer.arm.com/-/media/Arm%20Developer%20Community/PDF/Learn%20the%20Architecture/TrustZone%20for%20Armv8-A.pdf)
(sections 3.4–3.5) distinguishes Secure and Non-secure physical address spaces
in cache tags. With the MMU off, EL3 accesses the Secure space and EL1 accesses
the Non-secure space. Maintenance by virtual address operates on the translated
physical address space of the caller.

Two rules follow directly for SunstoneOS startup.

- **Boot publication.** Cleaning code or tables with `DC CVAC` at EL3 while
  the MMU is off acts on the Secure space alone. To prevent stale Non-secure
  cache lines from hiding freshly written descriptors or boot records, each
  core runs `DC CIVAC` at Non-secure EL1 with the MMU off over `os_boot_record`,
  its EL1 stack backing and the EL1 translation tables before enabling
  `SCTLR_EL1.M` ([designs/cpu-table-walks.md](designs/cpu-table-walks.md)).
- **Executable memory.** The returning probe assumed immutable code and
  clean aliases. Publishing data or verifying an upload cannot prove that a
  warm code replacement is visible. Publish through the existing Non-secure
  mapping before entering the monitor. An EL3 clean with translation off
  cannot reach dirty Non-secure executable aliases.
- **Concurrent data cleanup.** When cached writers finish before an uncached
  reader inspects shared RAM, every writer must publish its final store, clean
  and invalidate the written range through the same Non-secure mapping (`DC CIVAC`)
  and complete `DSB SY`. All writers must reach the barrier and stop writing
  before the reader starts. See Trusted Firmware-A
  [cache_helpers.S](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/lib/aarch64/cache_helpers.S).

External reference archives are pinned in `sources.lock.json`, and local audit
snapshots live under `~/.cache/sunstoneos/evidence/multicore-reference-audit-20261018/`.
No Linux code runs in SunstoneOS.
