# Engineering review for robotics and multimodal inference

**21 December 2026.** This review uses the implementation, retained board
results and host fixtures. The failure paths below are findings from source
inspection unless a board record is cited. The proposed workloads have yet
to run as complete systems. See the [handoff](../handoff.md#subsystem-status)
for the evidence behind individual capabilities.

Start with ownership. A robot needs to know which sensor reading drove an
output and whether it arrived on time. A vision application needs to know
when the camera can overwrite a frame. Both fail if a completion belongs to
an earlier request or if a timeout frees memory still in use.

| Order | Change | Evidence that would settle it |
| --- | --- | --- |
| First | Hold allocations through device retirement and preserve stop failures | Force a late completion. The next request cannot overwrite a live buffer or inherit the old completion |
| In parallel | Fix completion ownership, startup reporting and network recovery | Two callers cannot claim one result. USB explains why a service is unavailable. The application survives loss of Wi-Fi |
| Then | Exercise control and inference together | Attribute missed deadlines and dropped frames to specific waits, transfers or work. Verify the outputs |
| After that | Tune placement, copying, batching and clocks where the workload warrants it | Compare equal work, including queueing time, correctness and the temperature reached |

## Protect active buffers and stop writers

**A valid address can outlive its allocation.** In the [memory ledger](../../apps/os/large.c),
`os_large_extent` checks a range. Another task can release and reuse that
allocation after the check. A device mapping alone does not hold the ledger
entry. Extend the existing GPU lease mechanism to [G2D and scanout](../status/display-g2d.md)
and [deinterlacing and encoding](../status/video.md). Acquire the hold while
checking the extent. Release it after the last DMA access and cache handoff.
Make the hold identify the allocation generation so a late release cannot
affect a replacement at the same address.

- In [display.c](../../apps/os/display.c), keep the current and pending surfaces
  separate. A flip timeout can leave a command pending. Protect its command
  page and both surfaces until the flip completes or the engine stops.
  Return shutdown failure to the caller when the owner records a fault.
- In [camera.c](../../apps/os/camera.c), retire the waiter on stop and carry
  a stream generation in frame tokens. A delayed release from the previous
  session must fail. In [video_encode.c](../../apps/os/video_encode.c),
  contain the engine before returning failed buffers for reuse.
- Apply the same ordering to [audio DMA startup](../../apps/os/audio.c)
  after enable and to [NVMe stop](../../apps/os/nvme.c) after a failed port
  close. Keep the buffers reserved if the driver cannot prove that the
  device stopped. Inject the failure in the existing owner model first.

**Distinguish a halted console from a stable memory image.**
[Stop supervision](../../apps/os/cpu-return.c) can publish `halted` after
an owner overruns its deadline. The console and thermal service remain live.
[USB memory reads](../../apps/os/usb0.c) check halt and memory type. Report
the owner failure and refuse a snapshot of a region whose writers may still
be active. Preserve the reset command so a failed stop remains recoverable.

**Bind a write to the approved card.** The [runner](../../tools/board_images.py)
checks admission. The [SD owner](../../apps/os/sd_owner.c) derives a fence
from the card it opens. Carry the expected card identity across that handoff
and reject a swap before enabling writes. Check the mismatch in a fixture
without writing either board. Keep the partition and slot fences. Use the
[sector counter](../status/storage.md) to compare one settings save with
the same save split across multiple queue drains before changing flush policy.

## Measure a control loop

The [10 kHz interrupt](../status/scheduler.md#capabilities) reached 3.0 µs
at p99.99 and 3.6 µs maximum with Mimus running. That profile reserved the
timer and omitted the streaming load. In separate 1, 2 and 4 kHz task tests,
p99.99 was 19.7–24.5 µs against a 10 µs target. A task can meet the
[regression allowance](../status/latency.md) and still miss that target.

1. Reserve a quiet core with [the real-time declaration](../designs/scheduler-realtime.md).
   Preallocate a sensor transaction. Time sampling, I2C completion, task
   dispatch, computation and the PWM or GPIO latch on an observable output.
   Count missed periods and stale readings alongside the worst delay.
2. Fix [I2C result ownership](../../apps/os/i2c.c) before sharing a bus.
   Two consumers can see `DONE`, copy one result and both store `FREE`.
   A late store can erase a newer submission. Bind retrieval to the submitting
   task or make claiming the result atomic. Wake the waiter for its bus.
3. Add camera traffic and inference, then inspect queue dwell, owner CPU
   time, interrupt masking and [lock waits](../status/scheduler-locks.md)
   at the worst transition. Priority donation can speed up an owner.
   Earlier FIFO requests still run first. Bound work per request before
   changing scheduler policy.

Use the demonstrated 1 ms camera interrupt moderation as a starting point.
An [earlier 40 µs experiment](../status/driver-realtime-audit.md) put the USB
host and PMIC owners together on CPU0 and saw 1,019 ms without PMIC progress.
The current host owner can move between eligible A55s. Record where it ran,
CPU0 interrupt cost and PMIC progress before attributing a stall to that
earlier configuration. Leave the normal per-core timers enabled.

## Run a media pipeline

Start with [USB MJPEG](../status/usb.md), which has streamed 1080p30 on the
board. Gather a compressed frame for [JPEG decoding](../video-decode-os.md),
convert and scale with [G2D](../status/display-g2d.md), submit a prepared
[NPU graph](../status/npu.md) and publish a timestamped result. Pair frames
with recorded PCM by timestamp until a microphone is available. This tests
the consumers while [MIPI capture](../status/camera-isp.md) awaits a sensor.

Use a bounded pool with one completion per downstream user. When the pool
fills, drop an obsolete unclaimed video frame and count it. Preserve audio
ordering and report gaps. Record capture-to-result time, oldest queued frame,
bytes copied and peak live memory. Compare pixels and model output with a CPU
reference. Unplugging the source must retire the pipeline without releasing
an active buffer. These decisions can live in the application using existing
task and device interfaces.

**Shared memory can dominate.** In [run 1794707177945351013-cb244af9](../evidence/latency.jsonl),
adding five CPU memory streams at 6.46 GB/s to concurrent GPU and NPU work
produced the following change. The run returned with zero output mismatches
and missed its performance predictions.

| Operation | Both accelerators | With CPU streams | Longest completion wake with streams |
| --- | ---: | ---: | ---: |
| GPU vector add | 7,344 jobs/s | 3,512 jobs/s | 17.042 µs |
| NPU ReLU | 175,536 jobs/s | 81,744 jobs/s | 9.958 µs |

These small jobs establish contention. A model's slowdown depends on its
traffic. Reuse resident tensors and avoid full-frame copies first. Assign
A76 workers explicitly where CPU work dominates. Measure the cost of
zeroing large allocations outside the control path. Then adjust batch size
within the frame deadline. [Empty GPU jobs](../status/gpu.md) cost 103.167 µs
median for a serial round trip versus 15.009 µs per job in chains of eight
and 3.714 µs in chains of 64. Waiting to fill a batch can erase that saving.

For the NPU, align the [queue header](../../include/sunstone_npu_queue.h)
with the [per-fetch bound](../designs/npu-resources.md#joined-command-sequences).
The 524,280-byte limit applies to one fetch. Physical coverage of joined
jobs stops short of a fetch transition. Inspect clocks, temperatures and
throttling during useful work. [A lowered CPU trip](../status/power-thermal.md)
proved a policy response. Live accelerator changes and sustained protection
at the production thresholds still need evidence.

## Keep the system reachable

- **Recover locally.** Keep the control loop independent of network startup.
  The [controlled reconnect](../status/radio.md) opened TCP after 2.506 s.
  Exercise access-point disappearance and a channel change. Publish association,
  DHCP and socket state separately. Recreate failed sockets after the lease
  returns. Give telemetry an explicit drop policy. [UDP send](../../include/sunstone_udp.h)
  offers no wake when space returns. Reject payloads above the IPv4 UDP limit
  before queueing, and arm and recheck whole-packet capacity for lossless users.
- **Make status reliable.** Publish a consistent [Wi-Fi snapshot](../../apps/os/wifi-status.c)
  instead of racing ordinary fields behind a sequence counter. Serialize
  [locale](../../apps/os/os-locale.c) changes and report when a restart is needed.
  In [Bluetooth](../../apps/os/bluetooth.c), distinguish task work from an IRQ
  before consuming its timestamp. Otherwise a task wake can count an old IRQ.
- **Show why login failed.** Accepting `ss_ssh_serve` configures a service.
  Expose listener readiness or the terminal startup error over USB. Keep
  network login opt-in. Share the existing setup handlers across images that
  offer a local console, and list only linked commands in [help](../../apps/os/ssh-info.c).
  In [USB setup](../../tools/sunstone.py), hold one port for the whole update
  and identify which fields were saved if it stops halfway.
- **Make application contracts explicit.** Document which task consumes a
  completion, which call can wait and who joins workers before `ss_finish`.
  Align [public memory flags](../../include/sunstone_app.h) with the
  [single EL1 address space](../memory-protection.md). A read request alone
  cannot make an ordinary allocation immutable. Keep heap growth distinct
  from buffers the application can release.

## Spend fewer board runs on development

1. Remove the stale `queue-gemm` selection in [the build](../../cmake/a733-os.cmake)
   if it has no registered application. Resolve external application checkouts
   only when selected. A first [hello build](../os-image.md) should stand alone.
2. In the [board runner](../../tools/board.py), distinguish transport return,
   command status and the expected result. An intentional refusal needs its
   own expectation. A successful leave must preserve earlier errors. In the
   [evidence tool](../../tools/evidence.py), keep decoder failures separate
   from performance predictions. Cover these cases with saved transcripts.
3. Treat `README.md` like the other documentation for check selection.
   Today its path requests a supervised OS build even for a prose edit.
   Include its links in the documentation check before changing the rule.
   Reuse a compatible checkout and build directory for incremental changes.
4. Use the [affected checks](../landing.md) once per integration. Reuse the
   same dependency index when comparing a tip with several prior results.
   Reserve a board for questions that depend on a physical signal, contention
   or timing. Retain the image identity, input and measured result so another
   reviewer can answer the next question without repeating the run.
