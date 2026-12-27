# Applications and development execution

**Status** — Implemented. The FreeRTOS application kit links one trusted
Exception Level 1 (EL1) application statically into the A733 OS image. The
init hook configures main-task placement and supervision, `<name>_main`
starts once FAT32 volume startup settles, optional device services activate
on first call, and inputs are read as files.
[Application guide](../application-guide.md)

The main task reports progress to the watchdog supervisor and publishes its
result through `ss_finish()`. On the bench, the runner waits over USB0,
requests `halt`, reads results and diagnostics from halted RAM, and sends
`reboot usb` to return to Allwinner's FEL USB loader (losing DRAM). A board
failure such as `ss_fail()` saves the first failure in retained real-time
clock (RTC) breadcrumbs and resets via the watchdog.
[Current stop and failure contract](../designs/failure-return.md)

**Host-checked scope.** Application binary interface (ABI) checks verify
image composition and entry points. QEMU OS checks cover startup, heap and
task behavior, and exception handling. Owner-specific host tests verify
bounded halt and retirement. Software checks test different contracts from
physical USB launch, transport, and board recovery.
[ABI checks](../../checks/sunstone-app-abi.py) ·
[QEMU checks](../../checks/qemu-os-boot.py) ·
[Owner audit](../designs/failure-return-audit.md)

## Capabilities

| Capability | Board evidence and limit |
| --- | --- |
| Developer checkpoint | At `d08fa6708`, 3-1 returned Adler-32 4092261806 for 1 MiB. Removing the input triggered application error 2 and a watchdog reset to FEL. Restoring the input gave the same checksum with the same image. On 3-3, ten GPU open, submit and close cycles and one peer job completed with checksum 8840. [Results](../evidence/application.jsonl) · [Failure](../evidence/failure-return.jsonl) · [GPU](../evidence/gpu-compute-queue.jsonl) |
| Application without a manifest | On port 3-3, the default-placement test published 48 bytes after ten deadlines 100 ms apart with 32 µs maximum lateness. Separate frozen images returned the 1 MiB `hello-compute` checksum, a graphics processing unit (GPU) add with checksum 8840, the 90-frame CPU recognizer reference, and a joined neural processing unit (NPU) result with zero mismatched bytes (`1796718735627560831-5f6246db` and `1796824485477820728-1d10e1d7` through `1796824600270895971-a87f22a4`). [Records](../evidence/application.jsonl) |
| CPU recognition and replay | Six fresh paced replay runs of image `d789333c6090` on port 3-1 matched the recording and captured thermal rows. Separate corpus images preserved all 32 CPU text references at about 0.028× real time in aggregate (the default-pin control recognized a 29.84 s clip in 990.664 ms). The 90-frame image `326405a81043` returned exact output on port 3-3 in 96.166 ms of compute. [Paced runs](../evidence/mimus.jsonl) · [Corpus scope](mimus-cpu.md) · [Application records](../evidence/application.jsonl) |
| Allocation from the memory ledger | Port 3-3's December 11 CPU-only allocation diagnostic (`1237b4d2780f`) acquired and released 256 MiB and 1 GiB extents from Cortex-A55 and Cortex-A76 tasks, completing 1 GiB acquisitions in 93.0–93.1 ms with zero cache-clean time. The allocator zeroes on the caller's core and normally leaves released addresses in the kernel identity map. [Records](../evidence/application.jsonl) · [Allocator](../../apps/os/large.c) |
| Accelerator recognition | The 512-frame NPU case preserved formatted text and feature checksums in 250.7 ms compared with 599.4 ms on CPU. The measured GPU recognition case preserved exact output in 327.476 ms compared with 135.474 ms on CPU. Both figures apply to their specific workloads. [NPU scope](npu.md) · [GPU scope](gpu.md) |
| Concurrent CPU, GPU and NPU | On 3-1, the [small sweep](../designs/concurrent-accel.md#sustained-progress) verified 60 progress intervals, phase-final outputs, five fresh thermal channels, and clean retirement (`1797899990885859274-de5a7821`). Five memory streams slowed small vector-add and ReLU GPU and NPU rates by 51% and 52% relative to a one-second control. [Record](../evidence/latency.jsonl) |
| Failure after useful work | Three November frozen images on port 3-3 returned to FEL without a watchdog reset under the earlier warm-return path, covering GPU failure after two jobs, recognition failure with the NPU queue open, and failure after a 512 MiB read. Those runs establish owner retirement in those images, whereas the current USB0 halt, read, and reboot path has a separate reset contract. [Warm-return records](../evidence/failure-return.jsonl) · [Current contract](../designs/failure-return.md) |
| External physics engine | On 3-1, native MuJoCo 4.2.0 replayed a six-axis arm and a floating quadruped with four foot contacts. Both matched desktop joint samples and selected the same hold. Two A76 tasks scored three quadruped holds in 96 ms, against 145 ms serial. On 3-3 two three-second grip trials took 374 ms and two six-second stance trials took 1.152 s. The arm held the marker only with sufficient friction. The quadruped recovered from a simulated lateral push. On 3-1 one A76 computed 34,000 steps of a 17 s walk in 1.780 s. The body advanced 77.9 mm over four swings. Eight metrics agreed with the desktop within 10⁻¹² in SI units. Terrain and state were known. [Captures and limits](../evidence/application.jsonl) |
| Card startup and management | Port 3-3 has a scoped autonomous slot boot with a published result and a separate remembered-network Secure Shell (SSH) run reaching a Dynamic Host Configuration Protocol (DHCP) lease in 2.968 s from reset (`6eb4b70cc997` on its configured access point). [Card startup](storage.md) · [Wi-Fi timeline](../evidence/radio.jsonl) · [SSH functions](ssh.md) |

## Open work

1. Exercise a requested halt with device work still in flight. Verify
   retirement, readback eligibility and FEL return using the
   [failure controls](../designs/failure-return.md).
2. Measure control-task wake latency and completion deadlines under live
   sensor I/O, concurrent inference, and management traffic. Keep
   allocations outside control loops, measure queue backpressure, and cover
   startup, disconnect, and stop. [Scheduler scope](scheduler.md) ·
   [USB scope](usb.md)
3. Run live audio capture through the same recognition pipeline and qualify
   end-to-end latency, sustained operation, accelerator restart, and
   concurrent thermal behavior, reporting volume/model load, capture,
   compute, and publication separately. Live microphone and headset runs
   require physical peripherals and admitted capture paths.
   [Audio scope](audio.md)
In the [shared EL1 mapping](../../include/sunstone_app.h), CPU access flags
describe intended use. Release ends ownership and can leave the address
mapped. [Task tags](../../include/os_space.h) distinguish application workers
from OS services at shutdown.

## Evidence

Board results are recorded in `docs/evidence/application.jsonl` and added
with `tools/evidence.py add`.
