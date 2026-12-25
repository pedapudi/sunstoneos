# Design: exact mimus integer matrix products on the GPU

This design specifies the exact-sum PowerVR compute kernel, job encoding,
cache contract, CPU floating-point read-out, and analytical time model for
Mimus speech-recognition linear layers. The kernel, job adapter, read-out
header, and host checks live in the external Mimus checkout pinned by
[apps/mimus/source.json](../../apps/mimus/source.json) under its `sunstoneos/`
directory, while SunstoneOS provides the generic compute queue
([gpu-mimus-service.md](../gpu-mimus-service.md)) and shared profile-3 command
encoders ([pvr_compute_job.c](../../drivers/gpu/pvr_compute_job.c)).

Status is split across three scopes. The exact-sum kernel and read-out are
implemented and host-tested ([gpu-mimus-compute.jsonl](../evidence/gpu-mimus-compute.jsonl)).
Two standalone exact-sum shapes (`K=512` and `K=516`) passed on port 3-1
through the returning caller ([gpu-mimus.md](../gpu-mimus.md)), and the pinned
eight-worker Mimus build completed 336 checked GPU jobs on a 512-frame
recording on port 3-1 ([status/gpu.md](../status/gpu.md),
[status/mimus.md](../status/mimus.md)). However, the baseline shader misses two
original design budgets at 3.39 Unified Shading Cluster (USC) instruction
groups per multiply-accumulate (MAC) against 1.75 and 7,624 code bytes against
4,000 (requiring two 4 KiB program pages) because pinned Mesa emits each signed
field extract as two groups and adds register moves. Later cooperative tiling
and compiler work ([gpu-linear-replay.md](gpu-linear-replay.md),
[gpu-operand-layout.md](gpu-operand-layout.md)) improved integer throughput on
the recorded grids while confirming that CPU-only placement remains faster for
production Mimus recognition.

This design complements [recognition-dispatch.md](recognition-dispatch.md)
(layer placement, failure policy, and build gate) and follows
[performance-architecture.md](../performance-architecture.md),
[gpu-runtime.md](gpu-runtime.md), and
[memory-architecture.md](memory-architecture.md).

A Mimus linear layer multiplies signed 16-bit (`int16`) activation codes by
signed 8-bit (`int8`) weight codes, sums the products exactly, converts each
sum to `float32` once, and applies scaling, bias, and optional residual
addition (`y += alpha * value`) in a fixed floating-point order called the
read-out. Computing exact integer sums on the GPU and running the read-out on
the CPU keeps outputs bit-identical to the host CPU reference. On a single
Cortex-A55 core at 494 MHz, linear layers take 14.894 s out of 19.476 s and
perform 4,167,910,560 MACs ([mimus.md](../mimus.md)).

In the two-worker recognition pair assumed by the analytical model below, the
recognition core pair is cores 6 and 7 in the Cortex-A76 build (or cores 2 and
3 in a Cortex-A55-only build). Below, core 6 and core 7 name the first and
second cores of that pair.

## Exact sums from 32-bit GPU arithmetic

Activation codes satisfy $|x| \le 32{,}767$ and weight codes satisfy
$|w| \le 128$, so any sum of at most 512 products has magnitude at most
2,147,418,112 (below $2^{31}$) in any summation order. The kernel sums
reduction length $K$ in chunks of at most 512 products into an `int32`
accumulator `c` and maintains two 32-bit state words per output across chunks.
`lo` holds the sum modulo $2^{32}$, and `t` holds the sum of arithmetic right
shifts `c >> 8`. Letting $E$ be the sum of discarded low bytes `c & 255`, the
exact sum equals $256 t + E$ with $0 \le E < 256 \times \text{chunks}$, so the
high word is

```c
hi = (t >> 24) + ((uint32)(t << 8) > lo);
```

Because `(uint32)(t << 8)` equals $(\text{sum} - E) \bmod 2^{32}$, it exceeds
`lo` if and only if adding $E$ wrapped past $2^{32}$. This rule stays exact for
all $K < 2^{16}$ (keeping $|t| < 2^{30}$ and $E < 2^{16}$) and takes three
operations per chunk and output compared with five for a carry-chain rule. A
job writes one `int32` per output when $K \le 512$ (Mimus's `fits32` case) and
one `int64` otherwise. Every Mimus linear sum satisfies
$|\text{sum}| \le 3{,}520 \times 32{,}767 \times 128 < 2^{34}$.

## Kernel and job construction

- **Program.** `sunstoneos/shaders/pvr_mimus_linear.cl` in the Mimus checkout
  is compiled offline by `tools/gpu-program-compile.py --session` using the
  profile-3 register interface ([gpu-compiled-programs.md](../gpu-compiled-programs.md)),
  which passes the argument record pointer, output base pointer, local thread
  index, and workgroup IDs and counts. Its compiled USC bytes link directly
  into the application and copy into GPU program pages when the context opens,
  with no sealed package envelope or output size cap.
- **Workgroup geometry.** Each lane computes 4 rows by 4 channels. A 32-lane
  workgroup of local shape `(4, 8)` covers 16 channels by 32 rows, padding the
  benchmark recording's MACs by 0.7%. Every four $K$ steps, each lane loads 12
  aligned 32-bit words, extracts 32 signed bytes and halfwords, and performs 64
  multiply-adds. Load indices clamp to the job's declared bounds, and a sum is
  stored only when `row < rows` and `channel < n_gpu`.
- **Completion proof.** After its sum stores finish, every lane (including
  padded lanes) stores the job's 32-bit sequence number into its own tag word.
  Because the pinned compiler removes `mem_fence` from a 32-lane workgroup, the
  kernel sets the issue-data-fence flag on every sum store, which expands to
  `st`, `idf`, and `wdf` before the tag store executes. A matching tag proves
  the lane reached its tag store after its sum stores, and the firmware's
  end-of-job cache flush makes both visible. Sequence numbers start at 1 per
  boot and continue across sessions, stopping GPU placement before 32-bit wrap.
  Zeroing the tag area once per boot before applying the CPU read-only mapping
  ensures every tag holds either 0 or a sequence from the current boot, so a
  missing tag catches partial grids, dropped Compute Data Master (CDM) kicks,
  or spurious firmware completions.
- **Branchless stores.** Stores to out-of-bounds channels and the unused high
  word of an `int32` sum target the lane's own tag word, which the final tag
  store overwrites.
- **Argument record.** The 32-byte record holds channel 0's weight GPU address
  (words 0–1), row 0's activation GPU address (words 2–3), `K` with `n_gpu` in
  the high 16 bits (word 4), `rows` (word 5), weight stride with activation
  stride in the high 16 bits in bytes (word 6), and `sequence` (word 7).
- **Job words.** `drivers/gpu/pvr_compute_job.c` builds the profile-3
  Programmable Data Sequencer (PDS) and CDM blocks with per-job workgroup
  counts. In the single-job layout, the argument record and CDM stream share
  one 128-byte cache-line-aligned span on the job page, written and cleaned
  only while idle. The 31-workgroup limit applies only to sealed package
  sessions.
- **Admission at open.** The adapter rejects any tensor whose `K` is not a
  multiple of 4, whose weight stride is less than `K`, whose weight offset or
  stride is not 4-byte aligned, or whose weight extent
  `offset + (n_gpu - 1) * stride + K` leaves its model region (checked with
  overflow-safe helpers in `a733_range.h`, preventing reads across the adjacent
  model region). It sets each tensor's `job_rows` to
  `min(floor(2^26 / (K * n_gpu)), floor((2 MiB - 64 KiB) / (n_gpu * width)), 32 * floor(512 / ceil(n_gpu / 16)))`,
  bounding arithmetic work to 64 Mi MACs, sums to the output region, and
  workgroups to the 512 groups that fit in the 64 KiB tag area. Any tensor with
  `job_rows < 32` runs on the CPU.
- **Admission at submit.** The adapter rejects `rows == 0`, `rows > job_rows`,
  `sequence == 0`, activation offsets or row strides that are not multiples of
  4, strides below `2 * K` (avoiding unaligned word loads), and activation
  extents `offset + (rows - 1) * stride + 2 * K` outside the arena span. That
  validation takes at most 12 comparisons and guarantees at most 512 workgroups
  and bounded output writes.

## One job in flight

Each linear call executes as one job, or as consecutive jobs split on 32-row
boundaries when `rows > job_rows`. Keeping one job in flight per call needs
only one output region. All 204 benchmark calls fit in 204 single jobs, with
the largest (a 224-row subsampling block) totaling 62,447,616 MACs, below the
$2^{26}$ limit. Adding a second job in flight would require a second output
region, sequence-ordered waits, and deferred early refusals while saving only
0.6% in the 2,002 MHz Cortex-A76 pair model (below the 2% threshold under
Limitations).

## GPU address layout and cache contract

| Range | Size | GPU access |
| --- | --- | --- |
| Model regions at `0x43000000` and `0x43800000` | 8 MiB each | Read-only |
| Activation arena span at `0x46000000` | 12 MiB | Read-only |
| Output region at `0x46C00000` (64 KiB tag area, then sums) | 2 MiB | Read-write while device-owned |
| Program pages and job page | 8 KiB and 4 KiB | Read-only |

The GPU runtime maps these ranges with page sizes up to 256 KiB
([gpu-mimus-service.md](../gpu-mimus-service.md)) and leaves an unmapped gap
after every range in GPU virtual memory so any overrun faults into `RESET`. The
time model assumes the GPU Translation Lookaside Buffer (TLB) covers the 30 MiB
working set without TLB-miss stalls.

**CPU mapping of the output region.** Because AArch64 stage-1 page permissions
cannot grant EL1 write access while keeping EL0 read-only, the OS image maps
`0x46C00000`–`0x47000000` read-only at both EL0 and EL1
(`A733_GPU_OUTPUT_EL0_READ_ONLY`). Because the architecture checks `DC IVAC`
as a write, the worker uses clean-and-invalidate (`DC CIVAC`,
`A733_GPU_OUTPUT_CLEAN_INVALIDATE`), which needs read permission only and sees
no dirty lines. Boot code zeroes and cleans the tag area to the point of
coherency before installing the read-only mapping.

Each job's tags sit at `[64 KiB - tags * 4, 64 KiB)` right below its sums at
`[64 KiB, 64 KiB + sums)`, allowing one contiguous cache-maintenance range.
Each job executes three `aarch64_device_cache` calls (six `DSB SY` barriers
total). Because AArch64 orders cache operations by virtual address only against
same-core accesses to the same cache line, the helper's leading `DSB SY`
enforces two cross-core ordering invariants.

- **Activation clean.** Cleans the activation extent rounded outward to 64-byte
  lines inside the 2 MiB-aligned arena. After cores 6 and 7 produce activation
  codes through `ParallelFor`, the leading `DSB SY` orders core 6's clean after
  the `ParallelFor` join's acquire load so the GPU never reads stale codes.
- **Job-word clean.** Cleans the line-aligned 128-byte job-word area before
  ringing the doorbell.
- **Output clean-and-invalidate.** After completion, cleans and invalidates
  tags and sums from a 128-byte-aligned start to the line-rounded end. The
  leading `DSB SY` orders this invalidation after the worker reads the
  completion record so a speculative CPU cache refill cannot leave a stale sum
  beside a fresh tag.

Any refusal from the cache helper is a class-1 refusal before hardware kick, so
the call runs on the CPU. Reusing the same addresses across jobs depends on
firmware flushing and invalidating GPU caches per job. Board validation runs
compare every GPU sum against CPU arithmetic until unchecked production caching
and read-only mappings are fully qualified.

## Ownership, interrupts and cores

The activation arena uses session-scoped ownership. The CPU owns and writes it,
the GPU reads it, and the hook submits a job and waits for completion before
touching that call's codes again. Per-job cache cleans maintain coherency, and
per-job extent checks prevent out-of-bounds reads.

Completion arrives on Shared Peripheral Interrupt (SPI) 63 (INTID 95). After
observing the completion record, the worker cleans and invalidates tags and
sums (whose trailing `DSB SY` completes maintenance for all cores) and posts
completion. The recognizer verifies every lane tag against the job's sequence
before reading out sums.

- **GPU-only calls (`n_gpu = N`).** The recognizer runs floating-point read-out
  across cores 6 and 7 through `ParallelFor`, whose release-acquire hand-off
  orders core 7's reads after cache maintenance. On the Cortex-A55 pair,
  parallel read-out makes GPU-only execution faster than splitting channels
  (for example, 6.25 ms versus 7.95 ms on the 176-to-704 layer at 222 rows).
- **Channel splits (`n_gpu < N`).** Both cores compute CPU channels through
  `ParallelFor`. After joining and observing GPU completion, core 6 reads out
  the GPU channels alone.

Current integrated OS builds deliver IRQ95 directly through the fast path
([gpu-fast-path.md](gpu-fast-path.md)), whereas earlier timed-wake builds
recorded `wake=irq` or `wake=timed` to exclude 4 ms backup-poll runs from
timing records.

## Failure handling

The recognition dispatcher defines three failure classes.

- **Refusal before device access (class 1).** The CPU computes remaining rows
  `[returned, rows)` over GPU channels `[0, n_gpu)` only, because the CPU
  branch already computed channels `[n_gpu, N)`. The context remains open.
- **Tag mismatch (class 2).** Firmware reported completion while at least one
  lane failed to write its tag, so GPU lanes may still be active. The
  recognizer stops reading the output region and requests a firmware stop. Once
  stop acknowledges within `T_stop`, the hook calls `os_dispatch_incomplete`,
  the CPU computes `[returned, rows)` over `[0, n_gpu)`, and GPU placement
  stays disabled for the rest of the boot. If stop misses `T_stop`, class 3
  applies.
- **RESET or LOST (class 3).** Before computing any fallback row, the hook
  invokes the dispatcher's failure callback, which records the event and calls
  `board_fail` so the watchdog resets the board. Until reset, SPI 63 stays
  masked, no further GPU or power I/O occurs, and every lease, firmware page,
  and GPU page table stays retained.
- **Missing reply.** Bounded service deadlines (`max_job_us` from kick) and
  bounded caller windows ensure every job terminates in `OK`, `RESET`, `LOST`,
  or protocol timeout leading to `board_fail`.

## CPU read-out of GPU sums

Each tensor class applies the exact floating-point operation order of Mimus
revision `3e05158` compiled with `-ffp-contract=off`.

- **Plain calls** (subsampling convolution, feed-forward first linear, query,
  key, value, positional projection, pointwise convolution 1, output head)
  match `GemmCombine` in `gemm_combine_portable.cc`, computing
  `y = (0 + float(sum) * ws[n] * xs[r]) + (bias[n] or 0)`.
- **Residual calls** (feed-forward second linear with `alpha = 0.5`, attention
  output, pointwise convolution 2) match `MimusGemmS16Accumulate`, computing
  `y = y + alpha * value`.
- **Subsampling output** (`K = 3,520`, at most 32 rows) matches `Int40ToFloat`
  (single rounding identical to `static_cast<float>`) followed by `Combine`.
- **Row post-functions** (`RawReadout::post`) run after each row as in
  `gemm_epilogue.cc`, while calls with block sinks remain on the CPU unless
  verified column-order invariant.

The portable C++ read-out functions (`pvr_mimus_readout_i32`, `_i64`,
`_i32_accumulate`, and `_i64_accumulate`) compile to AArch64 `SCVTF` on 4S
lanes for `int32` sums and `SCVTF` on 2D lanes plus `FCVTN` for `int64` sums,
followed by `FMUL` and `FADD`. Because $|\text{sum}| < 2^{34} < 2^{53}$, 2D
conversion is exact and `FCVTN` rounds once, matching scalar
`static_cast<float>` bit for bit.

## Time model

`checks/gpu-mimus-time-model.py` in the Mimus checkout replays all 204 calls
across core 6, core 7, and the GPU using the call table printed by
`checks/gpu-mimus-layers`. Its baseline analytical assumptions (meant to be
replaced by board constants) are listed below.

- The USC issues one 32-lane instruction group per clock at 400 MHz at the
  measured groups-per-MAC ratio.
- Each 32-lane task stalls $L$ GPU clocks after each of its 12 loads per 4-$K$
  pass and after each of its 32 sum stores. Up to $R$ resident tasks hide those
  stalls ($R = 8$ at 106 temporary registers under Mesa's 28,672-word cluster
  unified-store budget), giving `max(issue, chain / R)` clocks per task where
  `chain` is `217 + 12 * L` clocks per pass plus `32 * L` for stores. At
  $R = 8$, the loop becomes latency-bound above roughly 127 clocks, and above
  112 temporaries fewer than 8 tasks fit.
- Firmware overhead is modeled as 25 µs per job, with 25 µs each for
  submit-to-kick and completion-to-wake.
- Each maintained CPU cache line costs 20 cycles, and a `ParallelFor` read-out
  hand-off to core 7 costs 10 µs.
- Each Cortex-A76 core executes twice as many NEON MACs per clock and retires
  two read-out instructions per clock compared with a Cortex-A55 core.

One 4 × 4 tile over four $K$ steps executes 64 integer MACs, 12 word loads, 32
signed extractions, and roughly 4 loop instructions, yielding 1.75 groups per
MAC with single-group extraction and full-rate multiply-add (2.19 with
two-group extraction, 2.75 with half-rate multiply-add). Without cache reuse,
each lane fetches 12 bytes per 16 MACs (3.1 GB per recording), while reusing
the 32 rows and 16 channels across the workgroup reduces traffic to 80 bytes
per 512 MACs (0.65 GB).

## Qualified figures

The table below holds the host measurements from record
`gpu-mimus-compute-host` in
[gpu-mimus-compute.jsonl](../evidence/gpu-mimus-compute.jsonl) (builds, host
checks, and the 400 MHz analytical model, with no GPU silicon execution).

| Metric | Budget | Result | Met |
| --- | --- | --- | --- |
| Output bytes differing from Mimus's CPU path | 0 | 0 of 12,923,134 bench outputs, 0 in every other case | Yes |
| Copies per weight, code, and sum byte | 0, 0, 0 | 0, 0, 0 | Yes |
| Jobs per recording | 204 | 204 | Yes |
| USC instruction groups per MAC | At most 1.75 | 3.39 (217 groups per 64 MACs) | No |
| Program code bytes | At most 4,000 | 7,624, two 4 KiB program pages | No |
| Temps per instance | At most 112 (8 tasks resident) | 106 | Yes |
| GPU compute, all channels | 0.574 s issue-bound | At least 1.111 s (1.726 s with 200-clock loads) | No |
| DRAM bytes read per MAC, per lane | 0.75 | 0.75 | Yes |
| Lines maintained per recording, GPU only | 597,601 cleaned, 988,060 cleaned and invalidated | 597,397 cleaned, 988,060 cleaned and invalidated | Yes |
| `DSB SY` per job and tag words per recording | 6 and 815,008 | 6 and 815,008 | Yes |
| Read-out instructions per recording | At most 43.3 M | 37.6 M | Yes |
| Compares per job, translations, and hashes | At most 12, none, none | 9, none, none | Yes |
| Ring and job-word bytes per job | At most 300 | 276 | Yes |
| Linear stage, best channel split, 494 MHz | 0.629 s | At least 0.997 s (80.6% of MACs on the GPU) | No |
| Linear stage, best channel split, 2,002 MHz | 0.396 s | At least 0.535 s (45.5%), misses 0.4435 s goal | No |
| Linear stage, GPU only, 2,002 MHz | 0.612 s | At least 1.149 s | No |
| GPU leaf entries | 17 | 18 | No |
| `.text` of images linking `pvr_compute_job.c` | No growth | Compute service model 512 B smaller, render app 300 B smaller, others unchanged | Yes |

For comparison, two Cortex-A76 cores alone take 3.72 s at 494 MHz and 0.918 s
at 2,002 MHz in this model, and no modeled two-core split meets the 0.15 s
linear-stage target.

**Instruction-count cause.** Each 4-$K$ inner-loop pass contains 64
multiply-adds, 32 signed extractions, 32 redundant zero-width selects inserted
by pinned Mesa after each `ibfe`, 42 register moves, 36 address adds, loads, and
waits, and 11 loop-control groups. The PCO compiler overlay later removed those
redundant zero-width selects and added cooperative common-store tiling, as
measured on hardware in [gpu-linear-replay.md](gpu-linear-replay.md).

**Code size.** In `drivers/gpu/pvr_compute_job.c`, the shared grid encoders are
`always_inline` and the constant word-copy loop disables unrolling so tables
stay in `.rodata` without inflating `.text` across linked images.

## Checks

The external Mimus checkout owns `checks/gpu-mimus-layers.py`,
`checks/gpu-mimus-readout.py`, `checks/gpu-mimus-program.py`, and
`checks/gpu-mimus-time-model.py` (commands in
[gpu-mimus.md](../gpu-mimus.md#checks)). None executes USC instructions on
silicon.

- **Layers.** Executes the kernel as C across the 204 benchmark calls with
  `PROT_READ` output enforcement, cross-core barrier verification, admission
  refusals, `RESET`/`LOST` paths, partial-call failure, stale tags, and
  negative chunk sums at `K = 1,584` and `K = 3,520`.
- **Read-out.** Executes compiled AArch64 read-out routines under Unicorn on
  edge cases (`-0`, `±(2^24 + 1)`, `int32` limits, `±2^34`, and negative chunk
  carries) and checks bit-exact scalar equivalence and instruction counts.
- **Program.** Verifies linked USC bytes against the compile manifest, counts
  inner-loop instruction groups, and confirms tag stores follow sum stores and
  their data fences.
- **Shared OS code.** `checks/gpu-queue-inline.py` and `checks/gpu-queue.py`
  verify the shared profile-3 inline/grid encoders and generic compute queue
  within SunstoneOS (records in
  [gpu-first-job.jsonl](../evidence/gpu-first-job.jsonl) and
  [gpu-mimus-compute.jsonl](../evidence/gpu-mimus-compute.jsonl)).

## Limitations

Optimizations omitted from the baseline design are reconsidered only when
board-calibrated modeling predicts more than a 2% linear-stage reduction on the
2,002 MHz Cortex-A76 pair. Modeled savings at 2,002 MHz were 0.33% for a second
in-flight job (0.6% in the initial model), 0.02% for dual-core GPU read-out
during channel splits (2.8% at 494 MHz), 0.00% for shifting CPU channels to
core 7 while core 6 cleans caches, at most 0.8% for producer-side cache cleans
before `ParallelFor` join, and under 0.1% for eliminating two `DSB SY` barriers
per job.

Also excluded from this design are skipping activation cleans across unchanged
quantized inputs (belongs with shared query-key-value quantization), attention
products, 8-bit activations, and 4-bit weights because the Orange Pi Mimus
model uses `int16` activations and `int8` weights on every linear layer. Local
common-store staging and float kernels were evaluated separately in
[gpu-linear-replay.md](gpu-linear-replay.md) and
[gpu-compute-layout.md](gpu-compute-layout.md).

## Open work

1. **Unchecked production recognition and fault recovery.** Complete board
   verification of multi-producer cache visibility, production-address
   read-only `DC CIVAC` maintenance, missing-tag detection, and fault recovery
   during active inference if GPU recognition is ever re-enabled over CPU-only
   execution.
2. **Per-layer hardware latency calibration.** Measure GPU per-layer times
   against a single-load latency probe and 30 MiB versus 2 MiB TLB sweeps to
   separate load latency, task residency, and store-fence overhead.
