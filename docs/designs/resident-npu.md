# Resident NPU ownership and recovery

Applications open the Neural Processing Unit (NPU) service through `ss_npu_open` ([application ABI](app-abi.md)), sizing the [NPU memory pool](npu-resources.md) for graphs, tensors, and queue entries. While the synchronous service can reopen after a local stop, a resident direct queue lasts for one session per boot and requires its producer task to be pinned to `ss_npu_core()` before opening.

## Completion and timeout

Each queued job has a 1-second hardware execution deadline covering every fetch and the post-interrupt wait for full hardware idle. [`drivers/npu/npu_runtime_queue.c`](../../drivers/npu/npu_runtime_queue.c) verifies both the completion event and idle state before completing a fence. If no interrupt arrives, the [idle clock owner](npu-idle-power-owner.md) enforces the same deadline.

Any timeout permanently fails the queue. [`runtime/npu_app_queue.c`](../../runtime/npu_app_queue.c) wakes the producer once on failure, and late interrupts cannot complete the failed fence or launch further work. Because timeout alone cannot prove DMA has stopped, the driver retains the job and its buffers. On normal completion, releasing a receipt frees ring slots, and the CPU may access tensor buffers only after acquiring the handle ([`include/sunstone_npu_queue.h`](../../include/sunstone_npu_queue.h)) following the last use of all linked buffers.

## Thermal control and supervision

Passive CPU cooling allows NPU jobs to continue. Stale thermal readings pause new dispatches until all five sensors refresh, and persistent staleness or a critical trip requests a terminal stop. [`apps/os/npu-queue.c`](../../apps/os/npu-queue.c) blocks new submissions, waits for the active job within the stop deadline, and hands the device back for local stop only after a verified drain.

Outside shutdown, a contained fault marks the NPU unavailable while the OS keeps running, whereas loss of interrupt-mask control risks the shared GIC and ends the boot. During shutdown, [`apps/os/quiesce.c`](../../apps/os/quiesce.c) records any fault, and a retained queue blocks clean-stop certification.

The [supervisor](../../apps/os/services.c) enforces a 5-second progress window on active NPU clients while tracking blocked waits separately. After a clean close, a suspended client needs no further reports as long as its published result, live interrupt state, and worker state still prove clean stop (a late interrupt invalidates that proof).

## Card boot and open work

On card boots ([boot slots](../boot-slots.md)), applications read graph packs and inputs from FAT32 while stage 2 checks [DMA-capable devices](../remote-writers.md) and [NPU startup](../npu-startup.md) verifies the SRAM route, resets, and PLL. Current [NPU board results](../status/npu.md) cover USB ROM launches. Card-booted inference and recovery after a watchdog reset mid-job remain unverified, including the state of the [shared SRAM route](npu-sram-route.md) at ROM entry after reset.
