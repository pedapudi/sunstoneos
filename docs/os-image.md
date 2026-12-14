# Native OS images and applications

SunstoneOS builds a FreeRTOS OS image independently of any recognizer. The
OS owns board startup, session admission, device services, supervision,
interrupt routing, thermal policy and return to the host. An image contains
zero or one statically linked application. A session grants the services that
the image links ([services are granted at admission](#services-are-granted-at-admission)).

The application kit consists of `include/sunstone_app.h`,
`include/sunstone_session.h`, `tools/sunstone_abi.py`, and the CMake
functions `add_sunstone_application()` and `add_sunstone_image()`.
[The application interface](designs/app-abi.md) defines their records and
calls. [hello-compute](../apps/hello-compute/) is the in-tree example: it
returns the Adler-32 checksum of an input region.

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

The last image selects hello-compute with the CPU-return lifetime.
`tools/dev-run.py cpu-return --image "$build/control-hello/sunstone-a733-os-hello.elf"`
prepares it through the generic application interface and normalizes CPU rails
by default. Its fixed default image path still names the cached control build.
The 2026-10-31 board attempt finished the application while the CPU clock owner
was in REQUEST; the merged return path requires FOLLOW and stopped.
[The handoff](handoff.md#board-state-and-recovery) records the failure and open fix.

`sunstone-a733-os-core` is an object library built from the board composition
and OS sources. It does not copy the mimus board target. Application sources
form a separate object target and inherit the OS compilation settings.
Image composition binds the application's source and library inputs,
effective settings and OS inputs into the build identity.
The link check verifies the start and supervision tables, interrupt
routes, image identity and the application's external symbol references.

## Lifetimes

`add_sunstone_image()` selects `supervised` or `return`. A supervised image
admits two lifetimes and selects one at run time from the contract magic
([the design](designs/one-os-image.md#lifetime-word-and-sealed-session)): the
supervised lifetime uses the bounded board session, which the run's deadlines size,
and in the resident lifetime the watchdog owner renews the watchdog from
service progress. The returning lifetime has its own contract magic; a finished
or failed run halts, keeps serving USB0 while the host reads the result, and
ends with the OS stop's reset (`reboot usb`, or the session deadline)
([the ending](designs/failure-return.md)); the runner launches every image in it.
Faults retain resources unless their owning path proves retirement.

`tools/dev-run.py cpu-return` runs one CPU-return image on one board under
the host-armed watchdog. It builds the typed session for the image, uploads the
inputs given with `--input`, and decodes the
result with the application's decoder module: `apps/<name>/host.py` for an
application in this tree, or the module given with `--decoder`. For
hello-compute, a run passes when the returned checksum equals the Adler-32 of
the input. `--check-only` prepares the bundle and compares the board's
read-only clock, GPADC and SID state with the image's entry checks without a
launch.

## The session carries its lifetime

The session lifetime is the time from the launcher arming the board to the
diagnostic deadline. The session carries it in seconds, in the board prefix
field `lifetime_seconds`, so one image runs sessions of different lifetimes. EL3
admission requires the contract's diagnostic deadline to fall that many seconds
after arming, the session decoder bounds the run's deadlines by it, and the
thermal reading table takes ten rows per second of it from the memory ledger,
below 4 GiB, at admission. Once the OS has halted the runner reads the table's head from image RAM
and then the rows at the address the head holds, over USB0.
The image itself compiles no lifetime: its watchdog marker (version 3) leaves the
lifetime word zero, and the runner takes the lifetime from the session.

`tools/session.py build` writes the lifetime given with `--lifetime-seconds`, or
by default the one [session_lifetime.py](../tools/session_lifetime.py) derives
from the run's deadlines:

    lifetime = max(60 s, ceil(1 s startup + 2 s setup + run_us + return_reserve_us))

The 1 s is `A733_BOARD_STARTUP_SECONDS`. The 2 s is an allowance (with the 1 s startup bound, 2.5 times the worst time outside the application measured in the 2026-11-02 runs, 1.20 s; see `tools/session_setup_time.py`) for service
start, application admission and input digests before `main`; an application
that needs longer sets a longer `--run-us`. The 60 s floor is the lifetime
of an application that needs less, so its services and the runner's failure
recovery keep their earlier timing. A given lifetime has no floor, but it must
hold the startup and setup allowance, `run_us` and `return_reserve_us`. The OS
session decoder refuses a run whose `run_us` ends later than the lifetime
minus `return_reserve_us`. The derivation includes both terms.

The board prefix encodes the lifetime as an unsigned 32-bit count of seconds,
and the contract encodes deadlines as 64-bit counter ticks. The supervisor
renews the 16 s watchdog while the session runs. The host rejects a lifetime
whose thermal report would exceed its unsigned 32-bit byte count. The memory
ledger admits the required table below 4 GiB, with ten 56-byte rows per
declared second and two additional rows.

The RTC breadcrumb TIME word stores the low 29 bits of the 24 MHz counter
shifted right by 10. Its power-on timestamp wraps after about 22,906 s.
`tools/a733-crumbs.py` reports `seconds_since_power_on` modulo that period,
including during longer sessions. [Breadcrumb layout](../include/sunstone_crumb.h)
The 600 s limit in the [probe contract](board-probe-contract.md) applies to
raw probe images.

A test that needs five minutes sets `--run-us` to 300 s and gets a 308 s
session. The storage-write test derives its write guard from the session's own
deadline (six seconds before it, for the sync and close), not from a fixed time.

## Admission, startup and memory

The application's code and the session state what a run needs: the init hook
places the main task and sets the supervision window, and the session gives the
inputs, outputs, devices and deadlines. Tables compiled from the application's
name and the services the image links (`apps/os/image-tables.c`) supply
startup, supervision and interrupt routing. The OS authenticates input contents
before calling the application main function. An image with no application
creates no main task.

A session contains the 592-byte board prefix, a 64-byte header binding the
image's build ID, and aligned typed extents, among them the run description
(inputs, outputs and the run fact). Device grants replace application
workload policy; the board prefix retains its transitional startup value.
The stage-2 loader checks the opaque session header and board identity,
stamps the prefix epoch and binds the complete session into the contract.
OS admission validates the service records and application grant.

The CPU access bits declare what trusted applications may do. General INPUT
mappings remain writable in hardware; they do not isolate a faulty or hostile
application. The legacy GPU profile separately enforces its CPU read-only
output mapping. [Memory protection](memory-protection.md) records the
system's trust model.

## Services are granted at admission

A session grants services; the image does not fix them. The decoded session
(`struct os_session`) holds the NPU, I2S and CPU clock records of every
image and a mask, `granted`, of the services that this session carries:

- **I2S capture:** the I2S device bit and the receive record, together. A record
  without the device bit, or the device bit without the record, is refused.
- **Radio station:** the board prefix's workload 1 (and, in a build that has the
  radio, only with USB storage).
- **CPU clock grant and the performance service:** the grant record
  ([cpu-clock.md](cpu-clock.md)), for a session built with `--clock-grant`
  (and `--perf` for the performance service). Every image
  has this code; a session without the record reads nothing of the CPU clock tree.
  A cluster on the A76 cores and a grant both need CPU-B on its boot PLL point,
  which the thermal start checks once.
- **NPU:** the service's record.
- **DMA0 RAM copy:** every session but the returning I2S fixture's. The OS owns
  DMA0 from startup: its EL3 opens the controller before EL1, sets every channel
  Non-secure and routes every channel to the CPU (`apps/os/dma-open.c`), and EL1
  derives the handoff (`os_dma0_handoff`). A session carries no DMA record; the
  decode refuses a DMA extent. With the I2S stream, the stream takes channel 0
  and the copy service channel 1 of the one owner.

The wire form is unchanged: a record is present only for a granted service, and
the thermal record's size field names the board prefix plus the records present.
A service whose code the image does not link cannot be granted. I2S capture, the
radio station, the A76, CPU clock and performance code are in every image. The
Bluetooth controller service, with its Classic profiles (the HFP gateway and its
mSBC decoder among them), and the GPU queue are in every image too. The headset service library that the
`audio-headset` device once linked was retired on 2026-12-13; a headset is a
Hands-Free peer of the bluetooth device ([HFP](bluetooth-hfp.md)), and every
session that names the old device is refused. The NPU service, its
EL0 ring and its diagnostic observer are in every image too: the session's NPU
bounds grant the service, `in_flight` above one selects the ring, and `observe`
admits the observer in a returning session. The contract magic selects the
lifetime ([the design](designs/one-os-image.md)).

A service that is not granted touches no hardware. Its start entry returns before
it authorizes a pin, binds a callback, creates a task or reads a register, the
supervisor requires no progress from it, and the EL3 identity hook reads the radio
profile and the chip ID only for the radio workloads 1 and 3. Every service has its id in every
image (`OS_SERVICE_*`).

The compositions that admission refuses are one table, `refused_compositions` in
`apps/os/grants.c`, each row with its reason: the NPU with I2S capture or the radio
owner (Wi-Fi or Bluetooth), resident CPU grants with I2S or the
radio, and the NPU with CPU grants outside a recorded or performance-mode image.
Image-level rows refuse I2S capture and the radio in a returning
image (the scanning image keeps the radio), in an image with the USB camera
decoder and in a supervised GPU image.
`checks/os-session-grants.py` lists them and checks the wire sizes.

### Adding a service

The services are declared once, in `apps/os/os-services.h`. Its lists name, for
each service, its grant bit and the build option that links it
(`OS_GRANT_ROWS`), its session record (`OS_RECORD_ROWS`), its entry in the fixed
start list (`OS_START_ROWS`) and the tasks the supervisor watches
(`OS_SUPERVISED_ROWS`). The grant bits, service ids, start list, supervision
table, record decode, wire size and the host session builder's record table
(`apps/os/host.py`) are derived from these rows, and the host models include the
header instead of copying it.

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

The application ABI numbers stay where applications read them: the device bits
in `include/sunstone_app.h` and the extent types in `include/sunstone_session.h`.
`tools/sunstone_abi.py` and `apps/os/host.py` parse them from there, and the rows name
them.

A new service is therefore:

1. its device bit or extent type, if it needs one, in the SDK header;
2. a row in each list of `apps/os/os-services.h` that applies, with the start
   entry's deadline-owner count;
3. its code: the start entries, the record's field in `struct os_session` and
   its validation in `os_session_valid` (`apps/os/admission.c`), and any rows of
   `refused_compositions` that a shared resource requires;
4. its host check: a session that does not grant it reaches none of its
   registers.

## Host messages and results

The OS owns USB0 and the 64-byte frame header on every boot. Operations 5–8
preserve fault, NPU, thermal and performance reports. Operation `0x80` reads
the generic `ss_result_record`; its 56-byte header binds epoch, generation,
status and payload length. Application payloads are opaque to the OS.
Operation `0x82` reads physical memory that the OS maps as Normal, one reply
frame at a time, and only once the OS has halted (`include/sunstone_session.h`
`SS_HOST_MEMORY_OP`): the runner reads the result and output regions with it
before it stops the board.

Application requests use a declared operation range. The USB owner wakes the
responder through a task notification. It admits the next request only after
the previous reply completes on USB. Mimus owns operations 0–4 and transcript
decoding. Application requests need the session's `usb-device`.
`ss_finish()` publishes the generic result, then ends the task; in a bench run
the OS then halts.

## Capture services

The OS I2S service exposes PCM through `ss_capture()`, with 64
writable bytes before the samples for an application container header.
I2S capture uses the admitted exact frame count. Mimus writes
its WAV header in that headroom and processes the same sample buffer.
Headset audio no longer goes through `ss_capture()`: the Bluetooth controller
service delivers the HFP gateway's PCM as Classic events
(`include/sunstone_classic.h`), and the application cuts and frames its own
segments.

## Thermal service

The thermal owner, CPU clock grants and performance modes remain OS services.
`ss_throttled()` exposes the load hint. The activity and clock-information
calls preserve application thermal-window and clock records without putting
device access in the application. Detailed thermal mechanisms and historical
measurements are in the [service record](os-image-history.md#thermal-service).

## One owner serves the AIC8800 module

The radio owner is the module's one owner: it loads the firmware and serves the
Wi-Fi station and the Bluetooth controller service, which a session grants with
the radio or the bluetooth device. The OS owns UART, SDIO, Wi-Fi and Bluetooth
device service state.
[The shared-owner record](os-image-history.md#one-owner-serves-the-aic8800-module)
retains the supported wiring, firmware and scheduling constraints.

## Performance-mode service: USB0 operation 8

Performance-mode requests remain OS operation 8. CPU, GPU and NPU owners
retain their existing resource coordination and failure bounds.
[The service record](os-image-history.md#performance-mode-service-usb0-operation-8)
contains the operating-point and protocol details.

## Supervised preparation and launch

`apps/os/prepare.py` produces an offline input package and typed
session. It marks that package as requiring launch admission. It grants no
physical authority and launches no device. Application-specific preparation
and capture, including mimus's full reviewed board admission, live with the
application. The board coordinator must validate those inputs and own the
board lock before execution.

## First bounded launch with recorded audio

Mimus's recorded, storage and repeated keyboard modes use its external
application and host tools. Physical evidence applies to the exact frozen
images recorded in [the mimus evidence](mimus-evidence.md) and the handoff.
Compilation and emulation do not establish physical operation of the split.

## Checks

The generic ABI, native runtime, typed-session and image-link checks live in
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
The generic GPU and NPU drivers stay in SunstoneOS. Replacing this session
with [the compute queue](designs/gpu-compute-queue.md) remains separate work.

No new board qualification is claimed. Board recovery, accessories and
performance requirements remain in the hardware matrix and handoff.

## Hardware facts

The [A733 hardware facts](hardware/a733-facts.md) (and [the probe](hardware/a733-facts-probe.md)) record what the hardware presents (GIC views, CPU
identity, NPU admission words) with the view, core and source register of each value. The `hw-facts`
application measures them in one board run, and host models and checks read the file.
