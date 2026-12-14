# GPU: historical status record 2026-11-01

This log holds the prose evidence of [the current status](../status/gpu.md) as it stood on the date above. It is not updated. Board results that have queue entries are in the records `docs/evidence/gpu.jsonl`.

**Status: implemented.**

**Board-qualified scope:** Firmware lifecycle, finite queue workloads and one
reference recognition input, including exact FP32 sums; four changed-input
generic local-memory GEMMs pass on port 3-1. General GPU coverage remains
unqualified.

## Current arithmetic and local-memory qualification

The 32-lane compute ABI supports up to 240 DWORDs of per-workgroup on-chip
coefficient storage and uniform workgroup barriers. The source-admitted
compiler refuses global backing, scratch and spills for this profile.
[The design](../designs/gpu-compute-local-memory.md) defines the limits,
resource encoding and provenance. This is a bounded capability, not support
for barriers across hardware tasks or arbitrary workgroup sizes.

The generic global-memory GEMM control and the matched local-memory GEMM both
pass four changed-input jobs on port 3-1, every output, 32 guard words and
normal GPU retirement. The local case uses 384 bytes per workgroup. The
external recognizer's direct and tiled FP32 shaders each pass all 1,737,312
exact CPU sum comparisons across 148 jobs, with reference CRCs and transcript.

| Port 3-1 entry | Case | Result |
| --- | --- | --- |
| `1793565561444800193-61cd0ed0` | Direct FP32, exhaustive comparison | Returned; zero mismatches |
| `1793565751525688109-fee8241b` | Direct FP32, comparison disabled | Returned; compute 497.222 ms, device 380.470 ms |
| `1793566402339564949-f2aad6a6` | Generic GEMM control | Returned; four jobs, zero local bytes |
| `1793566602125877874-e604614d` | Generic local GEMM | Returned; four jobs, 384 local bytes |
| `1793567014678511403-498b089f` | Tiled FP32, exhaustive comparison | Returned; zero mismatches |
| `1793567400575391633-770ecbf2` | Tiled FP32, comparison disabled | Returned; compute 501.761 ms, device 384.985 ms |

These are single diagnostic timing samples. Neither FP32 variant improves on
the integer shader's 216.716 ms device total and 327.476 ms uninstrumented
recognition median. CPU-only remains 135.474 ms. Reduced logical load and
conversion counts do not establish a speed gain. Current production code is
Mimus `d30bca183`; the selected tiled shader is `692b3efcf`.

Evidence is under `~/.cache/sunstoneos/build/gpu-fp32-local-1101/`:
`runs.json`, `fp32-timed-summary.json`, `tiled-timed-summary.json`, full parsed
job records, `qemu-tiled-parity/`, and `validation/`. Focused compiler,
cooperative-shader, resource-encoding and PMU host checks pass. OS-only,
hello-compute and external-Mimus image builds, the selected integration gate
and the check index pass. QEMU executes a CPU sum model, not USC instructions.

## Open work in priority order

1. Calibrate GPU-master traffic counters before reporting measured bytes.
   `SUNSTONE_GPU_NSI_PMU=ON` is implemented and host-checked, but has no board
   result. Rebuild current sources with timing and the minimal probe enabled,
   then compare all six raw phases for idle/minimal and production jobs.
   Require stable clocks, a non-expired period, known-work increments and
   restored counter ownership. [The diagnostic design](../designs/gpu-nsi-traffic.md)
   explains the unresolved live/latch semantics. NSI counts describe traffic
   after GPU caches, including command and firmware traffic, not DRAM pins.
2. Measure a small explicit CPU/GPU split using 224-row CPU producers to match
   the CPU control. Generate costs from `tiled-timed-jobs.json` and the measured
   CPU PROFILE; use `MIMUS_GPU_PLACEMENT=explicit` for an honest comparison if
   the optimizer selects no GPU work. Qualify the selected sums first, then
   measure three comparison-disabled runs. No such experiment has run.
3. Select the fastest qualified shader rather than promoting a regression.
   Compare arithmetic and common-store instruction costs using the recorded
   counts and traffic measurements. The shared byte-split screen is rejected:
   its smallest program is 8,368 bytes against the 8,128-byte limit.

## Built images, approvals and shared files

All six submitted images above have results. Two unrun host compilation
artifacts remain; neither is the next ready measurement image:

- Generic GEMM compilation: `~/.cache/sunstoneos/build/gpu-fp32-local-1101/board-image-2/README-unrun.md`.
- Earlier NSI diagnostic: `~/.cache/sunstoneos/build/gpu-fp32-local-1101/counters-overlap/native2/README-unrun.md`.

No electrical or storage approval is requested. Further board work waits for
the owner's resumption instruction. The owner lands `work/gpu-mimus-1031`;
this branch is not pushed or merged into bringup.

The fastpath worker owns submission behavior. Shared files changed here are
`drivers/gpu/pvr_compute_queue.c` (descriptor admission, one resource snapshot
and the resource-encoder call only), `drivers/gpu/pvr_compute_job.c`,
`include/{gpu_queue,pvr_compute_job,pvr_compute_queue,pvr_compute_package}.h`,
and `apps/gpu-program/compile.py`. Preserve the fastpath worker's submit/kick
implementation when integrating these hunks. Optional NSI sampling also shares
`platform/a733/gpu_backend.c`, `apps/os/gpu-timing.c`,
`include/gpu_queue_timing.h` and `cmake/sunstone-os-core.cmake` with lifecycle
and timing work. No submission path redesign belongs to this branch.

Native firmware loading, power/interrupt ownership,
compute, rendering and application bindings have software evidence. Finite
queue execution, sharing, restart, injected-timeout recovery and one recorded
recognition input have board evidence. General graphics and thermal recovery
remain unqualified.

**Earlier qualified scope:** Standalone firmware start, health, stop and restart,
eight compute jobs and two production exact-sum shapes pass at 1008 MHz/960 mV.
The shapes use K=512 and K=516, each with 33 rows and 17 channels. All 1,122
sums, tags and guards match; context cleanup, firmware OFF, isolation, provider
parking and normal ROM return pass for those frozen inputs.
The external recognizer also completes 154 batched submissions and compares
1,737,312 sums with zero mismatches on port 3-1. Its reference CRCs are
`ac657a3b` and `a7ade80e`, and its transcript is `There was silence.`
The qualification entry is `1793558596353360282-28c39811` under
`~/.cache/sunstoneos/board-queue/entries/`.

Evidence paths are relative to `~/.cache/sunstoneos/evidence/`:

- `board-session-20261025-20/port-3-1/` and
  `board-session-20261025-22/port-3-1/` record firmware stop/restart.
- `board-session-20261025-29/port-3-1/` records eight jobs.
- `sol-resume-20261028/port-3-1/gpu-exact-sum/` binds the exact-sum inputs
  and healthy retirement.
- `sol-resume-20261028/port-3-1/gpu-cache-permission/` tests the CPU-only
  read-only-output cache helper; it does not establish general GPU visibility.

The reference firmware image at `fed5813f` starts and stops firmware with zero
jobs and returns the reference transcript on 3-1. Its evidence is in
`dev-runs-1031/3-1-gpu-return-210941/`, with RETURN_ROM and watchdog mode 0.
This result does not qualify the later combined queue image.

The generic compute queue retains one program and memory map, up to four buffer
leases and two trusted application slots. The native job path submits in the
caller, retains four jobs and collects interrupt-published fences through direct
task notifications. The service owns lifecycle and recovery. Its one-tick safety
watchdog reads CPU fence state and never polls a timeline for successful
completion. Diagnostic configurations without native IRQ admission retain the
one-slot service path and its 4 ms backup poll. Shared mutable
mappings bypass the GPU system cache; data pages are at most 256 KiB.
Startup uses executed-command health, vendor secure writes, initial timer
correlation and MMU-cache completion before READY.

Healthy close powers off while retaining memory for reopen. Timeout/reset
recovery requires idle checks, ordered reset write/read completion, power-off
and firmware-memory reclaim before queue resumption. Failed isolation retains buffers and owed
records. Final completion quiesces both callers before CPU return or resident
suspension. The primary application owns lifecycle; the second has independent
manifest admission, submission sequence and completion queue.

Host checks cover 204 exact-sum jobs, ten shared open/close cycles, queued-peer
preservation during reset recovery, native reset access policy and final
quiescence. The mimus shader/readout checks preserve exhaustive sum comparison.
These modeled results supplement the finite board cases below. The OS uses the
[application kit](../designs/app-abi.md) and does not depend on mimus.

The texture frame fixture measures native render-service work for three scenes,
with two frames each. Its timed probes compile the actual service scheduling
code with modeled time and task readiness. Burst, CPU-run and submission
exemption mutations fail. Work counters exclude the scheduler itself. Extended
texture and batch fixtures prepare their pools once; native translation checks
reject incorrect final write-back and uncached blocks before GPU construction.
Host evidence is under
`~/.cache/sunstoneos/build/gpu-integrate-1031/texture-prepare-1101/` and
`~/.cache/sunstoneos/build/gpu-integrate-1031/texture-scheduling-1101/`.

GPU capture supports image-bound GPU/thermal receipts and bounded binary
expectations in the shared runner. The following port 3-3 cases return normally.
Each entry is under `~/.cache/sunstoneos/board-queue/entries/`; its
`run/result.json` binds the ELF hash, frozen inputs, native return and receipts.

| Workload | Entry | Observed result |
| --- | --- | --- |
| Firmware without jobs | `1793560443073044909-2795e0f8` | Zero GPU jobs; reference transcript; complete version-2 thermal capture |
| One vector job | `1793558556213820434-b15a959e` | 65 exact elements; checksum 8,840; one completed GPU job |
| Eight vector jobs | `1793558639545392070-81ba2729` | Eight checked outputs; eight completed GPU jobs; 144–178 µs each |
| Ten shared open/close cycles | `1793558732769026225-99c2d8da` | Ten owner jobs, one peer job, ten opens and ten closes |
| Injected timeout recovery | `1793560094069288734-8923c447` | One HANG fault and recovery; queued peer and next owner complete |
| Qualified recorded recognition | `1793560622000131271-53954059` | 186 completed GPU jobs; exact reference CRCs and transcript; complete version-2 thermal capture |

Successful GPU receipts show GPU OFF and a parked worker; CPU return receipts
show all seven secondary CPUs OFF. The recognition ELF compiles
`MIMUS_GPU_QUALIFY_SUMS=1`, comparing every offloaded sum with its CPU reference.
The input produces feature CRC `ac657a3b`, log-probability CRC `a7ade80e`,
90 frames and 57,440 samples. Its text is “there was silence” and its formatted
output is “There was silence.” These results qualify the named finite inputs;
they do not establish sustained load, thermal protection or arbitrary fault recovery.

Additional passing controls are firmware entry `1793558145641638619-38d15f35`
and qualified recognition entry `1793560272415337471-7f3b4f28`. The current
controls include the absolute thermal schedule from `bringup` revision
`f9375cb7`. The thermal merge changes sampling and capture. GPU driver code
and queue job inputs match the earlier passing cases.

Retained failure records distinguish the corrected conditions:

- Entry `1793556885965480682-30338083` reports no accessible new FEL instance
  and no native receipt. The coordinator identified missing udev access;
  the rebuilt firmware control returns after physical recovery.
- Entry `1793558247336076757-d91d1dbf` records application detail `0x412`:
  job 1 receives PARKED before admission. Diagnostics yield and retry for at
  most 500 scheduler ticks while the session remains live.
- Entry `1793558878520344931-0ec4f97b` records a recovery shutdown refusal.
  Entry `1793559451655627386-914e388f` locates its origin at the reset equality
  poll: step 15, timeout, last low word `0xe8000020`. The
  [reset completion contract](../designs/gpu-recovery-reset-readback.md)
  preserves the vendor write and discarded fence read, with mandatory idle
  checks and OFF/reclamation before returning buffer ownership.

Host evidence under `~/.cache/sunstoneos/build/gpu-integrate-1031/` includes
54 vector-add cases and 50 lifecycle cases in `parked-1101/`; 124 shutdown
fault cases, 44 native breadcrumb cases, native backend and vendor comparisons,
five focused QEMU recovery cases and the three baseline builds in
`recovery-1101/`. The merged thermal checks cover eight native cadence cases,
nine decoder cases and the linked return writer. The selected integration gate
and check index pass. These models establish software behavior within their
stated hardware boundaries.

Remaining work includes sustained concurrent workloads, arbitrary stuck-device
recovery, thermal throttling and critical-temperature protection, and graphics.
CPU performance evidence does not establish GPU speedup. Frozen earlier failed
inputs and fault origins remain in [the hardware worklog](../hardware-worklog-20261031.md).
See [backend](../gpu-backend.md), [power](../gpu-power.md),
[rendering](gpu-render-20261213.md) and [compiled programs](../gpu-compiled-programs.md).

## Device execution dominates reference recognition latency

The comparison shader in external mimus revision `99c700db0` takes
444.437 ms without timing diagnostics, against 135.474 ms for CPU-only
recognition of the same 3.59 s recording.
Both paths use CPU-L 1794 MHz, CPU-B 2002 MHz and DSU 1274 MHz.
The GPU uses 1008 MHz at 960 mV. Exhaustive CPU sum comparison is disabled
in these timing runs; the qualification entry above covers that comparison.

| Port 3-1 entry | Diagnostic timing | Compute | Aggregate `kick_us` | Outcome |
| --- | --- | ---: | ---: | --- |
| `1793560651607761780-3cb221f5` | OFF, control | 444.437 ms | 339.188 ms | 154 jobs, reference CRCs/text, healthy shutdown and ROM return |
| `1793561022387122671-06be5388` | ON, firmware timestamps | 448.492 ms | 342.515 ms | Same result, all 154 timing rows present |

Raw output and result records are in each entry's `run/` directory under
`~/.cache/sunstoneos/board-queue/entries/`.
The images' SHA-256 values are respectively
`1d169eb93ab45c52c06b032809bcb214a3b7aeea3b2d14e31a42ad685a6efea4` and
`935573354591c78c9c4bef570557e47faae777f9673ef7bd76c4851db0a29297`.
Parsed records, `analyze.py`, `phase-summary.json`, parity checks and build
evidence are under `~/.cache/sunstoneos/build/gpu-job-timing-1101/`.
The diagnostic pair differs by 4.055 ms, or 0.91% of recognition time.
One pair cannot separate instrumentation cost from run variation.

The following intervals partition submit-to-client-return time for each job.
The means cover all 154 jobs; independent minima need not sum to a job's minimum.

| Interval | Mean per job | Observed range |
| --- | ---: | ---: |
| Client submit to worker dispatch | 17.585 µs | 15.542–27.958 µs |
| CPU preparation excluding cache publication | 1.890 µs | 1.625–3.625 µs |
| Input/argument cache publication, including barriers | 8.011 µs | 2.958–55.375 µs |
| Client command construction/write through firmware command preparation | 20.442 µs | 19.208–23.875 µs |
| Firmware kick register write and barrier | 0.499 µs | 0.458–0.875 µs |
| Kick to firmware PRE timestamp | 39.593 µs | 34.780–47.771 µs |
| Firmware PRE to POST: device scheduling and execution | 2160.780 µs | 644.064–11176.889 µs |
| Firmware POST to interrupt-handler entry | 8.455 µs | 7.341–9.262 µs |
| Interrupt-handler entry to blocked GPU worker resumption | 2.320 µs | 1.792–3.292 µs |
| Worker resumption to output acquisition | 15.615 µs | 13.167–17.500 µs |
| Output cache acquisition, including barriers | 1.838 µs | 0.292–4.583 µs |
| Completion record preparation | 0.635 µs | 0.542–1.292 µs |
| Completion marker to waiting client's return | 7.303 µs | 6.875–13.042 µs |
| **Total submit to client return** | **2284.966 µs** | **758.000–11349.125 µs** |

For example, job 97 executes a 3 × 3 × 1 grid. Its device interval is
644.064 µs, `kick_us` is 705 µs and submit-to-client-return time is 758 µs.
Every job has one completion interrupt that resumes a blocked GPU worker.
The 171 total worker blocks include 17 backup-poll expirations during longer
jobs. No job waits for a backup poll after its firmware POST timestamp.

CPU timing uses the 24 MHz architectural counter.
The GPU timer advances at 3.93747 ticks/µs, matching 1008 MHz divided by 256.
Firmware PRE/POST intervals match rounded integer nanoseconds within 0.953 ns
of a GPU timer quantum. This establishes their nanosecond interpretation by
independent clock correlation; the unit remains inferred from measurements.
The PRE/POST interval includes firmware/device scheduling and command setup.
It does not isolate arithmetic cycles or GPU memory stalls.

The PRE/POST span totals 332.760 ms, or 94.6% of aggregate job elapsed time.
`kick_us` encloses this span; its name does not identify firmware overhead.
Removing every measured interval outside PRE/POST would save only 19.125 ms
across these jobs, before accounting for CPU/GPU overlap or trace overhead.
Interrupt polling cannot recover the roughly 309 ms penalty over CPU-only.

## Optional diagnostics preserve the disabled path

`SUNSTONE_GPU_TIMING=ON` enables
[the bounded timing recorder](../../apps/os/gpu-timing.c).
It uses link wrappers, the existing GPU breadcrumbs and the FreeRTOS queue-block
trace hook. [The backend](../../platform/a733/gpu_backend.c) records the actual
kick write and brackets GPU timer reads with CPU timestamps.
[The GPU service](../../apps/os/gpu.c) records interrupt-handler entry.
No file under `drivers/gpu/` changes for these measurements.

The recorder inserts firmware PRE/POST timestamp commands around the existing
compute command, before its completion update. The pinned native DDK declares
PRE/POST command IDs 209 and 217 with eight-byte firmware-address payloads.
Its `rgxccb.c` brackets the device task with these commands, and
`rgxfwutils.c` allocates 64-bit CPU-readable timestamp destinations.
The native payload declarations are in `rogue/rgx_fwif_km.h`.
These cached references belong to the existing `gpu-first-job-ddk-2ac08e8c`
source selection documented in [the compute queue design](../designs/gpu-compute-queue.md).

Timestamp destinations use unused words in the retained uncached timeline page.
Publication and acquisition barriers preserve ordering with the device.
The original timeline update remains the completion condition.
Diagnostic GPU timer reads require a live, admitted backend and an actual kick;
refusals and failed recovery paths do not gain register access.

The external application's `GPUTIME` records print after timed recognition.
`GPUTIME_FIELDS` names the columns; stamp values are 24 MHz tick deltas from
`base`, and -1 denotes an absent stamp. Cache fields are accumulated CPU ticks.
Firmware fields and GPU counter samples remain raw in the output.
`GPUTIME_END rows=154 total=154` establishes complete capture for this input.
The public diagnostic record API is declared in
[gpu_queue.h](../../include/gpu_queue.h) and
[gpu_queue_timing.h](../../include/gpu_queue_timing.h).

With the option OFF, no timing buffer, wrappers, timestamp commands, trace calls
or diagnostic output is linked. Compared with the qualified control, executable
instructions are unchanged; source-line fault constants move where lines shift.
The sanitized [producer check](../../checks/gpu-job-timing.py), native ON build,
all three baseline builds, selected integration gate and check index pass.

## Proposed driver changes target measured costs

The current workload's observed overhead outside device PRE/POST is
112.266 µs at best and 124.186 µs on average. These are observed overheads
with diagnostics; a universal firmware minimum is not established.
Within `kick_us`, the residual outside PRE/POST is 58.111–71.063 µs,
averaging 63.343 µs. A timestamped minimal kernel is needed to separate fixed
device setup inside PRE/POST from shader execution and establish a firmware floor.
The smallest production job already spends 644 µs inside that interval.

The estimates below are inferred ceilings or targets from measured intervals.
They are not demonstrated speedups, and overlapping savings cannot be added.
They use the comparison shader above. Driver implementation belongs to the
GPU queue owner.

1. **Characterize and reduce device execution first.** Compare minimal, small
   and large kernels using the same timestamp commands and retained context.
   Then vary tile size, load reuse and occupancy while preserving exact sums.
   Halving the measured device span saves up to 166.4 ms per utterance before
   overlap. The factor of two is a hypothetical target.
2. **Batch ready descriptors behind fewer kicks.** Extend `pvr_compute_queue`
   and its service to retain multiple independently ready descriptors, emit
   their commands in order and retire each sequence from timeline updates.
   Assume 60–90 µs of amortizable transport per job, using the measured
   63.343 µs `kick_us` residual as a reference and including some CPU dispatch.
   A four-job burst would reduce that cost to 15–23 µs per logical job.
   Across 154 jobs the ceiling under this assumption is 6.9–10.4 ms,
   before dependencies and CPU overlap. Admission, lease lifetimes, cancellation
   and per-sequence failures require explicit ownership throughout the burst.
3. **Keep command streams resident where they repeat.** The program, context,
   model mappings and firmware already persist. Cache validated command
   templates and stage the next descriptor while the device runs.
   Assume a target reduction of 20–40 µs per job, informed by the measured
   20.442 µs command preparation and 39.593 µs launch delay.
   This target would save up to 3.1–6.2 ms per utterance.
   Removing firmware launch latency requires measured support for streaming
   commands; a CPU-side template alone cannot remove it.
4. **Publish only CPU-dirtied ranges.** Track ownership and dirty generations
   for arguments, activations and outputs instead of maintaining every declared
   range. Cache calls total 1.517 ms for the utterance, or 9.849 µs per job.
   That total is the maximum direct saving; immutable model mappings already
   persist. Skipping required publication without ownership tracking is invalid.
5. **Keep interrupts; consider only bounded completion polling.** Eliminating
   IRQ-to-worker resumption saves at most 2.320 µs per job, or 0.357 ms total.
   Even eliminating POST-to-acquisition saves at most 26.390 µs per job,
   or 4.064 ms. Polling consumes a CPU and can reduce useful CPU/GPU overlap.

An application-visible job below 100 µs needs reduced transport overhead and
a device interval below the remaining budget. At a hypothetical 40 µs total
host/firmware overhead, the device interval must fall below 60 µs: more than
10 times faster for the smallest job and 36 times faster at the observed mean.
Batching amortizes overhead per logical projection; it increases the work in
each physical kick and does not make a larger physical job finish in 100 µs.

## In-job readbacks confirm the applied GPU top point

Port 3-1 entry `1793562523846617254-42844119` returns with reference CRCs and
text, 27 checked minimal jobs, 154 production jobs and complete timing capture.
The readbacks use the existing power provider and validated firmware mappings.
No queue-driver source changes for these diagnostics.

| Readback | Observed value | Interpretation |
| --- | --- | --- |
| GPU PLL control | `0xf9105300` | PLL enabled, output enabled, lock asserted; vendor factors select 1008 MHz |
| GPU clock mux/divider | `0x80000000` | GPU PLL selected, divisor one, gate enabled and no update pending |
| GPU bus/reset | `0x00010001` | Bus gate enabled and reset released |
| CORE6 power policy and status | `8`, `8` | Domain ON before, during and after jobs |
| PMIC DCDC4 selector/enable | `0xae`, `0xff` | Selector low seven bits `0x2e`, rail enable bit set: programmed 960 mV |
| Firmware core-clock metadata | `1008000000` | Configured timestamp frequency; independent PLL/divider readbacks establish the applied setting |
| Firmware DVFS enable | zero | Autonomous PDVFS disabled in the sampled firmware configuration |
| Firmware active-power latency/persistence | `0 ms`, `1` | Retained native runtime configuration |

The PLL, divider, domain and retained rail signatures are unchanged in every
retained state sample: 181 before kicks, 181 after completion and first/latest
middle samples from nine long production jobs.
Nineteen middle observations occur while PRE is published and POST remains
unpublished across the CPU sampling interval. Exported first/latest observations
retain their CPU timestamps and raw firmware timestamp words.
Their firmware state is ON; every pre-kick firmware state is IDLE.
No retained sample shows domain OFF or forced idle.

The voltage record is an actual startup PMIC provider readback retained under
its original rail/request leases and checked against their live identities.
It establishes the programmed selector during this owned lifetime.
It is not a fresh I²C transaction during each job or an analog voltage reading.
The thermal sampler records temperature independently.

Firmware IDLE is a command-scheduling state while CORE6 remains powered.
The samples contain no domain-OFF state or evidence of per-kick full-domain
power-up. They do not exclude brief transitions between samples.
The idle-gap experiment below bounds their observable latency effect.

## A checked minimal dispatch takes about 153 microseconds after its kick

The external application's optional `MIMUS_GPU_MINIMAL_PROBE=ON` runs before
timed recognition. It retains the production context and shader, submits one
workgroup with K=4, one row and one output channel, and checks its zero sum
and every padded lane's completion tag. Borrowed activation bytes are restored
before recognition. Twenty-seven jobs cover three repetitions at each idle gap.
`SUNSTONE_GPU_TIMING=ON` supplies the same PRE/POST commands as production jobs.

| Requested idle gap | Median device PRE–POST | Median kick-to-completion |
| --- | ---: | ---: |
| 0 ms, including the first dispatch | 96.000 µs | 157 µs |
| 1 ms | 94.730 µs | 155 µs |
| 2 ms | 97.016 µs | 156 µs |
| 4 ms | 96.762 µs | 156 µs |
| 8 ms | 96.000 µs | 155 µs |
| 16 ms | 96.000 µs | 156 µs |
| 32 ms | 96.507 µs | 155 µs |
| 64 ms | 97.270 µs | 157 µs |
| 256 ms | 97.016 µs | 157 µs |

Excluding the first dispatch, medians are 96.254 µs inside PRE/POST,
156 µs kick-to-completion and 213.479 µs submit-to-client-return.
The respective best observations are 93.460, 152 and 209.708 µs.
The first dispatch takes 121.396 µs inside PRE/POST, about 25 µs above the
warm median. This is a one-time cold-dispatch effect of unresolved origin.
There is no idle-gap latency step through 256 ms; warm gap medians span
94.730–97.270 µs. No measured hysteresis explains the production millisecond
kernel costs.

These figures measure the observed cost of the near-empty retained production
program, including its setup and padded work. They do not isolate a zero-instruction
firmware cost. No tested dispatch finishes in 100 µs; reaching that target
requires a change to the measured path. Amortizing dispatch across logical
operations is a separate goal.
Queue batching belongs to the fastpath implementation stream.

The optimized shader repeats this experiment in entry
`1793563985616621662-f052bac6`, with 27 minimal and 148 production jobs.
Its warm medians are 93.461 µs inside PRE/POST, 153 µs kick-to-completion and
210.062 µs submit-to-client-return. Best observations are respectively
91.174, 150 and 207.042 µs. Its first device interval is 120.635 µs,
about 27 µs above the warm median. Warm device medians across idle gaps
span 92.952–94.730 µs, with no onset through 256 ms.
All retained clock, domain and PMIC signatures remain at the applied top point.
The unchanged interface contributes about 60 µs outside the minimal device
interval after the kick, before the application's other preparation and return.

Evidence is under `~/.cache/sunstoneos/build/gpu-device-exec-1101/`:
`before-summary.json`, `before-probes.json`, `before-state.json`,
`large-probe-summary.json`, the QEMU
probe-to-recognition parity checks and the three baseline builds in `validation/`.
The disabled diagnostic control, entry `1793562362886636744-4b4fa9c2`, returns
154 production jobs in 444.063 ms after the lifecycle recovery merge.

## The optimized reference program remains slower than CPU-only

The external application's smaller register tile and wider loads reduce its
timed device interval total from 335.998 to 221.633 ms with the same 154 jobs.
Larger producer calls then reduce the workload to 148 jobs and device time to
216.716 ms. These are single diagnostic traces with CPU sum comparison disabled.
The shader, placement and producer changes belong to mimus; OS queue-driver
code matches `bringup` `2651238d`.

Three runs with diagnostics and CPU comparison disabled take 327.617,
327.476 and 327.169 ms. Their median is 327.476 ms, with a
327.169–327.617 ms range. This is 26.3% below the merged GPU control's
444.063 ms and 2.42 times CPU-only 135.474 ms. It remains above the
179.5 ms recognition target for the 3.59 s recording.
All three use ELF SHA-256
`62bd94efdb4fd356d886f8ae9fddf5ecb5b97fa61bbdaacca5674ce179d02fbb`.

Both the 154-job shader and the 148-job larger producer pass exhaustive
comparison of all 1,737,312 GPU sums, with reference CRCs and text.
The larger producer's arena peak is 5,295,696 bytes against 2,330,576 bytes
for 224-row calls, within the existing 12 MiB application grant.
All successful entries retain native proof of completed GPU work, GPU OFF,
worker parking, retired PMIC sampling, seven secondary CPUs OFF and ROM return.
This qualifies the reference recording and healthy shutdown, with the broader
GPU qualification limits stated above.

| Port 3-1 entry | Case | Outcome | Compute |
| --- | --- | --- | ---: |
| `1793562362886636744-4b4fa9c2` | Merged GPU control, diagnostics OFF | Returned | 444.063 ms |
| `1793562523846617254-42844119` | Comparison shader, readbacks and 27 minimal probes | Returned | 453.758 ms |
| `1793562798861818897-0827fa55` | Smaller tile, exhaustive sums ON | Returned | 708.073 ms |
| `1793563069525024856-fae93123` | Smaller tile, timed 154 jobs | Returned | 339.535 ms |
| `1793563416684239128-a996b815` | Larger producer, exhaustive sums ON | Returned | 702.618 ms |
| `1793563721079634350-e908cac3` | Larger producer, timed 148 jobs | Returned | 333.483 ms |
| `1793563985616621662-f052bac6` | Optimized shader and 27 minimal probes | Returned | 333.315 ms |
| `1793564152591260158-7b442d20` | Final timing, diagnostics OFF, trial 1 | Returned | 327.617 ms |
| `1793564244209939257-9848a75a` | Final timing, diagnostics OFF, trial 2 | Returned | 327.476 ms |
| `1793564362816985826-5f5fd2b5` | Final timing, diagnostics OFF, trial 3 | Returned | 327.169 ms |

The task build directory retains `board-outcomes.json`, complete `PROFILE.txt`,
`final-timings.json`, raw parsed jobs, per-image README commands and hashes,
and `roofline/comparison.md`. The latter distinguishes source-level integer
operations and byte requests from conditional FP32 and DRAM references.
Actual GPU DRAM transactions are not measured by these diagnostics.
## Caller submission and interrupt fences

**Board-qualified scope:** The zero-element vector shader completes 20,064 jobs
per measured input on port 3-3, including 10,000 serial samples and 10,000 jobs
at depth four. The admitted-ring image returns normally with GPU OFF, a parked
worker and seven secondary CPUs OFF. This finite workload does not qualify
the worst-case timing targets, recovery under load or arbitrary programs.

The [design](../designs/gpu-fast-path.md) defines retained payloads, context-bound
fences, four-job batch admission, priorities and the guarded caller-task EL1
gateway. Each batch uses one kernel entry and one firmware KICK per job.
Mappings remain fixed until context retirement. Write-back payloads remain the
default; uncached payloads have no demonstrated tail advantage.

| Entry on port 3-3 | Condition | RTT p50 / p99 / maximum, µs | Submit wall p50 / p99 / maximum, µs | Pipeline jobs/s |
| --- | --- | ---: | ---: | ---: |
| `1793563967717509980-ac170b9a` | Guarded ring, write-back | 104.458 / 121.083 / 175.958 | 13.458 / 24.000 / 75.500 | 9,506.375 |
| `1793564171325300569-9135052d` | Guarded ring, uncached | 104.417 / 120.792 / 335.583 | 13.250 / 22.708 / 76.500 | 9,516.749 |
| `1793567368102223375-02dbc4e4` | Admitted ring, write-back | 103.792 / 115.833 / 247.958 | 3.833 / 11.250 / 51.875 | 9,539.784 |

IRQ C-entry to notification return in the admitted-ring run is
2.292 / 8.167 / 118.000 µs, with all 10,000 samples present. IRQ C-entry to
collection return is 3.417 / 11.333 / 119.208 µs. The first interval excludes
the vector/dispatcher prefix; submission wall time includes preemption and
measurement overhead. These distributions establish neither a five-microsecond
submission CPU bound nor a twenty-microsecond maximum wake bound.

Zero-job controls `1793563824693939001-7c9def1d` and
`1793567279428783460-552e5684` return normally. The guarded-ring image is built
from `16729f62`, SHA-256
`ffa80959528c62ffd25d8167b226cc7e6a64aa88425c8484c17ad4d708a2c229`.
The admitted-ring image is built from `74f8ec3c`, SHA-256
`9cb215e5134ae94348249c6c1b48840281f1a73c3e87ecc843116396b35b4e80`.
Raw evidence lives in each entry's `run/` under
`~/.cache/sunstoneos/board-queue/entries/`. The recorded runner Git revision
identifies `bringup`; the image source revisions above identify this branch.

The eight-job application entry `1793567482542195083-8703e806` returns normally
with eight GPU jobs and healthy retirement, but its runner outcome is
`result-mismatch`. Its 48-byte payload passes `apps/queue-add/host.py`: eight
jobs, 65 elements, checksum 8,840, sequence 8 and times
130, 96, 98, 103, 101, 104, 100 and 91 µs. The frozen expectation contains a
literal JSON byte string because the submission uses the legacy `mode/words`
format. It does not contain the intended bounded binary expectation.
`queue-add-capture-validation.json` in the build directory records the independent
decode. No later GPU run is submitted after this failure.

The recognition baseline on `work/gpu-mimus-1031` uses external mimus revision
`99c700db0`. Entry `1793560651607761780-3cb221f5` on port 3-1 measures 444.437 ms
compute and 339.188 ms aggregate job time across 154 jobs. Timed entry
`1793561022387122671-06be5388` assigns 94.6% of aggregate elapsed job time to
device scheduling and shader execution. Every completion interrupts the blocked
worker before its backup poll expires. These data do not support attributing
the recognition penalty to tick polling. The caller-submission recognition
image has no board result yet.

Host evidence under `~/.cache/sunstoneos/build/gpu-fastpath-1101/` includes
delayed firmware acceptance, execution and IRQ models, direct EL0 calls with
the service suspended, coalesced fences, two clients, ownership conflicts,
out-of-order collection, missing interrupts, retained faults, raw-ring wrap and
backpressure, close/reopen and forced-idle deadline expiry. The native source
and compiled-image guard rejects message hops, delays and mapping updates in
selected hot functions. Timing-disabled builds omit all timestamp fields and
IRQ counter reads. Independent review covers the gateway and queue changes.
The three baseline images, kernel check, eight-core soak, external mimus model
and check index pass. The repaired gate record is
`gate-repaired/gate-gpu-fastpath-repaired/summary.txt`; it pins the external engine
to `99c700db0`. The first gate's OS-only baseline remains valid.

## Next actions and integration boundaries

1. Correct the queue-add submission expectation to schema
   `sunstone-board-expect-u32-v1`, using its actual 12 output words and bounds.
   Check it without USB, then request one new queued entry with the corrected
   expectation. Preserve the failed entry; do not relabel it as runner success.
2. Run the built recognition image with the same model, input and placement as
   the 154-job baseline after queue-add passes. Use the pinned mimus checkout
   in the build directory. Validate reference
   CRCs/text and healthy retirement before comparing recognition time.
3. Explain the roughly 104 µs dispatch interval and the 118 µs notification tail
   before changing timing budgets. Inspect firmware scheduling and measure
   interference separately. The latency worker records long shared kernel-lock
   waits, but those observations do not attribute these GPU tail samples.

Built images and their image READMEs are beneath
`~/.cache/sunstoneos/build/gpu-fastpath-1101/`:

| Image | ELF | README | Board state |
| --- | --- | --- | --- |
| Admitted-ring benchmark | `benchmark-admitted/sunstone-a733-os-gpu-fast.elf` | `benchmark-admitted/os-image/sunstone-a733-os-gpu-fast/README.md` | Control and measured input return |
| Eight vector jobs | `queue-add/sunstone-a733-os-queue-add.elf` | `queue-add/os-image/sunstone-a733-os-queue-add/README.md` | Valid payload; runner expectation mismatch |
| Reference recognition | `recognition-pinned/sunstone-a733-os.elf` | `recognition-pinned/os-image/README.md` | Built, not submitted |

The recognition ELF SHA-256 is
`42920c809e9a6ed624e5455adb796bc7297c5a5526956b88e407823c648b4883`;
the vector ELF SHA-256 is
`93bd14285f913a39085d27ee9431820ba809053f4767df52953a4888693af96f`.
The recognition program comes from the isolated `mimus-source/` worktree at
`99c700db0`, with exhaustive CPU comparison disabled for matched timing.

No approval is pending for the committed job-path changes. Further board runs
wait for the coordinator's next session. New clock/voltage points and storage
writes require coordinator approval. Idle timeout and hysteresis remain with
the lifecycle owner; no such power-policy change is implemented here.

The coordinator lands `work/gpu-fastpath-1101`. Its lifecycle base includes
`c8209f1e` through merge `c0856f1a`. Shared files with the lifecycle worker are
`drivers/gpu/{pvr_gpu_service,pvr_compute_queue,gpu_queue}.c`, their headers,
`platform/a733/gpu_backend.c` and `apps/os/gpu.c`. The mimus timing worker also
touches command/completion instrumentation; this branch uses the separate
`SUNSTONE_GPU_FAST_TIMING` flag. The later CPU-lock evidence remains on
`work/latency-1101`; it is not merged into this branch.
