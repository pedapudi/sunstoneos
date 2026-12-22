# Selecting CPU and GPU work in Mimus

CPU recognition is the default. For the checked GPU path, use the
[external application build](os-image.md#build-an-os-image) with
`-DSUNSTONE_MIMUS_GPU=ON`, `-DSUNSTONE_MIMUS_WORKERS=8` and
`-DSUNSTONE_MIMUS_GPU_MODEL_DIR=DIR`. Supply `base.mimus` and
`overlay.mimus` in that directory. Put those same files and
`recording.wav` on the bench volume. Select one accelerator per image.
[Recorded results](status/mimus.md)

## The placement table

The pinned Mimus checkout owns the table and its consumers. Paths below
start at `sunstoneos/` in that checkout.

| Component | Responsibility |
| --- | --- |
| `apps/os/placement.py` | Check both model hashes against `apps/mimus-board/recognition-models.json` and choose a channel split and row limit per tensor. |
| `apps/os/dispatch.c` | Enable the table when open succeeds. Return zero placement while throttled or outside the table. |
| `apps/mimus/gpu_linear.c` | Check the tensor extents against the context leases. |
| `apps/os/gpu_hook.cc` | Submit one job at a time, validate each returned batch and expose accepted sums. |
| `apps/mimus-board/recognition-ss.cc` | Own file input, work buffers, the recognition task and queue shutdown. |

The table uses the engine's model order. Overlay replacements retain their
base ordinal and new tensors follow the base tensors. Each row gives
`n_gpu` leading output channels and a maximum `job_rows`. A zero row keeps
the whole call on the CPU. The engine receives a bitmap of placed ordinals
so unplaced calls can keep their streaming buffers.
[Placement model](designs/recognition-dispatch.md)

## The dispatcher

The [exact-sum hook](designs/gpu-recognition.md#engine-requirements)
checks the weight identity and shape on each offered call. A layer can
span several jobs because the output block and workgroup count are
bounded. The engine can compute other channels while one job is outstanding.
The CPU recomputes the sums before using them.

## Board evidence

On a returning image, compare the raw text, formatting, both CRCs and
`verify_crc` with the CPU control. Check `return_report.gpu` separately
for completed work, job count, worker retirement and GPU power-off.
This distinguishes queue activity from a CPU-only transcript. An accepted
queue job can still produce a result the hook rejects. The internal
dispatch counters do not travel with the transcript.
[GPU service and failure handling](gpu-mimus-service.md)
