# SunstoneOS subsystem index

Device-owner notification changes have passing NPU recognition, thermal capture,
GPU lifecycle, read-only SD and CPU/background records in
[NPU](evidence/npu-owner-events.jsonl), [thermal](evidence/thermal-owner-events.jsonl),
[GPU](evidence/gpu-owner-events.jsonl), [SD](evidence/sd-owner-events.jsonl) and
[other-owner evidence](evidence/other-owner-events.jsonl). Physical DMA and I2S
validation needs current nonsecure DMA access authority. Headset validation
needs an accessory and admitted input; the radio's implemented 25 MHz mode does
not meet the vendor-rate requirement. [Remaining provider waits](designs/remaining-owner-waits.md)
cover Type-C, GPIO power, PMIC and legacy diagnostics.

SunstoneOS runs FreeRTOS on the Orange Pi Zero 3W/A733. The
[accepted objective](goal.md) requires complete usable hardware and native
applications. No subsystem has complete physical qualification.
[The hardware inventory](hardware.md) defines required functions independently
of application use. Update current state in the subsystem files below. Each
subsystem file is a short summary whose board results are machine-readable
records in `docs/evidence/`; [the evidence rules](evidence.md) give the one-command
workflow, and `docs/history/` holds the superseded prose.

<a id="board-state-and-recovery"></a>
<a id="coordinator-launch-and-capture"></a>

The coordinator establishes live identity, permissions, per-port lock and failed
instance state before queue operations. Saved USB descriptors do not prove ROM
execution. Preserve both microSD cards; neither board has eMMC or UFS populated.
[The runner](board-runner.md) owns launch admission and bounded recovery.

## Subsystem status

Implemented means code exists. Board-qualified scope applies only to its named
inputs, operation and cleanup. Blocked functions state the missing prerequisite
in their subsystem file; host evidence establishes no physical qualification.

- [CPU](status/cpu.md): implemented; bounded eight-core workloads pass. Boot task reporting and trace enumeration have focused host evidence. Scheduler masking and wake timing, sustained load and thermal/fault recovery remain open; use the current [latency status](status/latency.md).
- [Memory/DMA](status/memory-dma.md): implemented; DRAM restoration passes on both boards, while full-map memory and device DMA qualification remain open.
- [Power/thermal](status/power-thermal.md): implemented; finite observations and rail normalization pass, while transitions and protection remain unqualified.
- [GPU](status/gpu.md): implemented; six finite queue workloads, restart, injected-timeout recovery and exact recognition pass on port 3-3. Recognition takes 327.476 ms against 135.474 ms CPU-only. Graphics and thermal recovery remain unqualified.
- [NPU](status/npu.md): implemented; startup, inference, model switching, SDK access, a 200-job sustained run, local restart and the resident queue (10.25 µs p50 per job, 26,925 jobs/s) pass. Eight-core concurrency, idle gating and repeated lifecycle remain open.
- [USB](status/usb.md): implemented; returning USB0 exchange passes. With TYPEC24 empty, the source-disabled control, a one-second 5 V pulse and a ten-second hold return normally on port 3-1 (rise 6.8 ms, fall under 2 ms). No USB peripheral is attached.
- [Storage](status/storage.md): implemented; scoped PIO/DMA reads pass, while SDR104, writes and autonomous card boot remain unqualified.
- [Radio](status/radio.md): implemented; fitted wiring, top-rate SDIO, returning shutdown and physical interoperability remain blocked.
- [Display/G2D](status/display-g2d.md): implemented; physical output, watchdog return and recovery remain unqualified.
- [Video](status/video.md): implemented; codec/deinterlace output, drain and numerical device behavior remain unqualified.
- [Audio](status/audio.md): implemented; internal I2S0 loopback, cyclic cancellation and drain, and raw-ring overrun pass on port 3-3. External microphone and headset operation remain unqualified.
- [Camera/ISP](status/camera-isp.md): implemented; no camera is attached. The ISP control with the 324 MHz video PLL passes; IRQ replay and the pixel comparison remain open. Sensors sit behind a class interface (`include/camera_sensor.h`).
- [Buses/RTC](status/buses-rtc.md): implemented; exposed I2C empty-bus scans, PMIC reads, RTC progression and watchdog records pass. The public serial service is host-tested; external UART, I2C and other peripheral qualification remains open.
- [Security](status/security.md): implemented; CE exclusion, private memory, entropy evidence and returning execution remain blocked.
- [PCIe](status/pcie.md): implemented; no endpoint is available for physical qualification.
- [Application](status/application.md): implemented; paced recognition with thermal capture passes six fresh sessions. All 32 corpus recordings run exactly on the CPU at 0.028× real time aggregate; the default source pins reproduce one recording at 0.0332× on the board. Accelerator and autonomous execution remain open. [The application guide](application-guide.md) explains how to write, build and run an application.

## Decisions for the owner

Each item below waits for the owner of the boards and the project. Nothing in this list blocks the other work, except
where an item says so. Recorded on 2026-11-15.

1. **How long the SD owner may hold the application's main task without the watchdog noticing.**
   - *Context.* Since 2026-11-15, the SD owner task (`apps/os/sd_owner.c`) exists from OS start and opens the card
     on the first storage call. When the main task waits for a storage request, it declares itself blocked to the
     supervisor until `OS_SD_PIECE_BOUND_US` (`apps/os/sd_hw.h`) has passed. That bound covers one write piece after
     one loader read. Past it, the wait goes on undeclared, and the supervisor stops renewing the watchdog one
     progress window later.
   - *Why it matters.* The write enable re-reads the backup sectors, and the close, or a piece that needs recovery,
     can outlast the bound. Such a request could reset the board with the card in the middle of a write.
   - *Options.* (a) Give each request kind its own bound, taken from its measured worst time, in `post`. The
     watchdog then still catches a hung request. (b) Declare every storage wait blocked until the session deadline.
     That is simpler, but a hung request keeps the board alive until the session ends. The recommendation is (a).
   - *Blocks.* The board run in item 2. The work is item 12 of [storage open work](status/storage.md).
2. **Reconnect port 3-3.** The board on USB port 3-3 is off the bus and needs a physical replug.
   - *Waiting on it.* The board qualification of the SD owner created at OS start: `storage-write-test` mode 6 on
     the scratch card, predicted to match run `1794607200843702122-d2ed7876`
     ([storage status](status/storage.md), item 11). Settle item 1 first, because the run writes to the card.
   - *Unaffected.* The board on port 3-1 runs every other stage.
3. **Old radio results that may hold the names of nearby networks.**
   - *Context.* Before commit `691e349e2` (2026-11-14), the radio image's scan record kept each access point's
     network name (SSID). The image now records only the access point's hardware address, frequency and signal
     strength. `tools/radio_result.py` refuses a record that carries any name bytes, and `tools/evidence.py` keeps
     addresses out of committed evidence. Nothing from those old results is in the repository.
   - *What remains.* 28 radio runs from before that commit keep their results in the local board queue,
     `~/.cache/sunstoneos/board-queue/entries/<run>/run/`: 27 runs from 2026-11-03, submitted by the radio staging
     work, and one from 2026-11-14. No one has opened them to check which of them hold names.
   - *Options.* Delete those runs' result files, or keep them as they are. An earlier report called them
     "the 11-06 results"; the queue holds no radio run from that date.
4. **Whether CPU0 is held to the real-time bar.**
   - *Current ruling (2026-11-14, reversible).* CPU0 is the service core. It runs the scheduler tick, the PMIC,
     RTC and supervisor services, the expiry of precise deadlines, and the USB2 and radio owners when an image
     builds them (`include/os_space.h` gives OS service tasks CPU0 by default). The latency bar applies to cores
     1-7. It takes the worst busy wake over the whole busy phase, including the first wake after a load step, as
     the maximum over three runs. A candidate passes when that maximum is at most the baseline's plus 1 µs. CPU0 is
     still measured and reported.
   - *Why.* The robots' load changes in steps, and with the services on one core the other seven can be judged on
     worst-case wake latency. CPU0's own longest busy wake in the NPU load stage was 44.96 µs with the NPU running
     and 50.79 µs without ([latency status](status/latency.md)).
   - *If reversed.* The services would need to move to other cores or have bounded run times, and the bar would
     include CPU0, which today misses it.

<a id="open-branches"></a>

## Development follow-ups

Three focused workstreams remain active:

- [Scheduler waits and task reporting](https://github.com/pedapudi/sunstoneos/issues/13): the boot-reporting correction and interrupt-encoding guard are host-tested. Owner-local precise waits, keyed expiry completion and the saved race/latency diagnostics still need integration and qualification.
- [Public UART service](https://github.com/pedapudi/sunstoneos/issues/14): the API, stream engine and owner lifecycle are host-tested and the native loopback image builds. Physical internal loopback, header I/O and electrical behavior remain unqualified.
- [Joined NPU application submissions](https://github.com/pedapudi/sunstoneos/issues/15): preserve the sequence-registration draft while adapting it to current resource declarations, tensor ownership and power-owner behavior.

[Full tickless idle](https://github.com/pedapudi/sunstoneos/issues/16) and [larger read-only SD DMA transfers](https://github.com/pedapudi/sunstoneos/issues/17) are deferred behind correctness and required device functionality.

The [source-preservation inventory](history/worktree-preservation-20261204.md) records original branches, named detached tips, ten source checkpoints and the verified backup bundle. Intermediate scheduler and shutdown work remains available even when its checkout is retired. The [previous branch assignments](history/branch-handoff-20261204.md) are historical.

Use the [landing workflow](landing.md) and its affected checks and evidence reuse. A full suite requires an explicit milestone or shared-dependency reason. Board work remains paused; establish live admission and recovery state before any future run.
