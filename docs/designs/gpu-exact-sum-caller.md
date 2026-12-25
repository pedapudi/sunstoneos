# Run two exact-sum jobs through the returning GPU caller

The standalone OS-hosted returning exact-sum caller (`--fw-mimus` in
`apps/gpu-power-id/build.py`) and its OS host checks are no longer in this
repository because the application-specific GPU session was removed from the
OS in favor of the generic compute queue ([gpu-mimus-service.md](../gpu-mimus-service.md)).
The exact-sum shader and job adapter belong to the external Mimus checkout
pinned by [apps/mimus/source.json](../../apps/mimus/source.json). Host results
of the earlier OS-hosted caller are preserved in
[gpu-exact-sum-caller.jsonl](../evidence/gpu-exact-sum-caller.jsonl), and the
historical standalone port 3-1 run (`K=512` and `K=516`, 1,122 exact sums,
normal USB Boot ROM return on 2026-10-28, binary SHA-256
`305ab703202b95337b06ccaa4de1b3ae9c7fa9f4eb63fee7bde2a30f877e8144`) is
documented in [gpu-mimus.md](../gpu-mimus.md#two-exact-sum-shapes-pass-on-the-board).
A replacement Mimus-side standalone returning caller remains open.

## Purpose and workload

This qualification caller exercises the linked exact-sum shader through the
returning GPU image's session path, reusing the firmware context, command ring,
timeline, and shutdown sequence of the returning caller that completed eight
32-lane arithmetic jobs on the board. Shutdown requires an explicit hardware
idle proof before firmware power-off.

The workload submits two jobs on one context with reduction depths `K = 512`
and `K = 516`, each covering 33 rows and 17 channels across four workgroups
(exercising padded rows and channels). Weights alternate between `-128` and
`127`, and activation rows alternate between `32,767` and `-32,767`, so the
second job produces both positive and negative sums outside signed 32-bit
range. The caller compares all 1,122 sums against scalar `int64` arithmetic and
verifies all 128 per-lane completion tags per job.

## Memory and submission

- **Mappings and backing.** The returning image keeps its 18 MiB DRAM
  reservation. The caller allocates 16 KiB of weights, 128 KiB of activations,
  128 KiB of output, a 4 KiB job page, and 8 KiB of program pages across 71
  4 KiB GPU mappings. Every CPU page maps identity-addressed with write-back
  attributes before publication. GPU input and program pages are read-only,
  while output bypasses the GPU System-Level Cache (SLC).
- **Extent admission.** Session configuration accepts optional `arena_bytes`
  and `output_bytes` (zero selects the production 12 MiB and 2 MiB extents).
  Explicit extents must be page-aligned within those ceilings, CPU bases stay
  2 MiB aligned, context open checks overlap across effective extents, and
  submission verifies activation bounds and output capacity before writing
  arguments or advancing the sequence counter.
- **Guard regions and tag checks.** Because this diagnostic owns CPU-writable
  output memory, it fills guard bytes outside the tag and sum ranges and writes
  stale tags inside the tag range before each job, confirming those stale tags
  cannot satisfy the next sequence. After the firmware timeline arrives and the
  kick is accepted, the session invalidates CPU output cache lines and the
  caller verifies tags, sums, and guards before touching any buffer again.
  Qualifying the production read-only output mapping is a separate test.
- **Resource footprint.** Keeping the context-switch programs, fixed arithmetic
  allocations, and command builders costs roughly 360 KiB of retained backing
  with no dynamic allocator, service worker task, interrupt handler, or extra
  firmware transport.

## Bounds and failure handling

Both jobs share a 200 ms total budget that includes a 50 ms cleanup reserve,
and the second job starts only if at least 10 ms remain before that reserve.
The caller stops immediately on any missing timeline, tag mismatch, numerical
mismatch, damaged guard, transport failure, or unexpected firmware event while
retaining all backing. Context cleanup requires a completed timeline, reset, or
never-kicked state, and shutdown independently requires the hardware idle proof
before power-off. Because this standalone caller uses fixed synthetic buffers
and synchronous session calls, it makes no throughput or latency claim and does
not exercise the Mimus engine hook, multicore activation publication, or
concurrent accelerators.

## Open work

1. Provide a Mimus-owned qualification caller in the Mimus checkout that runs
   the `K = 512` and `K = 516` workload over the current generic queue
   interface, along with host checks covering narrow and wide jobs, missing
   tags, wrong sums, damaged guards, and missing timelines.
2. When a Mimus-owned caller replaces the historical standalone binary, run it
   under coordinator supervision (RAM-only) against prediction record
   `gpu-exact-sum-caller-physical`, verifying two jobs, 1,122 sums, zero bad
   tags, sums, or guards, context cleanup status 1, exact-sum `COMPLETE`,
   status zero, and normal CPU return under the 18 MiB RAM contract.
