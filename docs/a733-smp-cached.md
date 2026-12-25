# Cached eight-core start of the A733

Every SunstoneOS image boots through one sequence on the Allwinner A733. Core 0
enters at EL3 (highest privilege), admits the boot contract, builds stage-1
translation tables, powers on cores 1 through 7 and coordinates all eight cores
into cached Non-secure EL1 (kernel privilege) before launching one FreeRTOS
scheduler.

| File | Responsibility |
| --- | --- |
| [apps/os/boot.c](../apps/os/boot.c) | EL3 on core 0 (contract copy, watchdog readback, MBUS 600 MHz restore, GIC distributor setup, secondary power-on, DMA0 security handoff, stop and reset) |
| [apps/os/admission.c](../apps/os/admission.c) | Version-3 boot contract validation, named refusal codes and the EL1 boot record (`os_boot_record`) |
| [apps/os/continue.S](../apps/os/continue.S) | Per-core EL3-to-EL1 setup, EL3 and EL1 vector tables, stackless fault path and breadcrumb supervisor calls |
| [apps/os/platform.c](../apps/os/platform.c) | EL1 pre-scheduler exclusive-access check, timer setup, interrupt dispatch and privileged exit |
| [platform/a733-smp-cached/start.S](../platform/a733-smp-cached/start.S) | Image entry point |
| [platform/a733-smp-cached/continue.c](../platform/a733-smp-cached/continue.c) | Per-core CPU and DSU errata, local GIC-600 redistributor setup, EL3 cache enable, optional L3 partitioning and core barriers |
| [platform/a733-smp-cached/memory.c](../platform/a733-smp-cached/memory.c) | EL3 and EL1 translation-table construction, guarded EL1 stacks and upper-DRAM mapping |
| [platform/a733-smp-cached/irq_table.c](../platform/a733-smp-cached/irq_table.c) | Static Shared Peripheral Interrupt (SPI) routing and constant-time dispatch |

`cmake/a733-smp-cached.cmake` generates the patched FreeRTOS kernel, AArch64
port and per-core GIC continuation source compiled by the OS image. Detailed
component contracts live in [CPU power sequencing](cpu-start.md),
[secondary entry](cpu-entry.md), [local GIC continuation](cpu-continue.md),
[coherence and reset controls](cpu-coherence.md) and
[EL1 memory protection](memory-protection.md).

## Boot memory stays consistent while cores enable translation

Boot state, entry mailboxes, retained reports and EL3 stacks occupy
`0x42000000`–`0x421f0000`. Every core accesses that range at EL3 as Secure
Device-nGnRnE (non-gathering, non-reordering, no early write acknowledgment)
both before and after enabling the Memory Management Unit (MMU). Naturally
aligned scalar loads and stores paired with `DSB SY` publish boot flags, with
no exclusive instructions on Device memory. Boot C units compile with
`-mstrict-align` and `-mgeneral-regs-only`
([code generation flags](designs/code-generation-flags.md)).

Translation tables occupy `0x421f0000` and above. Three 4 KiB pages hold the
EL3 level-1, level-2 and level-3 tables. Five 4 KiB pages hold the OS EL1
tables (level 1, level 2, the level-3 alias page and two level-2 pages for the
application image area), followed by the 64-byte checksum line
`a733_cached_el1_table_sum`. EL3 maps whole table pages as Normal
non-cacheable memory, selecting the Non-secure physical address space for the
EL1 level-1 and level-2 pages. EL1 has no identity mapping of `0x42000000` and
modifies its tables only through the write-back alias described in
[memory protection](memory-protection.md).

Ordinary DRAM uses Write-Back, Write-Allocate (WBWA), Inner Shareable
attributes at both EL3 and EL1, with EL3 RAM descriptors targeting the
Non-secure physical address space so cache tags match Non-secure EL1. Code
starts at `0x41000000` in read-only executable 2 MiB blocks, followed by a
read-only execute-never data block. All remaining mapped RAM is execute-never,
and memory-mapped I/O (MMIO) stays Device memory.

The contract's startup deadline (one second after the watchdog was armed)
bounds every wait across five boot stages.

1. Core 0 admits the version-3 contract, checks watchdog timer (WDT0) and ROM
   redirect registers against it and builds `os_boot_record`. It cleans and
   invalidates the table section and EL1 stack backing with `DC CIVAC`, writes
   all descriptors with Device stores, publishes code, initial RAM and any
   bench volume with `DC CVAC`, applies CPU and DynamIQ Shared Unit (DSU)
   errata while cores 1–7 stay parked, restores MBUS to 600 MHz and initializes
   the GIC distributor and SPI route table.
2. Core 0 powers and releases cores 1–7 through the
   [secondary entry protocol](cpu-entry.md), prepares DMA0 security and applies
   cold-boot security settings. Each secondary applies its local CPU errata,
   verifies that its DSU identity matches core 0, initializes its GIC-600
   redistributor (including reschedule SGIs 0–3) and marks readiness in its
   Device record.
3. All eight cores wait at a Device-memory barrier for every GIC record. Each
   core clears and verifies `SCR_EL3.SIF` (allowing Secure instruction fetches
   from Non-secure read-only code), enables EL3 translation and caches, records
   `SCTLR_EL3` and `TTBR0_EL3`, configures optional DSU L3 partitioning when
   declared and waits until all eight cores adopt EL3 translation.
4. Each core enters Non-secure EL1 through stackless assembly in
   `apps/os/continue.S`. With translation off, it flushes the Non-secure
   aliases of `os_boot_record` and its own EL1 stack backing, verifies the EL1
   table checksum and enables cached EL1 via `a733_cpu_coherence_enable_el1()`.
   It then switches to its guarded stack alias, installs
   `a733_cached_el1_vectors`, enables the Non-secure Group 1 CPU interface
   and checks that `SCTLR_EL1.A` is clear (`0x207` on mismatch).
5. All eight cores execute a bounded exclusive-access check (`LDAXR`/`STLXR`,
   32 increments per core reaching 256 total) in `a733_smp_pre_scheduler()`.
   Core 0 then starts FreeRTOS while secondaries wait for
   `ucPrimaryCoreInitDoneFlag` and enter their first task via `SVC #106`.

Using Device memory for shared boot state during incremental MMU adoption
follows Arm Trusted Firmware-A
[`firmware-design.rst`](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/docs/design/firmware-design.rst).
Device-nGnRnE matches the semantics of MMU-off data accesses.

## Exception paths preserve the cache transition

Core 0 alone writes shared DSU workaround registers, while secondaries verify
the required mask without modifying them ([CPU coherence](cpu-coherence.md)).
Setup clears inherited `CPUACTLR2_EL1` bit 16 on Cortex-A76 so store-to-load
forwarding stays active.

To satisfy the speculative address-translation errata (Cortex-A55 1530923 and
Cortex-A76 1165522), EL3 blocks both EL1 table-walk ranges (`TCR_EL1.EPD0` and
`EPD1`), runs `ISB`, sets `SCTLR_EL1.M` and runs `ISB` while executing at EL3.
Before `ERET` to EL1, `continue.S` writes `SCTLR_EL1`, runs `ISB` and writes
`TCR_EL1` last, matching Trusted Firmware-A `context.S` and
`el3_common_macros.S`. Every EL3 exception entry re-blocks EL1 table walks
before accessing retained records.

Every core installs `a733_cached_el1_vectors`, entering synchronous and IRQ
handlers directly without Spectre branch-history mitigations under the single
trusted-application model ([security status](status/security.md)). EL1 entry
requires `FEAT_SSBS` on every core, sets `SCTLR_EL1.DSSBS` and enters with
`SSBS=1`. Before EL1 translation turns on, `a733_cached_cold_vectors` routes
every exception through a stackless `SMC` to the EL3 fault monitor so no
uncertain RAM access occurs. Cold-entry TLB invalidations run locally with the
duplicated sequence required by Cortex-A76 erratum 1286807.

## The contract and the retained result

The version-3 boot contract (`platform/a733-smp-cached/boot.h`, magic
`A733_OS_CONTRACT_MAGIC`, 224 bytes) is the complete handoff from the stage-2
card loader or the host bench runner. `a733_smp_contract_refusal()` in
[apps/os/admission.c](../apps/os/admission.c) validates build identity, epoch,
generation and its bitwise inverse, boot source (card or bench), WDT0 mode and
expiry times, and any bench FAT32 volume range. A refusal halts with a named
term from [a733_admission_refusal.h](../include/a733_admission_refusal.h),
tested by `checks/admission-stop-name.py` and
`checks/os-contract-admission.py`.

Core 0 writes the terminal status to the retained result at `0x42000000`, and
each core keeps a 128-byte boot and fault record. EL1 reaches those records
only through `SMC` because EL1 cannot write the monitor block. Boot code never
feeds or disarms WDT0, so a boot hang resets the board when the watchdog
expires.

Cache publication cleans owned ranges to the point of coherency with `DSB SY`.
It cannot repair unknown dirty firmware aliases, drain foreign DMA masters or
interrupt a stalled interconnect transaction.

## A fixed interrupt table serves images with several device owners

When `SUNSTONE_A733_IRQ_TABLE` is defined (as in every OS image),
`vApplicationIRQHandler()` dispatches Shared Peripheral Interrupts (SPIs)
through the compile-time table `a733_irq_routes`, where each row names an
interrupt ID, target core, stored Secure priority byte and handler.
[irq_table.c](../platform/a733-smp-cached/irq_table.c) provides three
functions.

- `a733_irq_table_valid()` checks that every ID is a distinct board SPI, every
  core is in `0..7`, every handler is non-null and every stored priority is at
  least `0xd8` (`A733_IRQ_TABLE_MIN_PRIORITY`, the Secure-view value matching
  the Non-secure FreeRTOS API mask `0xb0`, see
  [GIC priority views](hardware/a733-facts.md#priority-views)).
- `a733_irq_table_route()` runs once at EL3 on core 0 while distributor groups
  are disabled. It waits for `GICD_CTLR.RWP` to clear, verifies every listed
  SPI is disabled, inactive and not pending, configures each as a
  level-sensitive Non-secure Group 1 SPI routed to `Aff1 = core`, reads every
  register back and waits for `RWP` again. A timeout returns
  `A733_IRQ_TABLE_RWP_TIMEOUT`. Enabling each line stays with its device owner.
- `a733_irq_table_dispatch()` performs an `O(1)` lookup by SPI and core. Any
  unrouted interrupt or wrong-core delivery stops with status 4.

## Checks

- `checks/qemu-os-boot.py` exercises the OS contract admission and startup on
  the eight-core virtual board ([virtual OS board](qemu-os-board.md)).
- `checks/cached-device-reservations.py` verifies EL3 and EL1 tables and the
  pre-scheduler barrier on eight QEMU cores
  ([cached device reservations](cached-device-reservations.md)).
- `checks/device-memory-capacity.py` checks every EL1 and EL3 descriptor built
  by `memory.c` ([device memory pools](device-memory-capacity.md)).
- `checks/cpu-table-walks.py` verifies table flushes, checksums and `TCR_EL1`
  selection ([EL1 table walks](designs/cpu-table-walks.md)).
- `checks/rt-cores.py` verifies DSU L3 partition derivation and fault cleanup.

Host models do not simulate physical A733 cache tags, DSU snooping,
interconnect ordering or real interrupt latency. Those require board runs
([CPU status](status/cpu.md)).
