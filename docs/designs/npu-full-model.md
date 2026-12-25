# ShuffleNetV2 NPU timing model and fixed job cost

**Status.** Board-measured on port 3-3 at 492 MHz and 852 MHz (800 mV) using the published ShuffleNetV2 graph, giving doorbell-to-interrupt times of 3.69 ms and 2.91 ms ([npu-full-model.jsonl](../evidence/npu-full-model.jsonl)). The finite single-core measurement image (`apps/npu-finite`) and standalone convolution backend (`drivers/npu/npu_convolution.c`) used for this study have since been retired. The overhead reductions this analysis motivated are documented in [npu-job-overhead.md](npu-job-overhead.md), and current board NPU execution uses the OS service and resident queue ([status/npu.md](../status/npu.md)).

## Model and timing phases

The measured graph is catalogue entry `shufflenet-v2-published` in [tools/npu-models.json](../../tools/npu-models.json), a 964,224-byte compiled Network Binary Graph (NBG) containing 125 neural-network operations, a 150,528-byte UINT8 input and a 2-byte UINT8 output `[0, 255]` ([npu-complete-nn.md](../npu-complete-nn.md)). Its compiled command stream emits one completion event after all 125 operations, so each hardware interrupt times the complete graph instead of individual layers.

In the pre-optimization measurement build, timestamps from the 24 MHz system counter (`CNTPCT_EL0`) and NPU cycle counters ([npu-irq-completion.md](npu-irq-completion.md)) split each job into five sequential phases.

| Phase | Start | End | Work performed in baseline build |
| --- | --- | --- | --- |
| Submit | Client SUBMIT | Publication entry | Clear 1,093,632-byte working pool, copy 150,528-byte input, queue handoff |
| Publish | Publication entry | Counter start | SHA-256 hash of coefficients, descriptors and commands, plus 19,442 cache-line clean/invalidates (removed in [npu-job-overhead.md](npu-job-overhead.md)) |
| Pre-trigger | Counter start | Doorbell write (`+0x3A4`) | Seven NPU register accesses and memory barriers |
| NPU | Doorbell write | Interrupt delivery | Hardware execution of all 125 operations plus interrupt latency |
| Completion | Interrupt delivery | Completion record | Worker wake and six NPU register reads |

## Two-frequency job time model

A job's hardware execution time at NPU clock frequency $f$ is modeled as

$$T(f) = \frac{C}{f} + M$$

where $C$ is the clock-bound work in NPU cycles and $M$ is the clock-independent memory and control latency in seconds. Measuring the same graph at 492 MHz and 852 MHz determines both parameters directly.

$$C = \frac{T_{492} - T_{852}}{\frac{1}{492\text{ MHz}} - \frac{1}{852\text{ MHz}}}, \qquad M = T_{492} - \frac{C}{492\text{ MHz}}$$

- **One-operation convolution.** Gives $C \approx 0$ and $M \approx 4.3\text{ }\mu\text{s}$, showing that a tiny graph is wholly bound by DRAM round-trip latency.
- **Published ShuffleNetV2.** Gives $C \approx 902{,}000$ cycles and $M \approx 1.85\text{ ms}$ (`npu-full-model-shufflenet-prediction`). The 1.85 ms clock-independent term exceeds the 0.8 ms predicted from 0.9 MB of DRAM traffic and per-operation overhead. Decoding the 125 neural descriptors accounts for roughly 0.59 billion multiply-accumulate operations (four times nominal ShuffleNetV2's 146 million) because this compiled binary runs the first convolution at $224 \times 224$ before subsampling and the final $1 \times 1$ convolution at $14 \times 14$.

## Baseline fixed cost of a one-operation job

Four one-operation convolution jobs in the pre-optimization build took 22.7 to 23.9 µs from publication to interrupt at both clocks (`npu-full-model-fixed-job-cost`).

- **Per-register access (~1.6 µs).** Inferred from the 5.0 µs average gap between cycle-counter and system-counter windows spanning three register reads and one clock read. Each baseline access combined the bus read or write, an address-translation check (`AT` plus `PAR_EL1` decode) and surrounding `DSB SY` barriers.
- **Publication to doorbell (~11 µs).** Seven register accesses (three configuration reads, idle read, event read, `+0x654` address write and `+0x3A4` doorbell write) with two `DSB SY` barriers.
- **NPU execution (4.0 to 4.4 µs).** Constant at 492 MHz and 852 MHz, bounded by DRAM latency for command, descriptor, weight, input and output transfers.
- **Unattributed delivery margin (~8 µs).** Interrupt propagation, exception entry and any NPU startup or tail cycles counted as idle.
- **Interrupt to completion record (~16 µs).** Six register reads (~10 µs) plus worker wake, interrupt controller masking and clock reads (~6 µs).

[npu-job-overhead.md](npu-job-overhead.md) removes the per-access translation checks, redundant barriers, per-job SHA-256 hashing and extra register reads. The 4.3 µs DRAM latency floor does not scale with NPU frequency.

## Limits

- **Saturated output.** The ShuffleNetV2 output `[0, 255]` sits at both UINT8 clamp limits. Matching those two bytes confirms byte-identical execution of this binary without proving general classification accuracy. Comparing an unsaturated intermediate tensor from DRAM against the SDK simulator's `vpm_run --layer_dump` remains open.
- **Inferred register latency.** The 1.6 µs per-access figure is derived from counter window differences and does not separate bus latency from translation and barrier overhead.
