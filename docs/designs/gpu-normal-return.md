# Successful return after recorded GPU recognition

This retirement path is implemented and board-demonstrated on port 3-1 for the
returning recognition image running GPU linear-layer recognition. Physical
cleanup timing itself was not timed separately.

When a returning OS image exits back to the boot ROM while preserving DRAM
(`os_returning` in `apps/os/cpu-return.h`), GPU retirement runs alongside CPU
worker acknowledgements, thermal and Power Management Integrated Circuit (PMIC)
closure, per-core return terminals, and host RAM restoration. If the
application also started the NPU service, shutdown requires NPU retirement
(`os_npu_retirement_check`) as well, which is host-tested together with GPU
retirement ([os-gpu-npu.md](os-gpu-npu.md)).

## Retirement sequence

- After the synchronous transcription call returns, the recognizer waits for
  every parallel worker's stop acknowledgement (`apps/mimus/parallel_runtime.cc`)
  so no CPU task can read a lent GPU output during shutdown.
- The GPU hook rejects any in-flight job, uncollected output, or dispatch
  fault, removes its exact-sum hook, and seals admission.
- `os_gpu_queue_retire` and `os_gpu_queue_return` in
  [apps/os/gpu.c](../../apps/os/gpu.c) run `runtime_close` under the one-second
  `CLOSE` budget (skipped if the session is already thermally parked).
- `a733_gpu_backend_stopped` verifies both firmware idle/off acknowledgements,
  retired KCCB and control queues, offline firmware memory, observed isolation,
  platform `OFF`, released resource token, and masked SPI 63.
- GPU memory and the DCDC4 rail lease stay held through platform `OFF` and
  isolation (full firmware shutdown establishes the handoff without issuing a
  separate common-context `CLEANUP` command).
- `PVR_GPU_SERVICE_PARK` runs on the GPU worker from `STOPPED` under a fresh
  one-second deadline. Its `return_park` callback rechecks
  `a733_gpu_backend_stopped` and calls `a733_gpu_platform_park`, which
  authenticates and reaps the retained PMIC supply sample without issuing an
  I²C transaction. Failure retains the service, sample, and backing memory.
- After `PARKED`, the client task verifies empty queues and suspended/idle
  state, suspends the GPU worker (`vTaskSuspend`), writes the 64-byte
  retirement proof plus four 64-bit wait telemetry counters to
  `os_gpu_return_report[12]`, and signals return readiness before
  `os_cpu_return_begin` publishes completion to the supervisor.

## Interrupts and memory

- The EL3 monitor saves and restores the fixed Thermal Sensor (`THS`, INTID 71)
  and GPU (SPI 63, INTID 95) interrupt fields, waiting for active state to
  drain and clearing pending bits before returning to the boot ROM.
- The GPU write-back pool sits below `0x41c00000` and the uncached pool spans
  `0x41c00000` through `0x41e00000`, inside the host's backed-up
  `0x41000000`–`0x42200000` DRAM reservation. Final cache publication cleans
  through the write-back pool and the 16 MiB arena through the monitor's
  Non-Secure alias.
- The host runner captures and validates the GPU retirement record before
  restoring DRAM. As noted in
  [gpu-owner-events.md](gpu-owner-events.md#failure-return-preserves-retirement-proofs),
  the record's fixed `960000` marker confirms PMIC sample retirement without
  proving the live DCDC4 selector.

## Timing and cost

- The GPU job submission hot path adds no operations, allocations, copies,
  barriers, or wake-ups for shutdown.
- After parallel workers stop, finalization enters before the 5 s recognition
  cutoff, giving GPU `CLOSE` and `PARK` separate 1 s budgets while reserving
  the final 3 s for CPU, thermal, PMIC, and per-core return.
- Historical code-size overhead for the returning-image retirement hooks was
  2,016 bytes plus 456 bytes for sample/park helpers and 123 mutable bytes
  (including the 64-byte proof).

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| Return after full recorded recognition with exact-sum qualification | Returned, all GPU jobs retired | [gpu.jsonl](../evidence/gpu.jsonl) `1793560272415337471-7f3b4f28` |
| Return after qualified recognition | 186 completed GPU jobs, reference CRCs and transcript exact | [gpu.jsonl](../evidence/gpu.jsonl) `1793560622000131271-53954059` |
| Software checks | Service, supply, finalizer, terminal, and capture cases pass | [gpu-normal-return.jsonl](../evidence/gpu-normal-return.jsonl) `gpu-normal-return-software` |

## Build note

The historical returning recognition build used
[apps/os/NORMAL-RETURN.md](../../apps/os/NORMAL-RETURN.md) with
`-DSUNSTONE_A733_OS_GPU_LINEAR=ON` and `-DSUNSTONE_A733_OS_MODEL_DIR=MODEL_DIRECTORY`.
In current OS builds, the compute queue is linked by default (`SUNSTONE_GPU=ON`),
and bench images return to FEL via `tools/dev-run.py` and the OS quiesce path.
