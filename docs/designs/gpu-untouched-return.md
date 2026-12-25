# Return a GPU construction refusal without claiming GPU execution

The untouched-return proof is implemented and host-tested in
[apps/os/gpu.c](../../apps/os/gpu.c) (`os_gpu_queue_return_untouched` and
`gpu_return_untouched_body`). The pre-scheduler constructor-refusal outcome
itself has not yet run on a physical board.

When GPU service construction fails before the FreeRTOS scheduler starts (or
when an application never opens the GPU), GPU `OPEN` remains disabled and
workloads continue on the CPU. The shutdown receipt reports explicitly that no
GPU execution occurred, preventing a CPU-only run from being misread as GPU
qualification. On a constructor refusal, `start_refused` in `apps/os/gpu.c`
suspends any partially created worker task and stores an immutable refusal
code (`1` through `15`) in `gpu.constructor_refusal`.

## Proof required for the return

`gpu_return_untouched_body` emits an untouched receipt only when every GPU
state structure confirms zero hardware activation.

- Either the entire static `gpu` struct is zero (unconstructed) or the
  constructor recorded a refusal (`1..15`) or left the service `COLD` with no
  open, park, epoch, ticket, failure, or submitted job.
- The power platform is `A733_GPU_PLATFORM_NEW` (or zeroed) with no resource
  token, Power Management Integrated Circuit (PMIC) request, rail lease,
  performance state, or power-domain row activity.
- The backend is `A733_GPU_BACKEND_BOUND` (or zeroed) with no identity read,
  compute mode, recovery flag, or error.
- The GPU service is `PVR_GPU_SERVICE_COLD` with empty request and reply
  queues and every compute client slot closed.
- The worker task is either absent or reported `eSuspended` by FreeRTOS
  (`eTaskGetState`). A merely blocked worker fails the proof.

Partial software construction may have allocated memory from the OS ledger.
The untouched receipt makes no hardware-drain claim and leaves RAM restoration
to the host runner after CPU cleanup. Any accepted `OPEN`, pending request, or
uncertain hardware state follows the failure return path instead.

## Return record

`os_gpu_return_report[12]` writes the 64-byte retirement proof followed by
four 64-bit telemetry counters (`event_wakes`, `deadline_wakes`, `idle_wakes`,
`idle_wait_us`, total 96 bytes). For an untouched return, the proof uses
version `2` (`os_gpu_untouched_return_version`), reports zero completed jobs
and zero hardware flags, and places `gpu.constructor_refusal` (or `0` for an
unopened `COLD` service) in word 7. It asserts no firmware power-off,
isolation, voltage, or GPU output.

## Why the proof holds

`os_gpu_queue_start` constructs platform/PMIC bindings, firmware and queue
memory pools, backend bindings, and FreeRTOS queues and tasks before the
scheduler starts. Those steps only initialize RAM, verify mappings, and read
architectural counters. Power-on, GPU register writes, and Direct Memory
Access (DMA) occur only inside the worker after runtime `OPEN`. If a final
binding fails, `start_refused` suspends the worker before scheduling starts.

`eTaskGetState` runs only during shutdown verification and adds zero overhead
to GPU job submission or inference.

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| Software-tested image code-size growth | Task-state getter 364 bytes, refusal proof 1,828 bytes, constructor 608 bytes | [gpu-untouched-return.jsonl](../evidence/gpu-untouched-return.jsonl) `gpu-untouched-return-staged-image` |

## Open work

Exercise the pre-scheduler constructor-refusal path on a physical board and
record its version-2 receipt.
