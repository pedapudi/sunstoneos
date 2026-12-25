# Secondary CPUs wait for authorization before continuing startup

The [secondary entry trampoline](../platform/a733/cpu_entry.S) is the reserved
AArch64 EL3 entry point for A733 cores 1 through 7. Each secondary core owns a
shared-RAM mailbox split into a primary command half and a secondary status
report half. After the [power controller](cpu-start.md) starts a secondary, the
trampoline validates its architectural state, publishes its identity and waits
for release. The [boot coordinator](../platform/a733/cpu_entry.c) issues
release only after power-request cleanup succeeds and the arrival report passes
validation.

Host sanitizer checks, Unicorn instruction emulation and freestanding AArch64
compilation pass, and all seven secondaries execute this handoff at every OS
boot on hardware ([CPU status](status/cpu.md)).

## The boot owner reserves memory before starting a CPU

The [interface](../include/a733_cpu_entry.h) exclusively borrows one
initialized, unpolled `struct a733_cpu_start` power controller for the entire
handoff. Platform startup must reserve the linked entry code, temporary
vectors, continuation target, mailboxes and EL3 stacks, zero the mailbox array
once before any secondary starts, publish code to physical memory and remove
dirty or cacheable aliases covering those allocations. A nonzero `epoch`
identifies one startup attempt and is never reused within the reservation's
lifetime.

| Allocation | Size and alignment | Ownership |
| --- | --- | --- |
| `a733_cpu_mailboxes` | 2 KiB, 128-byte aligned | Eight 256-byte slots, each separating the 128-byte primary command from the 128-byte secondary report to prevent false sharing |
| `a733_cpu_entry_stacks` | 32 KiB, 4 KiB aligned | Eight 4 KiB EL3 stacks (top of stack for core `n` sits at `(n + 1) * 4096`) |

Core 0's slot and stack remain unused. The [native primary adapter](../platform/a733/cpu_entry_native.c)
runs only on core 0 at EL3 with translation and data cache disabled and
little-endian access. It verifies that entry code, mailboxes and stacks occupy
disjoint physical DRAM below 4 GiB and that `a733_cpu_secondary_continue` lies
outside those ranges. It publishes commands with `DSB SY` followed by `SEV`.

## Entry validates architecture before writing memory

The trampoline checks `CurrentEL == EL3`, masks DAIF exceptions and requires
little-endian access with `SCTLR_EL3` M, C and I clear (`A733_ENTRY_SCTLR_REJECT`).
It installs temporary EL3 vectors and decodes core index `1..7` from
`MPIDR_EL1` Aff1, parking on core 0 or invalid affinities.

Before writing memory, the secondary requires an armed command
(`A733_ENTRY_ARMED`) with matching magic (`A733_ENTRY_MAGIC`), core index,
nonzero epoch, bitwise inverse epoch and zero reserved fields, plus an
all-zero report half. It writes its epoch, core, `MIDR_EL1`, `MPIDR_EL1` and
`SCTLR_EL3`, publishes `A733_ENTRY_ARRIVED` after `DSB SY`, signals `SEV` and
enters an event-driven wait loop (`SEVL`/`WFE`). The loop rechecks immutable
command fields on every wakeup and records a fault if the command mutates
outside the `ARMED` to `RELEASE` transition. It never touches hotplug or PPU
registers.

Temporary exception vectors invoke a stackless handler that re-derives core and
mailbox addresses, checks the epoch, records `ESR_EL3`, `FAR_EL3`, `ELR_EL3`
and `SPSR_EL3`, publishes `A733_ENTRY_FAULT` and parks. Nested faults and
pre-admission faults park without writing a report. Architectural assumptions
follow Trusted Firmware-A `0892ad4d`
[EL3 entry macros](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/include/arch/aarch64/el3_common_macros.S)
and
[register definitions](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/include/arch/aarch64/arch.h).

## The primary retains ownership through release

Each call to `a733_cpu_entry_poll()` executes one mailbox step or one
`a733_cpu_start_poll()` step under the power controller's absolute microsecond
deadline. Core 0 checks that the slot is zero, arms the command, drives the
power controller to `A733_CPU_START_POWERED`, waits for a valid arrival report,
publishes `A733_ENTRY_RELEASE` and waits for `A733_ENTRY_RELEASED`.

Report validation checks the part identifier in `MIDR_EL1` against
[Cortex-A55](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/include/lib/cpus/aarch64/cortex_a55.h)
for cores 1–5 and
[Cortex-A76](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/include/lib/cpus/aarch64/cortex_a76.h)
for cores 6–7, retaining variant and revision fields for errata planning. All
eight board cores are physically identified in
[hardware facts](hardware/a733-facts.md#cpu-identity-every-core-read-at-el1).

Any error or deadline expiry transitions to `A733_CPU_ENTRY_RETAINED` with no
rollback or retry. `A733_CPU_ENTRY_DISPATCHED` proves that the secondary
acknowledged release before branching to the fixed continuation symbol.

## The continuation establishes the remaining CPU state

On release, the trampoline loads `SP_EL3` with the core's reserved 4 KiB stack
top (optionally painting `A733_ENTRY_STACK_WATERMARK` when
`SUNSTONE_A733_OS_STACK_WATERMARK` is enabled), publishes
`A733_ENTRY_RELEASED` and branches to `a733_cpu_secondary_continue`
([apps/os/continue.S](../apps/os/continue.S)).

| Register | Value on entry to `a733_cpu_secondary_continue` |
| --- | --- |
| `x0` | Core index (`1..7`) |
| `x1` | Startup epoch |
| `x2` | Physical address of this core's report |
| `x3` | Physical address of this core's command |
| `SP_EL3` | Top of this core's 4 KiB EL3 stack |

DAIF stays masked with MMU and caches off. The continuation must replace the
temporary vectors before enabling caches or altering `TPIDR_EL3`, and must
never return. Returning branches to a fault-and-park stub.

## Host verification

Run the sanitizer and instruction-emulation check on the host (add
`--resident-owner` to exercise resident-mode entry).

```sh
~/.cache/sunstoneos/venv/bin/python checks/a733-cpu-entry.py \
  --evidence ~/.cache/sunstoneos/evidence/cpu-entry-check
```

The sanitizer suite exercises the coordinator with `cpu_start.c` across all
seven targets, injecting premature release, faulty callbacks, stale slots,
clock regression and terminal silence. The Unicorn harness runs the linked
`cpu_entry.S` trampoline and enforces that secondary writes touch only the
target core's report half. System registers, barriers and events are modeled.
Physical board status is tracked in [CPU status](status/cpu.md).
