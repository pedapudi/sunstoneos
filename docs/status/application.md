# Applications and development execution

**Status: implemented.** The FreeRTOS application kit links one trusted EL1
application into the A733 OS image. The init hook configures the main task and
its supervision window. The main task starts when volume startup settles.
Device services start on demand and the application reads inputs from FAT32.
[Application guide](../application-guide.md)

The application reports progress to the watchdog supervisor and publishes its
result with `ss_finish`. The bench runner waits over USB0, requests `halt`,
reads the result and diagnostics from halted RAM, and requests `reboot usb`.
The reset returns to FEL and loses DRAM. A board failure such as `ss_fail` leaves
the first failure in retained RTC breadcrumbs and ends at the watchdog.
[Current stop and failure contract](../designs/failure-return.md)

**Host-checked scope.** The application ABI checks cover image composition and
entry points. The QEMU OS checks cover startup, heap and task behavior, and
the exception path. Owner-specific checks cover bounded halt and retirement.
These checks exercise different contracts from the physical launch, transport
and recovery sequence.
[ABI checks](../../checks/sunstone-app-abi.py) ·
[QEMU checks](../../checks/qemu-os-boot.py) ·
[Owner audit](../designs/failure-return-audit.md)

## Capabilities

| Capability | Board evidence and limit |
| --- | --- |
| Application without a manifest | On port 3-3, the default-placement test published 48 bytes after ten deadlines 100 ms apart. The maximum measured lateness was 32 µs. Separate frozen images returned the 1 MiB hello-compute checksum, a GPU add with checksum 8840, the 90-frame CPU recognizer reference and a joined NPU result with zero wrong bytes. See entries `1796718735627560831-5f6246db` and `1796824485477820728-1d10e1d7` through `1796824600270895971-a87f22a4`. [Records](../evidence/application.jsonl) |
| CPU recognition and replay | Six fresh paced replay runs of image `d789333c6090` on port 3-1 matched the recording and collected thermal samples. Separate corpus images preserved all 32 CPU text references at about 0.028× real time in aggregate. The default-pin control for that series recognized a 29.84-second clip in 990.664 ms. The 90-frame image `326405a81043` returned exact output on port 3-3 with 96.166 ms of compute. [Paced runs](../evidence/mimus.jsonl) · [Corpus scope](mimus-cpu.md) · [Application records](../evidence/application.jsonl) |
| Allocation from the memory ledger | Port 3-3's December 11 CPU-only allocation diagnostic acquired and returned 256 MiB and 1 GiB extents from callers with A55 and A76 affinities. Its 1 GiB acquisitions took 93.0–93.1 ms with zero cache-clean time. The run used image `1237b4d2780f`. The current allocator zeroes on the calling task's core and ordinarily leaves the released address in the kernel's identity map. [Records](../evidence/application.jsonl) · [Allocator](../../apps/os/large.c) |
| Accelerator recognition | The 512-frame NPU case preserved formatted text and feature checksums and measured 250.7 ms against 599.4 ms of CPU compute for its input. The measured GPU recognition case preserved exact output and took 327.476 ms against 135.474 ms on the CPU. These are workload-specific measurements. [NPU scope](npu.md) · [GPU scope](gpu.md) |
| Concurrent CPU, GPU and NPU | On 3-1 the [small sweep](../designs/concurrent-accel.md#sustained-progress) verified 60 intervals of progress, phase-final outputs, five fresh thermal channels and retirement. Five streams reduced GPU and NPU rates by 51% and 52% against a one-second control. These are small vector-add and ReLU jobs. [Record](../evidence/latency.jsonl) `1797899990885859274-de5a7821` |
| Failure after useful work | Three November frozen images on port 3-3 returned to FEL without a watchdog reset under the warm-return implementation. The images cover GPU failure after two completed jobs, a recognition failure with the NPU queue open, and a failure after a verified 512 MiB read. These records establish owner retirement in those images. The current USB0 halt/read/reboot sequence has a different host and reset contract. [Warm-return records](../evidence/failure-return.jsonl) · [Current contract](../designs/failure-return.md) |
| Card startup and management | Port 3-3 has a scoped autonomous slot boot with a published result and a separate remembered-network SSH run with a DHCP lease at 2.968 s from reset. The Wi-Fi startup measurement is for image `6eb4b70cc997` and its configured access point. [Card startup](storage.md) · [Wi-Fi timeline](../evidence/radio.jsonl) · [SSH functions](ssh.md) |

## Open work

1. Qualify the current image's full bench sequence with a small result, a
   separate injected application failure and a started device through halt.
   Record the result read, first failure, owner retirement and return to FEL
   for the relevant cases. Use the existing [hello-compute](../../apps/hello-compute/main.c)
   and [failure controls](../designs/failure-return.md).
2. Measure control-task wake latency and completion deadlines with actual
   sensor I/O, concurrent inference and management traffic. Keep allocations
   outside the control loop, measure bounded queue backpressure and include
   startup, disconnect and stop. Finite timing and empty-port results alone
   cover narrower conditions. [Scheduler scope](scheduler.md) · [USB scope](usb.md)
3. Run live audio capture through the same recognition pipeline and qualify
   end-to-end latency, sustained operation, accelerator restart and concurrent
   thermal behavior. Separate volume/model load, input collection, compute and
   output publication. The recorded CPU corpus establishes compute parity and
   throughput for its images. Live microphone and headset qualification require
   the peripherals and admitted capture paths. [Audio scope](audio.md)
4. Match the memory API to actual CPU mapping semantics. For CPU-only read
   requests the allocator keeps the shared mapping writable, and release usually
   leaves the identity mapping in place. Either give those flags enforceable
   semantics or narrow the public contract to the GPU protection it implements.
   Remove `ss_large_attach` after the diagnostic drops its redundant call.
   Creation already tags application tasks, and retagging an OS task can make
   the stop suspend it as if it belonged to the application.
   [Memory implementation](../../apps/os/large.c) · [Task tagging](../../include/os_space.h)

## Evidence

Board results are records in `docs/evidence/application.jsonl`; add one with `tools/evidence.py add`.
