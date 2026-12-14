# Applications and development execution

**Status: implemented.**

SunstoneOS supplies the FreeRTOS application kit, an OS-only image, the hello-compute control and optional service profiles. Applications own their algorithms and assets in external repositories.

Applications carry no manifest. The init hook places the main task (`ss_main_task`, `ss_progress_window`); the session
states inputs, outputs, devices, run deadline and result size (`tools/session.py build`); and the tools take NPU use from
the NPU entry points the image links ([application guide](../application-guide.md#each-need-is-stated-in-the-init-hook-the-session-or-the-linked-code)).

The returning OS image uses one registered stop protocol for every granted
owner. Its supervisor orders application queues, device owners, CPU clock
lowering, thermal stop, PMIC stop and per-core terminals within three seconds.
Device faults during the window retain their resources and record the owner and
code while other cleanup continues. Terminals run only after every owner proves
retirement. [The owner audit](../designs/failure-return-audit.md) lists the
implemented stop proofs, admission limits and retained faults.
The USB0 device grant has its own registration and fault records. Its returning
composition remains refused because active USB0 has no proven native close path.

GPU compute, NPU recognition with an open queue, and failure after a verified
512 MiB storage read return to FEL without watchdog reset on port 3-3
([return evidence](../evidence/failure-return.jsonl)). Those cases qualify healthy
device retirement after application failure. Earlier application failures and
EL0 exceptions also returned without watchdog reset, as the evidence table
records. An NPU failure before its service starts publishes a
never-started report. EL1/EL3 exceptions, SError, unsafe ownership and unfinished
returns retain their watchdog ending. The
[return design](../designs/failure-return.md) defines these boundaries.

**Board-qualified scope:** One eight-worker CPU-only mimus recording matches its
90-frame reference, retires seven secondary cores and restores RAM, boot clocks
and CPU rails. A corrected hello-compute control returns normally with seven
secondaries off. These inputs do not establish general recognition or startup
repeatability. Selected GPU compute, open-queue NPU recognition and verified
read-only storage failures also retire all eight cores without a watchdog reset
([return evidence](../evidence/failure-return.jsonl)). [CPU status](cpu.md)
identifies the CPU result and failed controls. In one returning image, GPU vector-add jobs, NPU relu jobs and five CPU
streaming workers ran together on port 3-1 with every output correct, both device retirement receipts valid and PLL_NPU
locked through three GPU power cycles ([concurrent design](../designs/concurrent-accel.md), entry
`1794707177945351013-cb244af9`).

## Capabilities

| Capability | Status | Key figure | Evidence and design |
| --- | --- | --- | --- |
| Application kit and session ([design](../designs/app-abi.md)) | implemented | 4,096-byte session page: a 592-byte board prefix, a 64-byte header with the image identity, typed extents | `app-abi-host-layout-checks` in [app-abi.jsonl](../evidence/app-abi.jsonl) |
| OS-only, hello-compute and external-mimus builds | host-tested | 12 OS variants, 84 indexed checks passed | `application-host-gate-selection` in [application.jsonl](../evidence/application.jsonl) |
| Failure return to the boot ROM ([design](../designs/failure-return.md)) | host-tested; selected GPU, NPU and read-only storage failures board-qualified | 13 registered owner identities; three selected failures return without watchdog reset or secondary owner fault | [owner audit](../designs/failure-return-audit.md), [records](../evidence/failure-return.jsonl) |
| Eight-worker CPU-only mimus recording | qualified on the board | 90-frame reference matched, seven secondaries off | [CPU status](cpu.md) |
| GPU compute queue and trusted GPU peer | selected compute failure board-qualified | two completed jobs, one abandoned output, firmware OFF and worker PARK at return | [return record](../evidence/failure-return.jsonl); broader GPU scope in [GPU status](gpu.md) |
| Typed session for an image that grants a device (`tools/session.py`) | host-tested | control, NPU, GPU and credential-free radio-scan profiles have typed builders; USB host facts remain required | `checks/session-build.py`; [runner document](../board-runner.md) |
| Concurrent CPU, GPU and NPU operation ([design](../designs/concurrent-accel.md)) | correctness and retirement qualified on the board; throughput under CPU streaming open | 278,635 NPU completions with a GPU job in flight, no output mismatch, GPU and NPU retirement receipts valid, PLL_NPU word and lock unchanged through 52 PLL_GPU0 writes; with five workers streaming 6.5 GB/s the GPU job rate falls 63% (9,558 to 3,512 jobs/s) and the NPU relu rate 54% (177,768 to 81,744 jobs/s) | `1794707177945351013-cb244af9` in [latency.jsonl](../evidence/latency.jsonl) |
| Lifetime from the contract magic in one OS image ([design](../designs/one-os-image.md#lifetime-word-and-sealed-session)) | returning: board-qualified for the scoped images; supervised: host-qualified EL3 stop paths; resident: bounded hello-compute completion and watchdog reset qualified on port 3-3 | resident: matching RTC session, core-0 EL3 stop `0x0111/0x5000`, no retained fault or board failure, return to FEL and lost DRAM | resident `1794474070488494360-23d98e20` below; returning `1793948483319321125-4d7fb7af` and the [NPU](npu.md), [latency](latency.md) and [radio](radio.md) records; supervised `1793940886685882479-99c7d548` and `1793943016757588735-a94fc5b2`; `checks/el3-stop-trace.py`, `checks/os-lifetime-admission.py`, `checks/os-sealed-session.py`, `checks/board-lifetime-admission.py` |
| Application without a manifest ([design](../designs/application-manifest-removal.md#stage-1-an-application-without-a-manifest-builds-and-runs)) | board-qualified on port 3-3 | `apps/no-manifest` returns its 48-byte result with the default grant (any Cortex-A55 core, no worker cores); ten deadlines 100 ms apart, latest wake 32 µs late | `1796718735627560831-5f6246db` below; `checks/sunstone-app-abi.py`, `checks/qemu-os-boot.py` (`no-manifest-default`) |
| Session lifetime carried by the session ([design](../designs/application-manifest-removal.md#stage-2-the-session-carries-its-lifetime)) | removed: an OS session has no time bound, and the board runner's `--run-seconds` bounds a run ([os-image.md](../os-image.md#a-session-has-no-time-bound)); it was board-qualified on port 3-3 at 60 s and 97 s | One OS image admits sessions of different lifetimes (`lifetime_seconds` of the board prefix); the thermal table takes its rows from the ledger and the runner copies them from the address in its head; the watchdog marker carries no lifetime. `sunstone-a733-os-no-manifest` returned from both sessions with a complete 9-row thermal window, tables of 602 and 972 rows, and finish margins of 53.83 s and 90.83 s | `checks/os-lifetime-admission.py`, `checks/board-lifetime-admission.py`, `checks/qemu-os-boot.py` (`no-manifest-session-lifetime`); [board records](../evidence/application.jsonl) (`1796746444237575251-ff782790`, `1796746476759788062-88fd9d31`) |
| Harness facts carried by the session ([design](../designs/application-manifest-removal.md#stage-3-harness-facts-move-to-the-session)) | implemented and host-checked; board run pending on port 3-3 | The session header binds the image's build ID; the INPUTS, OUTPUTS and RUN extents carry input addresses, outputs and the result capacity (the run time and return reserve were later removed), which admission checks without the manifest. Admission allocates the result record in the ledger below 4 GiB and the image's fixed 104-byte record names it. The A55 hello-compute image has no manifest and returns the Adler-32 of an input the host placed | `checks/os-session-host.py`, `checks/session-build.py`, `checks/admission-preflight.py`, `checks/qemu-os-boot.py` (`hello-without-manifest`) |
| Manifest removed ([design](../designs/application-manifest-removal.md#stage-7-main-task-attributes-come-from-code-and-the-manifest-is-deleted)) | board-qualified on port 3-3 | No application has a manifest; hello-compute (Adler-32 of 1 MiB), queue-add (checksum 8840), the mimus recording (90 frames, reference text) and the joined NPU sequence (0 wrong bytes, joined job 10.5 µs) return their references | `1796824485477820728-1d10e1d7`, `1796824513149830006-41506b20`, `1796824541604912894-140eb597`, `1796824600270895971-a87f22a4` in [application.jsonl](../evidence/application.jsonl) |
| Memory taken while the application runs ([design](../designs/application-memory-layout.md#memory-requests-while-the-application-runs)) | board-qualified on port 3-3 | `ss_memory_acquire` zeroes, cleans and maps whole 2 MiB blocks of the ledger in the application's tables; `ss_memory_release` gives back only memory that call returned and no GPU address space maps. Uncached memory (`SS_MEMORY_UNCACHED`), which the CPU and the GPU may both write, is host-tested in QEMU only. `apps/memory-acquire` took and gave back 256 MiB and 1 GiB from a Cortex-A76 and a Cortex-A55 task: every take read zero and read back its pattern, acquire ran at 5.4 GB/s (the first 256 MiB at 1.9 GB/s), release took 20 to 33 µs | `1796764520102396469-ade1feb4` below; `checks/app-region.py`, `checks/qemu-os-boot.py` (`memory-acquire-release`, `memory-released-faults`, `memory-read-only-write-faults`) |
| Warm PCM-to-transcription time | open | target 0.05 times the audio duration | `application-recognition-time-target` (not run) |

## Open work

USB and radio failure-injection stages await reviewed USB launch admission
facts. An empty USB port cannot qualify started-xHCI retirement. Audio and headset
capture need physical accessories and return qualification. Storage has an
owner-held consistency record, but failure during a filesystem write remains
unqualified.

1. Run an NPU image that fails before its NPU service starts, to confirm on the board that the never-started stop report keeps the port usable.
2. Run the checks that need external inputs (H.264 capture, SAE); the full gate lists nine remaining checks.
3. Qualify GPU recovery and application recognition.
4. Recover GPU and NPU throughput under CPU streaming. Five workers streaming 6.5 GB/s cut the GPU job rate by 63% and the
   NPU relu rate by 54% (entry `1794707177945351013-cb244af9`). A sweep of streaming sets (entry
   `1794709286170370328-b5d81897`) shows that the loss grows with the number of concurrent CPU streams more than with the
   bytes they move: one A76 stream at 7.6 GB/s costs the NPU 29%, three A55 streams at 7.0 GB/s cost it 48%. The vendor
   sets no quality-of-service value for these masters. A 262,144-element add and a 360,448-byte relu lose more, 68-69% at the
   stage-1 set, and three interleaved areas on one core cost about the same as one at fewer bytes (entry
   `1794711666388475314-76dd9c8e`). An add with four elements per lane runs the GPU alone at 676 jobs/s, three times the one-element add
   (entry `1794714617637336813-d6d9ac0d`). The open levers are the CPU-side bandwidth limiter and per-master request counters ([design](../designs/concurrent-accel.md#stage-1c-larger-jobs-lose-more-under-cpu-streaming)).
5. Qualify returning accelerator execution; [NPU status](npu.md) lists the finite images that already pass.
6. Add broader application inputs, native audio input, autonomous card boot, fault recovery and concurrent thermal qualification.
7. Qualify continued resident supervision after application completion and autonomous card boot. The bounded hello-compute diagnostic passes over FEL with no USB0 grant; it intentionally stops renewal after successful completion. Ordinary resident builds continue supervision, with host evidence. USB0-granted FEL sessions still need ROM takeover admission and current rail readbacks ([entry contract and open work](../designs/resident-fel.md), [physical evidence](../evidence/application.jsonl)).
8. Qualify ledger-backed USB host memory with one empty-port board run after port 3-1 recovers. Host cases and linked images pass at device counts 24 and 127; the build setting `SUNSTONE_USB_HOST_DEVICES` defaults to 24. Controller backing is NC, HID parser state is cached, and OS images reserve no linked arena ([design and host evidence](../designs/ledger-nc.md)).
9. Size the USB serial slots (4 per port, `SS_USB_SERIAL_SLOTS` in `drivers/usb/host/serial.c`) from the session. Their transport-buffer loans already use NC ledger backing. The application gives the input event queue's depth to `ss_input_open` (a power of two), and the queue takes ledger storage from `os_usb_service_memory` in `apps/os/usb-service.c`.

## Evidence

Board results are records in `docs/evidence/application.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-application-20261101.md).

<!-- evidence-table:begin -->
29 records in `docs/evidence/application.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `application-host-gate-selection` | 2026-11-01 |  | `` | not-run | passed | os_variants_built 12 variants, core_checks 7 checks, indexed_checks_passed 84 checks, indexed_successes_links_full 74 checks, checks_resumed 9 checks, check_index_entries 790 entries, pure_host_checks 89 checks, remaining_external_input_checks 9 checks |
| `1793579984604886693-7d81d397` | 2026-11-02 | 3-1 | `5bd520a766cf` | failure-return | passed | run_total 170.794 s, secondaries_off 7, rail_return 2.09 s |
| `1793582514152160909-ecc5988b` | 2026-11-02 | 3-1 | `1c4c195b3dce` | failure-return | passed | run_total 171.159 s, secondaries_off 7 |
| `application-recognition-time-target` | 2026-11-02 |  | `` | not-run | inconclusive |  |
| `1793940886685882479-99c7d548` | 2026-11-06 | 3-1 | `ec96397e0cd1` | returned | passed | run_total 32.036 s, launch 14.61 s, npu_trigger_to_irq_p50 2907.9 us, npu_trigger_to_irq_max 2913.1 us, jobs 4, mismatches 0 |
| `1793943016757588735-a94fc5b2` | 2026-11-06 | 3-1 | `6d710e0fbc62` | returned | passed | run_total 35.077 s, launch 17.33 s, npu_trigger_to_irq_p50 2906.6 us, npu_trigger_to_irq_max 2915.5 us, jobs 4, mismatches 0 |
| `1793944293922210812-d6f96434` | 2026-11-06 | 3-1 | `d71fd555fb48` | host-error | passed | run_total 32.203 s, run_total 32.202 s, launch 14.694 s, npu_trigger_to_irq_p50 2906.3 us, npu_trigger_to_irq_max 2914.2 us, jobs 4, mismatches 0 |
| `1793948483319321125-4d7fb7af` | 2026-11-06 | 3-1 | `e44044de5574` | returned | passed | run_total 32.4 s, run_total 32.4 s, launch 14.78 s, npu_trigger_to_irq_p50 2906.5 us, npu_trigger_to_irq_max 2913.5 us, jobs 4, mismatches 0 |
| `1794468954726206112-8d88da24` | 2026-11-12 | 3-3 | `28155e9b4b9d` | watchdog-reset | failed | run_total 24.846 s, launch_stage 9.62776 s, rtc_stage 273, rtc_stop_value 24575, rtc_core 0, board_failure_core 1, wdt_mode_before 65, wdt_mode_after 0 |
| `1794474070488494360-23d98e20` | 2026-11-12 | 3-3 | `1b798ae0d45e` | watchdog-reset | passed | run_total 25.15 s, run_total 25.1497 s, launch_with_uploads 10.7867 s, rtc_stage 273, rtc_value 20480, rtc_core 0, rtc_fault 0, wdt_before 65, wdt_after 0 |
| `1794491155007317124-af2f5180` | 2026-11-12 | 3-3 | `65b3cb6fdde2` | failure-return | failed | run_total 134.437 s |
| `1794491353241460574-0a73bdb5` | 2026-11-12 | 3-3 | `00e11fb42d05` | returned | passed | run_total 135.03 s, compute 317.733 ms, compute_previous 317.766 ms, frames 512 frames |
| `1794494318186325693-458570f3` | 2026-11-12 | 3-3 | `f547b9c3fa72` | returned | passed | run_total 135.769 s, compute 318.174 ms, frames 512 frames |
| `1794502187341105927-1317448c` | 2026-11-12 | 3-3 | `19644ac31930` | returned | passed | run_total 137.225 s, compute 317.786 ms, frames 512 frames |
| `1796718735627560831-5f6246db` | 2026-12-08 | 3-3 | `53483d18565d` | returned | passed | run_total 17.95 s, deadlines 10, late_max 32 us, elapsed 1.00001e+06 us, finish_margin 53.96 s |
| `1796723554574355804-d773d2da` | 2026-12-08 | 3-3 | `0400a3ebf47e` | returned | passed | run_total 17.968 s, deadlines 10, late_max 32 us, elapsed 1.00001e+06 us, finish_margin 53.96 s, lifetime 60 s |
| `1796746444237575251-ff782790` | 2026-12-08 | 3-3 | `8a8c29269b69` | returned | passed | run_total 19.034 s, deadlines 10, late_max 8 us, elapsed 1.00001e+06 us, finish_margin 53.83 s, lifetime 60 s, thermal_rows 9, thermal_capacity 602 |
| `1796746476759788062-88fd9d31` | 2026-12-08 | 3-3 | `8a8c29269b69` | returned | passed | run_total 18.733 s, deadlines 10, late_max 8 us, elapsed 1.00001e+06 us, finish_margin 90.83 s, lifetime 97 s, thermal_rows 9, thermal_capacity 972 |
| `1796764520102396469-ade1feb4` | 2026-12-08 | 3-3 | `939bdc2dc1d1` | returned | passed | run_total 18.286 s, acquire_256m_a76 142.718 ms, acquire_1g_a76 198.235 ms, acquire_256m_a55 49.963 ms, acquire_1g_a55 200.153 ms, release_256m_a76 21.92 us, release_1g_a76 33.04 us, release_256m_a55 19.67 us, release_1g_a55 33.29 us |
| `1796770395348150736-41848b50` | 2026-12-08 | 3-3 | `7b9db8ecbff8` | returned | passed | run_total 18.237 s, acquire_256m_a76 50.037 ms, acquire_1g_a76 199.723 ms, acquire_256m_a55 49.995 ms, acquire_1g_a55 200.194 ms, release_1g_a76 33.5 us |
| `1796770423023818110-f825f920` | 2026-12-08 | 3-3 | `717eed651531` | returned | passed | run_total 18.008 s, checksum 8840, jobs 1 |
| `1796770453175294006-59d81c0f` | 2026-12-08 | 3-3 | `77ce8a05e4ac` | returned | passed | run_total 47.443 s, compute 96.312 ms, load 93.924 ms, heap_reserved_peak 103680 B |
| `1796798371288670311-aaf33074` | 2026-12-09 | 3-3 | `dcec5f8e0f32` | returned | passed | run_total 18.66 s, us_per_job_k64 5.557 us, refusals_k128 32739, joined_job 10.575 us, pair 12.251 us, first_joined 13.042 us |
| `1796824485477820728-1d10e1d7` | 2026-12-09 | 3-3 | `67cf0683b3bf` | returned | passed | run_total 19.614 s, input 1 MiB |
| `1796824513149830006-41506b20` | 2026-12-09 | 3-3 | `5df8725f6c70` | returned | passed | run_total 18.673 s, checksum 8840, jobs 1 |
| `1796824541604912894-140eb597` | 2026-12-09 | 3-3 | `326405a81043` | returned | passed | run_total 47.124 s, frames 90, compute 96.166 ms |
| `1796824600270895971-a87f22a4` | 2026-12-09 | 3-3 | `9b4a8a4a4dc4` | returned | passed | run_total 19.342 s, us_per_job_k64 5.561 us, refusals_k128 32797, joined_job 10.549 us, pair 12.256 us |
| `1796968758956013868-554ff81f` | 2026-12-11 | 3-3 | `b0104e2f8312` | returned | passed | run_total 23.45 s, a76_256m_zero 37.939 ms, a76_256m_clean 11.886 ms, a55_256m_zero 38.092 ms, a55_256m_clean 11.91 ms, a76_1g_zero 152.775 ms, a76_1g_clean 47.448 ms, a76_1g_acquire 200.261 ms, a55_1g_zero 152.76 ms, a55_1g_clean 47.431 ms, a55_1g_acquire 200.229 ms |
| `1796969176287688758-c0b8e15d` | 2026-12-11 | 3-3 | `1237b4d2780f` | returned | passed | run_total 23.476 s, a76_256m_zero 23.152 ms, a76_256m_acquire 23.179 ms, a55_256m_zero 23.269 ms, a55_256m_acquire 23.296 ms, a76_1g_zero 92.959 ms, a76_1g_acquire 93 ms, a55_1g_zero 93.07 ms, a55_1g_acquire 93.108 ms, clean 0 ms, a55_1g_acquire_rate 11.532 GB/s |
<!-- evidence-table:end -->
