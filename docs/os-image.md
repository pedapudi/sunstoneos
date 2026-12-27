# Native OS images and applications

SunstoneOS builds a FreeRTOS operating system image independently of any
speech recognizer or other workload. The OS owns board startup, device
services, watchdog supervision, interrupt routing, thermal policy, and
shutdown. Each image contains zero or one statically linked C or C++
application, which uses a service by calling its C API
([services start at boot or at first use](#services-start-at-boot-or-at-first-use)).

The application kit consists of `include/sunstone_app.h`,
`include/sunstone_host.h` (the host frame and result layouts),
`tools/sunstone_abi.py`, and the CMake functions
`add_sunstone_application()` and `add_sunstone_image()`.
[The application guide](application-guide.md) shows how to write, build,
and run an application, and [the application interface](designs/app-abi.md)
defines the records and calls. [hello-compute](../apps/hello-compute/) is
the in-tree example that returns the Adler-32 checksum of `/input/data`.

Mimus, the separate external speech-recognition application, owns its
recognizer, WAV adapter, result protocol, tensor placement, graphics
processing unit (GPU) kernel, preparation tools, and application checks
under `sunstoneos/` in its own repository. Its `SUNSTONEOS_DIR` selects
the kit. When you pass `-DSUNSTONE_APPLICATION=mimus`,
[CMake](../cmake/external-applications.cmake) reads `local_worktree` from
[apps/mimus/source.json](../apps/mimus/source.json) for that configuration
only. The default checkout is `~/git/mimus-worktrees/sunstoneos`. CMake
checks its Git revision against the record and prints the clone command
if the checkout is missing. Use a full history so the separate engine
revision is available. Set `-DMIMUS_CJSON_DIR=PATH` to the directory
containing cJSON 1.7.19 if the firmware build has not installed it.

To build against a different external checkout, pass
`-DSUNSTONE_EXTERNAL_APPLICATIONS=CHECKOUT`. CMake caches this list
across reconfigurations. Clear it with `-DSUNSTONE_EXTERNAL_APPLICATIONS=`
to restore automatic selection from `apps/<name>/source.json`.

## Build an OS image

Run these commands from the repository root. `tools/configure.py` supplies
the pinned compiler, linker, and source dependency paths from
`~/.cache/sunstoneos/`. Keep one build directory per image configuration
under the cache for repeated edits.

For a single build, set `out` to a directory where the target ELF does not
already exist. `--once` builds that target and exports only the ELF.
It removes the temporary build tree after success or failure. The tree
uses RAM when available and falls back to disk.

```sh
"$HOME/.cache/sunstoneos/venv/bin/python3" -B tools/configure.py --once . \
  "${out:?}/sunstone-a733-os-hello.elf" -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=hello-compute
```

Keep a persistent build for incremental work or to inspect link reports.

```sh
build="$HOME/.cache/sunstoneos/build/os-examples"
export PATH="$HOME/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH"

"$HOME/.cache/sunstoneos/venv/bin/python3" -B tools/configure.py . "$build/core" -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=
cmake --build "$build/core" --target sunstone-a733-os

"$HOME/.cache/sunstoneos/venv/bin/python3" -B tools/configure.py . "$build/hello" -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=hello-compute
cmake --build "$build/hello" --target sunstone-a733-os-hello

"$HOME/.cache/sunstoneos/venv/bin/python3" -B tools/configure.py . "$build/ssh" -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=ssh-shell
cmake --build "$build/ssh" --target sunstone-a733-os-ssh-shell
```

For Mimus, pass `-DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=mimus` in a
separate build directory and build `sunstone-a733-os`.
[Board setup](designs/board-setup.md) covers Wi-Fi credentials, SSH login
keys, and network discovery for the SSH shell image.

Queue `hello-compute` through the board runner, replacing `NAME`, `TEXT`,
and `PATH#ANCHOR` with the worker name, prediction, and reference section
for the planned physical run.

```sh
"$HOME/.cache/sunstoneos/venv/bin/python3" -B tools/board.py submit \
  "$build/hello/sunstone-a733-os-hello.elf" --kind cpu-return --port any \
  --worker NAME --input data=input.bin --hypothesis TEXT --reference PATH#ANCHOR --wait
```

[Bench launch instructions](board-runner.md#launch-an-os-image-on-the-bench)

`sunstone-a733-os-core` is an object library built from the board
composition and OS sources. Application sources compile into a separate
object target that inherits the OS compilation settings. Image composition
hashes the application's source and library inputs, effective settings, and
OS inputs into the build identity (`build-id.txt`). A post-build link check
(`tools/sunstone-image-link.py`) verifies the start and supervision tables,
interrupt routes, image identity, and external symbol references of the
application.

## Choosing device support

Each major peripheral group can be turned off at configure time to shrink
the image and remove its dependencies. For example, for a board that never
connects a monitor, pass `-DSUNSTONE_DISPLAY=OFF`. Restore it with
`-DSUNSTONE_DISPLAY=ON`. CMake remembers the setting in the build directory.
All eight groups below default to enabled.

| Build option | Name in boot.txt | What it controls |
| --- | --- | --- |
| `SUNSTONE_DISPLAY` | `display` | External display service, including HDMI. The 2D graphics accelerator (G2D) and GPU compute stay available. |
| `SUNSTONE_CAMERA` | `camera` | Camera Serial Interface (CSI) camera and sensor drivers. USB webcams stay available. |
| `SUNSTONE_PCIE` | `pcie` | Peripheral Component Interconnect Express (PCIe) root port and Non-Volatile Memory Express (NVMe). USB host support stays available. |
| `SUNSTONE_DEINTERLACE` | `deinterlace` | DI301 deinterlacer, independent of video decoding. |
| `SUNSTONE_BLUETOOTH` | Build only | Omit Bluetooth Low Energy (LE) and Classic profiles while keeping Wi-Fi and SSH. |
| `SUNSTONE_RADIO` | Build only | Shared radio, Bluetooth, Wi-Fi, Secure Digital I/O (SDIO), and network stack. The local USB console stays available. |
| `SUNSTONE_GPU` | Build only | GPU compute queue, peer tasks, and firmware. Display and G2D stay independent. |
| `SUNSTONE_NPU` | Build only | Neural processing unit (NPU) queue, model support, and service tasks. CPU scheduling and thermal protection remain active. |

For a local application with no wireless or accelerator needs, pass
`-DSUNSTONE_RADIO=OFF -DSUNSTONE_GPU=OFF -DSUNSTONE_NPU=OFF`. Keep
`SUNSTONE_MANAGEMENT=none` (the default) when `SUNSTONE_RADIO=OFF`, because
cable provisioning and SSH require the radio stack. Re-enabling
`SUNSTONE_RADIO` restores the previous Bluetooth selection. GPU peer
declarations require `SUNSTONE_GPU=ON`.

Disabling a group at build time omits its compiled objects, start entry,
and interrupt routes. An application that calls an omitted driver fails to
link. Smaller images occupy fewer sectors inside the existing microSD boot
slot while partition sizes remain unchanged.

To run one compiled image across boards with different attached hardware,
place one line in `/sunstone/boot.txt` on the microSD card's FAT32 data
partition. For example, to skip the display and CSI camera owners on the
next boot, write the following line.

```text
disable=display,camera
```

For a RAM bench launch, pass `--input boot.txt=PATH` to `tools/board.py`,
which places the file at `/input/boot.txt` for that run. List any subset of
`display`, `camera`, `pcie`, and `deinterlace` with no spaces or duplicates.
A trailing LF or CRLF is optional. A missing file or unmounted volume starts
all linked groups. A malformed file logs `boot.txt ignored` and discards the
entire list. Delete the file to restore default startup. Boot options can
only suppress services that are linked into the image.

The storage worker reads `boot.txt` once after mounting and before
application main starts. Each disabled owner skips creating its task and
its 4,096-word stack (32 KiB on 64-bit Arm). Calls to a disabled owner
return `-1`, while the driver code, static data, and pre-scheduler
registrations remain in the image. An application worker started from the
init hook can wait for the mount decision on its first call. Because
enabled, unopened devices already remain idle, disabling them changes idle
CPU use very little.

Run `lsdev` over the USB console or SSH to inspect the outcome. For
example, `info device/display` prints `boot=disabled` when `boot.txt`
suppressed the display task. A driver omitted at build time has no row. A
linked boot-selectable driver reports `pending` until task launch finishes,
then `enabled`, `disabled`, or `task-failed`. An enabled driver shows
`service=unstarted` until its first request. The
[service state](designs/system-information.md) reflects software activation
and does not detect whether an external cable is plugged in.

## Running and stopping

Every OS image runs until stopped. A stop comes from `reboot`, `reboot usb`,
or `halt` over the USB0 console or SSH shell, from the bench runner reaching
its `--run-seconds` timeout and sending `reboot usb`, or from a fatal fault.
Because the application runs as FreeRTOS tasks inside the OS, shutdown needs
no cooperation from application code. The first stop step suspends every
tagged application task wherever it sits (even while blocked inside an OS
call), and the OS then stops each device service class in order
(`application_quiesce_step` in [application.c](../apps/os/application.c)).
Any fault retains affected memory and leases unless the owning driver proves
hardware retirement.

On the bench, `tools/board.py submit` builds an in-RAM FAT32 volume from
`--input` files, uploads the OS image and volume over Allwinner's FEL USB
loader, and optionally decodes the returned result with `--decode-application`
(which loads `apps/<name>/host.py` for an in-tree application) or an
explicit `--decoder` module. The `hello-compute` decoder verifies that the
returned checksum matches the Adler-32 digest of the input file.

The thermal owner appends readings at 8 rows per second into an in-RAM ring
buffer (`OS_THERMAL_ROWS` in `apps/os/thermal.c`). Once the OS halts, the
runner reads the ring head and rows from physical memory over USB0 using
`SS_HOST_MEMORY_OP`.

A deadlocked OS still resets cleanly. The OS renews the host-armed watchdogs
`WDT0` and `S_WDG` only while supervised services report progress. When a
hang stops renewal, the watchdog resets the board. The image's watchdog
marker (`os_cpu_return_watchdog` in `apps/os/cpu-return.c`, version 4)
declares the `WDT0` mode word and carries no fixed run duration.

The real-time clock (RTC) breadcrumb `TIME` word stores the low 29 bits of
the 24 MHz system counter shifted right by 10, so its power-on timestamp
wraps every 22,906 s (about 6.4 hours). `tools/a733-crumbs.py` reports
`seconds_since_power_on` modulo that period. [Breadcrumb layout](../include/sunstone_crumb.h)
The 600 s timeout in the [probe contract](board-probe-contract.md) applies
only to raw probe images.

## Startup and memory

An application states its requirements in C or C++ code. Its optional init
hook sets main-task placement and the supervision window, and its tasks open
the services and files they need. Tables compiled from the application name
and linked services (`apps/os/image-tables.c`) drive startup, supervision,
and interrupt routing. The storage worker probes the FAT32 volume, reads
[device settings](#choosing-device-support), launches enabled device tasks,
and loads radio settings when the radio is linked. The application main task
waits for storage settlement, runs its opted-in constructors, and enters
`<name>_main`. A failed mount leaves the volume absent so file calls return
errors. An OS-only image omits the application main task.

The boot record read at Exception Level 1 (EL1) via `os_boot()`
(`apps/os/os-boot.h`) is written once by Exception Level 3 (EL3) admission
from `struct a733_smp_contract` (`platform/a733-smp-cached/boot.h`). It
records `boot_source` (1 for microSD card, 2 for RAM bench) and, on the
bench, the physical base address and byte size of the uploaded FAT32 volume.

CPU access flags declare intended usage for trusted applications. General
`INPUT` mappings remain writable in hardware and provide no isolation
against a buggy or hostile application. Only write-back GPU output uses a
read-only CPU page-table mapping to prevent dirty CPU cache lines from
clobbering GPU writes. [Memory protection](memory-protection.md) describes
the single-trust-domain model.

## Services start at boot or at first use

Trusted application tasks may call every service linked into their image.
The registration and start tables separate services into two lifecycles.

- Core services establish the board power management integrated circuit
  (PMIC), watchdog, and USB0 host channel, and start the thermal, memory
  ledger, Secure Digital (SD), storage, and console owners (plus the
  Translation Lookaside Buffer invalidate, TLBI, diagnostic issuer when
  enabled). Failure to start a core service aborts boot. Storage publishes
  its mount outcome separately.
- Optional services defer hardware activation until the first API call that
  needs them. Their boot entries register pins and create tasks or state
  structures without powering the peripheral. For example, the first USB
  class call starts the USB host, and the first Bluetooth or network call
  can activate the shared radio. Absent hardware is reported through the
  service's return codes.

The video decoder, video encoder, and Secure Shell (SSH) server are separate
object libraries added through the application's `LIBRARIES` list in
`add_sunstone_application()`. Default images include the SD and FAT32
storage service, the USB0 console, the NPU and GPU compute queue, and the
radio and Bluetooth controller with Classic profiles. GPU rendering uses a
separate build option (`SUNSTONE_GPU_RENDER`).
[Image composition](../cmake/sunstone-image.cmake) and
[service rows](../apps/os/os-services.h) define the full link and start sets.

Direct memory access controller 0 (DMA0) handoff happens before the
scheduler starts. EL3 grants non-secure access and routes DMA0's interrupt,
and the shared EL1 owner drives channel 0 for Inter-IC Sound (I2S) audio
and channel 1 for RAM copies. [Shared hardware](designs/one-os-image.md#shared-hardware)

### Adding a service

All OS services are declared in one place, `apps/os/os-services.h`.
`OS_SERVICE_ROWS` lists each service's start entry, build-option macro,
deadline-owner count, and class (`OS_CORE` or `OS_OPTIONAL`), and
`OS_SUPERVISED_ROWS` lists tasks watched by the supervisor. The service
IDs, start list, and supervision table are generated from those macros, and
host models include the same header directly.

Each service declares how many of its tasks register a precise-wait
deadline slot (`sunstone_deadline_register` in `runtime/deadline.c`). The
image tables size the slot array from `OS_DEADLINE_OWNERS`, which sums all
linked services and board tasks. `checks/deadline-owners.py` verifies each
row's count and each image's total directly from linked Executable and
Linkable Format (ELF) binaries.

A waiting task locates its own deadline slot through its task-local pointer.
One read of the task register yields both the task handle and the pointer
(`sunstone_task_self_local` in `include/sunstone_task_self.h`), and
`checks/deadline-self-lookup.py` verifies from the linked binary that the
wait performs exactly one such read and masks it to the task field. The
supervisor reads another task's slot under the kernel lock paired with that
service's blocked state. Because a bound slot never changes owner, the
supervisor locates the slot once outside the lock (`apps/os/services.c`),
and `checks/deadline.py` fails any scan placed inside a critical section.

Adding a new service requires four steps.

1. Add a row to `OS_SERVICE_ROWS` (and `OS_SUPERVISED_ROWS` if supervised)
   in `apps/os/os-services.h`, specifying its deadline-owner count and class.
2. Implement its pin registration and start entry, plus the `os_service_open`
   activation hook for an optional service.
3. Expose its public C calls in `include/sunstone_app.h` or a dedicated
   public header.
4. Add a host check verifying that an optional service touches none of its
   hardware registers if never opened.

## USB console and SSH

Every OS image serves the local USB0 diagnostic console through
`SS_HOST_CONSOLE_OP` (`0x81`). The host sends one command line and reads
back streamed output and the exit status. Commands such as `dmesg`,
`lsdev`, `ps`, `free`, `rt`, `net`, `reboot`, and `halt` run without any
network connection. Streaming commands cancel automatically when the host
stops polling for output. See [the console client](../tools/usb0_console.py)
and [its command table](../apps/os/ssh-info.c).

Pass `-DSUNSTONE_MANAGEMENT=usb` to add USB cable provisioning alongside an
application, or `-DSUNSTONE_MANAGEMENT=ssh` to add network SSH login and
SFTP file access as well. Both options require `SUNSTONE_RADIO=ON`. Note
that `-DSUNSTONE_MANAGEMENT=ssh` does not embed MicroPython.

When an application serves its own SSH commands, keep
`SUNSTONE_MANAGEMENT=none`, add `sunstone-a733-os-ssh` to `LIBRARIES`, and
call `ss_ssh_serve()`. That configuration also enables USB provisioning and
embeds MicroPython by default. The `ssh-shell` application uses this mode.
Pass `-DSUNSTONE_MICROPYTHON=OFF` to build `ssh-shell` without the Python
interpreter. [Board setup](designs/board-setup.md) covers card and USB
provisioning, and [SSH status](status/ssh.md) records OpenSSH host checks
and board-tested login, shell, application relay, SFTP, and interpreter runs.

## Host messages and results

The OS owns USB0 and its 64-byte response frame header (`struct ss_host_frame`
in `include/sunstone_host.h`) on every boot. Operations `0x05` through `0x08`
carry OS fault, NPU, thermal, and performance reports. Operation `0x80`
(`SS_HOST_RESULT_OP`) reads the generic result record (`struct ss_result`),
whose 56-byte header carries the boot epoch, status, and payload length. The
OS treats the application payload bytes as opaque. Operation `0x82`
(`SS_HOST_MEMORY_OP`) reads physical memory mapped as Normal in the OS page
table, one reply frame at a time, only after the OS reaches a quiescent halt.
The runner uses `0x82` to collect result buffers and thermal logs before
resetting the board.

Application-defined host requests use a dedicated operation range. The USB0
owner notifies the application responder task and admits the next request
only after the previous reply finishes transmitting. Mimus uses application
operations 0 through 4 to return transcripts. `ss_finish()` waits for GPU,
USB, and NPU retirement, publishes the generic result record, and suspends
the main task while keeping the volume mounted for SSH and the console until
the OS stops.

## Capture services

The OS I2S service delivers pulse-code modulation (PCM) audio through
`ss_capture()`, reserving 64 writable headroom bytes immediately before the
sample buffer so an application can write a WAV container header in place
without copying samples. `ss_capture_open()` allocates the buffer for the
requested frame count. The Bluetooth controller service delivers Hands-Free
Profile (HFP) gateway PCM separately through Classic events
(`include/sunstone_classic.h`), and the application frames its own segments.

## Thermal service

The thermal owner manages all five on-chip sensors, CPU clocks, and
performance modes. Applications check the load hint with `ss_throttled()`
and record thermal-window activity and clock summaries through
`ss_activity_begin()`, `ss_activity_end()`, and `ss_clock_info()` without
direct hardware access. Thermal implementation details live beside the code
in `apps/os/thermal.c`.

## One owner serves the AIC8800 module

The radio owner loads firmware for the AIC8800D80 wireless chip and owns
its Universal Asynchronous Receiver-Transmitter (UART), SDIO, Wi-Fi station,
and Bluetooth controller state. Opening the radio or any service that
depends on it, such as TCP or Bluetooth, triggers module activation.

## Performance-mode service: USB0 operation 8

Performance-mode requests use OS USB0 operation `0x08`. The CPU, GPU, and
NPU owners retain their independent resource coordination and bounded
failure handling.

## First bounded launch with recorded audio

Mimus's recorded-audio, card-storage, and repeated-keyboard modes use its
external application checkout and host tools. Physical evidence applies only
to the frozen images recorded in [the mimus evidence](mimus-evidence.md)
and the handoff. Compiling or emulating an image does not establish physical
board operation.

## Checks

Generic application binary interface (ABI), native runtime, and image-link
checks live in SunstoneOS. Speech-recognition, application-protocol, tensor
placement, and model checks live under `sunstoneos/checks/` and
`sunstoneos/apps/` in the Mimus repository. [Validation policy](validation.md)
maps changed behavior to required checks. The integration gate builds core
OS variants without external applications by default. Include external
checkouts with `--application CHECKOUT` or the
`SUNSTONE_EXTERNAL_APPLICATIONS` environment variable, and pass
`--build-root` to keep a task's builds and logs together.

## GPU compute and remaining integration

<a id="not-yet-integrated"></a>

The GPU compute queue is built into the native OS image. Its
[design and evidence](designs/gpu-compute-queue.md) cover board execution
of queue workloads, including recorded recognition. For current accelerator
coverage and open graphics and thermal work, see [GPU status](status/gpu.md).

## Hardware facts

The [A733 hardware facts](hardware/a733-facts.md) (and
[the probe](hardware/a733-facts-probe.md)) record hardware-reported values
such as Generic Interrupt Controller (GIC) views, CPU identity registers,
and NPU admission words, along with the view, core, and source register for
each value. The `hw-facts` application captures them in one board run, and
host models and checks load the resulting file.
