# NPU

SunstoneOS runs application-supplied graphs on the A733 NPU through a
synchronous service or a resident queue. The native runtime owns model
admission, memory mappings, clock and SRAM transitions, IRQ 97 and fault
retirement. The [NPU implementation](../npu.md) describes both interfaces and
the host compiler and simulator dependencies.

**Implemented.** The synchronous API copies logical tensors and supports
local restart after CLOSE. The resident queue uses shared tensor buffers,
fences and FIFO backpressure. It supports run-time registration, tensor links,
joined submissions and internal clock gating. The resident queue's CLOSE is final
for the OS lifetime. Its idle clock gate and the synchronous service's local
stop both leave the NPU power domain and the shared 800 mV supply on.

**Host-checked.** [Service checks](../../checks/os-npu-service.py) cover
construction, declaration and graph admission, restart and thermal
cancellation with modeled device effects. [Queue and sequence checks](../../checks/npu-queue.c)
exercise joins across hardware fetch boundaries. The [application queue
fixture](../../checks/npu-app-queue.c) checks that submissions wait for the
producer to collect a joined handle. It also checks cache addresses and fence
ownership over 1,024 jobs sharing three of 145 handles. The [two-fetch ReLU
pair](../npu.md#prepare-the-two-fetch-relu-pair) uses the public ring and
one fence per submission. Host checks model its interrupts and outputs. [Memory checks](../../checks/npu-memory.py)
and [MMU checks](../../checks/npu-mmu.py) exercise buffer and translation
admission. [Idle checks](../../checks/npu-idle-queue.py) cover gating,
resume and retention. A resident job must reach full idle before its
deadline even when the interrupt arrives on time. The host model verifies
that a late idle fails the fence and retains the job. [Owner-event evidence](../evidence/npu-owner-events.jsonl)
covers notification waits and synchronous timeout. The [host worker
check](../../checks/event-npu.py) verifies that a failed cancellation
during MMU recovery reports the I/O error to the waiting caller. A missing
interrupt expires at the requested deadline. Both failures retain the
controller and a late interrupt produces no second reply.

## Capabilities

The following board results use finite returning images on ports 3-1 and 3-3.
The [paired graphics workload](gpu.md) alternated two speech tiles on CPU1.
All 30 resident jobs matched the full reference. Both Vulkan fences in
each pair completed before its NPU interrupt. The [owner event check](../designs/npu-owner-events.md)
covers deferred queue startup and bootstrap failure on the host.
The [warm speech corpus](mimus.md) used 9,858 jobs for 32 recordings.
Feature checksums matched on every recording. Five transcripts differed
from the CPU reference. Independent replay of the frozen quantized graphs
reproduced all five board transcripts and log-probability checksums.

The NPU starts at 852 MHz and 800 mV. Entry IDs refer to the
[board results](../evidence/npu.jsonl) below.

| Capability | Board-demonstrated scope |
| --- | --- |
| Startup, IRQ completion and local stop | 4.0 ms startup. ShuffleNetV2 gives matching output with 2.91 ms from doorbell to IRQ. The image closes the service, stops locally and returns to ROM. [Startup and IRQ measurements](../designs/npu-irq-completion.md) |
| Model and operator admission | Published ShuffleNetV2 and selected NN, SP, activation, transpose and shader graphs match reference outputs. Tests cover 15 single-operation graphs and two layer-normalization graphs. A separate test completes 200 jobs. The 184- and 276-frame attention layers execute in blocks of 92 rows at 4.83 and 8.00 ms per job. The tested flat gather width fails at 65,536 elements. [Command format and limits](../hardware/npu-command-formats.md#shader-operations-kind-1) |
| Synchronous recovery and restart | Injected descriptor and command address MMU faults recover in about 32 ms. Under eight-core CPU load, 20 local stop and restart cycles produce 40 exact ShuffleNetV2 and conv8 outputs. The run with a declared 520 KiB command budget and 1.5 s caller timeout uses single-fetch jobs, with a slowest call of 6.615 ms and a maximum CLOSE plus local stop of 101.125 µs. [Lifecycle](../designs/npu-lifecycle.md) · `1796954556489889631-9102f56e` |
| [Clock changes after local stop](../designs/npu-lifecycle.md#compare-npu-clocks-between-local-stops) | On port 3-1 the synchronous service restarted at 492 MHz and then at 852 MHz. Live readbacks confirmed both rates at 800 mV. The fixed-rate control and the switched run each matched 40 outputs under eight-core CPU load. |
| Resident queue | A ring with 31 resident slots and depth 64 shows backpressure. The ReLU sweep averages 5.45 µs per job (183,400 jobs/s), and the add sweep averages 10.4 µs per job. This depth belongs to the test configuration. The queue depth is bounded by the application's declared `in_flight` and available memory. [Resources](../designs/npu-resources.md) · `npu-status-runs-and-queue` |
| Graph supply and tensor links | An application registers 31 graphs in 12.5 ms with no graphs linked into the OS. A separate image loads 18 graphs from a runner input region and runs them in 22.75 ms per pass. Compatible resident tensors are linked at queue open. `1793935520100554658-94afd2bd` · [Model-pack evidence](../evidence/npu-resources.jsonl) |
| Joined submissions ([issue 15](https://github.com/pedapudi/sunstoneos/issues/15)) | Two linked ReLU graphs produce exact outputs through the public API with one fence per joined pair. A joined pair averages 10.365 µs, against 12.184 µs as two dependent jobs, and the first joined pair after gated idle takes 22.625 µs. This meets the public join milestone for one hardware fetch. The 524,280-byte limit is per fetch. [Joined sequences](../designs/npu-resources.md#joined-command-sequences) · `1796954447746298538-647795e8` |
| [Two-fetch ReLU pair](../npu.md#prepare-the-two-fetch-relu-pair) | On port 3-1 the 524,520-byte sequence crossed the fetch boundary under one fence. Both cleared outputs matched after gated idle and on replay. Three gates and resumes completed with a longest resume of 7 µs. The NPU stopped with no retained work. `1797897496365777912-fafaa229` |
| Resident queue idle clocks | At the 10 ms gate threshold, the idle test reports 34 gates and resumes, with none in 5 ms gaps. The longest ungate is 7 µs. First-job median latency is 16.67 µs after 20 ms idle and 6.88 µs after 5 ms. The joined-job image gates and resumes in each of three 20 ms gaps, with exact outputs. Energy savings and break-even idle time are unmeasured. [Power owner](../designs/npu-idle-power-owner.md) · `1796895505999593045-3607f364` · `1796896511913674791-f6838835` |
| Sustained ReLU with CPU and GPU load | The queue completed 4,814,631 jobs in one minute with at least 79,711 per observed interval. The application checked the final tensor of each phase and the runner verified retirement. This covers one small graph. [Record](../evidence/latency.jsonl) `1797899990885859274-de5a7821` |
| Concurrent work and failure return | Four NPU jobs match with eight CPU workers active and overlap confirmed for every job. A separate application failure with an open queue returns to ROM within the 3 s limit and reports the NPU stopped with no retained resources. `1793592717914134756-b95efca0` · `1794129852115418766-3f09a1ed` · [Failure return](../designs/failure-return.md) |

### Recognition

On port 3-1, the NPU-assisted Mimus image processes one 20.46 s recording with
512 encoder frames. It runs subsampling and all 16 encoder layers on the
NPU and keeps the front end and CTC head on the CPU. WAV parsing through
formatting takes 249.164 ms across 772 jobs, compared with 537.503 ms on
eight CPU workers. These intervals exclude model load, graph preparation
and runner transfer. Preparing 145 graphs takes 43.684 ms, including 2.053 ms
of native setup. The text, formatted text and feature checksum match the
CPU reference. The log-probability checksum matches the quantized host
simulator chain.

The queue walks ordered members of a DMA lease. The [host fixture](../../checks/npu-app-queue.c)
with 145 handles and 290 tensors reserves 28,864 bytes for tables, down
from 49,288 bytes. This calculation covers queue metadata only.
[Mimus records](../evidence/mimus.jsonl) `1797917407238779442-fcf738b1`
and `1797902540945539507-da3233bb` differ by 113 µs on the board. A
single pair cannot establish a speed change.
[CPU comparison](mimus.md)

The encoder-only image opens a 96-graph pack in 33.719 ms and runs 768 jobs
in 233.524 ms with every output CRC matching the reference. The workload
keeps up to two step jobs in flight, with one tensor link per layer.
`1796968809383531182-4974dfe6` · [Tiled execution](../designs/npu-tiled-execution.md)

Host simulator runs yield the CPU transcript at 90, 300, 512 and 1024 frames.
On 12 held-out utterances the simulator chain and CPU both produce 5.63%
word error rate (8 errors in 142 words). The board reproduced the 90- and
512-frame transcripts across 210 transcriptions with one model load.
The 1,024-frame clip used
2,568 NPU jobs with no reported saturation and 10,256,544 bytes of arena
space. Step copies occupied 274.745 ms of CPU time and can overlap NPU work. [Recognition status](mimus.md)

The [Swish and multiply pair](../npu.md#prepare-swish-and-multiplication-across-two-fetches)
spans two fetches. The intermediate and final tensors matched byte for byte
after idle and on replay. The joined path took 94.391 ms per round against
94.395 ms for the paired path. This establishes the dependency across the
boundary. The two rounds give no evidence of a throughput gain.
[Record](../evidence/npu.jsonl) `1797921040770381976-cdcac335`.

## Open work

1. Qualify a production graph split across the fetch boundary. Repeating
   identical operations leaves individual writes within a graph unobservable.
2. Qualify active-job timeout, missing IRQ, startup refusal and recovery
   under concurrent load. The synchronous service has a precise deadline
   wait. The resident queue has its own IRQ and busy-owner timeout checks.
   Repeat clock changes across local restarts and test thermal interruption.
   Reopening the resident queue would
   require lifecycle changes.
3. Measure shared SRAM access while the internal clocks are gated, fault
   recovery from gated idle, and the energy and idle duration at which
   gating pays back. The shared rail has no current readback through the
   PMIC provider. Use an external meter. Physical NPU domain OFF is
   unsupported because the ROM depends on shared SRAM. The physical-OFF
   diagnostic provides no return or retained first failure. Its frozen
   queue entry is `1793514996007883230-40e64d60`.
4. [Passive CPU cooling](power-thermal.md) allows NPU work to continue.
   Qualify thermal STOP, stale readings and sustained inference under load,
   then card-booted NPU use with an admitted graph pack. [Resident NPU](../designs/resident-npu.md)
5. Reduce the [quantized model differences](mimus.md#transcript-differences)
   and qualify paced NPU replay with the same model and reference checks.
   Qualify live input and representative concurrent radio or headset use
   when peripherals are available. The external compiler remains the graph
   generation dependency. [Compiler record](../npu-compiler.md)
6. Measure recognition latency with concurrent GPU and CPU memory traffic.
   The existing combined benchmark loses 54% of its ReLU job rate with
   five CPU workers streaming 6.5 GB/s. The tiled encoder copies inputs and
   outputs at each step, and graph handles have no per-job tensor rebinding.
   Step copies accounted for 59.2 ms of CPU time in the recorded 512-frame
   profiling run and overlapped NPU work. Measure their contribution to
   memory pressure before adding rebinding.
   [Concurrent benchmark](application.md) ·
   [Tile buffers](../designs/npu-tiled-execution.md) ·
   `1794505489803680032-17215a28`

## Evidence

Board results and their run conditions are in [npu.jsonl](../evidence/npu.jsonl).

<!-- evidence-table:begin -->
125 records in `docs/evidence/npu.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1793514996007883230-40e64d60` | 2026-11-01 | 3-3 | `5523f7c97f28` | no-return | failed | run_total 88.496 s |
| `1793558381244643310-6a29a71d` | 2026-11-01 | 3-3 | `dd826f5ff757` | returned | passed | run_total 110.813 s, matching_jobs 2, matching_completions 4 |
| `1793558909256910454-ab3a76b4` | 2026-11-01 | 3-3 | `8ede7a8341fa` | returned | passed | run_total 110.785 s, matching_jobs 3, matching_completions 4 |
| `1793559233825594424-693cc430` | 2026-11-01 | 3-3 | `a0dd10679c00` | returned | passed | run_total 110.751 s, matching_jobs 2, matching_completions 3 |
| `1793559627833816772-2003f2e7` | 2026-11-01 | 3-3 | `f9cc623ab7de` | returned | passed | run_total 110.927 s, matching_jobs 200, matching_completions 201 |
| `1793563838443635411-92c1fdae` | 2026-11-01 | 3-3 | `862114046425` | returned | passed | run_total 111.246 s, job_p50 463.88 us, job_p99 472.46 us, job_max 478.92 us, jobs_per_s 2029.97 jobs/s, task_cpu_per_job 491.16 us, submit_to_doorbell_p50 401.29 us, submit_to_doorbell_p99 410.38 us, submit_to_doorbell_max 411.92 us, submit_to_doorbell_mean 403.44 us, interrupt_completions 1002 count |
| `1793564135238449408-5dbdd6ad` | 2026-11-01 | 3-3 | `2a6411ba3fcc` | returned | passed | run_total 112.541 s, job_p50 10.25 us, job_p99 12.83 us, job_max 18.71 us, jobs_per_s 26925.3 jobs/s, task_cpu_per_job 34.19 us, submit_to_doorbell_p50 0.96 us, submit_to_doorbell_p99 0.96 us, submit_to_doorbell_max 2.67 us, submit_to_doorbell_mean 0.943 us, irq_elapsed_per_job 1.19 us, interrupt_completions 1002 count |
| `1793565141195481474-2e135a8c` | 2026-11-01 | 3-3 | `ae8dc27e6c16` | returned | passed | run_total 111.135 s, fifo_stages_per_s 45987.3 stages/s, fifo_task_cpu_per_stage 19.87 us, fifo_chain_interval 13.94 us, fifo_intermediate_events 1000 count, joined_stages_per_s 48166.7 stages/s, joined_task_cpu_per_stage 18.7 us, joined_chain_interval 12.02 us, joined_intermediate_events 0 count, hardware_jobs 4001 count, irqs 4002 count |
| `1793572859635159128-187e5901` | 2026-11-01 | 3-3 | `7f18c978f34c` | watchdog-reset | failed | run_total 51.235 s |
| `1793573593531771376-a5c808a4` | 2026-11-01 | 3-3 | `a2e66e80dd5c` | refused-before-launch | inconclusive | run_total 0.594 s |
| `1793576493129223154-47e61f61` | 2026-11-01 | 3-3 | `c8b67e0dd9e4` | returned | passed | run_total 133.524 s, workload 5.001 s, cores_verified 8 cores, npu_jobs 0 jobs |
| `1793576635217632637-5879361e` | 2026-11-01 | 3-3 | `e574d622a946` | watchdog-reset | failed | run_total 71.723 s |
| `1793581334418340064-a4b4d83e` | 2026-11-02 | 3-3 | `ea38709362f5` | result-mismatch | failed | run_total 77.417 s |
| `1793587317962103239-5bbfc48d` | 2026-11-02 | 3-3 | `5669db271593` | returned | passed | run_total 126.154 s, window_jobs_per_s 26653.6 jobs/s, window_latency_p50 10.125 µs, window_latency_p99 11.04 µs, window_latency_max 17.04 µs, charged_cpu_per_job 34.5 µs, cold_job_p50_9ms_gap 10.58 µs, cold_job_p50_100ms_gap 10.58 µs, matching_jobs 61231 jobs, deadline_margin_at_end 12.69 s |
| `1793592163786755757-7c8b2818` | 2026-11-02 | 3-3 | `c0fb7bbadc21` | watchdog-reset | failed | run_total 26.192 s, first_failure_line 257, open_reply_state 1 |
| `1793592717914134756-b95efca0` | 2026-11-02 | 3-3 | `24f8f0f6a0b5` | returned | passed | run_total 31.329 s, npu_jobs 4, npu_output_mismatches 0, overlap_mask 15, cpu_cores_acknowledged 8, npu_trigger_to_irq_p50 2904 us, npu_trigger_to_irq_max 2911.96 us |
| `1793595222816645677-be2320f0` | 2026-11-02 | 3-3 | `1417c8183b75` | returned | passed | run_total 24.292 s, jobs 61231, window_jobs_per_s 26964.4 jobs/s, window_latency_p99_ticks 251, window_latency_max_ticks 429, charged_cpu_per_job_ticks 816.693, gates 0, resumes 0, register_writes 0, resume_max_ticks 0, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595292307271613-0417379e` | 2026-11-02 | 3-3 | `b3e4795f525c` | returned | passed | run_total 23.857 s, jobs 61231, window_jobs_per_s 26964.9 jobs/s, window_latency_p99_ticks 259, window_latency_max_ticks 426, charged_cpu_per_job_ticks 816.792, gates 130, resumes 130, register_writes 780, resume_max_ticks 183, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595393793090144-178725b8` | 2026-11-02 | 3-3 | `4fd7815df3e0` | returned | passed | run_total 24.043 s, jobs 61231, window_jobs_per_s 27005.8 jobs/s, window_latency_p99_ticks 258, window_latency_max_ticks 403, charged_cpu_per_job_ticks 816.552, gates 0, resumes 0, register_writes 0, resume_max_ticks 0, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595461923184040-005689c1` | 2026-11-02 | 3-3 | `1417c8183b75` | returned | passed | run_total 24.102 s, jobs 61231, window_jobs_per_s 26962.4 jobs/s, window_latency_p99_ticks 256, window_latency_max_ticks 428, charged_cpu_per_job_ticks 816.586, gates 0, resumes 0, register_writes 0, resume_max_ticks 0, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595557085395502-ba052514` | 2026-11-02 | 3-3 | `b3e4795f525c` | returned | passed | run_total 24.02 s, jobs 61231, window_jobs_per_s 26965.4 jobs/s, window_latency_p99_ticks 252, window_latency_max_ticks 430, charged_cpu_per_job_ticks 816.488, gates 130, resumes 130, register_writes 780, resume_max_ticks 170, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595585257669811-c80ab9ea` | 2026-11-02 | 3-3 | `4fd7815df3e0` | returned | passed | run_total 24.095 s, jobs 61231, window_jobs_per_s 27011.6 jobs/s, window_latency_p99_ticks 251, window_latency_max_ticks 405, charged_cpu_per_job_ticks 816.401, gates 0, resumes 0, register_writes 0, resume_max_ticks 0, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595613409995497-5db5d0ff` | 2026-11-02 | 3-3 | `1417c8183b75` | returned | passed | run_total 25.411 s, jobs 61231, window_jobs_per_s 26963.9 jobs/s, window_latency_p99_ticks 255, window_latency_max_ticks 443, charged_cpu_per_job_ticks 816.599, gates 0, resumes 0, register_writes 0, resume_max_ticks 0, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595642848063892-cd5db0e8` | 2026-11-02 | 3-3 | `b3e4795f525c` | returned | passed | run_total 24.007 s, jobs 61231, window_jobs_per_s 26965.3 jobs/s, window_latency_p99_ticks 250, window_latency_max_ticks 428, charged_cpu_per_job_ticks 816.608, gates 130, resumes 130, register_writes 780, resume_max_ticks 175, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595670424088724-d888a853` | 2026-11-02 | 3-3 | `4fd7815df3e0` | returned | passed | run_total 24.022 s, jobs 61231, window_jobs_per_s 27003.2 jobs/s, window_latency_p99_ticks 309, window_latency_max_ticks 403, charged_cpu_per_job_ticks 816.336, gates 0, resumes 0, register_writes 0, resume_max_ticks 0, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595698599182458-0c1066a4` | 2026-11-02 | 3-3 | `1417c8183b75` | returned | passed | run_total 23.986 s, jobs 61231, window_jobs_per_s 26970.6 jobs/s, window_latency_p99_ticks 255, window_latency_max_ticks 428, charged_cpu_per_job_ticks 816.598, gates 0, resumes 0, register_writes 0, resume_max_ticks 0, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595726557173335-e009f1c3` | 2026-11-02 | 3-3 | `b3e4795f525c` | returned | passed | run_total 23.974 s, jobs 61231, window_jobs_per_s 26963.8 jobs/s, window_latency_p99_ticks 250, window_latency_max_ticks 428, charged_cpu_per_job_ticks 816.34, gates 130, resumes 130, register_writes 780, resume_max_ticks 165, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595754162008571-71c3a964` | 2026-11-02 | 3-3 | `4fd7815df3e0` | returned | passed | run_total 24.022 s, jobs 61231, window_jobs_per_s 27003.5 jobs/s, window_latency_p99_ticks 308, window_latency_max_ticks 407, charged_cpu_per_job_ticks 816.505, gates 0, resumes 0, register_writes 0, resume_max_ticks 0, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595781813556905-b8d31af9` | 2026-11-02 | 3-3 | `1417c8183b75` | returned | passed | run_total 24.072 s, jobs 61231, window_jobs_per_s 26961 jobs/s, window_latency_p99_ticks 259, window_latency_max_ticks 425, charged_cpu_per_job_ticks 817.111, gates 0, resumes 0, register_writes 0, resume_max_ticks 0, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595809517564687-116973a0` | 2026-11-02 | 3-3 | `b3e4795f525c` | returned | passed | run_total 24.111 s, jobs 61231, window_jobs_per_s 26966 jobs/s, window_latency_p99_ticks 255, window_latency_max_ticks 426, charged_cpu_per_job_ticks 816.489, gates 130, resumes 130, register_writes 780, resume_max_ticks 169, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595837683091653-202bf23e` | 2026-11-02 | 3-3 | `4fd7815df3e0` | returned | passed | run_total 23.97 s, jobs 61231, window_jobs_per_s 27004.3 jobs/s, window_latency_p99_ticks 323, window_latency_max_ticks 407, charged_cpu_per_job_ticks 816.311, gates 0, resumes 0, register_writes 0, resume_max_ticks 0, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595865267017264-80a35307` | 2026-11-02 | 3-3 | `1417c8183b75` | returned | passed | run_total 24.23 s, jobs 61231, window_jobs_per_s 26964.4 jobs/s, window_latency_p99_ticks 257, window_latency_max_ticks 432, charged_cpu_per_job_ticks 816.772, gates 0, resumes 0, register_writes 0, resume_max_ticks 0, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793595893101543391-d845400a` | 2026-11-02 | 3-3 | `b3e4795f525c` | returned | passed | run_total 24.01 s, jobs 61231, window_jobs_per_s 26967 jobs/s, window_latency_p99_ticks 294, window_latency_max_ticks 429, charged_cpu_per_job_ticks 816.553, gates 130, resumes 130, register_writes 780, resume_max_ticks 169, resume_limit_ticks 2400, value_deviation_cycles 0, deviation_mask 0 |
| `1793599212547775355-868652d5` | 2026-11-02 | 3-1 | `835daa9f532d` | result-mismatch | failed | run_total 23.118 s, graphs_listed 15, graphs_run 1, first_difference_byte 2, observed_byte 60, expected_byte 59, first_graph_us 998.8 |
| `1793599501583289076-4e5e8892` | 2026-11-02 | 3-1 | `83ef6b2a55fb` | result-mismatch | failed | run_total 22.181 s, graphs 8, graphs_matching 3, max_error_16bit 17 |
| `1793599785143842348-e58c3f38` | 2026-11-02 | 3-1 | `653e167425fb` | result-mismatch | passed | run_total 21.663 s, graphs 8, graphs_matching 8, differing_bytes 0, graph_us_min 984.3 us, graph_us_max 999.5 us |
| `1793599845892192862-30dc9323` | 2026-11-02 | 3-1 | `7a00716d1fd9` | returned | passed | run_total 21.941 s, graphs 7, graphs_matching 7, differing_bytes 0, graph_us_min 984.9 us, graph_us_max 999.2 us |
| `1793600480786110831-4d4877ee` | 2026-11-02 | 3-1 | `bd9603642b7c` | watchdog-reset | failed | run_total 18.745 s |
| `1793601039576662539-3cfb241d` | 2026-11-02 | 3-1 | `dbc06474fcbc` | watchdog-reset | inconclusive | run_total 18.69 s |
| `1793601982806302701-49b951b4` | 2026-11-02 | 3-1 | `69a7aa80419f` | returned | passed | run_total 21.817 s |
| `1793602347321241109-498efad0` | 2026-11-02 | 3-1 | `cfb505b770a8` | returned | passed | run_total 21.199 s |
| `1793605718512399089-e43229a0` | 2026-11-02 | 3-1 | `808f31915bb4` | returned | passed | run_total 65.724 s |
| `1793610943103960873-cbaaa9b6` | 2026-11-02 | 3-1 | `f6d56b1c7141` | host-error | failed | run_total 46.685 s |
| `1793615676480712051-ab430778` | 2026-11-02 | 3-1 | `f7dde3731608` | returned | passed | run_total 45.4 s, jobs_per_k 1000, us_per_job_k1_to_64 10.4 us, jobs_per_s 96300, refusals_k_le_64 0, pool_bytes_31_slots 6.29146e+06, bytes_per_slot 32768 |
| `1793615803497721940-6794c04f` | 2026-11-02 | 3-1 | `a26fd9e4dfc9` | host-error | inconclusive | run_total 112.832 s |
| `1793616163904565650-da3f264f` | 2026-11-02 | 3-3 | `9117aaf6a95f` | returned | passed | run_total 88.57 s, jobs_per_k 1000, us_per_job_k2_to_128 5.45 us, jobs_per_s 183400, refusals_k_le_64 0, refusals_k128 38255, linked_pair 11.4 us |
| `1793616402162300846-13133d4b` | 2026-11-02 | 3-1 | `2c64a0a714ea` | returned | passed | run_total 21.996 s |
| `1793616938769293285-42647824` | 2026-11-02 | 3-1 | `7d5acbff80f3` | returned | passed | run_total 24.225 s, jobs_per_k 1000, us_per_job_k2_to_128 5.45 us, jobs_per_s 183400, refusals_k_le_64 0, refusals_k128 38258 |
| `npu-status-admission-qualified` | 2026-11-02 |  | `` | returned | passed | fault_recovery 32 ms, cancel_poll 20 ms, slots 31 slots, ring_depth 64 jobs, pool_use_31_slots 6.29146e+06 bytes, registered_buffers 125 buffers |
| `npu-status-attention-step` | 2026-11-02 |  | `` | returned | passed | step_job 229.4 us, step_total 458.8 us |
| `npu-status-board-scope` | 2026-11-02 |  | `` | returned | passed |  |
| `npu-status-larger-catalogue-and-backlog` | 2026-11-02 |  | `` | returned | passed | graphs 18 graphs, pass_time 22.75 ms |
| `npu-status-long-attention-layers` | 2026-11-02 |  | `` | returned | passed | board_job_92_frames 1.26 ms, board_job_184_frames_92row_blocks 4.83 ms, board_job_276_frames_92row_blocks 8 ms, board_job_184_frames_whole 5.81 ms, board_job_276_frames_whole 35.6 ms, board_job_368_frames_92row_blocks 14.77 ms, board_job_460_frames 47.8 ms, board_job_512_frames 45.3 ms |
| `npu-status-runs-and-queue` | 2026-11-02 |  | `` | returned | passed | relu_us_per_job 5.45 us, relu_jobs_per_s 183400 jobs/s, add_us_per_job 10.4 us, add_jobs_per_s 96300 jobs/s, link_pair 11.4 us, k128_refusals_min 38255 refusals, k128_refusals_max 38258 refusals |
| `1793663674220336593-99dbc180` | 2026-11-03 | 3-3 | `ccdb5441a47c` | returned | failed | run_total 25.651 s, job_p50 753.3 µs, job_min 751.6 µs, job_p99 799.4 µs |
| `1793664173227863386-90f70e13` | 2026-11-03 | 3-1 | `1f77cd5adde1` | returned | passed | run_total 73.971 s, job_p50 495.8 µs, job_min 493.6 µs, job_p99 541.4 µs |
| `1793665169652521941-79f0d183` | 2026-11-03 | 3-1 | `61e58fa3364c` | returned | passed | run_total 212.859 s, job_p50 221.6 µs, job_min 219.8 µs, job_p99 239 µs |
| `1793665620604466101-a312e346` | 2026-11-03 | 3-1 | `2d66c899b0d0` | returned | failed | run_total 162.139 s, job_p50 391.2 µs, job_min 389.8 µs, job_p99 426 µs |
| `1793665824405367432-7def0e13` | 2026-11-03 | 3-1 | `7ecec187d2d3` | returned | passed | run_total 25.68 s, job_p50 906.6 µs, job_min 906 µs, job_p99 957.2 µs |
| `1793665932622614738-61ffecfb` | 2026-11-03 | 3-1 | `cb4aa17185c8` | returned | passed | run_total 25.819 s, job_p50 622.5 µs, job_min 621.6 µs, job_p99 670.8 µs |
| `1793666001596247189-bae5598b` | 2026-11-03 | 3-1 | `fe40a6d33a2e` | returned | passed | run_total 25.483 s, job_p50 871.4 µs, job_min 871 µs, job_p99 919.1 µs |
| `1793666062767994561-6a9d8cc7` | 2026-11-03 | 3-1 | `bc2a74a82f18` | returned | passed | run_total 25.14 s, job_p50 303.3 µs, job_min 303 µs, job_p99 340.3 µs |
| `1793666124325449583-48b4f19a` | 2026-11-03 | 3-1 | `70ea27030909` | returned | passed | run_total 24.342 s, job_p50 161.8 µs, job_min 161 µs, job_p99 192.2 µs |
| `1793666171093864199-12181392` | 2026-11-03 | 3-1 | `9e655c1dd344` | returned | failed | run_total 24.737 s, job_p50 303.3 µs, job_min 303 µs, job_p99 339.6 µs |
| `1793666202399765909-18a4fce7` | 2026-11-03 | 3-1 | `5107675f42fe` | returned | failed | run_total 26.92 s, job_p50 731 µs, job_min 728.1 µs, job_p99 780.3 µs |
| `1793666366906891069-9a72ca56` | 2026-11-03 | 3-1 | `0f45dff3d769` | returned | failed | run_total 228.74 s, job_p50 221.6 µs, job_min 221.2 µs, job_p99 256.6 µs |
| `1793667205533452916-4c9bfc05` | 2026-11-03 | 3-1 | `b9fe39fdaad4` | host-error | inconclusive | run_total 35.274 s |
| `1793667292474700968-bd255624` | 2026-11-03 | 3-1 | `b9fe39fdaad4` | returned | passed | run_total 257.257 s, job_p50 229.4 µs, job_min 227.8 µs, job_p99 264.5 µs |
| `1793719053555565452-4cbcbf1a` | 2026-11-03 | 3-1 | `d32f27cd975e` | result-mismatch | passed | run_total 32.097 s, flat_width 98048 elements, gather_bytes 196096 bytes, output_bytes_differing 37 bytes |
| `1793719090977603447-05602472` | 2026-11-03 | 3-1 | `086f59ba1ab3` | returned | passed | run_total 28.053 s, flat_width 37380 elements, gather_bytes 598080 bytes, output_bytes_differing 0 bytes |
| `1793719124804236417-18292fe6` | 2026-11-03 | 3-1 | `22dd89ef81bb` | returned | passed | run_total 27.164 s, flat_width 54656 elements, gather_bytes 437248 bytes, output_bytes_differing 0 bytes |
| `1793719227420443802-d3a3883b` | 2026-11-03 | 3-1 | `f7b7d9319c42` | result-mismatch | passed | run_total 26.675 s, flat_width 66458 elements, gather_bytes 531664 bytes, output_bytes_differing 54 bytes |
| `1793719329671640562-91b56adc` | 2026-11-03 | 3-1 | `0419095357aa` | returned | passed | run_total 26.278 s, flat_width 65400 elements, gather_bytes 523200 bytes, output_bytes_differing 0 bytes |
| `1793719431661400089-4f6a7d7e` | 2026-11-03 | 3-1 | `61ee14873aae` | returned | passed | run_total 27.385 s, flat_width 32640 elements, gather_bytes 522240 bytes, output_bytes_differing 0 bytes |
| `1793719534250914902-0b709b24` | 2026-11-03 | 3-1 | `6cc60b2a4044` | returned | passed | run_total 25.056 s, flat_width 32640 elements, gather_bytes 261120 bytes, output_bytes_differing 0 bytes |
| `1793720834073494547-a97df65a` | 2026-11-03 | 3-1 | `7b1cbb57fd41` | returned | passed | run_total 28.842 s, jobs 48 jobs, job_time 14582.9 µs, copy_time 24285.1 µs, total_time 49733.9 µs, output_bytes_differing 0 bytes |
| `1793935467247712577-0bdb29cf` | 2026-11-06 | 3-1 | `0023d8c953f9` | returned | passed | run_total 32.032 s, jobs 4 jobs, jobs_mismatched 0 jobs, job_p50 2906.75 µs, job_max 2915.4 µs, thermal_row_offset_max 0.94 ms |
| `1793935520100554658-94afd2bd` | 2026-11-06 | 3-1 | `10d71c38f5e9` | returned | passed | run_total 24.698 s, graphs_registered 31 graphs, registration_time 12.5 ms, refusals_k1_to_64 0 jobs, refusals_k128 32964 jobs, job_time 5.5 µs, linked_pair 13.5 µs, output_bytes_differing 0 bytes |
| `1793935572311306576-e41afabe` | 2026-11-06 | 3-1 | `6830414bb9fc` | returned | passed | run_total 94.305 s, jobs 768 jobs, jobs_with_wrong_output_crc 0 jobs, output_bytes_differing 0 bytes, total_time 656532 µs, job_time 233573 µs, output_and_convolution 146788 µs, open_time 81061.9 µs, prepare_time 83950 µs, pool_bytes 3.35544e+07 bytes, tensor_bytes 253952 bytes |
| `1793936685988479024-ab3ea6c2` | 2026-11-06 | 3-1 | `12b9653f0b20` | watchdog-reset | failed | run_total 107.647 s |
| `1793937305201698413-011e3447` | 2026-11-06 | 3-1 | `9a231c3ee7bd` | returned | passed | run_total 94.352 s, jobs 768 jobs, jobs_with_wrong_output_crc 0 jobs, output_bytes_differing 0 bytes, total_time 656412 µs, job_time 233562 µs, output_and_convolution 146850 µs, open_time 81090.3 µs, prepare_time 83862 µs, pool_bytes 3.35544e+07 bytes |
| `1793948790338851093-e0058393` | 2026-11-06 | 3-1 | `82e22b96a911` | returned | passed | run_total 94.452 s, run_total 94.45 s, jobs 768 jobs, jobs_with_wrong_output_crc 0 jobs, output_bytes_differing 0 bytes, total_time 656435 µs, job_time 233702 µs, output_and_convolution 146902 µs, open_time 81254.5 µs |
| `1794109002293798247-5e0cadb9` | 2026-11-08 | 3-1 | `6da554ecb90a` | returned | passed | run_total 94.542 s, jobs 768 jobs, total_time 294374 µs, job_time 233190 µs, copy_time 60267.6 µs, open_time 83339.9 µs, jobs_with_wrong_output_crc 0 jobs, links 16 links |
| `1794109672057250443-e8703c20` | 2026-11-08 | 3-1 | `9a2554ad3e38` | returned | passed | run_total 96.974 s, jobs 768 jobs, total_time 233449 µs, job_time 154010 µs, copy_time 62344.8 µs, open_time 99736.4 µs, jobs_with_wrong_output_crc 0 jobs, links 16 links, pool_bytes 3.77487e+07 bytes |
| `1794110118028576471-71b20fd2` | 2026-11-08 | 3-1 | `67530aeeefc8` | returned | passed | run_total 97.396 s, jobs 768 jobs, total_time 233960 µs, job_time 152633 µs, copy_time 63662.3 µs, polled_pass_total 233764 µs, checked_pass_total 237561 µs, blocked_fraction 0.652, wake_cost 1.5 µs, open_time 99994.7 µs, jobs_with_wrong_output_crc 0 jobs |
| `1794126613592469548-a5cce9e2` | 2026-11-08 | 3-1 | `666dbc1ce9bc` | returned | failed | run_total 129.854 s, frames 512 frames, compute_time 422661 µs, load_time 93709 µs, front_end_time 9243 µs, subsampling_time 161236 µs, layers_time 240148 µs, head_time 9342 µs, punctuation_time 1591 µs, npu_job_wait 153880 µs, cpu_copy_and_convert 64597 µs, position_tables_time 21301 µs, position_embedding_time 3096 µs, first_table_time 4455 µs, jobs 768 jobs, arena_peak 4.34949e+06 bytes |
| `1794129852115418766-3f09a1ed` | 2026-11-08 | 3-1 | `853038725a33` | failure-return | passed | run_total 129.637 s |
| `1794132080083764983-dd19316f` | 2026-11-08 | 3-1 | `361756975b05` | returned | passed | run_total 130.467 s, frames 512 frames, compute_time 422957 µs, load_time 93728 µs, front_end_time 9236 µs, subsampling_time 161441 µs, layers_time 240327 µs, head_time 9372 µs, punctuation_time 1481 µs, npu_job_wait 140152 µs, cpu_copy_and_convert 78120 µs, position_tables_time 21210 µs, position_embedding_time 3062 µs, first_table_time 4413 µs, jobs 768 jobs, arena_peak 4.34949e+06 bytes |
| `1794136537959456752-4e4b7609` | 2026-11-08 | 3-1 | `010c92a30e5e` | returned | passed | run_total 129.963 s, frames 512 frames, compute_time 422783 µs, load_time 93685 µs, front_end_time 9256 µs, subsampling_time 161304 µs, layers_time 240274 µs, head_time 9372 µs, punctuation_time 1481 µs, npu_job_wait 152644 µs, cpu_copy_and_convert 65981 µs, position_tables_time 21323 µs, position_embedding_time 3071 µs, first_table_time 4431 µs, jobs 768 jobs, arena_peak 4.34949e+06 bytes |
| `1794464613159170511-919b9552` | 2026-11-12 | 3-3 | `bc5baa2f99b9` | returned | passed | run_total 129.959 s, run_total 129.959 s, frames 512 frames, compute_time 422934 µs, load_time 93720 µs, layers_time 240318 µs, job_time 152788 µs, copy_time 65884 µs, tables_time 21182 µs |
| `1794468055689078837-d0e79d05` | 2026-11-12 | 3-3 | `2324cfb256b0` | returned | failed | run_total 133.138 s, frames 512 frames, compute_time 331291 µs, load_time 93705 µs, front_end_time 9249 µs, subsampling_hook_time 83 µs, subsampling_tiles_time 71514 µs, layers_time 310038 µs, head_time 9348 µs, punctuation_time 1474 µs, npu_job_wait 211829 µs, cpu_copy_and_convert 80649 µs, position_tables_time 50038 µs, position_wait 53 µs, jobs 772 jobs, saturated_codes 0 codes, counted_codes 1.76864e+07 codes, arena_peak 4.67709e+06 bytes |
| `1794477852737523960-414cf3cc` | 2026-11-12 | 3-3 | `8d7fc8266582` | returned | failed | run_total 134.954 s, frames 512 frames, compute_time 317766 µs, load_time 93685 µs, front_end_time 9220 µs, subsampling_hook_time 78 µs, subsampling_tiles_time 61986 µs, subsampling_jobs_time 58642 µs, subsampling_entry_jobs_time 3043 µs, layers_time 296531 µs, head_time 9359 µs, punctuation_time 1479 µs, npu_job_wait 204564 µs, cpu_copy_and_convert 74509 µs, copy_entry_outputs 4489 µs, copy_steps 60289 µs, position_tables_time 48972 µs, position_wait 55 µs, jobs 772 jobs, saturated_codes 0 codes, counted_codes 1.76864e+07 codes, arena_peak 4.67709e+06 bytes |
| `1794491788400711310-b14ea0fe` | 2026-11-12 | 3-3 | `747ac099601b` | returned | failed | run_total 134.593 s, frames 512 frames, compute_time 352522 µs, load_time 93686 µs, front_end_time 9250 µs, subsampling_hook_time 79 µs, subsampling_tiles_time 61986 µs, subsampling_jobs_time 58647 µs, subsampling_entry_jobs_time 3039 µs, layers_time 331211 µs, head_time 9396 µs, punctuation_time 1484 µs, npu_job_wait 243046 µs, cpu_copy_and_convert 71144 µs, copy_entry_outputs 4546 µs, copy_steps 56983 µs, position_tables_time 34733 µs, position_wait 49 µs, jobs 772 jobs, saturated_codes 0 codes, counted_codes 1.76864e+07 codes, arena_peak 4.67709e+06 bytes |
| `1794501877221324055-64875288` | 2026-11-12 | 3-3 | `f12d44d332ab` | returned | passed | run_total 135.141 s, frames 512 frames, compute_time 317667 µs, load_time 93691 µs, front_end_time 9242 µs, subsampling_hook_time 81 µs, subsampling_tiles_time 62026 µs, subsampling_jobs_time 58653 µs, subsampling_entry_jobs_time 3047 µs, layers_time 296391 µs, head_time 9372 µs, punctuation_time 1479 µs, npu_job_wait 206186 µs, cpu_copy_and_convert 72727 µs, copy_entry_outputs 4498 µs, copy_steps 58579 µs, position_tables_time 48807 µs, position_wait 47 µs, jobs 772 jobs, saturated_codes 0 codes, counted_codes 1.76864e+07 codes, arena_peak 4.67709e+06 bytes |
| `1794503978134939430-c6c37888` | 2026-11-12 | 3-3 | `45f12b20e357` | returned | passed | run_total 170.128 s, frames 512 frames, compute_time 308625 µs, load_time 93783 µs, front_end_time 9247 µs, subsampling_hook_time 80 µs, subsampling_tiles_time 62027 µs, subsampling_jobs_time 58688 µs, subsampling_entry_jobs_time 3039 µs, layers_time 287341 µs, head_time 9378 µs, punctuation_time 1481 µs, npu_job_wait 196245 µs, cpu_copy_and_convert 73020 µs, copy_entry_outputs 5069 µs, copy_steps 58820 µs, position_tables_time 48700 µs, position_wait 53 µs, jobs 772 jobs, saturated_codes 0 codes, counted_codes 1.76864e+07 codes, npu_prepare_time 116379 µs, npu_graph_bytes 2.71164e+07 bytes, npu_graphs 145 graphs |
| `1794505489803680032-17215a28` | 2026-11-12 | 3-3 | `a679a23affb9` | returned | passed | run_total 130.625 s, frames 512 frames, compute_time 308357 µs, load_time 93824 µs, layers_time 287097 µs, subsampling_tiles_time 61999 µs, npu_job_wait 195677 µs, cpu_copy_and_convert 73332 µs, copy_entry_outputs 5047 µs, copy_steps 59162 µs, jobs 772 jobs, saturated_codes 0 codes, counted_codes 1.76864e+07 codes, npu_prepare_time 83555 µs, npu_prepare_layout 39552 µs, npu_prepare_native 24423 µs, npu_graph_bytes 1.58775e+07 bytes, npu_graphs 145 graphs, npu_range 5.66231e+07 bytes, launch_stage 115.39 s |
| `1794506252076994875-247497f5` | 2026-11-12 | 3-3 | `a9e1c5345580` | watchdog-reset | failed | run_total 33.179 s |
| `1794506933827430720-5ffeeae8` | 2026-11-12 | 3-3 | `a735d49c4236` | returned | failed | run_total 32.181 s, entry_p50 768.5 us, step_p50 229.7 us, output_p50 219.8 us, convolution_p50 173.5 us, final_p50 320.4 us, subsampling_p50 14622.9 us, graph_mul_p50 10.8 us, graph_mul_pipelined 9.7 us, graph_sh_pad_p50 4.3 us, idle_wait_max 0.25 us |
| `1794507437019165469-02ac874c` | 2026-11-12 | 3-3 | `beee74a6d316` | returned | passed | run_total 22.442 s, step_q64_p50 229.9 us, step_q64_pipelined 228 us, step_q128_p50 581.7 us, step_q128_pipelined 580.1 us, step_total_q64_512 117.7 ms, step_total_q128_512 148.9 ms |
| `1794508867203238346-402089f4` | 2026-11-12 | 3-3 | `07b829dc9820` | returned | passed | run_total 58.737 s, sub_4k_p50 14647.8 us, sub_1m_p50 14603.5 us, sub_64k_p50 14602.8 us, add_4k_p50 1257 us, add_1m_p50 1258.7 us, sub_cycles_per_job 1.24396e+07, sub_idle_cycles_per_job 1803, add_read_counts 165949, add_write_counts 81920, sub_4k_read_counts 1.33559e+06, sub_1m_read_counts 1.31707e+06, sub_write_counts 624848 |
| `1794509651684078706-d1eaad0b` | 2026-11-12 | 3-3 | `dd16cabb2a80` | watchdog-reset | failed | run_total 29.826 s, run_total 29.826 s |
| `1794511367819209028-d215a2d7` | 2026-11-12 | 3-3 | `6537a4cfd911` | returned | failed | run_total 30.047 s, entry_p50 769.2 us, step_p50 231.9 us, subsampling_p50 14626.2 us, sub_shader_multiply 9359.6 us, sub_conv3x3 3598.9 us, sub_conv3x3_macs_per_cycle 931, sub_conv0 555.8 us, sub_conv_second 949.7 us, entry_shader_46 135.7 us, entry_shader_48 136.2 us, entry_estimated_ops 472.9 us, entry_unestimated_ops 293.5 us, step_shader_50 1.6 us |
| `1794512615335201916-41b66297` | 2026-11-12 | 3-3 | `4c6c1a6027f3` | returned | passed | run_total 130.341 s, frames 512 frames, compute_time 271491 µs, load_time 93912 µs, layers_time 250211 µs, subsampling_tiles_time 24906 µs, subsampling_jobs 21470 µs, npu_job_wait 158103 µs, cpu_copy_and_convert 74023 µs, jobs 772 jobs, saturated_codes 0 codes, counted_codes 1.76864e+07 codes, launch_stage 115.299 s |
| `1794522682691274524-5eac6fe7` | 2026-11-12 | 3-3 | `18f88be9346d` | returned | passed | run_total 132.223 s, frames 512 frames, compute_time 255330 µs, load_time 93928 µs, layers_time 234065 µs, subsampling_tiles_time 23923 µs, subsampling_jobs 21502 µs, npu_job_wait 142757 µs, cpu_copy_and_convert 73210 µs, position_tables_time 49596 µs, jobs 772 jobs, saturated_codes 0 codes, launch_stage 116.974 s |
| `1794590078179771720-1d80956f` | 2026-11-13 | 3-3 | `7fc2ed6397fc` | returned | passed | run_total 132.03 s, frames 512 frames, compute_time 251269 µs, front_end_time 6333 µs, front_end_frames 4871 µs, front_end_prep 621 µs, head_time 9730 µs, head_in_hook 9732 µs, layers_time 242275 µs, npu_job_wait 142497 µs, end_wait 19482 µs, cpu_copy_and_convert 73462 µs, jobs 772 jobs, saturated_codes 0 codes, arena_peak 5.75331e+06 bytes |
| `1796748626479685366-9c20a2eb` | 2026-12-08 | 3-3 | `11ca4509cd1d` | returned | passed | run_total 19.996 s, us_per_job_k2_to_128 5.47 us, refusals_k_le_64 0, refusals_k128 32979, linked_pair 13.1 us, cpu_l_mhz 1794 MHz |
| `1796748664211591031-22b42392` | 2026-12-08 | 3-3 | `77a8faa0f7b5` | returned | passed | run_total 18.71 s, joined_job 10.41 us, dependent_pair 12.17 us, first_joined_job 12.8 us, wrong_bytes 0, refusals_k128 32905, cpu_l_mhz 1794 MHz |
| `1796750409898487948-0df9bb0d` | 2026-12-08 | 3-3 | `06a9c5187b21` | returned | failed | run_total 32.789 s, gates 34, ungates 34, ungate_max 7 us, job_warm_p50 6.79 us, job_after_5ms_p50 7.13 us, job_after_20ms_p50 16.88 us, added_p50 9.75 us, npu_gated_minus_on -114 mC, npu_gated_minus_on_se 55 mC, cpul_gated_minus_on -159 mC, npu_minus_cpu_gated_minus_on 39 mC |
| `1796894955577284642-ee215492` | 2026-12-10 | 3-1 | `de25c0599393` | returned | passed | run_total 21.166 s, runs_matched 40, wrong_bytes 0, starts 20, stops 20, restart_plus_conv8_job 3.39 ms, restart_plus_shufflenet_job 6.95 ms, conv8_load_and_job 0.26 ms, shufflenet_load_and_job 4.68 ms, close_and_stop_max 102 us, cycles_total 153 ms |
| `1796895325701133853-24a2792a` | 2026-12-10 | 3-1 | `d1389bed426e` | returned | failed | run_total 20.009 s, joined_job 10.47 us, dependent_pair 12.23 us, first_joined_job 12.54 us, idle_gates 0, wrong_bytes 0, refusals_k128 32769, cpu_l_mhz 1794 MHz |
| `1796895505999593045-3607f364` | 2026-12-10 | 3-1 | `8cc009f2b62d` | returned | passed | run_total 33.574 s, idle_gates 34, idle_resumes 34, ungate_max 7 us, job_after_5ms_p50 6.88 us, job_after_20ms_p50 16.67 us, added_p50 9.79 us, cpu_l_mhz 1794 MHz |
| `1796895697788934564-053e849b` | 2026-12-10 | 3-1 | `aff19753c96f` | returned | failed | run_total 19.355 s, before_sweep_job 7.33 us, after_sweep_job 19.58 us, first_joined_job 22.96 us, joined_job 10.46 us, dependent_pair 12.24 us, idle_gates 2, idle_resumes 2, ungate_max 7 us, wrong_bytes 0, cpu_l_mhz 1794 MHz |
| `1796896511913674791-f6838835` | 2026-12-10 | 3-3 | `d355a78a147f` | returned | passed | run_total 20.434 s, idle_gates 3, idle_resumes 3, ungate_max 7 us, before_sweep_job 20.17 us, after_sweep_job 17.54 us, first_joined_job 23.38 us, joined_job 10.46 us, dependent_pair 12.24 us, wrong_bytes 0, cpu_l_mhz 1794 MHz |
| `1796954447746298538-647795e8` | 2026-12-11 | 3-3 | `9f974ed0079a` | returned | passed | run_total 24.262 s, joined_job 10.365 us, dependent_pair 12.184 us, first_joined_job 22.625 us, wrong_bytes 0 |
| `1796954556489889631-9102f56e` | 2026-12-11 | 3-3 | `e5e42c03eb46` | returned | passed | run_total 23.038 s, exact_outputs 40, wrong_bytes 0, starts 20, stops 20, slowest_run 6.615 ms, cycles 145.999 ms, close_and_stop_max 101.125 us |
| `1796968436310476225-9dc05267` | 2026-12-11 | 3-3 | `9212a6fada13` | returned | failed | run_total 66.179 s, queue_open 98.974 ms, jobs 768, wrong_job_crcs 756, final_wrong_bytes 152811 |
| `1796968528567667704-57e86205` | 2026-12-11 | 3-3 | `38b3d2ba3228` | returned | passed | run_total 82.339 s, compute 250.473 ms, native_setup 26.746 ms, decode 6.127 ms, prepare 85.469 ms, jobs 772, idle_resumes 2 |
| `1796968711412482714-9f4004cc` | 2026-12-11 | 3-3 | `ee4c7c190aa8` | returned | passed | run_total 66.897 s, queue_open 99.131 ms, timed_pass 233.374 ms, native_setup 12.693 ms, decode 6.181 ms, jobs 768, wrong_job_crcs 0 |
| `1796968809383531182-4974dfe6` | 2026-12-11 | 3-3 | `b87179799dac` | returned | passed | run_total 64.471 s, queue_open 33.719 ms, open_saved 65.412 ms, timed_pass 233.524 ms, native_setup 4.328 ms, decode 3.142 ms, jobs 768, wrong_job_crcs 0 |
| `1796968885579385349-5949127f` | 2026-12-11 | 3-3 | `7e0a9e6f96ae` | returned | passed | run_total 82.209 s, compute 250.701 ms, native_setup 7.36 ms, decode 3.117 ms, prepare 62.899 ms, jobs 772, idle_resumes 2, longest_resume 10 us |
| `1797897086865254850-1ed8e15c` | 2026-12-21 | 3-1 | `ef18508d35cd` | watchdog-reset | failed | run_total 27.724 s, producer_core 2, irq_core 1 |
| `1797897496365777912-fafaa229` | 2026-12-21 | 3-1 | `87d6130f5f6f` | returned | passed | run_total 29.138 s, producer_core 1, idle_gates 3, idle_resumes 3, idle_resume_max 7 us, wrong_first_output_bytes 0, wrong_output_bytes 0, first_joined_job 60907.3 us, joined_job 60926.1 us, dependent_pair 60883.7 us, retained 0 |
| `1797921040770381976-cdcac335` | 2026-12-21 | 3-1 | `edeb4038cf9d` | returned | passed | run_total 29.516 s, joined 94391.2 µs, pair 94395.3 µs, first 94399.1 µs, gates 3, resumes 3, max_resume 7 µs, intermediate_errors 0 bytes, final_errors 0 bytes |
| `1797969361635467658-68ec863e` | 2026-12-22 | 3-1 | `f645afb028ba` | returned | passed | run_total 21.174 s, starts 20, stops 20, matches 40, middle_live 852 MHz, final_live 852 MHz, run_close_sum 138.484 ms, command_2_wall 5017 µs, command_4_wall 5016 µs, middle_conv8_load_median 254.271 µs, middle_conv8_restart_median 3090.79 µs, middle_shufflenet_load_median 4514.02 µs, middle_shufflenet_restart_median 6522.23 µs, final_conv8_load_median 254.625 µs, final_conv8_restart_median 3086.75 µs, final_shufflenet_load_median 4506.33 µs, final_shufflenet_restart_median 6527 µs |
| `1797969411794069859-7a1f7c57` | 2026-12-22 | 3-1 | `f645afb028ba` | returned | passed | run_total 21.293 s, starts 20, stops 20, matches 40, middle_live 492 MHz, final_live 852 MHz, run_close_sum 144.653 ms, command_2_wall 6016 µs, command_4_wall 6015 µs, middle_conv8_load_median 253.479 µs, middle_conv8_restart_median 3086.88 µs, middle_shufflenet_load_median 5286.85 µs, middle_shufflenet_restart_median 7302.12 µs, final_conv8_load_median 254.083 µs, final_conv8_restart_median 3088.5 µs, final_shufflenet_load_median 4505.12 µs, final_shufflenet_restart_median 6528.38 µs |
<!-- evidence-table:end -->
