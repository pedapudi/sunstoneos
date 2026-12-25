# GPU firmware compatibility, health, and event service

The firmware control module (`drivers/gpu/pvr_gpu_control.c`, `include/pvr_gpu_control.h`) bridges completed [firmware startup](gpu-start.md) to live queue operation. It validates the firmware's published compatibility record, activates the [command transport](gpu-queues.md), runs the startup health-check command, acknowledges MIPS firmware interrupts, and dispatches bounded batches of firmware events. It is **implemented and board-demonstrated** inside the [FreeRTOS GPU service](gpu-service.md) across all compute, replay, Vulkan, and lifecycle board runs ([GPU status](status/gpu.md)).

Readers should be familiar with interrupt handlers and shared-memory queues. `pvr_gpu_control_init()` requires a `BOOTED` `pvr_gpu_start` instance and a `PREPARED` `pvr_ccb` queue built over the same firmware buffers. One privileged FreeRTOS worker serializes all calls, and no application work is admitted until the controller reaches `PVR_GPU_CONTROL_READY`.

## Published compatibility data precedes queue activation

After booting, the firmware writes a 64-byte compatibility record at byte offset `40` of its OS initialization page (`0xc0fe0000`) and sets byte `56` (the `updated` flag) to `1`. The worker polls byte `56`, acquires all 64 bytes once it reads `1`, and verifies that byte `56` remains `1`. Firmware must publish the record before setting byte `56` and keep it immutable for that boot epoch.

Both the hardware and firmware revision blocks inside the record must declare layout version `3` and BVNC `36.56.104.183` (Branch, Version, Number of scalable units, Configuration). The controller saves all 64 bytes in `compatibility[]` for diagnosis, recording processor version, software build, build options, and OS count without gating admission on them, and ignoring padding. This runtime handshake runs in addition to build-time firmware SHA-256 verification and the backend's direct hardware identity read.

Once compatibility passes, the worker activates the Kernel Command Control Buffer (KCCB) and submits one 88-byte zero-filled health-check command (type `115`). Completion is checked in one of two ways.

- **Executed-count mode (used on the A733).** Calling `pvr_gpu_control_count_executed()` before compatibility completes registers a callback reading `kccb_cmds_executed` at OS data `+568`, matching upstream Linux (`pvr_watchdog_kccb_stalled`). The health check completes when the executed count advances by `1` and the KCCB read offset passes the command, after which `pvr_ccb_settle()` frees the slot (requiring any nonzero return word to be `1`). This mode is required on the A733 because the pinned open firmware leaves the return word at `0` for health checks ([firmware-stop design](designs/gpu-firmware-stop.md)).
- **Return-slot mode.** Without `pvr_gpu_control_count_executed()`, the controller waits for the return word to equal `1` (executed, with neither cleanup-busy nor poll-failure bits set).

One absolute microsecond deadline covers compatibility publication and the startup health check, with a clock check before entering `READY` so a late completion is rejected. The startup health check executes once per GPU `OPEN`.

## Interrupt handling drains a bounded amount of work

On the MIPS firmware processor, interrupt status sits at register `0x08a8` bit `0`, and writing `1` to `0x08b0` acknowledges the interrupt. Each call to `pvr_gpu_control_poll(control, event_budget)` (with `event_budget` from `1` through `31`) performs a fixed bound of work.

1. Read `0x08a8` and, if bit `0` is set, write `1` to `0x08b0` before draining events.
2. Receive and dispatch up to `event_budget` copied 88-byte Firmware Command Control Buffer (FCCB) events.
3. Run one KCCB command-return scan.
4. Re-read `0x08a8`.

The poll returns `PVR_GPU_CONTROL_AGAIN` whenever the event budget is exhausted or `0x08a8` bit `0` is set again, and it still checks the FCCB even when `0x08a8` bit `0` starts clear so events that arrived during acknowledgement are never stranded. During startup activation, a poll also advances queue activation, health submission, or health collection.

The Generic Interrupt Controller (GIC) top-half handler (`pvr_gpu_service_interrupt` in [gpu-interrupts.md](gpu-interrupts.md)) runs outside this module, masking Shared Peripheral Interrupt (SPI) 95 and waking the worker whenever event servicing is needed. Event handlers must be bounded and non-reentrant. In `pvr_gpu_service.c`, statistics updates (type `107`) update per-session counters, free-list grow (type `103`) and context resets (type `105`) route to replay/Vulkan/compute handlers, and GPU restart requests (type `109`) trigger recovery. Unknown event IDs, firmware page faults (type `112`), missing handlers, or failed handlers latch `PVR_GPU_CONTROL_FAILED` while retaining `last_event[]` for diagnosis.

## A service fault stops subsequent queue access

Before making any clock or device callback, `pvr_gpu_control_poll()` verifies that the underlying `pvr_ccb` queue is still healthy. If another producer failed the queue, control immediately latches `PVR_GPU_CONTROL_EXTERNAL`. Any control failure records `failed_phase` and `failed_line`, calls `pvr_ccb_abort()` without touching hardware, and blocks all further queue and interrupt I/O while preserving already-collected return tokens.

`pvr_gpu_control_retire()` transitions a `READY` controller and its queue to `RETIRED` without I/O after the power-off handshakes in [GPU shutdown](gpu-stop.md). `pvr_gpu_control_abort()` can still latch a subsequent hardware-teardown or platform-OFF fault from `RETIRED` to `FAILED`. Neither retirement nor abort stops hardware or authorizes releasing device-visible memory on its own.

## Footprint and retained host evidence

The standalone control unit-test suite (81 fault cases, compatibility/revision checks, bounded event batches, interrupt races, and upstream reference comparison) was retired from the active suite, with recorded results preserved in [gpu-control.jsonl](evidence/gpu-control.jsonl) and [gpu-firmware-stop.jsonl](evidence/gpu-firmware-stop.jsonl). Active host models (`gpu-service-model`, `gpu-irq-model`, `checks/pvr-gpu-flush.py`, `checks/gpu-queue.py`) and physical board runs ([GPU status](status/gpu.md)) exercise `pvr_gpu_control.c` on every GPU open and close.

In the standalone Clang 21 AArch64 build (`-mstrict-align -ffreestanding`), `pvr_gpu_control.c` compiled to `2,060` bytes of text and read-only data (up from `1,868` bytes before retirement/abort hooks) with zero writable static data, and `pvr_ccb.c` compiled to `3,372` bytes. Individual stack frames measured `64` bytes for init, `144` bytes for poll, and `32` bytes per helper, excluding nested queue and callback frames.
