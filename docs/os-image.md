# Native OS images and applications

SunstoneOS builds a FreeRTOS OS image independently of any recognizer. The
OS owns board startup, device services, supervision, interrupt routing,
thermal policy and the stop. An image contains zero or one statically linked
application, which uses a service by calling it
([services start at boot or at first use](#services-start-at-boot-or-at-first-use)).

The application kit consists of `include/sunstone_app.h`,
`include/sunstone_host.h` (the host frame and result layouts),
`tools/sunstone_abi.py`, and the CMake functions
`add_sunstone_application()` and `add_sunstone_image()`.
[The application guide](application-guide.md) shows how to write, build and
run an application, and [the application interface](designs/app-abi.md)
defines the records and calls. [hello-compute](../apps/hello-compute/) is the
in-tree example: it returns the Adler-32 checksum of the file `/input/data`.

Mimus owns its recognizer, WAV adapter, result protocol, tensor
placement, GPU kernel, preparation tools and application checks under
`sunstoneos/` in the mimus repository. Its `SUNSTONEOS_DIR` selects the kit.
An OS build reads that application only when `MIMUS_DIR` is supplied.
[The optional source record](../apps/mimus/source.json) records its revision
and branch; it is metadata rather than an OS source dependency.

## Build an OS image

The existing host configuration supplies Clang 21, cached lld, FreeRTOS,
TinyUSB, the radio stacks and newlib. Build directories stay outside source.
Run from the SunstoneOS repository root. The optional source record pins
mimus `port/sunstoneos-split` at `c2dcb5a9` in the checkout below:

```sh
os="$PWD"
mimus="$HOME/git/mimus-worktrees/os-refs-1031"
build="$HOME/.cache/sunstoneos/build/docs-current-1031"
cfg=$HOME/.cache/sunstoneos/bin/cfg.sh

"$cfg" "$os" "$build/os" -DMIMUS_DIR= -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=
cmake --build "$build/os" --target sunstone-a733-os -j12

"$cfg" "$os" "$build/hello" -DMIMUS_DIR= -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=hello-compute
cmake --build "$build/hello" --target sunstone-a733-os-hello -j12

"$cfg" "$os" "$build/mimus" -DMIMUS_DIR="$mimus" -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=mimus
cmake --build "$build/mimus" --target sunstone-a733-os -j12

"$cfg" "$os" "$build/control-hello" -DMIMUS_DIR= -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=hello-compute
cmake --build "$build/control-hello" --target sunstone-a733-os-hello -j12
```

`tools/board.py submit IMAGE --kind cpu-return --input data=FILE` runs an
image on a bench board ([launch an OS image on the
bench](board-runner.md#launch-an-os-image-on-the-bench)).

`sunstone-a733-os-core` is an object library built from the board composition
and OS sources. It does not copy the mimus board target. Application sources
form a separate object target and inherit the OS compilation settings.
Image composition binds the application's source and library inputs,
effective settings and OS inputs into the build identity.
The link check verifies the start and supervision tables, interrupt
routes, image identity and the application's external symbol references.

## Running and stopping

An OS image runs until it is stopped: by `reboot`, `reboot usb` or `halt`
over the USB0 console or the SSH shell, by the runner at the end of its wait
(`--run-seconds`, then `reboot usb`), or by a failure. The application is
threads of the OS, so a stop needs nothing from it: the stop's first step
suspends every application task wherever it stands, also blocked inside an OS
call, and the services it used then stop in their own classes
(`application_quiesce_step` in [application.c](../apps/os/application.c)).
Faults retain resources unless their owning path proves retirement.

The runner launches an image on the bench with `tools/board.py submit`. It
builds the bench volume from the `--input` files, uploads the image and the
volume, and decodes the result with the application's decoder module:
`apps/<name>/host.py` for an application in this tree, or the module given
with `--decoder`. For hello-compute, a run passes when the returned checksum
equals the Adler-32 of the input.

The thermal reading table is a ring in the image (`OS_THERMAL_ROWS` in
`apps/os/thermal.c`) that the thermal owner fills at 8 rows a second. The runner
reads the table's head and then the rows from image RAM over USB0, once the OS
has halted (`SS_HOST_MEMORY_OP`).

A hang still resets the board. The OS renews the host-armed WDT0 and S_WDG only
while its services report, so a hung OS stops renewing and the watchdog resets
it. The image's watchdog marker (`os_cpu_return_watchdog` in
`apps/os/cpu-return.c`, version 4) names only the WDT0 mode the host arms; it
carries no run length.

The RTC breadcrumb TIME word stores the low 29 bits of the 24 MHz counter
shifted right by 10. Its power-on timestamp wraps after about 22,906 s.
`tools/a733-crumbs.py` reports `seconds_since_power_on` modulo that period,
including during longer runs. [Breadcrumb layout](../include/sunstone_crumb.h)
The 600 s limit in the [probe contract](board-probe-contract.md) applies to
raw probe images.

## Startup and memory

The application's code states what a run needs: the init hook places the main
task and sets the supervision window, and the application opens the services
and files it uses. Tables compiled from the application's name and the
services the image links (`apps/os/image-tables.c`) supply startup,
supervision and interrupt routing. The OS starts the core services, mounts the
volume and then calls the application's main function. An image with no
application creates no main task.

The boot record that the OS reads at start (`os_boot()`, `apps/os/os-boot.h`)
comes from the contract (`struct a733_smp_contract` in
`platform/a733-smp-cached/boot.h`): the boot source (1 card, 2 bench) and, on
the bench, the address and size of the uploaded volume.

The CPU access bits declare what trusted applications may do. General INPUT
mappings remain writable in hardware; they do not isolate a faulty or hostile
application. The legacy GPU profile separately enforces its CPU read-only
output mapping. [Memory protection](memory-protection.md) records the
system's trust model.

## Services start at boot or at first use

Every linked service is available to the application; nothing is declared or
granted. `apps/os/os-services.h` marks each service as core or optional:

- **Core services** start at boot, and one that fails to start fails the boot:
  thermal, large memory, the SD owner and storage, the console and, where
  linked, the TLB-invalidate issuer.
- **Optional services** create their tasks at boot and touch their hardware
  only at the application's first open or call (`os_service_open`, which is
  idempotent): the crypto engine, the NPU, I2S capture, DMA0 RAM copy, the
  radio (Wi-Fi station), Bluetooth, I2C, serial, HIO, RTC, G2D, the GPU queue,
  the video decoder and encoder, and SSH. A service whose hardware is absent
  fails its open, and the call answers "no device"; it never fails the boot.

The supervisor watches only services that have started. The OS owns DMA0 from
startup: its EL3 opens the controller before EL1, sets every channel
Non-secure and routes every channel to the CPU (`apps/os/dma-open.c`), and EL1
derives the handoff (`os_dma0_handoff`). With the I2S stream, the stream takes
channel 0 and the copy service channel 1 of the one owner. The CPU clock and
the performance-mode service follow the chip's speed bin
([CPU clocks](cpu-clock.md#the-speed-bin-bounds-the-operating-points)).

The video decoder, the video encoder and SSH are object libraries that an
image links when its application lists them in `LIBRARIES`. The Bluetooth
controller service, with its Classic profiles (the HFP gateway and its mSBC
decoder among them), and the GPU queue are in every image. A headset is a
Hands-Free peer of the Bluetooth service ([HFP](bluetooth-hfp.md)).
[Shared hardware](designs/one-os-image.md#shared-hardware) lists the
combinations that share a block.

### Adding a service

The services are declared once, in `apps/os/os-services.h`. `OS_SERVICE_ROWS`
names, for each service, its start entry, the build option that links it, its
deadline-owner count and whether it is core or optional, and
`OS_SUPERVISED_ROWS` names the tasks the supervisor watches. The service ids,
start list and supervision table are derived from these rows, and the host
models include the header instead of copying it.

Each start entry also carries its number of deadline owners: the tasks that its
start function creates, directly or through the tasks it creates, and that
register a precise-wait slot (`sunstone_deadline_register`,
`runtime/deadline.c`). The image's own tables hold the slots, sized by
`OS_DEADLINE_OWNERS`, because only they see the services that the
application's options link; `apps/os/os-services.h` lists the terms of that
sum. `checks/deadline-owners.py` proves each column, and each image's slot
count, from the linked images.

A wait finds its own slot through its task-local pointer. One read of the task
register gives both the task and the pointer (`sunstone_task_self_local`,
`include/sunstone_task_self.h`), and `checks/deadline-self-lookup.py` proves
from the linked image that the wait makes exactly one such read and masks it to
the task field. The supervisor reads another task's record under the kernel
lock, paired with that service's blocked state. It finds the task's slot once,
by a scan outside the lock, because a slot never changes owner once bound
(`apps/os/services.c`); `checks/deadline.py` fails any scan made inside a
critical section.

A new service is therefore:

1. a row in each list of `apps/os/os-services.h` that applies, with the start
   entry's deadline-owner count and its class;
2. its code: the start entry, and for an optional service the open that the
   application's first call makes (`os_service_open`);
3. its calls in `include/sunstone_app.h`, or a header of its own;
4. its host check: an optional service that is never opened reaches none of
   its registers.

## Host messages and results

The OS owns USB0 and the 64-byte frame header on every boot. Operations 5–8
preserve fault, NPU, thermal and performance reports. Operation `0x80` reads
the generic `ss_result_record`; its 56-byte header binds epoch, generation,
status and payload length. Application payloads are opaque to the OS.
Operation `0x82` reads physical memory that the OS maps as Normal, one reply
frame at a time, and only once the OS has halted (`include/sunstone_host.h`
`SS_HOST_MEMORY_OP`): the runner reads the result and output regions with it
before it stops the board.

Application requests use a declared operation range. The USB owner wakes the
responder through a task notification. It admits the next request only after
the previous reply completes on USB. Mimus owns operations 0–4 and transcript
decoding. `ss_finish()` publishes the generic result, retires the application's
GPU, USB, storage and NPU work, and suspends the main task; the OS keeps
running.

## Capture services

The OS I2S service exposes PCM through `ss_capture()`, with 64
writable bytes before the samples for an application container header.
I2S capture uses the frame count that `ss_capture_open` sizes its buffer for. Mimus writes
its WAV header in that headroom and processes the same sample buffer.
Headset audio no longer goes through `ss_capture()`: the Bluetooth controller
service delivers the HFP gateway's PCM as Classic events
(`include/sunstone_classic.h`), and the application cuts and frames its own
segments.

## Thermal service

The thermal owner, the CPU clocks and performance modes remain OS services.
`ss_throttled()` exposes the load hint. The activity and clock-information
calls preserve application thermal-window and clock records without putting
device access in the application. Detailed thermal mechanisms and historical
measurements are in the [service record](history/os-image-history.md#thermal-service).

## One owner serves the AIC8800 module

The radio owner is the module's one owner: it loads the firmware and serves the
Wi-Fi station and the Bluetooth controller service, which start at the
application's first radio or Bluetooth call. The OS owns UART, SDIO, Wi-Fi and Bluetooth
device service state.
[The shared-owner record](history/os-image-history.md#one-owner-serves-the-aic8800-module)
retains the supported wiring, firmware and scheduling constraints.

## Performance-mode service: USB0 operation 8

Performance-mode requests remain OS operation 8. CPU, GPU and NPU owners
retain their existing resource coordination and failure bounds.
[The service record](history/os-image-history.md#performance-mode-service-usb0-operation-8)
contains the operating-point and protocol details.

## First bounded launch with recorded audio

Mimus's recorded, storage and repeated keyboard modes use its external
application and host tools. Physical evidence applies to the exact frozen
images recorded in [the mimus evidence](mimus-evidence.md) and the handoff.
Compilation and emulation do not establish physical operation of the split.

## Checks

The generic ABI, native runtime and image-link checks live in
SunstoneOS. Recognition, application protocol, placement and model checks
live under mimus's `sunstoneos/checks/` and `sunstoneos/apps/`.
[Validation policy](validation.md) selects checks by changed behavior.
The integration gate builds OS variants with an empty `MIMUS_DIR`; it adds
external application checks with `--application CHECKOUT` or the
`SUNSTONE_EXTERNAL_APPLICATIONS` environment variable. The optional
`MIMUS_DIR` compatibility selector names the mimus example checkout. `--build-root` keeps a task's new builds and logs together.

## Not yet integrated

The generic GPU compute queue remains a reviewed design with prototype
headers. Mimus's GPU path requires both `SUNSTONE_A733_OS_GPU_LINEAR=ON` and
`SUNSTONE_A733_OS_LEGACY_MIMUS_GPU=ON`. The compatibility implementation still
includes `apps/os/gpu.c`, `drivers/gpu/pvr_mimus_service.c`,
`drivers/gpu/pvr_compute_mimus.c`, `drivers/gpu/pvr_compute_mimus_usc.c`,
`platform/a733/gpu_mimus.c` and their `include/*mimus*.h` interfaces.
The generic GPU and NPU drivers stay in SunstoneOS. Replacing this path
with [the compute queue](designs/gpu-compute-queue.md) remains separate work.

No new board qualification is claimed. Board recovery, accessories and
performance requirements remain in the hardware matrix and handoff.

## Hardware facts

The [A733 hardware facts](hardware/a733-facts.md) (and [the probe](hardware/a733-facts-probe.md)) record what the hardware presents (GIC views, CPU
identity, NPU admission words) with the view, core and source register of each value. The `hw-facts`
application measures them in one board run, and host models and checks read the file.
