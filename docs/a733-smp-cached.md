# Cached eight-core start of the A733

Every SunstoneOS image starts the same way: core 0 enters at EL3, admits the
boot contract, builds the translation tables, starts the other seven cores,
and all eight enter nonsecure EL1 with translation and caches on before one
FreeRTOS scheduler runs on them. This document describes that start from the
admission to the scheduler.

The start code is in two directories:

| File | What it holds |
| --- | --- |
| [apps/os/boot.c](../apps/os/boot.c) | EL3 on core 0: contract copy, watchdog readback, interrupt distributor, secondary power-on, stop and reset |
| [apps/os/admission.c](../apps/os/admission.c) | The contract's terms and the boot record the OS reads afterwards |
| [apps/os/continue.S](../apps/os/continue.S) | Per-core EL3 setup, entry to EL1, vectors, fault path |
| [apps/os/platform.c](../apps/os/platform.c) | EL1: pre-scheduler check of the eight cores, tick, interrupt dispatch, exit |
| [start.S](../platform/a733-smp-cached/start.S) | The image's entry point |
| [continue.c](../platform/a733-smp-cached/continue.c) | Per-core CPU workarounds, redistributor, EL3 cache enable and the waits between the cores |
| [memory.c](../platform/a733-smp-cached/memory.c) | The EL3 and EL1 translation tables |
| [irq_table.c](../platform/a733-smp-cached/irq_table.c) | Routes of the device interrupts |

`cmake/a733-smp-cached.cmake` generates the patched FreeRTOS kernel and port
files and the per-core continuation that the OS target compiles.

## Boot memory stays consistent while cores enable translation

Boot controllers, entry mailboxes, retained reports and EL3 stacks occupy
`0x42000000..0x421f0000`. Every EL3 participant accesses those bytes as Secure
Device-nGnRnE before and after enabling its MMU. Naturally aligned scalar
loads/stores and `DSB SY` publish boot state. No exclusive instruction accesses
this region. Boot C uses `-mstrict-align` and `-mgeneral-regs-only`.

The translation tables occupy the separate reservation that starts at
`0x421f0000`. Three 4 KiB pages hold the EL3 level-one, level-two and
level-three tables. EL1 has a level-one and a level-two page, one level-three
page for aliases, and two level-two pages for the application image area.
EL3 maps the table pages as Normal non-cacheable memory, with the nonsecure
physical address space for the EL1 level-one and level-two pages. All table
writes of the boot finish before publication and the first walk. EL1 has no
identity mapping of this reservation; it reaches its own tables only through
the write-back alias that [memory protection](memory-protection.md) describes.

Ordinary RAM uses Write-Back, Write-Allocate, Inner Shareable attributes at both
exception levels. EL3 descriptors select the nonsecure physical address space,
matching nonsecure EL1. Code starts at `0x41000000` in as many read-only 2 MiB
blocks as it needs, and read-only data has the next block. Other ordinary RAM
is execute-never. MMIO remains Device memory.

The contract's startup deadline, one second after the watchdog was armed,
bounds every wait of this sequence:

1. Core 0 admits the contract and compares the watchdog registers with it. It
   cleans and invalidates the table section, writes the tables with Device
   stores, and publishes code and initial RAM with `DC CVAC`. It then applies
   its CPU and DSU reset workarounds while the other cores remain parked.
2. Core 0 powers and releases each secondary through the authenticated entry
   protocol. Each secondary applies its local reset workarounds and checks
   that the DSU identity matches core 0's. Each core prepares its GIC
   redistributor and publishes readiness in its own Device record.
3. All cores wait for every reset and GIC record. Each enables its EL3
   translation and caches after clearing and verifying `SCR_EL3.SIF`. That
   control must allow Secure instruction fetches from the immutable NS-mapped
   code. Each core records the actual SCTLR and TTBR readbacks, and waits until
   every core has published successful EL3 adoption. This barrier accesses only
   the Device monitor; it cannot introduce a Device/Normal alias on its flags.
4. Each core enters EL1 through a stackless assembly path. With translation
   off it removes the nonsecure cache lines of the boot record and of its own
   stack, then enables the cached RAM profile and verifies the control-register
   readbacks. Only then does it switch to its guarded stack, install the
   runtime vectors and publish its cached runtime record.
5. An eight-core exclusive-access check requires 32 protected increments per
   core and a final total of 256. Only then can the port start FreeRTOS.

Arm's Trusted Firmware-A documents Device memory for shared boot state during
incremental MMU/cache adoption in
[`firmware-design.rst`](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/docs/design/firmware-design.rst).
This start uses the stricter nGnRnE subtype, matching MMU-off data accesses.

## Exception paths preserve the cache transition

The pinned CPU implementation supplies revision-specific reset controls and
patch-store sequences through [the coherence component](cpu-coherence.md).
The primary alone writes shared DSU controls. Other cores verify the required
mask without modifying the shared register.

The speculative address-translation workaround blocks both EL1 table walks,
executes an instruction barrier, sets `SCTLR_EL1.M`, and executes another
instruction barrier while EL3 runs. Before entering EL1, the image restores
SCTLR, executes an instruction barrier, and restores TCR last. The ordering
follows pinned Trusted Firmware-A `context.S` and `el3_common_macros.S`.

Every EL3 exception entry blocks EL1 table walks before accessing the retained
report.

Every core uses the single EL1 vector table (`a733_cached_el1_vectors`), which
enters its synchronous and IRQ handlers directly without Spectre branch-history
clearing under the trusted-application model
([Security settings](status/security.md)). Fatal EL1 entries issue a stackless
SMC to the EL3 monitor.

EL1 entry requires `FEAT_SSBS` on every core, sets `SCTLR_EL1.DSSBS` so
exceptions enter EL1 with `SSBS=1`, and sets `SSBS` in the initial EL1 state.

Before EL1 cache enablement, a separate vector table has only stackless fatal
handlers. It remains installed through control-register verification. A failed
or late enable therefore cannot write ordinary RAM using uncertain attributes.
The EL3 monitor records the failure in that core's Device slot and retains all
ownership. Unsupported contexts and recursive report failures park.

The start's only TLB invalidations are the cold-entry local operations in the
coherence component. They include the required duplicated invalidation
sequence. What the running OS changes in its tables, and how it invalidates
them, is in [memory protection](memory-protection.md).
CPU coherence setup clears inherited `CPUACTLR2_EL1` bit 16 on Cortex-A76 so
store-to-load forwarding stays enabled.

## The contract and the retained result

The contract is the whole handoff from the program that loaded the image: the
card's stage 2 or the bench runner. [boot.h](../platform/a733-smp-cached/boot.h)
defines its layout, `A733_OS_CONTRACT_MAGIC` its magic, and its version is 3.
`a733_smp_contract_refusal` in [admission.c](../apps/os/admission.c) checks each
term because the boot depends on it: this image's build identity, the boot's
epoch and generation, the boot source, the watchdog as the writer armed it, and
the range of a bench volume. A refused contract stops with the name of the
refused term ([a733_admission_refusal.h](../include/a733_admission_refusal.h));
`checks/admission-stop-name.py` covers the names and `checks/os-contract-admission.py`
the terms.

Core 0 publishes the final status in the retained result at `0x42000000`. Each
core also has a retained boot and fault record. EL1 completion or failure
reaches those records through SMC; EL1 cannot write the secure monitor. The
start never feeds or disarms the watchdog, so a hang ends in its reset.

Publication cleans owned ranges and issues `DSB SY`. It cannot repair an
unknown firmware cache alias, drain another bus master or recover a stalled bus.
A software deadline cannot bound an instruction blocked by the interconnect.

## A fixed interrupt table serves images with several device owners

Defining `SUNSTONE_A733_IRQ_TABLE` adds one dispatch step to the shared
interrupt handler, after the timer and SGI cases. The image defines a constant
table, `a733_irq_routes`, with one entry per shared peripheral interrupt: its
interrupt ID, the one core that handles it, its GIC priority byte and its
handler. [irq_table.c](../platform/a733-smp-cached/irq_table.c) provides:

- `a733_irq_table_valid`: every ID is a distinct SPI, every core exists, every
  handler is set, and every priority is numerically at least `0xb0`, the
  FreeRTOS API ceiling in the secure-monitor configuration.
- `a733_irq_table_route`: run once at EL3 by the primary boot, before groups
  are re-enabled. It programs each entry as a level-sensitive nonsecure
  Group 1 SPI routed to its core, then reads every register back. It waits
  for the distributor's write-pending bit (`GICD_CTLR.RWP`) to clear before
  it reads the distributor state and again after the route writes, as Linux
  and TF-A do; if the bit stays set until the deadline it returns
  `A733_IRQ_TABLE_RWP_TIMEOUT`. It refuses before writing anything if the
  groups are enabled, an entry is already enabled, pending or active, or the
  deadline has passed. Enabling each source stays with its device owner.
- `a733_irq_table_dispatch`: runs the handler routed to the interrupt and
  core. An interrupt outside the table, or delivered to another core, keeps
  the existing status-4 stop.

The OS target defines `SUNSTONE_A733_IRQ_TABLE`.

## Checks

`checks/qemu-os-boot.py` admits a bench contract with the OS's admission and
runs the OS from there; a virtual board replaces the EL3 boot. These checks
run the start code itself:

- `checks/cached-device-reservations.py`: the tables at EL3 and EL1 on eight
  cores, and the pre-scheduler check
  ([cached device reservations](cached-device-reservations.md)).
- `checks/device-memory-capacity.py`: every EL1 and EL3 entry of the builder
  ([device memory](device-memory-capacity.md)).
- `checks/rt-cores.py`: the fault path's L3 partition cleanup.

No host model reproduces A733 cache tags, the DSU, interconnect ordering or
physical interrupt timing; those rest on board runs.
