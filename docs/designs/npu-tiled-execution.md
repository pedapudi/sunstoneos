# Length-independent NPU execution with tile graphs

**Status.** Tiled encoder graphs and end-to-end NPU-assisted recognition run on the board through the resident copy-per-job queue ([status/npu.md](../status/npu.md), [status/mimus.md](../status/mimus.md)). The per-job tensor rebinding API in Section 5 is **proposed and not implemented**.

This design explains how a fixed-shape NPU executes variable-length sequence models, using the 16-layer conformer encoder of the external mimus speech recognizer (176 channels, 4 attention heads of 44 channels, 704-wide feed-forward layers and depthwise convolution kernel width 31) as its concrete workload. Model-specific graph builders live in the mimus repository. Design evidence records are in [npu-tiled-execution.jsonl](../evidence/npu-tiled-execution.jsonl).

## 1. Why variable-length models use fixed tiles

Every compiled Network Binary Graph (NBG) fixes its tensor dimensions at compile time. Supporting arbitrary audio segment lengths (up to 20 s, or about 500 encoder frames at 40 ms per frame) by compiling separate full-length graphs fails for three reasons.

- **Weight duplication.** Each full-length graph set duplicates all model weights in the NPU pool (roughly 60 MB at 276 frames and 84 MB at 368 frames).
- **Quadratic memory growth.** Full self-attention score tensors grow as $O(T^2)$ with frame count $T$ and spill out of the 512 KiB on-chip VIP SRAM into DRAM.
- **16-bit shader shape limit.** The hardware shader clamps tensor width and height to 16 bits, so any flat shader tensor of 65,536 elements or more fails ([npu-command-formats.md](../hardware/npu-command-formats.md#shader-operations-kind-1)).

Tiling compiles one fixed set of graphs for a tile of $N$ frames and executes them repeatedly across $n = \lceil T / N \rceil$ tiles. Every weight resides in the NPU pool once regardless of $T$, and only the application's activation buffers grow with input length (roughly 1 MB at 500 frames).

## 2. Conformer layer decomposition

Each conformer layer applies feed-forward 1, relative-position self-attention, a depthwise convolution module, feed-forward 2 and final layer normalization. Every stage except self-attention and the depthwise convolution acts independently on each frame.

| Graph | Per-job inputs | Per-job outputs | Weights stored |
| --- | --- | --- | --- |
| Entry (fused tail of layer $L - 1$ and head of layer $L$) | Tile window `g` of $N + 30$ frames (depthwise halo), tile `x2` of $N$ frames | Tile `x1` (after feed-forward 1), `q+u`, `q+v`, `k`, `v` ($4 \times N \times 44$ each) | Depthwise kernel, pointwise 2, feed-forward 2 and final norm of layer $L - 1$, plus feed-forward 1, layer norm and projections of layer $L$ |
| Attention step | `q+u` and `q+v` for query tile $i$, `k` and `v` for key tile $j$, positional slice ($4 \times 44 \times (2N - 1)$), key mask ($N$), carried state `o`, `m`, `l` | Updated `o`, `m`, `l` | None |
| Output (per-frame) | Attention result `o` tile, residual `x1` tile | Tile `x2` (after output projection), tile `g` (pointwise 1 and gate) | Output projection, layer norm and pointwise 1 |

A depthwise convolution of kernel width 31 requires 15 neighboring frames on each side. The application stores `g` in a single buffer of $T + 30$ frames with 15 zero-padded frames at each end, and each entry job reads the $(N + 30)$-frame window starting at offset $t \cdot N$. Because halo frames come from neighboring tiles, tile boundaries remain numerically exact. Subsampling (two stride-2 convolutions) tiles with an analogous receptive-field halo.

## 3. Tiled relative-position self-attention

Attention processes query tile $i$ against key tile $j$ using an online running softmax per query row (as in FlashAttention). For each head, let $s = (q + u) k^\top + (q + v) p$ be the scaled score matrix ($1 / \sqrt{44}$) with key padding masks added, and let $(o, m, l)$ be the carried normalized output, running row maximum and running exponential sum. Each key tile updates them as follows.

```text
m' = max(m, rowmax(s))
l' = l * exp(m - m') + rowsum(exp(s - m'))
o' = (o * l * exp(m - m') + exp(s - m') * v) / l'
```

Keeping $o$ normalized bounds its magnitude to the range of $v$, which preserves precision in 16-bit dynamic fixed point. The first key tile starts from $m = -\text{large}$, $l = 0$ and $o = 0$. After all $n$ key tiles finish, $o$ holds the exact attention output for query tile $i$.

- **Shared graph across all tile pairs.** Relative offsets $d = \text{query\_pos} - \text{key\_pos}$ for tile pair $(i, j)$ span $(i - j)N - (N - 1)$ through $(i - j)N + (N - 1)$, a contiguous slice of $2N - 1$ columns from the layer's precomputed positional table starting at $C_0 - ((i - j)N + N - 1)$ (where $C_0$ is offset zero). Inside the step graph, row $a$ and column $b$ always index $N - 1 - a + b$, so one compiled graph handles every $(i, j)$ pair. At $T = 500$, the 16 positional tables occupy 5.6 MB total.
- **Padding and 16-bit bounds.** The key mask adds a large negative bias to padded columns in the final key tile, and padded query rows beyond $T$ are discarded. Flattening the positional gather input gives $N(2N - 1)$ elements per head (32,640 at $N = 128$, staying below 65,536 up to $N = 180$).
- **On-NPU state merge.** Computing the update inside the step graph allows consecutive steps for query tile $i$ to chain through queue tensor links without CPU intervention. A fallback CPU merge of block-local $(o, m, l)$ costs roughly 4% of NPU time if 16-bit rescaling ever loses accuracy.

## 4. Schedule, quantization and per-layer constants

Each layer runs $n$ independent entry jobs, $n$ independent chains of $n$ sequential attention steps and $n$ output jobs, totaling $2n + n^2$ jobs per layer.

```text
for tile t in 0..n-1:        entry(t)
for tile i in 0..n-1:
    for tile j in 0..n-1:    step(i, j)  after step(i, j - 1)
for tile t in 0..n-1:        output(t)   after step(i, n - 1)
```

All tensors use 16-bit dynamic fixed point with static per-tensor scales. Per-frame graphs calibrate across frames from diverse utterances. Because attention score ranges vary sharply across layers (near zero in early layers versus $-515$ to $+661$ in the final layer), each layer declares its own padding mask value and initial running maximum in a host-checked manifest guaranteeing that every masked key lies at least 25 below the smallest valid row maximum (`npu-tiled-execution-layer-constants`). The step packs `q+u` and `q+v` into one 8-head tensor. Compiler, simulator and board hardware all preserve negative row maxima ([npu-command-formats.md](../hardware/npu-command-formats.md#maximum-of-negative-values)).

## 5. Implemented execution and proposed tensor rebinding

**Implemented today.** The resident queue (`include/sunstone_npu_queue.h`) binds fixed tensor buffers to each registered graph handle at open. Applications write tile data via `ss_npu_queue_tensor`, mark CPU writes with `ss_npu_queue_dirty`, pass inter-graph state without CPU copies via `ss_npu_queue_open_linked` and read outputs after acquiring the handle. The loader admits graphs whose output tensor is also read as an intermediate by later operations (such as the entry graph's residual stream). A full encoder pack requires at least a 24 MiB NPU pool to accommodate the subsampling graphs.

On port 3-1, the 96-graph encoder-only pack opened in 33.719 ms and ran 768 jobs in 233.524 ms with every output CRC matching the simulator (`1796968809383531182-4974dfe6`). Full NPU-assisted Mimus recognition (145 double-buffered graphs) processed 512 frames in 249.164 ms across 772 jobs (`1797917407238779442-fcf738b1`), 1,024 frames in 737.111 ms across 2,568 jobs (`1797922275709117299-090b2107`) and 32 warm recordings in 3,417.007 ms (`1797957574363338335-91fe3ed6`), with 5 of 32 transcripts differing from CPU recognition ([status/mimus.md](../status/mimus.md)).

**Proposed, not implemented.** Every tile job currently copies its tile into and out of fixed handle buffers. Adding per-job tensor rebinding would let one handle operate directly on windows of an application-registered region without copying.

```c
int ss_npu_queue_register_set(struct ss_npu_queue *, const unsigned *prepared_entries,
                              size_t count, ss_npu_handle *out);
int ss_npu_queue_region(struct ss_npu_queue *, void *data, size_t bytes,
                        enum ss_npu_access, ss_npu_region *out);
struct ss_npu_binding { ss_npu_region region; uint32_t offset; };
struct ss_npu_job {
    ss_npu_handle handle;
    struct ss_npu_binding in[SS_NPU_QUEUE_MAX_TENSORS], out[SS_NPU_QUEUE_MAX_TENSORS];
    struct ss_npu_fence after;
};
int ss_npu_queue_submit_jobs(struct ss_npu_queue *, const struct ss_npu_job *,
                             size_t count, struct ss_npu_fence *last);
```

Under this proposal, the EL1 service validates each job before rewriting any address word. The region must belong to the queue with matching read or write access, `offset + tensor_bytes` must stay in bounds without 64-bit overflow, `offset` must preserve 64-byte alignment, and no output window may overlap another in-flight output window. Rewrites update only patch offsets recorded at admission, occur only when no prior job on that handle is queued or running, and clean modified cache lines before ringing the doorbell. Hardware MMU page tables still confine accesses to registered regions if software errs. Planned negative checks are listed in `npu-tiled-execution-rebinding-tests`.

## 6. Cost model and measured figures

With tile width $N = 128$, per-job handshake overhead (25 µs) stays at or below 3% of job time, score and positional tensors fit VIP SRAM and the 16-bit shader limit, and padding waste averages 64 frames. Splitting each 128-row attention step into two 64-query-row jobs avoids VIP SRAM spills ([npu-op-placement.md](../hardware/npu-op-placement.md)).

With padded length $T_p = nN$ and attention rate $b \in [45, 67]\text{ ns}$ per query-key pair, the analytical cost model is

$$\text{NPU}(T) = 16\bigl(10\text{ }\mu\text{s}\cdot T_p + b\cdot T_p^2 + 0.025\text{ ms}\cdot(2n + n^2)\bigr) + 0.048\text{ ms}\cdot T_p + 2.1\text{ ms}.$$

| Measurement | Value | Record |
| --- | --- | --- |
| 92-frame whole layer (board, 852 MHz / 800 mV) | 1.26 ms | `npu-tiled-execution-cost-model` |
| 368-frame layer in 64-row attention blocks (board) | 12.8 ms | `npu-tiled-execution-cost-model` |
| Attention step, two 64-row jobs against 128 keys (board) | 458.8 µs (229.4 µs each) | `npu-tiled-execution-step-cost` |
| Last-layer step error vs float (9 tile pairs, 294 frames, simulator) | 1.2% of signal RMS (shader form 4.7%) | `npu-tiled-execution-step-cost` |
| Composed tiled encoder estimate at 100, 250, 498 frames | 44.9 ms, 117 ms, 345 ms | `npu-tiled-execution-composed-times` |
| End-to-end 96-graph encoder on board (768 jobs) | 233.524 ms | `docs/evidence/npu.jsonl`, `1796968809383531182-4974dfe6` |

## 7. Open work

1. **Measure copy pressure before implementing rebinding.** In the 512-frame recognition profile, step copies took 59.2 ms of CPU time and overlapped NPU execution ([status/npu.md](../status/npu.md)). Measure whether those copies increase memory contention under concurrent CPU and GPU load before adding the EL1 rebinding service.
2. **Subsampling tile tuning.** Subsampling graphs of 32, 64 and 128 frames take 2.2 ms, 3.7 ms and 8.7 ms on hardware (`npu-tiled-execution-rebinding-tests`). Trade-offs against padding and pool size remain open.
3. **Quantized transcript quality.** Fresh calibration left [three CPU differences](../status/mimus.md#transcript-differences) across 32 recordings. Check word errors against independent transcripts before changing arithmetic to match the CPU.
