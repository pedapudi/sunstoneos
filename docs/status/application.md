# Applications and development execution

**Status: implemented.** The FreeRTOS application kit links one trusted EL1
application into the A733 OS image. The init hook configures the main task and
its supervision window. The main task starts when volume startup settles.
Device services start on demand and the application reads inputs from FAT32.
[Application guide](../application-guide.md)

The application reports progress to the watchdog supervisor and publishes its
result with `ss_finish`. The bench runner waits over USB0, requests `halt`,
reads the result and diagnostics from halted RAM, and requests `reboot usb`.
The reset returns to FEL and loses DRAM. A board failure such as `ss_fail` leaves
the first failure in retained RTC breadcrumbs and ends at the watchdog.
[Current stop and failure contract](../designs/failure-return.md)

**Host-checked scope.** The application ABI checks cover image composition and
entry points. The QEMU OS checks cover startup, heap and task behavior, and
the exception path. Owner-specific checks cover bounded halt and retirement.
These checks exercise different contracts from the physical launch, transport
and recovery sequence.
[ABI checks](../../checks/sunstone-app-abi.py) ·
[QEMU checks](../../checks/qemu-os-boot.py) ·
[Owner audit](../designs/failure-return-audit.md)

## Capabilities

| Capability | Board evidence and limit |
| --- | --- |
| Application without a manifest | On port 3-3, the default-placement test published 48 bytes after ten deadlines 100 ms apart. The maximum measured lateness was 32 µs. Separate frozen images returned the 1 MiB hello-compute checksum, a GPU add with checksum 8840, the 90-frame CPU recognizer reference and a joined NPU result with zero wrong bytes. See entries `1796718735627560831-5f6246db` and `1796824485477820728-1d10e1d7` through `1796824600270895971-a87f22a4`. [Records](../evidence/application.jsonl) |
| CPU recognition and replay | Six fresh paced replay runs of image `d789333c6090` on port 3-1 matched the recording and collected thermal samples. Separate corpus images preserved all 32 CPU text references at about 0.028× real time in aggregate. The default-pin control for that series recognized a 29.84-second clip in 990.664 ms. The 90-frame image `326405a81043` returned exact output on port 3-3 with 96.166 ms of compute. [Paced runs](../evidence/mimus.jsonl) · [Corpus scope](mimus-cpu.md) · [Application records](../evidence/application.jsonl) |
| Allocation from the memory ledger | Port 3-3's December 11 CPU-only allocation diagnostic acquired and returned 256 MiB and 1 GiB extents from callers with A55 and A76 affinities. Its 1 GiB acquisitions took 93.0–93.1 ms with zero cache-clean time. The run used image `1237b4d2780f`. The current allocator zeroes on the calling task's core and ordinarily leaves the released address in the kernel's identity map. [Records](../evidence/application.jsonl) · [Allocator](../../apps/os/large.c) |
| Accelerator recognition | The 512-frame NPU case preserved formatted text and feature checksums and measured 250.7 ms against 599.4 ms of CPU compute for its input. The measured GPU recognition case preserved exact output and took 327.476 ms against 135.474 ms on the CPU. These are workload-specific measurements. [NPU scope](npu.md) · [GPU scope](gpu.md) |
| Concurrent CPU, GPU and NPU | On 3-1 the [small sweep](../designs/concurrent-accel.md#sustained-progress) verified 60 intervals of progress, phase-final outputs, five fresh thermal channels and retirement. Five streams reduced GPU and NPU rates by 51% and 52% against a one-second control. These are small vector-add and ReLU jobs. [Record](../evidence/latency.jsonl) `1797899990885859274-de5a7821` |
| Failure after useful work | Three November frozen images on port 3-3 returned to FEL without a watchdog reset under the warm-return implementation. The images cover GPU failure after two completed jobs, a recognition failure with the NPU queue open, and a failure after a verified 512 MiB read. These records establish owner retirement in those images. The current USB0 halt/read/reboot sequence has a different host and reset contract. [Warm-return records](../evidence/failure-return.jsonl) · [Current contract](../designs/failure-return.md) |
| Card startup and management | Port 3-3 has a scoped autonomous slot boot with a published result and a separate remembered-network SSH run with a DHCP lease at 2.968 s from reset. The Wi-Fi startup measurement is for image `6eb4b70cc997` and its configured access point. [Card startup](storage.md) · [Wi-Fi timeline](../evidence/radio.jsonl) · [SSH functions](ssh.md) |

## Open work

1. Qualify the current image's full bench sequence with a small result, a
   separate injected application failure and a started device through halt.
   Record the result read, first failure, owner retirement and return to FEL
   for the relevant cases. Use the existing [hello-compute](../../apps/hello-compute/main.c)
   and [failure controls](../designs/failure-return.md).
2. Measure control-task wake latency and completion deadlines with actual
   sensor I/O, concurrent inference and management traffic. Keep allocations
   outside the control loop, measure bounded queue backpressure and include
   startup, disconnect and stop. Finite timing and empty-port results alone
   cover narrower conditions. [Scheduler scope](scheduler.md) · [USB scope](usb.md)
3. Run live audio capture through the same recognition pipeline and qualify
   end-to-end latency, sustained operation, accelerator restart and concurrent
   thermal behavior. Separate volume/model load, input collection, compute and
   output publication. The recorded CPU corpus establishes compute parity and
   throughput for its images. Live microphone and headset qualification require
   the peripherals and admitted capture paths. [Audio scope](audio.md)
4. Match the memory API to actual CPU mapping semantics. For CPU-only read
   requests the allocator keeps the shared mapping writable, and release usually
   leaves the identity mapping in place. Either give those flags enforceable
   semantics or narrow the public contract to the GPU protection it implements.
   Remove `ss_large_attach` after the diagnostic drops its redundant call.
   Creation already tags application tasks, and retagging an OS task can make
   the stop suspend it as if it belonged to the application.
   [Memory implementation](../../apps/os/large.c) · [Task tagging](../../include/os_space.h)

## Evidence

Board results are records in `docs/evidence/application.jsonl`; add one with `tools/evidence.py add`.

<!-- evidence-table:begin -->
30 records in `docs/evidence/application.jsonl`; run `tools/evidence.py sync` to regenerate this table.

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
| `1798061906359970491-77be8d53` | 2026-12-23 | 3-3 | `25447e292c29` | returned | passed | run_total 15.786 s, slot_payload 1.05062e+06 B, bss 785296 B, input 1.04858e+06 B |
<!-- evidence-table:end -->
