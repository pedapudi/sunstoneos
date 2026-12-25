# Selecting CPU and GPU work in Mimus

Central processing unit (CPU) recognition is the default in Mimus. To build the checked graphics processing unit (GPU) linear-layer path, configure the [external application build](os-image.md#build-an-os-image) with `-DSUNSTONE_MIMUS_GPU=ON`, `-DSUNSTONE_MIMUS_WORKERS=8`, and `-DSUNSTONE_MIMUS_GPU_MODEL_DIR=DIR`, where `DIR` holds `base.mimus` and `overlay.mimus`. Place those same model files and `recording.wav` on the bench volume. Each image selects at most one accelerator. See [recorded results](status/mimus.md).

## The placement table

Because linear layers differ in matrix shape and arithmetic intensity, a build-time table decides how many output channels each layer sends to the GPU and how many activation rows fit in one GPU job. The pinned Mimus checkout owns the generator and runtime consumers (paths below start at `sunstoneos/` in that checkout).

| Component | Responsibility |
| --- | --- |
| `apps/os/placement.py` | Verify both model hashes against `apps/mimus-board/recognition-models.json` and choose a channel split and row limit per tensor. |
| `apps/os/dispatch.c` | Activate the table after GPU queue open succeeds. Return zero GPU placement when thermally throttled or when an ordinal falls outside the table. |
| `apps/mimus/gpu_linear.c` | Check tensor extents against the admitted GPU context leases. |
| `apps/os/gpu_hook.cc` | Submit one GPU job at a time, validate each returned batch, and expose accepted sums to the engine. |
| `apps/mimus-board/recognition-ss.cc` | Own file input, work buffers, the recognition task, and queue shutdown. |

Table entries are indexed in the engine's model tensor order. Overlay replacements keep their base tensor ordinal, and new overlay tensors follow the base tensors. Each row stores `n_gpu` (the count of leading output channels assigned to the GPU) and `job_rows` (the maximum activation rows per GPU job). A zero row keeps the entire call on the CPU. The engine also receives a bitmap of placed ordinals so unplaced layers can keep their streaming activation buffers without extra staging. See the [placement model](designs/recognition-dispatch.md).

## The dispatcher

The [exact-sum hook](designs/gpu-recognition.md#engine-requirements) validates the weight pointer, dimensions, strides, and activation bounds on every offered call so two layers with identical shapes and distinct weights can never be confused. A large layer splits across multiple GPU jobs because the 2 MiB output block and workgroup tag buffer have fixed capacities. While one GPU job is in flight, CPU workers compute the remaining `N - n_gpu` channels. Before passing GPU sums back to the engine, the CPU recomputes and verifies every sum.

## Board evidence

On a board run, compare raw text, formatted output, both cyclic redundancy checks (CRCs), and `verify_crc=1` against the CPU-only control. Inspect `return_report.gpu` separately for completed work, job count, worker retirement, and GPU power-off so queue activity is verified independently of the transcript. Because the internal dispatch counters stay outside the transcript record, an accepted queue job can still fail hook verification and fall back to the CPU unless the companion verifier counters are enabled. See [GPU service and failure handling](gpu-mimus-service.md).
