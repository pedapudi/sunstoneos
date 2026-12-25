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
