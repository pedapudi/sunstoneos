# CPU cluster clocks and voltages use fixed operating points

Status: implemented and host-modeled. The driver follows the board thermal
policy, reads its permission from a grant record that an OS session can
carry, and times work in cycles of the cluster that ran it. The integrated OS
image links it in every build and calls it only when the session carries a CPU
clock grant ([the OS owner](#the-integrated-os-image-owns-the-driver-in-its-thermal-task)).
No prepared OS session carries a grant that names a cluster. Board bundle 20
runs the driver in a returning CPU0 image with a fixed grant of two CPU-B
changes at 800 mV ([top operating points](designs/cpu-top-opp.md)); it is
frozen and has not run. Nothing in the driver has run on a board. Any
physical use needs the user's approval for each clock or voltage change.

The A733 has two CPU clusters and a shared DynamIQ unit:

- **CPU-L**, the six Cortex-A55 cores (cpu0–cpu5). The board device tree
  supplies them from AXP8191 output DCDC5.
- **CPU-B**, the two Cortex-A76 cores (cpu6–cpu7), supplied from DCDC3.
- **DSU**, the DynamIQ Shared Unit with the L3 cache. It also uses DCDC5,
  so every DCDC5 voltage must cover both CPU-L and the DSU.

Boot0 leaves CPU-L at 494 MHz: the 26 MHz oscillator times N=38, divided by
2. The recognition timings in [mimus.md](mimus.md) were measured at that
configured rate. The pinned operating-point table permits CPU-L up to
1794 MHz and CPU-B up to 2002 MHz, depending on the chip's speed bin. These
rate ratios are upper bounds on speedup; work limited by memory or the DSU
clock gains less.

The implementation consists of [the API](../include/a733_cpu_clock.h) and
[the driver](../drivers/clock/a733_cpu_clock.c). It uses the shared
[clock registry](clock-leases.md), [rail ledger](power.md) and
[PMIC provider](pmic-runtime.md).

## Registers and rate decoding

Each domain has a PLL word and a word that holds its clock source selector
(the mux) and post-divider P. The CPU PLL block starts at `0x08870000`.

| Domain | PLL word | Mux and P word | Driver may write |
| --- | --- | --- | --- |
| CPU-L | `0x08871000` | `0x0887101c` | yes |
| CPU-B | `0x08872000` | `0x0887201c` | yes |
| DSU | `0x08873000` | `0x0887301c` | yes |

In the PLL word, bits 31 to 27 are enable, LDO enable, lock enable, lock and
output enable; bit 26 requests an update; N is bits 15:8. In the mux word,
bits 26:24 select the source and bits 17:16 hold P. Sources 0 to 2 are the
DCXO oscillator and source 3 is the domain's own PLL. The configured rate on
source 3 is `DCXO × N ÷ 2^P`. P is a power-of-two exponent because the
pinned `ccu_nkmp.c` computes the rate with `1 << p` and programs P with
`ilog2`. Sources 4 and 5 (PERI0 2X and PLL_CPU_BACK) are not decoded.

`a733_cpu_clock_report` reads the oscillator, the speed-bin word and all
three domains, and decodes their configured rates. It writes nothing, so any
image with read access to these words can use it to name the clock in a
timing record. A decoded rate is a configured value. The cycle timing below
measures the rate independently. The mimus recording path still prints only
CPU-L and omits the clock line from native images; it can call this report
and the cycle timing instead.

## Operating points come from the 26 MHz table columns

The driver holds the `opp-microvolt-26m-vf*` rows of the pinned
`sun60iw2p1-cpu-vf.dtsi` (version V0.9) for CPU-L, CPU-B and the DSU. The
board's oscillator runs at 26 MHz, and the vendor drivers select these
columns for that oscillator. The 24 MHz columns do not apply. Each row lists
one voltage per speed bin, and a zero voltage marks a point that the bin does
not support. For example, the 1794 MHz CPU-L point needs 1000 mV on bin
vf0000 and is unsupported on vf0100.

The speed bin comes from the SID eFuse word at `0x0300624c`, as in the
vendor `sunxi_get_soc_dvfs`. The code is bits 23:16 when they are nonzero and
bits 15:8 otherwise. The table's `vf_mapping_table` maps the code to a
column:

| Code | Column | Driver behavior |
| --- | --- | --- |
| `0x00` | vf0000 | Uses the envelope described below |
| `0x01`–`0x06` | vf0100–vf0600 | Uses that column |
| `0x14`, `0x15` | vf0401, vf0501 | Uses that column |
| `0x11`, `0x12` | vf0101, vf0201 | Refused: the tables have no such column |
| any other | none | Refused |

An unprogrammed fuse also reads code 0, so code 0 cannot distinguish a
vf0000 chip from a missing bin. For code 0 the driver uses an envelope: a
row is admitted only when every column supports it, at the highest voltage
among the columns. On CPU-L this admits 416, 1014, 1196 and 1404 MHz at 800,
800, 850 and 950 mV.

Every block defaults to the highest point of its column; lower points are
optional modes. [The top operating-point design](designs/cpu-top-opp.md)
derives those points for each bin and the board steps that reach them.

A PLL program for a point uses P=0 and N = rate ÷ 26 MHz at or above
676 MHz, and P=1 below it. These are the values that the pinned driver's
search chooses, within its 26 MHz range of N = 26–84 for CPU-L and 26–86 for
CPU-B.

## A session grants operating points

`a733_cpu_clock_request` refuses every transition unless the configuration
carries a grant with a nonzero session, the cluster's bit and a maximum rate
at or above the target. A grant of CPU-L also admits the DSU, which shares
DCDC5, under the DSU rules below. The grant does not count transitions: a
change costs a PLL relock and a rail ramp, both bounded below, and the
reviewed operating points are what the approval covers. (Until 2026-12-13 the
record carried a count of 1 to 64 changes, an approval budget from before the
points were reviewed; a long resident run lost its raised clocks after a few
thermal cycles.) A session carries a grant only when it is built with
`tools/session.py build --clock-grant` and the board runner admits it, and the
runner records the user's approval of its points in its evidence record
(`--approved-by coordinator`); the session does not carry it.

An OS session carries the grant as a 96-byte little-endian record, which
`a733_cpu_clock_grant_load` checks and converts into the driver's
configuration:

| Bytes | Field |
| --- | --- |
| 0..23 | Magic `0x4153373343505531`, version 1, size 96 |
| 24..31 | Owner of the driver's clock and rail leases; nonzero |
| 32..47 | Epoch and generation of the board session that carries the record |
| 48..51 | Cluster bits: 1 for CPU-L, 2 for CPU-B |
| 52..59 | Highest admitted operating point of CPU-L and of CPU-B, in MHz |
| 60..63 | Ignored (formerly the change count; recorded templates still carry 4) |
| 64..67 | `perf`: 0 none, 1 the performance-mode service with the high boot mode, 2 with the low boot mode; needs both clusters |
| 68..95 | Zero |

A record that grants nothing has zero cluster bits, and its epoch,
generation, maxima and `perf` are also zero. The driver
then refuses every request. A record that grants changes must name the
carrying session's nonzero epoch and generation, so it cannot admit changes in
another session; an epoch of zero is the unassigned form of a grant written to a
card, which the OS binds to the board's epoch, and any other epoch must be the
board's. Each admitted cluster's maximum must be a row of that
cluster's table, the other cluster's maximum must be zero, `perf` is at most 2 and needs both clusters, and the 28 bytes
after it are zero. The epoch becomes the grant's session. A record that
fails any rule leaves the configuration unchanged. Whatever a session holds,
`a733_cpu_clock_write_allowed` refuses a PLL word whose N field exceeds the top row of
its domain, and the PMIC driver repeats its voltage check on the byte that goes to the bus.

## The thermal policy selects operating points

`a733_cpu_clock_init` binds the driver to the board's
[thermal policy](thermal.md), which must already be initialized. The driver
reads the policy's level and the channels that have had a valid reading;
both are published for any task. A request needs a valid reading from the
cluster's own sensor, CPUL for CPU-L and CPUB for CPU-B, in addition to the
grant; the DSU, which has no sensor, uses CPUL. The policy reports NORMAL
before its first reading, so this rule keeps an unmeasured cluster at its
present rate. With a reading, NORMAL admits granted points; THROTTLE admits
only cluster points at or below 1014 MHz and DSU points at or below 780 MHz,
each of which needs 800 mV in every bin; CRITICAL refuses every transition. The driver keeps
CRITICAL once it has read it.

The owner coordinates all three domains on bin 4 after the session has
applied each domain's point. At the first passive trip it caps CPU-L, CPU-B
and the DSU at 1196, 1404 and 910 MHz. At the lower cooling stage it caps the
clusters at 1014 MHz. The vendor's three-quarters rule leaves 754 MHz for
the DSU, so the fastest supported row it can use is 598 MHz. These points
are rated at 800 mV on bin 4. A cluster already below its cap stays there.

The clock owner lowers the DSU before reducing any cluster that would
otherwise leave the DSU above its cap. As long as CPU-B runs at 1488 MHz or
more, the DSU stays at or above 910 MHz. CPU-L's voltage includes the present
DSU requirement because both use DCDC5. Each falling frequency precedes
its voltage reduction. Each rising voltage reaches its confirmed selector
and completes the ramp before the frequency rises. A fresh hot sample
can cancel a raise before the PLL is parked. If the rail has already
risen, the owner settles it at the clock that remained in place.

The driver keeps each pre-throttle rate until it can safely restore it.
When cooling clears, CPU-L can release voltage and ratio constraints on
the DSU. A restored CPU-B above 1488 MHz first needs at least 910 MHz on the
DSU. A low saved CPU-L rate can require a CPU-B step through 1404 MHz.

## A stop closes every granted domain to 800 mV

At a stop the owner calls `a733_cpu_clock_close`. The vendor drivers lower
nothing at suspend; the close exists because a returning image hands the
chip to the next image, which expects boot0's CPU-B point
(`os_cpu_admit`), and because no rail should stay raised once nothing runs
at speed. The call sets the driver closing: requests are refused, automatic
thermal work stops, and a transition in flight may finish a lowering but not
a raise. Once the driver is idle, each call reads the live rates and starts
one lowering of what the session raised above boot0's state: CPU-B and
CPU-L to 1014 MHz, boot0's point and 800 mV in every bin, and, with a CPU-L
grant, a DSU above boot0's 780 MHz. A raised DSU goes to
`a733_cpu_clock_dsu_top(bin, 1014, 1014)`, 598 MHz on bin 4, below boot0's
780 MHz, because the cluster lowerings need it under the cap (the vendor
rule gives 754 MHz, which is not a DSU row). A DSU at or below 780 MHz is
left alone: boot0's own state, 780 MHz beside two 1014 MHz clusters, is
26 MHz above that cap, and it is where the close returns to.

While the DSU is raised, the order keeps it within the vendor dsufreq rule
in every intermediate state (`sunxi-dsufreq.c` lines 284–291 and 316–323): CPU-B
first when the DSU fits the cap that CPU-B's boot point leaves, as cpufreq
lowers one cluster at a time; otherwise the DSU first, as dsufreq lowers it
before the cluster that bounds it (`cpufreq-dt.c` lines 85–109), but not
below 910 MHz while CPU-B runs at 1488 MHz or more, in which case CPU-B
steps to 1404 MHz first; CPU-L last. From the top points (1794, 2002 and
1274 MHz) that is three clock steps, CPU-B, the DSU to 598 MHz and CPU-L,
with two voltage writes. Each lowering writes its rail after the clock.

The close then settles each granted rail whose last confirmed voltage is not
the one its cluster's rate needs, as `a733_cpu_clock_settle` does: a rail
left raised by a raise that expired after its voltage write, or by an earlier
image (a watchdog reset does not reset the PMIC), ends at 800 mV. A rail the
owner never read is read once. The close compares live rates and only lowers:
a session that raised nothing, from FEL or card-boot words, gets no clock
step and writes no rail that is already at 800 mV. The close is permitted at every thermal
level, including CRITICAL, because a lowering only reduces heat. Every step
must complete: an expired or refused step fails the stop rather than return
with a rail between two voltages.

Partial grants and other bins use the independent cluster caps. An
inherited point can be lowered to 1014 MHz under a grant, keeping the
confirmed rail voltage. A
failed reduction is attempted once per thermal episode. The driver may
still reduce an independent domain if fresh readback permits the result.
An explicit owner request replaces the saved rate for that domain.

An inherited point must be an exact row supported by the
chip's bin. Inspection checks the oscillator, PLL, mux, modulation enables
and voltage before admitting it for thermal control. Unsupported rates,
including the recorded 494 MHz boot rate, remain readable without becoming
eligible for automatic transitions.

Before an inherited lowering or restoration, the driver acquires the clock
and rail leases and rereads the source. The source must still match the
tracked rate; a lowering also requires a source above 1014 MHz. The observed
voltage must cover the source point, target point and shared DSU
requirement. Insufficient voltage refuses the transition. These
inherited thermal transitions never write a PMIC selector, including during
restoration. A completed explicit owner request returns the cluster to the
ordinary requested-transition policy.

Inspection alone grants no clock change. Sessions without a grant leave
inherited high rates unchanged. The recognition
checkpoint pacing and critical-temperature stop remain active independently
of CPU clock authority. Physical clock changes still require approval for
each transition; this software path does not establish thermal qualification.

The first physical trial should be CPU-L at 1196 MHz. That point needs
800 mV on every bin except vf0100, and 850 mV on vf0100 or under the code 0
envelope.

## A transition orders voltage and frequency

One owner task calls `a733_cpu_clock_poll`. Each call performs one bounded
step and waits at most 20 µs:

1. Acquire the domain's clock scope exclusively. CPU-L also holds the DSU
   scope shared, because its voltage depends on the DSU rate; the DSU holds
   both cluster scopes shared, because their rates bound it.
2. Acquire the cluster's rail exclusively in the rail ledger.
3. Read and check the inherited state: a 26 MHz oscillator that is enabled
   and stable, a mapped speed bin, the cluster PLL enabled and locked with no
   update pending, the mux on that PLL, and N within range. The cluster's
   pattern and frequency-modulation enables, described below, must be clear.
   For CPU-L, the DSU rate must decode and have a supported DSU point.
4. Read the rail through a PMIC snapshot. The output must be enabled and its
   selector must decode.
5. Compute the target voltage: the target point's voltage, and for CPU-L at
   least the voltage of the lowest DSU point at or above the current DSU
   rate. DCDC5 feeds only CPU-L and the DSU, and DCDC3 only CPU-B, so no
   other consumer needs more. The voltage read first is not kept as a floor:
   boot0 writes no CPU rail, so it is the PMIC's 800 mV default or what an
   earlier image left.
6. When raising the rate, write a higher voltage first, then wait
   `|ΔV| ÷ 250 µV/µs`, the board device tree's ramp delay, rounded up to whole
   milliseconds as the vendor regulator driver rounds it
   (`axp2101-regulator.c` lines 383–409): any raise of up to 250 mV waits
   1 ms. No write is made when the present voltage is already enough. The DSU
   writes no voltage: its target must already be covered by DCDC5, or the
   transition is refused before any write.
7. Recheck the current thermal policy before the first mux or PLL write.
   A policy change during the PMIC read or voltage ramp can now refuse the
   target. Refusal preserves the old frequency and any confirmed higher
   voltage, then releases both leases; it makes no rollback write. Once the
   mux has switched, the bounded update and unpark sequence completes.
   The remaining time before the caller's deadline
   must cover both PLL waits and a 10 ms margin for the owner polls that
   follow lock, 90 ms in total; otherwise the transition ends EXPIRED here,
   before any PLL or mux write. Then park the mux on the DCXO and wait 20 µs,
   complete the N write, wait 20 µs, set the update bit, wait up to 10 ms
   for it to clear and up to
   70 ms (the pinned driver's limits) for three lock reads at least 3 µs
   apart, wait 20 µs, write P, select the PLL again and wait 20 µs. The lock
   rule is the vendor CCU helper's with `CONFIG_AW_STANDARD_CCU=y`, which the
   board kernel configuration sets (`ccu_common.c` lines 47–64), and boot0's;
   the 20 µs waits are boot0's after each mux switch. Every mux and P write is
   read back, and the final words must decode to the target rate.
8. When lowering the rate, write the lower voltage after the frequency
   change and wait for the same ramp.
9. Release both leases.

The control register's N is a manually updated parameter. The A733 manual
V1.00, section 5.1.4.2 (pages 244-246), permits the old N to remain visible
until UPDATE completes. The driver waits for UPDATE to clear before comparing
N with the requested value, as `ccu_nkmp_set_rate` does. Read failures, a stuck
UPDATE, a wrong N after completion and subsequent LOCK failures retain both
leases. The manual is pinned by `a733-user-manual-1.00` in `sources.lock.json`
(SHA-256 `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`).

The corrected UPDATE-first and LOCK timing image completed one GPU job and
returned normally on both boards. The eight-core reliability image still
failed during the 2002-to-1014 MHz close. Disassembly of its frozen ELF
confirmed both corrections. The first retained-setter diagnostic identified
the N comparison after UPDATE cleared, with no deadline or manager fault.
A second diagnostic read `0xf8804d00` at that statement: N remained 77 while
the driver expected 39, UPDATE was clear, and PLL enable, output and LOCK
remained set. These observations exclude an absent fix or disabled PLL.
Evidence is under `~/.cache/sunstoneos/board-queue/entries/`, entries
`1793512930164628324-8c5d13f4` and `1793513153733329412-dfa025f8`.

The pinned boot0 routine at blob offsets `0x2114`–`0x21b4` waits 20 us after
writing N and before requesting UPDATE. The native driver previously waited
before N only. Both native write adapters now complete PLL writes with DSB SY,
then the driver waits at least 20 us between N and UPDATE. The native sequence
still retains a wrong N after UPDATE; the delay does not replace verification.
The extra settle adds 21 us in the model, with two additional completion
barriers and unchanged register and PMIC write counts.

The short hello application can finish before the top-point raises. Its
successful control reports DCDC5 at 800 mV, rather than CPU-L's 1000 mV top
rail, so it does not establish the close path after the complete top-point
sequence. Sustained applications wait for those points and force CPU-B's
lowering. The different outcomes do not establish a thermal cause.

The native close sequence and its vendor comparison are:

| Operation | Vendor reference and native behavior |
| --- | --- |
| CPU-B registers | `ccu-sun60iw2-cpupll.c`: control at `0x08872000`, external P and mux at `0x0887201c`; both paths use these fields. |
| Inherited controls | Linux enables modulation during probe. Native admission requires it disabled and preserves PLL, LDO, output and lock enable bits. |
| Consumer clock | Linux adjusts N live under its modulation profile. Native parks on DCXO and settles for at least 20 us, following boot0. |
| N update | Complete the N write, settle at least 20 us as boot0 does, request UPDATE, wait up to 10 ms for clear, then validate N. |
| Divider | Linux grows P before changing N and shrinks it after UPDATE. Native changes P while still parked, then selects the qualified PLL; no consumer sees the intermediate rate. For 2002 to 1014 MHz, P remains zero. |
| Lock | The standard vendor helper qualifies three LOCK samples at least 3 us apart, then waits 20 us. Native uses that qualification with its existing 70 ms fault bound. |
| Reselect | Native reads back P/mux, selects the PLL, settles at least 20 us and verifies the final decoded rate before any lower rail write. |
| Rail | Frequency lowering precedes DCDC3 lowering and regulator settling. Voltage and its ramp precede a frequency raise. Lowering the rail first would expose the old fast CPU clock to insufficient voltage. |
| Shared DSU | CPU-L remains at 1794 MHz and its DCDC5 rail at 1000 mV during CPU-B close. The existing 1274 MHz DSU point remains within the vendor cap and shared voltage; CPU-B close writes neither. |

The manual's non-LFM recipe has duplicated UPDATE and inconsistent lock-status
wording. The effective Linux path uses one UPDATE request and polls its clear;
the native DCXO path preserves its existing enabled PLL and LDO. Its intervening
lock and mux settles also exceed the manual's minimum 1 us between updates.
The correction adds no register write or voltage transition and relaxes no
request, update, lock, burst or release deadline.

LOCK qualification uses both sides of each register read. The poll-entry
sample determines eligibility against the previous counted read's post-read
sample plus four whole microseconds. The driver then reads the PLL and samples
time again. An eligible set LOCK counts using that post-read time; any observed
clear LOCK resets the count. An early set LOCK never counts, even if preemption
delays its later timestamp. A failed post-read time sample retains ownership.
This preserves the vendor's minimum observation gap under preemption before
or after MMIO. It adds one existing counter-provider call per PLL poll, with
no new state, hardware write, sleep or configured timeout.

`checks/cpu-clock-model.c --lock-timing-only` covers preemption before and after
LOCK observation, failed post-read time, an early unlocked observation and
expiry while waiting inside the observation gap. The original timestamps fail
the first preemption case. A post-read-only mutation fails the second case,
which requires the pre-read eligibility check as well. All five cases preserve
high DCDC3 until successful lock qualification, mux reselection and settling.

`checks/cpu-clock-model.c --close-update-only` covers staged N during raise
and close, wrong N after completion, stuck UPDATE and read failure. The model
keeps visible and staged N separate, instead of making an N write immediately
visible. The close case first inspects DCDC3 at 800 mV and performs the
actual top raise. It then checks that all five lowering clock writes precede
the single DCDC3 write back to 800 mV. The old driver fails this case.

The pinned Linux driver changes N in place with linear frequency modulation
(LFM) enabled. At probe it sets these bits in each CPU PLL's control words:

- bits 29 and 30 of the pattern word PAT0 (`PLL + 0x4`), a triangular
  pattern;
- bit 31 of PAT1 (`PLL + 0x8`), `lfm_en`;
- bits 31 and 8 of the LFM word (`PLL + 0x18`), a 1.125 MHz/µs ramp.

With any of these enabled, N alone may not define the rate, and lock may be
reported before the PLL reaches its final rate. A lowering could then
reselect the PLL while it still runs fast and lower the voltage under it.
This driver reads the three words for the domain and refuses the transition
when PAT0 bit 29 or 30, PAT1 bit 31 or LFM bit 31 is set. It never writes
them. On port 3-3, bundle 14 read them clear for CPU-L and CPU-B after boot0.
Parking on the oscillator keeps the domain on a stable clock while the PLL
relocks, as boot0 does when it programs the CPU PLLs. After each mux write,
the park and the reselection, the driver spins at least 20 µs on its time
source before the next register write, boot0's wait. The time source counts
whole microseconds, so the spin runs until the reading exceeds its first
value by 21; the 3 µs gap between counted lock reads is kept the same way.
The pinned kernel driver never reparents at run time, so parking a running
cluster has only boot0 as precedent. The driver records the time from the
park write to the select readback of each frequency change, and its largest
value. A transition to the present rate completes without writes.

The DSU follows the vendor dsufreq rule (`sunxi-dsufreq.c` lines 178–295): a
DSU point is admitted only at or below three quarters of the faster
cluster's present rate, rounded down to a multiple of 26 MHz, and only when
its voltage does not exceed that of CPU-L's granted maximum. The vendor sets
the DSU after a cluster raise and before a cluster lowering, and the owner
orders its requests the same way. A CPU-L lowering keeps DCDC5 at the
voltage of the present DSU point. The A733 board kernel configuration leaves
dsufreq out (`CONFIG_AW_SUNXI_DSUFREQ` is not set), so no shipped Orange Pi
kernel moves the DSU from the rate that the boot firmware leaves.

`a733_cpu_clock_inspect` runs a read-only pass over one domain without a
grant: the leases, the report and the domain's pattern and LFM words, and
one PMIC snapshot, whose voltage it keeps. It also records supported inherited points for granted thermal control.
The inspection writes no clock or PMIC register.
`a733_cpu_clock_burst` polls once and then keeps polling while the cluster
is parked, up to a time budget and a bounded number of polls, so an owner that
polls once per tick does not leave a cluster on the oscillator across ticks
when the PLL locks quickly, and a stopped time source ends in RETAINED.

## The integrated OS image owns the driver in its thermal task

Every OS image has the owner. A session that grants the CPU clock carries the
grant record after its other facts, and the OS admission loads it against the
session's epoch and generation; a session without the record reaches no CPU
clock, SID, oscillator or PMIC register
([the one OS image design](designs/one-os-image-cpu.md)). The thermal
task, which runs every tick, calls the driver after each thermal step, so a
CRITICAL reading ends the session before any clock step. It inspects CPU-L
and CPU-B, requests each granted cluster's highest point once with a 120 ms
deadline when that cluster's sensor has a reading, and then lets the driver
follow the thermal level. Each pass is one burst with a 200 µs budget.
Automatic thermal transitions have a 500 ms deadline. The register adapter in
`apps/os/cpu.c` issues `DSB SY` after each mux write. The recognizer prints a `CLOCK` line before and after each recognition with the
applied points, the rail voltages, the transition count and the largest
parked time ([design](designs/cpu-a76-dvfs.md)).
After a CPU-return run the board runner reads the owner's last publication from
image RAM and reports it as `cpu_clock` in the return report: the applied CPU-L
and CPU-B points and voltages, the completed transition count, the DSU point,
the pattern bits and the longest park (`decode_clock` in
`apps/os/cpu-return-host.py`). The close always republishes, so
`published: false` means the owner never finished a close. `cpu_rails` holds the DCDC5 and DCDC3
readbacks the owner last confirmed before the close.

## Failure handling keeps ownership after any write

Refusals found during steps 1 to 4 release both leases and return REFUSED.
This includes a snapshot that shows the rail disabled or an undecodable
selector. A failed register read or a PMIC provider fault returns RETAINED
even before any write, because the access path itself is then uncertain.

A deadline reached before the PLL is touched returns EXPIRED with both leases
released. This includes a PMIC request that expired before it reached the bus,
and a remaining deadline too short for the PLL waits in step 7. At that point
the hardware holds at most a confirmed higher voltage, which covers the
present rate. A lowering whose voltage write has completed still finishes its
ramp wait. Any error, timeout, readback mismatch or rejected PMIC write after
the first write returns RETAINED. A deadline reached during the PLL update,
lock or unpark steps also returns RETAINED; step 7 admits the PLL change only
when the deadline covers those steps, so this requires the owner task to be
delayed by more than the 10 ms margin. After RETAINED the driver keeps the
clock and rail leases, marks both managers retained and makes no further
access. A PLL timeout leaves the cluster parked on the 26 MHz oscillator.

## Cycle timing names the clock that ran the work

The configured rate does not show what clock a timed piece of work actually
ran at. `a733_cpu_cycles_sample` reads the core's PMU cycle counter
(`PMCCNTR_EL0`) and the architectural counter (`CNTPCT_EL0`) together with
IRQs masked, along with the core identity in `MIDR_EL1` and `MPIDR_EL1`.
`a733_cpu_cycles_enable` first configures the calling core's cycle counter:
it sets `PMCR_EL0.E` and `LC`, clears `D` so that every cycle counts, writes
`PMCCFILTR_EL0` as zero so that EL0, EL1 and EL3 count, and enables the cycle
counter. It never resets a counter. A sample refuses a cycle counter that is
not configured this way. Both functions run only at EL1.

`a733_cpu_clock_timing` takes two samples and returns the core, its cluster,
the elapsed cycles and counter ticks, the measured rate
`cycles × counter rate ÷ ticks`, and, given a clock report, the configured
rate of that cluster. Both samples must name the same core. MPIDR Aff1 is the
core number; cores 0 to 5 must identify as Cortex-A55 (CPU-L) and cores 6
and 7 as Cortex-A76 (CPU-B). The interval must advance the counter, by at
most `2^64 ÷ counter rate` ticks, about 8.9 hours at 24 MHz.

The cycle counter belongs to one core, so the caller must keep the timed task
on one core between its samples. The counter stops while the core waits for
an interrupt. The measured rate therefore equals the clock only while the
core stayed busy, and is otherwise a lower bound. A recognition report can
state the core, its configured rate, its measured rate and the cycles that
recognition took.

Whether boot firmware lets EL1 access the PMU has not been tested. If
`MDCR_EL3.TPM` or `MDCR_EL2.TPM` traps these registers, the first access
takes an exception to that level. A first trial should therefore enable and
sample once, in a supervised session, before timing recognition.

## Validation

`checks/cpu-clock-check.py OUTPUT` is a host check. It compares the
driver's tables, bin map, eFuse location, PLL fields, wait limits, N and P
choices, PMIC profiles and board rail assignments with the pinned sources.
It also confirms that 1014 MHz needs 800 mV in every column and that the
driver's sensor channels match the thermal driver's channel order. It then
builds `checks/cpu-clock-model.c` with AddressSanitizer and
UndefinedBehaviorSanitizer and compiles the changed units for AArch64.

The focused `cpu-clock-model --late-policy-only` run covers fourteen cases
at the last boundary before clock writes. Both clusters refuse late THROTTLE
and CRITICAL after either sufficient inherited voltage or a completed upward
ramp. Inherited restoration is also refused; requests at the thermal ceiling
and safe lowerings still complete. The pre-fix driver reproduced a raise from
1,014 to 1,404 MHz with five clock writes after THROTTLE. The corrected cases
require zero subsequent clock or voltage writes, the old rate, the confirmed
voltage and complete lease release. Raw results and frozen inputs are in
`~/.cache/sunstoneos/evidence/cpu-late-thermal-20261024/`.

The additional permission check executes once per attempted clock transition:
two existing policy acquire loads, no additional state, MMIO, task wake or
poll. Clang 21 at AArch64 `-O2` grows the driver object text from 12,956 to
12,992 bytes. The existing PLL completion sequence and deadlines are unchanged.
This model evidence does not qualify physical thermal response, clock changes,
voltage changes or sustained multicore operation.

The model runs the actual driver, PMIC provider, rail ledger, clock registry
and thermal policy against modeled CPU PLL words, modeled temperature samples
and a modeled rail that ramps at 250 µV/µs. At every mux write and every voltage write it requires the rail's
present voltage to cover each domain's applied rate. The model also rejects a
PLL write while that cluster's mux selects the PLL. Its cases cover:

- decoding of the recorded 494 MHz configuration and the bin map;
- refusal without a grant, before any reading, with only the other
  cluster's sensor read, above the granted point and for points outside the
  table, all with no register access;
- raises with and without a voltage write, lowering with the voltage written
  last, and CPU-B on DCDC3;
- DCDC5 inherited at 950 mV with the DSU at 988 MHz: CPU-L at 1014 MHz writes
  nothing, and its lowering to 416 MHz writes the DSU's 900 mV;
- the envelope for code 0;
- THROTTLE refusal and automatic lowering; the raise back at NORMAL, which
  writes no voltage; a lowering after a stale channel without any CPU
  reading, and its restore at NORMAL; a third change admitted like the
  first; a raise
  refused before any write when THROTTLE returns first; terminal CRITICAL;
  and no retry of a refused throttle lowering until the next THROTTLE
  episode, which lowers the cluster;
- refusals for a 24 MHz oscillator, a PERI0 parent, an unlocked PLL, an
  undecodable DSU rate, a disabled DCDC5 snapshot and each pattern or LFM
  enable, all with no register or PMIC write;
- clean expiry while another owner holds the clock scope, while the
  snapshot is still queued, during the ramp wait of a raise, and after a
  raise's voltage write when 3 ms remain for a PLL that locks in 5 ms, with
  the PLL and mux untouched;
- a PLL that locks in 60 ms within a 95 ms deadline, which completes;
- retention after an update timeout, a lock timeout, a PMIC write whose
  readback differs and a selector changed after the snapshot;
- grant records that grant nothing or grant both clusters, one refusal for
  each field rule, and a loaded grant that admits its point through the
  driver;
- the close from the top points (also at CRITICAL), from a DSU above every
  cap, from a fast CPU-B held by the DSU's 910 MHz floor, from THROTTLE's
  intermediate point, from FEL and card-boot words with nothing raised (no
  clock step, the card-boot DSU kept at 780 MHz), with
  rails raised by an earlier image, for a CPU-B-only grant, for an inherited
  raised CPU-L and with a raise in flight: every state within the vendor DSU
  rule and covered by its rail, no change consumed, both rails at 800 mV;
- cycle timing on a Cortex-A55 and a Cortex-A76 core, a fractional rate, a
  missing report, and refusals for two cores, a mismatched or changed
  identity, a nonzero Aff0, a counter that does not advance or goes back,
  cycles that go back, a zero counter rate and intervals too long to scale.

The check then runs the AArch64 object of the native cycle code under
Unicorn, with each system register it reads or writes modeled. Enabling sets
the expected bits, keeps another enabled counter and never writes a counter
reset; it is refused at EL0 and EL2 and when the PMCR write does not take
effect. A sample reads both counters after masking IRQs and restores DAIF
right after them. It is refused, without writing its output, with `E` clear,
`D` set, the cycle counter disabled, EL1 filtered or at EL0, and it makes no
access for a null output.

In separate manual runs, each of these altered drivers failed the model:

- one that changes frequency before voltage, and one that skips the ramp
  wait;
- one without the step 7 deadline check, one that retains on a disabled
  snapshot and one that ignores the LFM enable;
- one that ignores the sensor reading, one that admits a raise at THROTTLE
  and one that drops the CRITICAL latch;
- one that retries a refused
  throttle lowering within the same episode and one that keeps a failed
  lowering across episodes;
- one that ignores the grant's epoch, one that ignores its approval hash and
  one that accepts timing samples from two cores;
- one without the settle after the park, and one that waits 2 µs: the model
  keeps time in nanoseconds, returns whole microseconds and rejects a PLL
  write less than 20 µs after the park;
- one that selects the PLL after a single lock read, one without the 20 µs
  after lock, and one whose lock reads are not kept 3 µs apart: the model
  rejects a reselection without three such reads and 20 µs after the third,
  including when the lock reads clear twice after it first sets;
- one that waits the unrounded ramp: a 10 mV raise must wait 1 ms;
- one whose DSU transition raises DCDC5, one that puts the DSU on DCDC3,
  one without the three-quarters cap and one without the CPU-L voltage
  ceiling;
- one whose burst has no poll bound, which never returns when the time
  source stops while the cluster is parked;
- one whose burst polls only once, which leaves the cluster parked at a tick
  boundary.

The model also runs a read-only inspection of both clusters with no grant,
and an A2 raise on a modeled board `3-3` (fuse word `0x00000496`, vf0400):
CPU-B from 1,014 to 2,002 MHz with DCDC3 from 900 to 1,050 mV, 5 clock
register writes and one PMIC write, the cluster parked 69 µs of model time
and no owner tick inside the parked window with a 20 µs lock. With a 300 µs
lock the owner sleeps one tick while parked. On the recorded port 3-3 state
it also runs CPU-B to 1,404 MHz and back at 800 mV with ten clock writes and
no PMIC write, then CPU-B to 2,002 MHz at 1,050 mV, CPU-L to 1,794 MHz at
1,000 mV and the DSU to 1,274 MHz with no voltage write.

Altered native cycle code failed the instruction model when it restored DAIF
after all reads, ignored the filter, wrote a counter reset or kept `D` set.
The check passed on 2026-10-24. Its inherited-rate cases cover both clusters,
repeated lowering and restoration, missing or exhausted authority, unsupported
source points and bins, changed source rates, insufficient rail voltage,
stale sensors, critical temperature and one attempt per throttle episode.
Three successive thermal transitions per cluster issue 15 clock writes and
zero PMIC writes. The existing requested raise still issues five clock
writes and one PMIC write in its voltage-raising case.

`checks/os-cpu-clock-native.py --build BUILD --output OUTPUT` uses a configured
CPU-clock-enabled OS build to compile and execute the actual OS register
adapter under AArch64 emulation. It verifies the admission report, all 17
allowed reads, six allowed writes, the barrier after each mux write, and
refusals for other addresses or owners. The CPU-clock-enabled supervised OS
also builds and passes its link check. Existing recognition thermal-checkpoint
evidence remains applicable because this change does not alter that code.

These are software results only. Physical lock time, settling, rail
accuracy, frequency, PMU access and thermal behavior remain unmeasured.

`checks/cpu-clock-model.c --n-stage-only` adds a delayed-capture hypothesis
for the observed old-N word and covers failed and stopped time sources after
N. The pre-fix model fails the successful-close case. The corrected case
keeps DCDC3 high until final lock and mux qualification; failed settles issue
no UPDATE. This model does not measure silicon staging latency.

The completed-write plus N-stage interval image returned on board 3-3 in
queue entry `1793513595977482947-679bf1ea`. All eight reliability workers
completed 4096 rounds, the independent host decoder matched all digests,
seven secondaries retired and WDT0 was disarmed. Its SHA-256 is
`ad25bc86d87130038dfafddae2a63250c694e2db7f375d4d01371967d978c4cf`.
This run establishes the combined correction for that workload; it does not
separate barrier completion from N-stage timing or qualify thermal coverage.
