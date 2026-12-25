# Local GIC-600 continuation and non-cacheable EL1 profile

The [CPU continuation module](../platform/a733/cpu_continue.c)
([include/a733_cpu_continue.h](../include/a733_cpu_continue.h)) provides two
pieces of A733 bring-up.

1. A bounded per-core GIC-600 redistributor initialization state machine
   (`a733_cpu_continue_init()` and `a733_cpu_continue_poll()`) plus the A733
   Software Generated Interrupt (SGI) affinity encoder `a733_cpu_sgi1r()`. Every
   SunstoneOS image compiles this state machine via
   `platform/a733-smp-cached/continuation-core.patch` and runs it on all eight
   cores during [cached startup](a733-smp-cached.md).
2. A standalone non-cacheable EL1 table builder (`a733_cpu_continue_tables()`)
   and preparation helper used by host checks. The integrated OS uses the
   cached EL3 and EL1 path in [apps/os/continue.S](../apps/os/continue.S) and
   [platform/a733-smp-cached/continue.c](../platform/a733-smp-cached/continue.c).

The state machine passes host AddressSanitizer and UndefinedBehaviorSanitizer
checks, and every eight-core OS boot executes its GIC-600 sequence on hardware
([CPU status](status/cpu.md)). `apps/os/continue.S` has no instruction-level
host emulation.

## Each CPU configures only its local interrupt bank

Before running `a733_cpu_continue_poll()`, core 0 must finish GIC distributor
setup and every SGI and Private Peripheral Interrupt (PPI) source for the
calling core must be quiescent. Each poll performs at most one MMIO read or
write with pre- and post-access monotonic microsecond checks against the boot
deadline.

1. **Distributor check.** Read `GICD_CTLR` (`0x03400000`), verify dual security
   states with affinity routing and Group 0 and Non-secure Group 1 enabled
   (`(val & 0x73) == 0x33`) and wait for `RWP` (bit 31) to clear. Expiry while
   `RWP` remains set returns `ERROR_DISTRIBUTOR_BUSY`.
2. **Redistributor scan.** Scan all eight 128 KiB frames starting at
   `0x03460000` via `GICR_TYPER`. Require each Aff1 core index `0..7` once,
   virtual LPIs disabled and the `Last` bit set only on frame 7.
3. **Secondary wake enable.** Cores 1–7 verify clear hotplug power-request bits
   and clear bit 1 (GIC wakeup disable) in `0x07050200 + core * 4`, preserving
   all other bits. Core 0 skips hotplug accesses.
4. **GIC-600 redistributor power-up.** Following Trusted Firmware-A `0892ad4d`
   [gic-x00.c](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/drivers/arm/gic/v3/gic-x00.c)
   (`cpu-continue-gic600-power` in `sources.lock.json`), wait until
   `GICR_PWRR` group power-down and power-off status bits match, write `0`
   (power on this core alone, `RDAG = 0`) and confirm `RDPD` (bit 0) clears. A
   rejected request during a group transition loops back to the stability check
   under the original deadline.
5. **Redistributor wake.** Confirm `GICR_CTLR.EnableLPIs` is clear and wait for
   `RWP` (bit 3). Following Trusted Firmware-A
   [gicv3_helpers.c](https://github.com/ARM-software/arm-trusted-firmware/blob/0892ad4db8f8f4c95775cc7d0505b6c12dda1f9e/drivers/arm/gic/v3/gicv3_helpers.c),
   if `GICR_WAKER.ProcessorSleep` is set, wait for `ChildrenAsleep`, clear
   `ProcessorSleep` and wait for `ChildrenAsleep` to clear.
6. **Local SGI and PPI configuration.** Disable all 32 local interrupts, wait
   for `RWP`, clear pending and active bits and confirm active reads zero.
   Write `0xffffffff` to `GICR_IGROUPR0` and `0` to `GICR_IGRPMODR0` so all
   implemented local interrupts belong to Non-secure Group 1. Set timer PPIs 29
   and 30 level-sensitive in `GICR_ICFGR1`, write SGI0 priority `0xf0` and
   enable SGI0.
7. **Verification.** Wait for `RWP` and verify group, modifier, enable and
   priority readbacks. Under Arm IHI 0069G section 12.11.12, unimplemented PPI
   bits in `GICR_IGROUPR0` are read-as-zero and write-ignored (A733 reads
   `0xfff0ffff`), so verification masks against `0x6000ffff` (all 16 SGIs plus
   timer PPIs 29 and 30). In OS images, `platform/a733-smp-cached/continue.c`
   subsequently configures reschedule SGIs 0–3. It sets up PPI 27 on core 0
   only when `SUNSTONE_TASK_DEADLINES` is enabled.

Any access error, mismatch or deadline expiry enters `A733_CONTINUE_RETAINED`
without rollback, and later polls issue no callbacks. `A733_CONTINUE_GIC_READY`
proves this local register sequence only. Because A733 places the core number
in Aff1 (`Aff0 = 0`), `a733_cpu_sgi1r(core, &out)` encodes single-target SGI0
as `(core << 16) | 1`.

## The standalone non-cacheable diagnostic profile

When built standalone without the cached OS platform, `a733_cpu_continue_tables()`
builds a two-page identity map for 128 MiB of Normal non-cacheable DRAM with
`MAIR_EL1 = 0x4400` and `TCR_EL1 = A733_CPU_COHERENCE_TCR_UNCACHED_WALK`
(`0x200803019`), keeping instruction and data caches disabled.

| Physical interval (upper endpoint excluded) | Memory type and permissions |
| --- | --- |
| `0x00000000`–`0x40000000` | Device-nGnRnE, EL1 read/write, execute-never |
| `0x40000000`–`0x48000000` | Normal non-cacheable, Inner Shareable (exceptions below) |
| `0x41000000`–`0x41200000` | Code, EL0 and EL1 read-only and executable |
| `0x42000000`–`0x42200000` | Monitor allocations, EL1 read/write, execute-never |
| Remaining mapped DRAM | EL0 and EL1 read/write, execute-never |

Because the [Cortex-A55 r2p0 manual](https://documentation-service.arm.com/static/5e7e09f6a3736a0d2e862d2f)
(section A6.4.2) allows a Data Abort on exclusive accesses (`LDAXR`/`STLXR`) to
non-cacheable regions lacking global monitor support, the standalone path runs
a private exclusive probe and `a733_smp_pre_scheduler()` before entering
FreeRTOS via `SVC #106`. Eight 32 KiB EL1 stacks reside in
`0x41200000`–`0x42000000`, while mailboxes, EL3 stacks, plan, records and
tables reside in `0x42000000`–`0x42200000`. The cached OS path replaces these
tables with the write-back profile in [memory protection](memory-protection.md).

## Host verification

Build and run the sanitizer check for the GIC-600 state machine and
non-cacheable table builder on the host.

```sh
~/.cache/sunstoneos/venv/bin/python checks/a733-cpu-continue.py \
  --evidence ~/.cache/sunstoneos/evidence/cpu-continue-check
```

The check tests all eight local banks with reordered redistributor frames,
powered-down frames, rejected group transitions, preserved unrelated bits,
table permissions and fault or deadline injection across all 38 operations in
the secondary sequence. It refuses to overwrite an existing evidence directory.
A transition of a GIC-600 redistributor from powered-off to powered-on on
hardware remains open alongside cold-boot repeatability in
[CPU status](status/cpu.md).
