# SunstoneOS project goal

Deliver a practical FreeRTOS system for the Orange Pi Zero 3W (A733) with
reproducible bootable images, recovery and updates, all usable onboard hardware
physically qualified, and native Mimus meeting the [recognition target](#run-mimus).
Missing accessories and documented limitations remain open requirements.

## Complete device paths

The [hardware matrix](hardware.md) defines coverage independently of any
application. Include initialization, resource ownership, application access,
interrupts where applicable, real operations and bounded failure handling.
Linux can supply source and development references. FreeRTOS runs the system.

Cover CPU cores, memory, interrupts, clocks, resets, power, DMA, storage, buses,
USB, Wi-Fi, Bluetooth, audio, camera, display, GPU, NPU, codecs, PCIe, timers,
watchdogs, thermal management, security engines and other usable functions.
Support OV5647 and OV5640. Keep panel configuration separate until a DSI panel
is selected. Record missing accessories and continue independent work.

## Qualify processors together

Show reliable startup, scheduling under load on all eight cores including
both Cortex-A76s, cache coherence, per-core interrupts and shutdown. Qualify
CPU, GPU and NPU operation, power transitions, throttling, critical thermal
protection, fault containment and safe quiescence under representative
concurrent workloads. A previous boot proves only the conditions it exercised.

## Coordinate independent work

Run independent device work in parallel when files and integration capacity
permit. Workers build and check isolated changes. The coordinator manages
[physical runs](board-runner.md) and [integration](landing.md). Select each
board by attachment, availability, recovery state and qualification. Keep
identities, access, locks, DDR training, platform state and evidence per port.

## Preserve recovery and storage

Start with supervised RAM-only execution. At transport loss stop communication,
retain evidence and quarantine, and verify recovery before reuse. After a
[watchdog reset](watchdog.md) preserve RTC breadcrumbs, reinitialize DRAM by
documented restore or full training and check PMIC rails independently. An
unexpected reset fails the run. An intentional reset tests only the stated
recovery procedure. USB power automation is optional. Neither current board
has eMMC or UFS. Keep both probes disabled.

Check CID, capacity, approved port and permitted sectors before physical writes.
A card swap invalidates the previous authorization. Host implementation and
testing of a writer confer no write permission.

- Preserve a verified host backup before writing to microSD unless the owner
  released that specific card for erasure. The replacement identified on 3-1
  was released for SunstoneOS. A port or an earlier worker brief grants nothing.
- On released media, keep the required [boot recovery ranges](boot-slots.md#owner-released-scratch-cards)
  before modifying boot contents. No full-card copy is required. Preserve
  verified extents, FEL recovery and fallback to the other slot.
- Confine ordinary writes to the card's designated FAT32 partition at or above
  sector 139264. An explicit update opens the [OS fence](../include/a733_storage_fence.h)
  for one target's header and payload at a time, either slot A, slot B or the
  monitor package. The OS cannot open the MBR or first stage.
  The [standalone writer](../apps/sd-boot-write-probe/README.md)
  needs approved boot bounds and a restore point. MBR replacement also needs
  separate per-image wipe approval. See [SD write controls](sd-card.md).
- Write to NVMe only on owner-designated scratch media.

## Run Mimus

Run the existing application from `~/git/mimus` against the OS kit. Establish
reference parity before acceleration. Preserve model, weights, transcription,
punctuation and formatting. Use recorded 16 kHz mono audio and paced replay
without a microphone. Support both I2S microphones and Bluetooth headsets.

Design for performance during bring-up. After hardware functionality, achieve
warm recognition in **0.05 times audio duration** and investigate **0.01 times**
as a stretch target. Time PCM through formatted output including preprocessing,
inference, decoding, punctuation, transfers and synchronization. Report loading
and live end-of-speech latency separately. Evaluate CPU, GPU and NPU paths
without changing the model or sacrificing accuracy.

## Keep the system minimal and continue autonomously

Prefer existing services, fixed configuration and adequate open-source
components. Track [dependencies](sources.md). The v0.1 evidence supports developing the [native NPU toolkit](../tools/npu/README.md)
alongside hardware work. Retain the reference tools until replacement criteria in
[issue 12](https://github.com/pedapudi/sunstoneos/issues/12) are met. Follow the [working rules](../AGENTS.md) for design,
review, validation, publication and evidence.

Local commits, issue updates and integration into `main` are authorized. The
coordinator pushes verified `main` to `origin`. Keep issues, the hardware matrix
and [handoff](handoff.md) current. Continue while useful authorized work remains.
Ask only for required physical actions, genuinely blocking information or work
outside scope. Report usage-limit interruptions and resume when limits reset.
