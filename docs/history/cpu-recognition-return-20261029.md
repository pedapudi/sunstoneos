# Recorded CPU recognition with successful ROM return

Record of 2026-10-29, moved from `apps/os/NORMAL-RETURN.md` on 2026-12-14. The returning lifetime, the session, its
grants and the approval and review procedure below were removed on 2026-12-13: the OS has one lifetime and runs until it
is stopped. The procedure is kept as it was run.

Status: the frozen CPU-only image passed one physical eight-worker recognition,
exact stable reference comparison, normal return and subsequent rail restoration
on 2026-10-29. GPU-assisted recognition, sustained load, thermal transitions and
failure recovery remain unqualified.

The physical recording contains 57,440 samples at 16 kHz and produces 90 frames.
Features, log probabilities, words, punctuation, capitals and formatted text
match the reference: `There was silence.`. Its reported compute time is
330,752 microseconds. This single functional recording is not the 8.87-second
performance qualification fixture.

Evidence is under `sol-resume-20261028/port-3-1/`: `cpu-recognition-return/`
contains the eight-core cleanup and actual RAM restoration; the compound
`cpu-recognition-followup/` contains parity, successor survey and successful
rail restoration. DCDC3 remained at 800 mV, DCDC5 changed from 1000 to 800 mV,
and all three boot clock words passed the helper guards. These are selector and
clock-word checks, not an external analog measurement. The board returned to
ROM without manual reconnection. The frozen ELF is
`fba722c5e33cbdeccc41b1b09a4a91752506e884c79e5f09f8c533a4cff74b70`.

The returning lifetime, which every OS image admits, runs one recorded recognition
with eight CPU workers, the PMIC provider and the thermal service. It requires
supervised staged workload 2, Cortex-A76 admission and CPU clock grants for both
clusters. The optional `GPU_LINEAR` configuration also supports this return;
its [final parking sequence](../designs/gpu-normal-return.md) precedes
CPU cleanup. NPU, radio, microphone, headset and performance-mode services are
excluded. Existing supervised and resident profiles keep their existing lifetime.

The first functional attempt may use the dedicated
`a733-os-cpu-return-clock-under-test-v1` approval. It asserts no passed B1
result. Other profiles retain the existing passed-B1 requirement. This original
under-test schema still requires historical steps 1 through 6 on the same
physical board. Its semantics and frozen evidence are unchanged.

The dedicated `a733-os-cpu-return-clock-compatibility-under-test-v1` alternative
reuses historical steps as mechanism evidence through an exact compatibility
review. Historical records keep the actual source board identity, port, date,
SID and evidence. The review binds the current target, image, session and source
pins, and reviews SoC/CPU implementation and revision, board topology and
regulator wiring applicability. It asserts no shared physical identity and no
target-device qualification. Current electrical, thermal, security, continuity
and writer exclusions remain mandatory. Target regulator transients, runtime
DVFS, recognition/thermal/IRQ integration and return/restoration remain under
test. Both under-test schemas preserve exact root-claim and helper-hash binding.

The distinction follows the old binder's actual port 3-1 refusal: its bin,
oscillator and supplies had not been read (`docs/designs/cpu-top-opp.md:531`).
The native guard now checks those current configuration predicates. The earlier
same-board multicore and integrated B1 observations remain separate
qualification (`docs/designs/cpu-a76-dvfs.md:325–363`). A PMIC snapshot proves
programmed voltage; it does not measure analog settling on the new target.

Before the first requested transition, the sole CPU clock owner completes
read-only inspections of both clusters and their enabled, decoded supplies.
The profile requires both supplies at 800 mV, no intervening transition, bin 4,
a valid 26 MHz oscillator, all three exact boot PLL/mux pairs and disabled
pattern/LFM controls. The thermal driver must have completed calibration and
startup without fault, and all five policy channels must have fresh valid
NORMAL readings under the 70 °C CPU critical policy. Missing first readings
wait; an invalid initial state retains the session. The entry review excludes
all competing native and external writers. These configured predicates are
checked by native code before any voltage or frequency request; they are not
prior captured measurements or physical qualification.

The under-test approval binds the image, build, session identities, fixed
inference configuration, exact thermal configuration and evidence, grant,
source obligations, historical qualification, root claim and exact rail helper.
To avoid a hash cycle, its template hash zeros only the grant approval field
at bytes 872 through 903 of this exact 904-byte session. The completed return
review then binds the full template and approval hash. The host refuses a
claim that differs from the reviewed claim and preserves the approved helper
hashes in the successful return receipt. Follow-up requires those exact ELF,
binary and raw manifest hashes.

The dedicated USB0 task publishes staged readiness and suspends before native
USB startup. The constructor chain creates metadata and PMIC bindings without
accessing the USB controller. The linked check rejects native USB startup
symbols; close also requires zero USB steps, preparation, writes, tokens and
requests. The inherited ROM USB state remains untouched until forced-FEL return.
The host collects the transcript through the returned ROM, after recognition.

Recognition must finish at least five seconds before the session deadline.
The recognizer requires no outstanding parallel or asynchronous job, sends one
stop job to each inference worker, receives seven explicit acknowledgments and
copies its transcript. Each acknowledged worker suspends without another job.
The recognizer then publishes one completion and suspends.

An application may finish before the CPU clock owner has raised every domain;
it need not wait for `ss_clock_ready()`. Once the return is requested, the
owner starts no further inspection or raise, and the driver is closing: a
transition already in flight, an inspection or a raise, finishes first, and a
raise in flight is refused before any write. When the supervisor requests the
clock owner's quiesce class, the owner runs the driver's close
(`a733_cpu_clock_close`, [cpu-clock.md](../cpu-clock.md#a-stop-closes-every-granted-domain-to-800-mv)):
CPU-B and CPU-L go back to boot0's 1014 MHz and, with a CPU-L grant, a DSU
raised above boot0's 780 MHz goes to 598 MHz, which the cluster lowerings
need under the vendor cap. Only what the session raised above boot0's state
is lowered, in the order the vendor DSU rule allows, each lowering writing
its rail after the clock. It then settles
each granted rail to the voltage its cluster's rate needs. Both rails end at
800 mV whatever raised them: the session's own points, a raise that expired
after its voltage write, or an earlier image. A session that raised nothing
writes no clock and no rail at 800 mV. A stop in START loads the grant,
inspects nothing and closes. The close consumes no grant change and runs at
every thermal level. The performance-mode service keeps stepping during the
stop, so it releases its shared rail lease and refuses commands. Every close
step must complete; one that is refused or expires retains the session with
its first-failure record. Before close completion, the owner reads CPU-B back
at 1014 MHz on its PLL and requires no held clock lease, rail lease or PMIC
request. Once the close is done the owner reports idle, so the thermal task
stops its 1 ms retry.

Before publishing clock completion, the owner records its last confirmed DCDC5
and DCDC3 PMIC readbacks in `os_cpu_return_rail_uv`. The host copies this
eight-byte report before restoring image RAM, saves `cpu-rails.bin` and its
hash, and includes both values in `result.cpu_rails`. Zero is decoded as
unread. `tools/dev-run.py` reports these readings and runs its general rail
helper after normal return. That helper accepts either rail from 800 mV to its
vendor top voltage at the boot clock words and restores both to 800 mV; after
the close it should find both at 800 mV and write nothing. The separate
fixed-DCDC3 helper used by the recorded recognition continuation has a narrower
entry contract.

After clock completion and lease release, the thermal owner masks its SPI,
waits for distributor write propagation and stops the converter and local
interrupt enables. Its owner acknowledgment follows the driver's STOPPED result.
The converter may still have an analog conversion in flight; its stopped local
interrupts cannot access application memory. THS clocks and configuration remain
owned and powered. Later peripheral admission must account for this state.

Only then does the supervisor request PMIC parking. The provider acknowledges
idle request slots, absent rail borrows, no retained fault and unheld register
and I2C mutexes. Eight terminal tasks remain blocked throughout recognition.
The supervisor runs on CPU0 and notifies its own terminal last, so it cannot
be preempted before notifying the other CPUs.

The monitor snapshots THS interrupt fields before the IRQ table's first write.
The per-core terminals reuse the success SVC/SMC provenance checks and Secure
Device cleanup stacks from the finite CPU qualification image. Every CPU stops
its timers and interrupt delivery, reaches the writer barrier and drains
SGI0/PPI30. The GIC-600 erratum 2384374 workaround toggles DPG bits after group
disable and before redistributor sleep; THS SPI delivery prevents using the
older timer-only erratum exclusion.

Each CPU validates the mapping of writable image RAM through `__heap_end`, of the 16 MiB
recognizer arena at 0x46000000 and of every published device range (2 MiB or 1 GiB
block by block), and then goes down with its caches cleaned by set/way: a secondary
cleans its L1 and L2 before it acknowledges, and CPU0 cleans its L1 and L2 and the
shared L3 after every secondary is off, as the boot monitor does before its reset.
The sweep reads CLIDR and CCSIDR on the core that runs it, so the Cortex-A76 cores
(64 KiB L1D, 256 KiB 8-way L2) clean their own shape. The cost is bounded by the
cache sizes (18,944 operations for CPU0, 2,560 for each Cortex-A55 secondary and
5,120 for each Cortex-A76), not by the size of the ranges; each core's sweep time is in the
`reserved` word of its report slot. The earlier line-by-line clean took 227 ms per
32 MiB range on every core. No Normal-memory writer executes after the sweep. Permitted architectural
controls are restored while enabled SRE bits remain set. CPU0 requires matching
secondary acknowledgments and independently observed PPU OFF before restoring
THS interrupt fields and shared GIC state. RVBAR 0x20 and RMR_EL3 2 then enter
the reviewed forced-FEL ROM path. ROM resets CPU-L and DSU clocks; it does not
restore CPU-B.

A successful host capture establishes RAM continuity. It checks every CPU's
capture, drain, clean, restore and OFF records and the copied transcript's session
identity before restoring backed-up DRAM. SRAM belongs to the returned ROM and
is never restored. The receipt sets `cpu_rail_restoration_pending=true` and
`ownership_release_permitted=false`. The coordinator retains the same queue
claim and admits no unrelated successor.

The dedicated bundle33 helper variant requires DCDC3 at 800 mV and DCDC5 at
1000 mV. It checks both supplies, all three boot PLL/mux pairs and disabled
pattern/LFM controls before any selector write. DCDC3 remains unchanged. The
existing rail helper holds CPU-L and DSU clocks, rechecks their words before
submission, lowers DCDC5 to 800 mV, waits at least 1 ms and verifies readback.
Other entry voltages refuse; this variant does not restore arbitrary inherited
rail states. The original bundle33 entry at DCDC3 1050 mV remains unchanged.

The claim remains retained until the helper succeeds, its normal ROM return
completes, and the coordinator records the resulting clock and rail state.
The existing helper runner overwrites its private RAM; it does not restore that
RAM's previous contents. CPU recognition capture has a separate explicit DRAM
restoration path. Subsequent devices still require their own authority. A helper refusal
keeps the claim retained. In the recorded OS, a missed acknowledgment, expired
bound, source/readback mismatch, interrupt drain failure or architectural fault
keeps the existing halt and retention behavior. This
profile does not provide recovery from a stopped CPU, interconnect or terminal
thermal fault.

The inference fast path receives no extra recurring operations. The thermal
owner adds three atomic close-state reads per existing pass, two in its clock
step. The existing supervisor checks completion every 20 ms. Normal
completion adds seven stop jobs and seven acknowledgments, owner acknowledgments,
eight terminal notifications and one set/way cache sweep per CPU.
There is no recurring terminal-task polling and no native USB detach interval.
The full native close must fit the fixed five-second reserve; physical timing
remains unmeasured.

The source comparison uses cached Arm IHI 0069G sections 4.1, 11.1 and 12.1.6,
GIC-600 SDEN-892601 version 12.0 erratum 2384374, the pinned TF-A
`cpu-continue/drivers/arm/gic/v3/gicv3_main.c` and `gic-x00.c`, and the Linux
boot contract in [the reference index](../reference-index.md). Existing
physical CPU timer-return evidence applies to its older exact images. Accepted
rail-helper checks remain limited to their recorded inputs.

Build the dedicated image with the existing configured dependency wrapper:

```sh
~/.cache/sunstoneos/bin/cfg.sh "$PWD" BUILD \
  -DSUNSTONE_A733_OS=ON
cmake --build BUILD --target sunstone-a733-os
```

The dedicated host adapter is `apps/os/cpu-return-host.py`. Its `prepare`
subcommand takes the image, linked manifest, reviewed admission, session template,
three recorded inputs, exact return review, compiler and linker. The ordinary
OS host adapter refuses this linked profile. The return review binds the exact
image, build identity, session, supervisor and source evidence. Board and thermal
parsers retain unconditional retention by default. The dedicated alternate
requires explicit failure-only retention and the successful-quiescence review.

New returning bundles also capture the existing immutable thermal window before
restoring DRAM. The host resolves its local objects from the exact ELF's defining
compilation unit and DWARF. Raw captures and hashes survive malformed telemetry.
A decode failure records `thermal_capture_status=malformed`; valid CPU/GPU return
proof still permits DRAM restoration and the mandatory rail continuation. Thermal
evidence remains incomplete in that case. Older sealed bundles retain their
original capture contract.

Before queue REVIEW, append `--check-admission-only CAPTURED_TARGET.json` to the
exact `run` command. The file contains only `node`, `identity` and `port` from the
recorded target. This executes the actual bundle and launch admission without
opening the queue or device. The physical command omits this flag and rechecks
the live identity under the port lock.

The helper build command is:

```sh
~/.cache/sunstoneos/venv/bin/python apps/board-bundles-power/build-opp.py \
  --bundle 33 --cpu-return-dcdc3-800 --platform-build BUILD \
  --evidence HELPER_EVIDENCE
```

It emits `execution_variant=os-cpu-return-dcdc3-800-v1` and the immutable
`os_cpu_return_rail_profile` marker. Before helper launch, the coordinator checks
its exact ELF, binary, marker and retained successful return receipt:

```sh
~/.cache/sunstoneos/venv/bin/python apps/os/cpu-return-host.py check-rail-followup \
  --return-session RETURN_EVIDENCE/session.json \
  --image HELPER_EVIDENCE/build/probe.elf --binary HELPER_EVIDENCE/probe.bin \
  --manifest HELPER_EVIDENCE/input-identities.json --output RAIL_BINDING.json
```

This check admits only that conditional helper. It does not release the claim
or create device authority. The coordinator uses the existing reviewed returning
runner and board queue for execution.

Software evidence is under `~/.cache/sunstoneos/evidence/sol-cpu-normal-return-1028/`:

- `terminal/`: fourteen linked terminal, GIC, restoration and mapping cases.
  Cache maintenance uses contiguous modeled batches while executing each block's
  mapping and range checks. These checks do not establish physical cache effects.
- `services3/`: eight actual owner/coordinator cases, including THS RWP and PMIC
  deadlines. Completed CPU DVFS, thermal STOPPED and RTOS calls are modeled API
  boundaries. Actual masking, idle predicates and terminal notification order run.
- `workers/`: real eight-core FreeRTOS stop success and a blocked worker's bounded
  failure, using the actual parallel adapter.
- `preparation/`: the actual dedicated bundle producer with labeled modeled
  authority and a top-point grant. Only its failed layout/seal step was resumed.
- `host/`: thirteen preparation-binding, native-output and capture/restore cases.
  `helper-host/` adds exact helper admission and default-retention coverage.
- `rail-admission2/`: ten linked helper application cases that reach rail
  acquisition only after the expected supplies and every boot clock word match.
  Thermal/provider initialization and CPU inspection are modeled API boundaries.
- `rail-provider/`: the actual helper with the actual PMIC provider and ownership
  registries: one DCDC5 write, three helper requests, twenty clock reads and
  unchanged DCDC3. Bus registers, time and task yielding are modeled.

The initial terminal, worker and helper records above remain evidence for
their exact unchanged inputs. The image with the additional entry guard has
thirty linked guard cases in `entry-guard2/`, nine owner ordering and readiness
cases in `entry-owner/`, nineteen under-test parser cases in `entry-review/`,
one selected successful terminal case in `entry-terminal-success/`, and a new
production preparation/capture path in `entry-model/`, `entry-host/` and
`entry-host-helper/`. The authority in these preparation records is explicitly
modeled and cannot admit hardware. The helper integration checks all three
approved hashes and missing pins. No physical run is recorded.

The frozen OS ELF SHA-256 is
`fba722c5e33cbdeccc41b1b09a4a91752506e884c79e5f09f8c533a4cff74b70`.
The rail helper ELF SHA-256 is
`ae00ce1d4a1f82b77ab1e016dc1a08f795e56c9c6f4c92d166f6434d75590098`;
its binary SHA-256 is
`f48a6be72b336c8990a124fd608bba5fddb5c8617ec62eac5642b2d50fb27c75`.
Independent source review found no blocking defect. None of these software
records grants physical execution or qualifies normal return.

The first CPU-only run keeps one compound queue claim through rail restoration.
`apps/os/cpu-return-followup.py` is the dedicated continuation. Its initial scope
is the CPU-only image; GPU follow-up is explicitly excluded. The ordinary
survey command keeps its existing exact prerequisite and recovery-identity
checks. Neither that command nor `bundle-run.py` can be used to finish the
CPU claim between native return and rail restoration.

Before CLAIM, root reviews the `cpu-return-compound-followup` prerequisite with
schema `a733-os-cpu-return-compound-followup-v1`. It pins the original prepared
bundle, clock/return approvals, exact host/source closure, accepted 40-byte
cache-off helper, survey binary/software, reference/comparator, conditional
entry800 rail helper, fixed evidence paths and private 18 MiB helper reservation.
The queue proposal hashes immutable image/helper/source inputs and fixed paths
first. After its ID is known, root finalizes claim-bound approval/session and
prepared bytes; queue REVIEW pins their final hashes before CLAIM. No claim
field is normalized out and no claimed review is edited.

The continuation reads the same SQL row, owner and port and checks immutable
submission/review hashes before every phase. The actual copied CPU report,
output, epoch/generation, seven secondary OFF observations and restored-DRAM
receipt authorize only that receipt's actual returned ROM instance. Its sequence
is fixed and attempted once: reference parity, cache-off, SRAM survey, the exact
rail helper, then final proof. Cache-off and survey preserve their bounded SRAM
backup/readback operations and existing survey decoder. Live identity is checked
under the port lock before every SRAM request. The new survey supplies all six
launcher gates on the successor instance; old entry identity is never relabeled.

The helper uses the existing kernel runner with that fresh survey and the full
DDR/warm-return chain, extended by the actual CPU receipt. Its private
`0x41000000..0x42200000` RAM is **retired and overwritten**, not restored to
pre-helper bytes. The CPU capture's earlier DRAM restoration remains true for
that earlier stage. The helper establishes initialized-RAM continuity and its
own completed state; these are separate facts. Never restore old ROM-owned SRAM
across either native return.

Final proof requires the exact helper image, a new responsive ROM instance,
monitor status zero, one exact completion line, matching before/after boot clocks
and clear modulation controls, the sole DCDC5 800 mV selector readback and the
helper's final rail inspections/quiescence. Controlled outcomes, refusals,
missing/duplicate proof and changed artifacts retain the claim. The compound
receipt alone can set rail restoration pending false and permit **root** to
finish the claim. The script performs no queue mutation or automatic finish;
every later device still requires its own authority. A device or native-proof failure stops remaining
phases without retry, fallback helper or recovery guarantee.

A reference mismatch or malformed optional thermal report remains a qualification
failure. After independently validated native cleanup and normal return, the
continuation records that failure and completes the mandatory rail helper once.
Its final receipt distinguishes the recorded failure from cleanup completion
and ownership release. Invalid native cleanup, changed authority or a transport
failure still stops the continuation and retains ownership.

```sh
~/.cache/sunstoneos/venv/bin/python apps/os/cpu-return-followup.py \
  --database QUEUE_DATABASE --claim ORIGINAL_CPU_CLAIM --owner coordinator \
  --review COMPOUND_REVIEW.json --fel PINNED_FEL --evidence FIXED_FOLLOWUP_DIRECTORY
```

The command runs only under the already reviewed and claimed CPU compound
proposal with `SUNSTONE_USB_PORT` set to its physical port. An existing evidence
directory refuses a second attempt. Source checks cover temporary SQL claim
bindings and modeled SRAM/helper proofs; full composition checks use the actual
frozen CPU bundle and new GPU-aware host reader with modeled access/helper
transport. These checks do not qualify a physical continuation.

Use `--check-review-only` on the same command after finalizing claim-bound inputs
and before queue REVIEW/CLAIM. It validates the finalized artifact/session
contract without opening the queue or device and creates no attempt directory.
It is not a queue claim check or a physical success receipt. The actual command
without that flag always requires the unchanged claimed row.

The final compound authority pins the finalized CPU prepared bundle. Original
CPU approval/return-review sources therefore refer to independent immutable
follow-up policy and source evidence, not the final compound-authority record.
Finalize the original CPU bundle first, then the compound authority, then queue
REVIEW. This also avoids a prepared-bundle/compound-authority hash cycle.

## First retained CPU-clock failure

Before the driver retains either shared manager, its optional observer records
the first fault statement as breadcrumb group `cpu_retained`. Later owner
refusals preserve that record. The auxiliary word contains state in bits 0–3,
domain in 4–5, transition origin in 6–7, owner phase in 8–9, request cursor in
10–11 and the prior stored driver result in 12–14. A prior COMPLETE describes
the preceding stored result, not completion of the active transition.

The value contains provider status in bits 0–7 (`0xff` for a local check),
and target MHz in 8–18. Bits 19–31 contain flags. In order, these are
inspection, closing, counter failure,
clock-manager failure, rail-ledger failure, PMIC failure, clock lease, rail
lease, PMIC request, expired request deadline, expired state timer, parked
consumer and critical thermal state. The observer performs no device writes
except the existing breadcrumb SVC and starts no voltage or clock operation.

The corrected PLL-update image completed one GPU job and returned on both
boards. The earlier eight-core reliability image refused with FOLLOW/cursor 3
and RETAINED on board 3-3. Its frozen disassembly contains both the UPDATE
wait and the pre-read/post-read LOCK timing checks. Evidence is under
`~/.cache/sunstoneos/evidence/cpu-clock-close-1031/`. The setter diagnostic
distinguishes that remaining failure from the corrected PLL fault.

A raw mismatch record uses group `cpu_pll`: the value is the unmodified PLL
control word; auxiliary bits 0–7 hold expected N, 8–9 domain, 10–13 driver
state and 14 closing. It precedes the generic retained record and survives
subsequent owner refusals. The reliability failure read N=77 with UPDATE clear
when N=39 was requested. Completing PLL writes and restoring boot0's 20 us
N-to-UPDATE interval produced a normal eight-core reliability return on 3-3;
[the CPU clock record](../cpu-clock.md) gives the frozen image and
queue evidence.
