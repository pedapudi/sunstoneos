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
When you select `mimus`, [CMake](../cmake/external-applications.cmake)
uses the checkout at `local_worktree` in the [source record](../apps/mimus/source.json)
for that configuration only. The record also pins the revision.

To use a different checkout, pass `-DSUNSTONE_EXTERNAL_APPLICATIONS=CHECKOUT`.
CMake caches this list across configurations. Clear it with
`-DSUNSTONE_EXTERNAL_APPLICATIONS=` to restore automatic selection.

## Build an OS image

Run from the repository root. The configure tool supplies the pinned
compiler, linker and source dependency paths. Keep one build directory per
image under the cache.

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

For mimus, pass `-DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=mimus`
in a separate build directory and build `sunstone-a733-os`.
[Board setup](designs/board-setup.md) covers the prerequisites and login
for the SSH image.

Queue hello-compute through the board runner, replacing the worker name,
hypothesis and reference with those for the planned run.

```sh
"$HOME/.cache/sunstoneos/venv/bin/python3" -B tools/board.py submit \
  "$build/hello/sunstone-a733-os-hello.elf" --kind cpu-return --port any \
  --worker NAME --input data=input.bin --hypothesis TEXT --reference PATH#ANCHOR --wait
```

[Bench launch instructions](board-runner.md#launch-an-os-image-on-the-bench)

`sunstone-a733-os-core` is an object library built from the board composition
and OS sources. Application sources form a separate object target and
inherit the OS compilation settings.
Image composition binds the application's source and library inputs,
effective settings and OS inputs into the build identity.
The link check verifies the start and supervision tables, interrupt
routes, image identity and the application's external symbol references.

## Choosing device support

For a product that never uses a monitor, add `-DSUNSTONE_DISPLAY=OFF` to
the configure command. Restore it with `-DSUNSTONE_DISPLAY=ON`. The build
directory remembers the setting. All groups below default to enabled.

| Build option | Name in boot.txt | What it controls |
| --- | --- | --- |
| `SUNSTONE_DISPLAY` | `display` | External display service, including HDMI. G2D and GPU compute stay available. |
| `SUNSTONE_CAMERA` | `camera` | CSI camera and sensor drivers. USB webcams stay available. |
| `SUNSTONE_PCIE` | `pcie` | PCIe root port and NVMe. USB host support stays available. |
| `SUNSTONE_DEINTERLACE` | `deinterlace` | DI301 deinterlacer, independent of video decoding. |
| `SUNSTONE_BLUETOOTH` | Build only | Omit LE and Classic profiles while keeping Wi-Fi and SSH. |
| `SUNSTONE_RADIO` | Build only | Shared radio, Bluetooth, Wi-Fi, SDIO and network stack. The local USB console stays available. |
| `SUNSTONE_GPU` | Build only | GPU queue, peer tasks and firmware. Display and G2D stay independent. |
| `SUNSTONE_NPU` | Build only | NPU queue, model support and service tasks. CPU scheduling and thermal protection remain active. |

For a local application with no wireless or accelerator dependencies, use
`-DSUNSTONE_RADIO=OFF -DSUNSTONE_GPU=OFF -DSUNSTONE_NPU=OFF`. Use
`SUNSTONE_MANAGEMENT=none` (the default) with the radio off. Cable provisioning
and SSH require the radio. Re-enabling the radio restores the previous
Bluetooth selection. GPU peer declarations require GPU support.

Turning a group off omits its objects, start entry and interrupt routes.
An application that calls a missing driver cannot link. Smaller images
use fewer sectors inside the existing boot slot. The partition sizes stay
the same.

To use one image on several boards, put one line in `/sunstone/boot.txt`
on the card's FAT32 data partition. For example, to skip the monitor and
CSI camera on the next boot, use

```text
disable=display,camera
```

For a RAM launch, pass the file with `--input boot.txt=PATH` to the
board runner. This places it at `/input/boot.txt` for that run.
Choose any subset, with no spaces or duplicates. A final LF or CRLF
is optional. A missing file or volume starts all linked groups. An invalid
file logs `boot.txt ignored` and discards the whole list. Remove the file
to restore the defaults. Boot options can only disable linked services.

The OS reads the file once after mounting, before application main. It
skips each disabled owner's task and its 4,096-word stack (32 KiB on
AArch64). Opens and queued calls to that owner return `-1`. The code,
static data and pre-scheduler registrations remain. An application worker
started early can wait for the mount decision on its first call. Enabled,
unopened devices already sleep, so expect little change in idle CPU use.

Run `lsdev` on the USB console or over SSH to check the result. For
example, `info device/display` shows `boot=disabled` if the file suppressed
the display task. An omitted driver has no row. A linked boot-selectable driver shows
`pending` until the OS finishes creating the tasks, then `enabled`,
`disabled` or `task-failed`. An enabled driver can still show `started=false`
until its first use. These fields say nothing about cable detection.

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
volume, and can decode the result with the application's decoder module using
`--decode-application`, which locates `apps/<name>/host.py` for an in-tree
application. Use `--decoder` to supply a module explicitly. The
hello-compute decoder compares the returned checksum with the Adler-32 of
the input.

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
supervision and interrupt routing. The storage worker probes the FAT32
volume, reads [device settings](#choosing-device-support), launches enabled
tasks and loads radio settings if the radio is present. The application main task waits for
storage to settle, then runs its supported constructors and main function. A failed mount leaves the volume absent and file operations report
the failure. An OS-only image has no application main task.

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

Trusted application tasks can call every service linked into their image.
The registration and start tables distinguish two lifecycles.

- Core startup establishes the board PMIC, watchdog and USB0 host channel,
  and starts thermal, memory, SD, storage and console services, with the
  TLB-invalidate issuer where selected. Failure to create a required service
  fails startup. Storage publishes its mount result separately.
- Optional services defer device activation to the first operation that needs
  them. Their start entries establish tasks or state as required by the
  device. For example, the first USB class operation opens the USB host, and
  the first Bluetooth operation can open the shared radio. An absent device
  is reported through its service API.

The video decoder, video encoder and SSH are object libraries selected by
the application's `LIBRARIES` declaration. The default image includes the SD
and FAT32 service, the USB0 console, the NPU and GPU compute queue, and the
radio and Bluetooth controller with its Classic profiles. GPU rendering
uses a separate build option. [Image composition](../cmake/sunstone-image.cmake)
and [service rows](../apps/os/os-services.h) define the link and start sets.

The DMA0 handoff precedes scheduler startup. EL3 grants nonsecure access
and routes its interrupts, and the shared EL1 owner uses channel 0 for I2S
capture and channel 1 for RAM copy. [Shared hardware](designs/one-os-image.md#shared-hardware)

### Adding a service

The services are declared once, in `apps/os/os-services.h`. `OS_SERVICE_ROWS`
names, for each service, its start entry, the build option that links it, its
deadline-owner count and whether it is core or optional, and
`OS_SUPERVISED_ROWS` names the tasks the supervisor watches. The service ids,
start list and supervision table are derived from these rows, and the host
models include the header instead of copying it.

Each service declares how many of its tasks can register a precise-wait slot (`sunstone_deadline_register`,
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

## USB console and SSH

Every OS image serves the USB0 diagnostic console through
`SS_HOST_CONSOLE_OP`. The host submits a command line and reads the output
and exit status. The console task runs commands such as `dmesg`, `lsdev`,
`ps`, `free`, `rt`, `net`, `reboot` and `halt` without a network
connection. Streaming commands are cancelled when the host stops asking
for output. See [the console client](../tools/usb0_console.py) and
[its command table](../apps/os/ssh-info.c).

For SSH, the application calls `ss_ssh_serve`. The service starts its
listener over Wi-Fi and uses the shared command engine. SSH adds interactive
editing, command execution and file access, and can hand application commands
to application tasks. The `ssh-shell` image adds Wi-Fi and Bluetooth
management commands. When built with MicroPython it also includes the
interpreter. USB provisioning through `setup` requires the SSH service to be
linked, even though the USB command itself runs directly over the cable.
[Board setup](designs/board-setup.md) describes card and USB provisioning.
[SSH status](status/ssh.md) records OpenSSH host checks and the board-tested
login, shell, application relay, SFTP and interpreter cases.

## Host messages and results

The OS owns USB0 and the 64-byte frame header on every boot. Operations 5–8
carry fault, NPU, thermal and performance reports. Operation `0x80` reads
the generic result record. Its 56-byte header includes the boot epoch,
status and payload length. The OS treats the application payload as opaque.
Operation `0x82` reads physical memory that the OS maps as Normal, one reply
frame at a time, and only once the OS has halted (`include/sunstone_host.h`
`SS_HOST_MEMORY_OP`): the runner reads the result and output regions with it
before it stops the board.

Application requests use a declared operation range. The USB owner wakes the
responder through a task notification. It admits the next request only after
the previous reply completes on USB. Mimus uses application operations 0–4
and decodes the transcript.
`ss_finish()` waits for GPU, USB and NPU retirement before publishing
the generic result and suspending the main task. The volume stays mounted
for SSH and the shell until the OS stops.

## Capture services

The OS I2S service exposes PCM through `ss_capture()`, with 64
writable bytes before the samples for an application container header.
I2S capture uses the frame count that `ss_capture_open` sizes its buffer for. Mimus writes
its WAV header in that headroom and processes the same sample buffer.
The Bluetooth controller service delivers the HFP gateway's PCM as Classic events
(`include/sunstone_classic.h`), and the application cuts and frames its own
segments.

## Thermal service

The thermal owner, the CPU clocks and performance modes remain OS services.
`ss_throttled()` exposes the load hint. The activity and clock-information
calls preserve application thermal-window and clock records without putting
device access in the application. Detailed thermal mechanisms are in the thermal service source.

## One owner serves the AIC8800 module

The radio owner loads the module firmware and owns its UART, SDIO, Wi-Fi
station and Bluetooth controller service state. Opening the radio or a service that uses it,
such as TCP or Bluetooth, requests activation.

## Performance-mode service: USB0 operation 8

Performance-mode requests remain OS operation 8. CPU, GPU and NPU owners
retain their existing resource coordination and failure bounds.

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
The integration gate builds OS variants without external applications.
Select external checks with `--application CHECKOUT` or the
`SUNSTONE_EXTERNAL_APPLICATIONS` environment variable. Use `--build-root`
to keep a task's builds and logs together.

## GPU compute and remaining integration

<a id="not-yet-integrated"></a>

The GPU compute queue is part of the native image. Its [design and
evidence](designs/gpu-compute-queue.md) describe board execution of queue
workloads, including recorded recognition. For current accelerator coverage
and remaining graphics and thermal qualification, see
[GPU status](status/gpu.md).

SSH login, SFTP, MicroPython and USB setup require a workload image with
the corresponding service linked and configured. The board setup workflow uses
`ssh-shell` for a managed shell. The [layering audit](layering-audit.md)
identifies what must move into image or OS configuration to offer the same
management workflow alongside a workload.

## Hardware facts

The [A733 hardware facts](hardware/a733-facts.md) (and [the probe](hardware/a733-facts-probe.md)) record what the hardware presents (GIC views, CPU
identity, NPU admission words) with the view, core and source register of each value. The `hw-facts`
application measures them in one board run, and host models and checks read the file.
