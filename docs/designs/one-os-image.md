# One OS image holds every service

**Status: implemented.** Every OS image links every service except the three
with large dependencies, and the application uses a service by calling it.

## Decision

A compile-time option per service multiplies the builds and checks, and every
pairing the options forbid is a combination no check covers. No shipped
configuration needs more than one OS, so one image contains every service:

- **Core services start at boot** and **optional services start on the
  application's first open or call** (`OS_SERVICE_ROWS` in
  [apps/os/os-services.h](../../apps/os/os-services.h);
  [services](app-abi.md#services-start-at-boot-or-at-first-use)). An optional
  service creates its tasks at boot and touches its hardware only after its
  open. A service whose hardware
  is absent fails its open, never the boot.
- **Board facts are compile-time constants** of the board port
  ([include/a733_board.h](../../include/a733_board.h)), each with its source.
  Drivers configure the hardware from them.
- **Parameters come with the open.** The NPU's slots and graph bounds
  (`ss_npu_open`), the capture format and length (`ss_capture_open`) and the
  USB input queue's depth (`ss_input_open`) size the memory the open takes from
  the ledger.
- **CPU operating points come from the chip's speed bin**
  ([cpu-clock.md](../cpu-clock.md)).

The removed options are listed, each with what replaced it, in
`checks/removed-options.py`, which fails when a tracked file still tests one of
them.

## Options that remain

| Option | Why it is a build option |
| --- | --- |
| `SUNSTONE_A733_OS_VIDEO_DECODE`, `SUNSTONE_A733_OS_VIDEO_ENCODE`, `SUNSTONE_A733_OS_SSH` | Object libraries with large dependencies; an image links one when its application lists it in `LIBRARIES` (`OS_WITH_x` in `apps/os/os-services.h`). |
| `SUNSTONE_MICROPYTHON` | Embeds MicroPython in the SSH service. |
| `SUNSTONE_TLBI_ISSUER`, `SUNSTONE_BG_LOAD`, `SUNSTONE_LATENCY_PRECISE`, `SUNSTONE_A733_OS_STACK_WATERMARK`, `SUNSTONE_A733_OS_GPU_RECOVERY_TEST` | Measurement and test builds. |
| `SUNSTONE_A733_OS_SD_SDR104_200` | The SD bus mode. |

The stage-2 loader, the storage probes and the probe and diagnostic images
built by `cmake/a733-*.cmake` are separate programs with their own interrupt
tables, not OS variants ([probe contract](../board-probe-contract.md)).

## Shared hardware

Two pairs of services share one hardware owner:

- **DMA0.** I2S capture and the RAM-copy service share DMA0's one owner and
  INTID 143. The audio service's pool is built before the scheduler and carries
  the copy channels too (`apps/os/dma.c`), so the line has one handler.
- **The AIC8800 module.** The Wi-Fi station and the Bluetooth controller share
  the radio owner. A Bluetooth-first open starts the module without the station,
  and the station does not start later in that boot.

No other pair of services is refused. The NPU with the Bluetooth hands-free
(HFP) gateway, the composition of the mimus speech recognizer, was measured
before the refusals went: `apps/compose-measure` ran shufflenet jobs back to
back on the NPU and served the HFP gateway from the same task for 600 s on port
3-3, alone and together. The NPU's p50, p99 and maximum job latency were 3.780,
3.788 and 4.806 ms alone and 3.780, 3.788 and 4.794 ms together (p99.9 rose
from 3.788 to 3.844 ms); the HFP stream lost no frame in either run; no
supervisor window was missed and the thermal level stayed NORMAL
([one-os-image.jsonl](../evidence/one-os-image.jsonl)). The NPU beside the
Wi-Fi station and beside I2S capture has not been measured;
`apps/all-services` runs every service together.

## Real-time cost

An optional service that is never opened costs its code size and its idle
tasks; nothing polls. An opened service's tasks, interrupts and supervision
windows are the same as when it was a build option. Service ids are fixed, so
the supervisor indexes the same arrays in every image.
