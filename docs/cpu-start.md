# Bounded secondary CPU power sequencing

The [CPU startup controller](../platform/a733/cpu_start.c) programs the A733
reset entry address, architecture mode and power-on handshake for secondary
cores 1 through 7. Every OS image invokes it from `apps/os/boot.c` on core 0.
Host sanitizer and firmware-comparison checks pass, and all seven secondaries
power on and boot into FreeRTOS on the board ([CPU status](status/cpu.md)).

ON and OFF are the Power Processing Unit (PPU) states for a single core while
the SoC and primary core 0 stay powered. Clock gating, reset lines and software
mailboxes are separate controls. The [interface](../include/a733_cpu_start.h)
accepts one serialized privileged boot owner, copied MMIO and clock callbacks,
a reserved entry address, a target core index and an absolute microsecond
deadline. Each call to `a733_cpu_start_poll()` performs at most one register
access or memory barrier with monotonic time checks before and after it.

## Ownership precedes power requests

Before initializing the controller, platform startup must exclusively reserve
the target core, its boot and power registers, clocks, rails, interconnect and
entry memory, publish executable code to DRAM and exclude remote firmware
writers. The nonzero `lease` field identifies that external reservation.

Only boot core 0 (`MPIDR_EL1` affinity level 1 equal to 0) may start
secondaries. `a733_cpu_index()` decodes the core index from Aff1, requires
Aff0, Aff2 and Aff3 to be zero and rejects reserved MPIDR bits or indices
outside `0..7`. Physical observations identify cores 0–5 as Cortex-A55 r2p0
(`MIDR_EL1 = 0x412fd050`) and cores 6–7 as Cortex-A76 r4p1 (`0x414fd0b1`,
[hardware facts](hardware/a733-facts.md#cpu-identity-every-core-read-at-el1)).

The entry address must be 4-byte aligned in DRAM below 4 GiB (`0x40000000` to
`0xffffffff`), matching the initial image placement. The secondary executes at
reset privilege (EL3) and must park in its [entry mailbox](cpu-entry.md)
without touching hotplug registers until core 0 completes power cleanup.

## The controller verifies entry and request cleanup

For secondary core index `n` (`1..7`), the controller uses these registers
([include/a733_cpu_off.h](../include/a733_cpu_off.h)).

| Register | Address | Relevant field |
| --- | --- | --- |
| Reset architecture | `0x08001000 + n * 0x1000` | Bit 0 selects AArch64 |
| Entry low and high words | Architecture address + 4 and + 8 | Low 32-bit entry address, high word 0 |
| Hotplug control | `0x07050200 + n * 4` | Bit 0 enables the request |
| Hotplug mode | `0x07050220 + n * 4` | Bit 0 requests power-on |
| PPU power policy | `0x07052000 + n * 0x1000` | `0x100` selects dynamic OFF |
| PPU power status | `0x07052008 + n * 0x1000` | Low four bits report OFF (0) or ON (8) |

The `held` field selects one of three entry policies
(`enum a733_cpu_start_entry`): `A733_CPU_START_FEL` (0, returning hotplug
sequence without policy writes), `A733_CPU_START_COLD` (1, stage-2 static OFF)
and `A733_CPU_START_RESIDENT` (2, used by `apps/os/boot.c`, accepting either
static OFF or FEL dynamic OFF `0x100`).

1. Verify PPU status low nibble is OFF (0), read hotplug control and mode with
   bit 0 masked off and (when `held` is nonzero) inspect PPU policy. Any core
   not OFF fails immediately with `A733_CPU_START_INITIAL_STATE`.
2. Write and verify entry low, entry high (zero) and AArch64 architecture bit,
   then execute a publication barrier.
3. If the core was held in a policy other than dynamic OFF (`0x100`), write
   `0x100` to PPU policy, verify readback and wait for status acknowledgment.
4. Set hotplug mode bit 0, then hotplug control bit 0, and poll PPU status
   until the low nibble reads ON (8).
5. Restore the original control and mode words (with bit 0 clear), verify both
   readbacks and execute a final barrier. Whole-word restoration preserves
   unrelated bits such as the GIC wakeup-disable bit.

`A733_CPU_START_POWERED` proves only that the PPU reported ON and hotplug
request cleanup completed before the deadline. Secondary arrival, EL3 setup,
GIC initialization and scheduler entry are verified separately by
[cpu-entry.md](cpu-entry.md) and [a733-smp-cached.md](a733-smp-cached.md). Any
callback failure, invalid initial state, readback mismatch, regressing clock or
expired deadline enters `A733_CPU_START_RETAINED` without rollback or retry,
and later polls invoke no callbacks.

## Published firmware corroborates the register sequence

The binary reference is the published board
[monitor firmware](https://github.com/orangepi-xunlong/orangepi-build/blob/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/monitor.fex)
(`monitor.fex`, 78,609 bytes, SHA-256
`8af16b86ae8e2eff634a3ebca76a8cdf3c10b3540387573d46c3d785545b2632`), kept
outside tracked source. The host harness executes three isolated helpers from
that image (`0xc4a0` entry words, `0xc298` AArch64 select, `0xc314` power
sequence) under Unicorn and verifies that every write for cores 1 through 7
matches `cpu_start.c`.

The experimental
[TF-A A733 port](https://github.com/InfernoEmbedded/arm-trusted-firmware/tree/5bc9605cbfc175276920c3204658c025da3ae279/plat/allwinner/sun60i_a733)
corroborates the NCAT2 power sequence and NCAT3 register layout. Its incomplete
power-management code serves as readable reference only.

## Host verification

Run the sanitizer and firmware-comparison batch on the host (add `--resident`
to also check resident static-OFF and dynamic-OFF entry).

```sh
~/.cache/sunstoneos/venv/bin/python checks/a733-cpu-start.py \
  --firmware ~/.cache/sunstoneos/sources/cpu-startup/monitor.fex \
  --evidence ~/.cache/sunstoneos/evidence/cpu-start-check
```

The check covers all seven targets, initial-state refusals, configuration
copying, fault and late-completion injection at every step, stuck power
requests, clock regression and terminal silence. Physical board status and open
cold-boot repeatability work are tracked in [CPU status](status/cpu.md).
