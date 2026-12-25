# SunstoneOS application interface and OS core build

**Status** — Implemented for one linked application with optional trusted GPU
peers, or for an OS-only image. The ABI check compiles hello-compute and the
host layout for host and AArch64 targets and runs checksum and progress cases
against a host model. Board evidence covers default placement, finite file and
accelerator workloads, and selected return paths.
[Application status and evidence](../status/application.md)

The next lifecycle check is a board stop with ordinary application workers
and started device owners still active. An empty USB port cannot exercise
retirement of a controller with active transfers.
[Open return qualification](../status/application.md#open-work)

An application links into the OS image. Its optional init hook sets main-task
placement and supervision. The build selects which services are linked, and
runtime calls usually start optional hardware. The main task waits for the
initial volume mount attempt before entering application code.
Applications reach the OS through `ss_*` functions. The OS core contains no
application; external applications such as the mimus speech recognizer build
against this kit ([layering audit](../layering-audit.md)).
[The application guide](../application-guide.md) explains how to write, build
and run an application against this interface.

## The kit

- `include/sunstone_app.h`: the application calls and the init-hook calls that
  place the main task.
- `include/sunstone_storage.h` provides volume file operations and bench
  access to the physical card. [Read-only comparisons](../sd-card.md#5-read-protocol)
  use `ss_card_open_read_only` without write approval.
- `include/sunstone_host.h`: the host frame and result layouts, which the OS
  and host tools share. Applications do not read them.
- `apps/os/os-services.h`: the service table (`OS_SERVICE_ROWS`), each service
  marked core (started at boot) or optional (started at first open).
- `tools/sunstone_abi.py` provides service row parsing, memory placement
  helpers and the NPU entry symbols used by host tools.
- `apps/hello-compute/`: an application in this repository that returns the
  Adler-32 checksum of the file `/input/data`.
- `checks/sunstone-app-abi.py`: compiles hello-compute for the host and for
  `aarch64-none-elf` and runs it at input boundaries.

## The application states its needs in code

- **Name and entry points.** The registration names the application
  (`add_sunstone_application`, a lowercase letter followed by `[a-z0-9-]`). The
  application defines `void <name>_main(void)` and optionally
  `void <name>_init(void)`, with `-` written as `_`, and declares them itself.
- **Main task.** The init hook can call `ss_main_task(priority, stack_bytes,
  affinity)` and `ss_progress_window(window_us)`. The defaults are priority 1,
  a 64 KiB guarded stack, the effective application mask (normally Cortex-A55
  cores 1–5) and a 1 s supervision window. Placement accepts priority 1 through
  `configMAX_PRIORITIES - 1`, a stack size in whole stack words with a minimum
  of `configMINIMAL_STACK_SIZE * sizeof(StackType_t)` bytes, and a nonempty core
  mask within cores 0–7. Any declared real-time partition and its complement
  require separate masks. The supervision window must be nonzero. A refusal in
  the hook prevents startup even if the hook ignores the return value.
- **Workers.** `ss_main_core()` reports the fixed main core or
  `SS_MAIN_CORE_ANY` for a multi-core mask. `ss_worker_cores()` reports the
  A55 cores outside the main task's affinity. If that affinity includes an
  A76, the hint also includes the remaining A76 cores. It excludes reserved
  real-time cores and assigned GPU peer cores.
  The application creates and places its own workers. NPU queue producers
  must honor `ss_npu_core()`. [Placement implementation](../../apps/os/application.c)
- **Devices.** Each device takes its parameters at its open and allocates from
  the memory ledger then: `ss_npu_open(&config)` the NPU's slots, ring depth and
  graph bounds; `ss_capture_open(&format)` the capture buffer for `max_frames`;
  `ss_input_open(events)` the USB input queue; `ss_usb_serial_open` and
  `ss_usb_camera_open` their retained buffers. A second open with different
  parameters of a device that has one user is refused.
- **Constants the image links.** `ss_result_bytes` (the largest result over 48
  bytes), `ss_host_reply_limits` (the largest reply of each host operation),
  `ss_wifi`, `ss_rt_cores`, `ss_gpu_shares`, and the Bluetooth profile
  declarations.

The OS derives composition from the build registration and linked symbols.
Runtime calls provide device parameters.

## Services start at boot or at first use

`OS_SERVICE_ROWS` lists each service's start entry, class and deadline-owner
count. The board also creates its own tasks in `apps/os/main.c`. The optional
`USB_HOST` service groups the Type-C, port-power and USB2 tasks. The
`RADIO` row uses the board radio owner and network client.

- **Boot.** The start list declares pins and registers owners before the
  scheduler starts. The [boot-selectable groups](../os-image.md#choosing-device-support)
  create their tasks after the volume probe. If task creation fails the OS
  logs the failure and the device stays closed.
  Core rows include thermal, the memory ledger, the SD
  owner, storage and the console. PMIC, USB0 and the supervisor also start at
  boot. Failure to construct an owner can fail boot even for an optional
  service. For example, failure to allocate the SSH owner task fails its start
  entry. [Start list execution](../../apps/os/start.c)
- **Optional hardware startup.** The first internal `os_service_open` changes
  a service from closed to starting and wakes its registered owners. Further
  calls report starting, ready or failed. Public APIs expose readiness and
  device absence through their own return contracts.
  [Service state](../../apps/os/services.c)
- **Startup triggers.** A USB class call opens the host, and a network call
  can open the radio. Linked Bluetooth profile declarations can open
  Bluetooth and the radio during boot. SSH begins serving on `ss_ssh_serve`
  through its own request path. SSH and the codecs are separate object
  libraries selected through `LIBRARIES`. The TLBI diagnostic has its own
  build option.
- **Supervision.** An optional service's first open starts the window for
  its supervised tasks. Radio and network progress is required from the
  later of service open and storage settlement, because their first work
  depends on volume files. [Service and supervision rows](../../apps/os/os-services.h)
- **Main entry.** Storage settles with or without a mounted volume. Main
  entry observes settlement and application liveness. Clock readiness,
  Wi-Fi association and USB enumeration have their own status interfaces.

## Inputs and outputs are files

The storage service attempts to mount the boot source's FAT32 volume before
main entry. [Storage owner](../../apps/os/storage.c)

- on a bench boot, the FAT32 image the runner placed in DRAM, through a RAM block
  backend; the contract names its base and size
  ([the bench volume](../board-runner.md#the-bench-volume));
- on a card boot, the FAT32 partition of the microSD card
  ([the card's files](../boot-slots.md#the-cards-files)).

Inputs are files under `/input/`, outputs files under `/output/`. A large input
can be read into a buffer allocated with `ss_memory_acquire`. It takes a
contiguous extent from the ledger in whole 4 KiB pages, or in 2 MiB blocks
when a GPU access bit is set. The calling task prepares and maps the extent
in the shared EL1 table. The mapping is read-write except for write-back GPU
output, which is read-only on the CPU. Allocate outside deadline-sensitive
loops to keep zeroing and mapping out of their timing budget. Release requires
the returned base address and refuses an extent still mapped by a GPU context.
Return outstanding device leases before reusing or releasing their buffers.
[Runtime memory](application-memory-layout.md#memory-requests-while-the-application-runs)

On the card the OS writes only
inside the FAT32 partition, and only when it starts at or after sector 139264;
the write fence is built from the card's partition table at mount
([include/a733_storage_fence.h](../../include/a733_storage_fence.h)).

## The contract and the boot record

The bench runner or the card's stage 2 writes the contract,
`struct a733_smp_contract` in
[platform/a733-smp-cached/boot.h](../../platform/a733-smp-cached/boot.h),
version 3. Besides its identity, timing and watchdog words it carries
`boot_source` (1 card, 2 bench), `volume_base` and `volume_bytes` (zero on a
card). EL3 admission (`apps/os/admission.c`) checks the magic, version, size,
the image's build ID, the generation and its complement, `epoch == armed_at`,
the boot source, the watchdog words against the boot source, the deadlines, the
FEL and redirect words and the volume range. It then copies the boot source,
epoch, generation, `armed_at`, watchdog mode and volume into the boot record
that EL1 reads through `os_boot()` (`apps/os/os-boot.h`). The watchdog policy
follows the boot source: a hang of a serving card boot boots the card again, and
a bench boot's hang returns to FEL ([card boot](card-boot.md)).

The contract keeps its 224-byte layout until stage 2 is next refreshed: the
words the boot record does not copy stay in place, unused
([boot slots](../boot-slots.md#the-entry-path-writes-the-os-contract)).

## Host tools read the image

- **Host tools** read the application's registered name and defined symbols
  from the ELF. They use the symbols to locate results and recognize use
  of the NPU ABI. [ELF reader](../../apps/os/host.py)
- **The image link check** (`tools/sunstone-image-link.py`) compares the start
  list, service table and interrupt routes of the linked image with the
  registration. It also refuses an application object that references a symbol
  outside its own sources, the `ss_*` calls, FreeRTOS and the C and C++
  libraries.

## Applications call the OS through plain functions

The application and the OS are one trust domain. The application's tasks are
ordinary FreeRTOS tasks at EL1 in the kernel's one translation table, as the
OS's tasks are ([memory protection](../memory-protection.md)); an application
calls FreeRTOS and the SDK directly. Device APIs use owner tasks and can
copy data, block for completion or lend the caller's priority to an owner.
Some APIs enforce caller and buffer ownership, including GPU client handles,
memory release and result publication. These checks protect operation
lifetimes within the shared trust domain.

| Call | Behaviour |
| --- | --- |
| `ss_progress()` | Report main task progress. |
| `ss_throttled()` | Thermal load hint. |
| `ss_clock_ready()` | 1 once the CPU clock owner publishes completion of its startup clock work. Read the clock observations for the applied rates. |
| `ss_capture(sequence, &pcm, &bytes)` | PCM in the format given to `ss_capture_open`. The 64 bytes before the samples belong to the caller, so an application writes a WAV header in place without a copy. After the final read, `ss_capture_close()` releases the samples and headroom and permits another format or playback. |
| `ss_host_recv(&request, wait_us)`, `ss_host_send(&reply)` | A mailbox for one 16-byte request in the application's range and its reply. The application's declaration bounds each reply's payload. The USB0 owner wakes the waiting task and passes the next request after the previous reply transfers. |
| `ss_usb_storage_info(index, &unit)`, `ss_usb_storage_read(id, lba, count, data, bytes)` | Enumerate [readable USB logical units](../usb2-host.md) and read adjacent blocks by unit ID. The ID expires on detach. Set `bytes` to `count * unit.block_bytes` after checking that the buffer fits the transfer. Repeat the same call while it returns 0. |
| `ss_key_report(&report)` | Get the next boot-keyboard report. |
| `ss_npu_open(&config)` | Sizes and allocates the NPU's tables and buffers from the ledger, then powers the NPU. Repeat with the same configuration while it returns 0. It returns 1 on success or a negative error. |
| `ss_npu_run(model, input, input_bytes, output, output_bytes, timeout_us)` | Submit and poll one registered graph through ordinary memory and atomics: 0 while pending, 1 after copied output, -2 refused, -1 unavailable or failed. |
| `ss_npu_close()` | Submit and poll CLOSE after consuming the final result. Close before finishing an application that used the NPU. |
| `ss_finish(result, bytes)` | From the main task, wait for GPU peers and retire GPU, application USB and NPU work. Copy the result into the OS record and suspend the main task. |
| `ss_fail(detail)`, `ss_fail_value(detail, value)` | Record a board failure with the caller's address and suspend the caller. During an OS stop, an application task suspends without adding a failure. |

The header also declares calls for CPU topology, work splitting and
observations, thermal status, counter ticks, activity, clock and heap-peak
telemetry, memory acquisition, NPU graph registration, fault information and the
NPU diagnostic observer. The header comments define them.

`ss_fail()` calls `board_fail_at()` with the application failure group, the
detail and the caller's return address. SVC `0x5c0e` preserves that record
through a watchdog reset. [The watchdog
record](../watchdog.md#rtc-words-retain-progress-and-the-first-failure)
defines the fields. `checks/harness.py` steps over that SVC in function-level
models without exception vectors.

The USB0 owner handles OS control requests independently of the application
mailbox. A pending application reply does not hold the OS report buffer.

**Main task.** The OS creates the main task from the placement that the init
hook set, or the default. The task waits until the volume's mount has settled,
runs the application's opted-in task constructors, releases the GPU peers and
calls `<name>_main`. Returning from `<name>_main` is a failure (detail `0x755`).

**Critical workers.** A worker can arm one watch with
`ss_worker_watch_arm(&watch, window_us)` and save the returned token.
Call `ss_worker_progress(&watch, token)` after completing work and
`ss_worker_watch_disarm(&watch, token)` before retiring. Use static storage
for the watch so a worker that exits unexpectedly leaves a valid record.
The supervisor checks each watch independently of main task waits and
completion. A gap longer than the window at a supervisor pass stops
watchdog renewal. The stop record carries reason 8, the token and the age
of the last report. Sampling cannot detect every gap between passes.

**Application completion and OS stop.** Finish leaves the volume mounted for
the shell and SSH. The application should arrange for ordinary workers to
exit and complete their device or file work before the main task calls
`ss_finish`. Workers can continue after the result is published, and the
main task no longer needs to report progress. An OS stop suspends tagged
application tasks once they leave OS locks, then runs the device owners'
stop steps, including storage unmount. The stop can proceed with no
application result. The lifetime policy determines whether the OS keeps
serving or leaves the image. [Application stop](../../apps/os/application.c)
[OS stop](../../apps/os/cpu-return.c)

**Result record.** `struct ss_result` holds magic, version, record size, epoch,
generation, status and payload length, followed by the payload. The image's
fixed record, the symbol `ss_result_record`, holds 104 bytes: the 56-byte header
and a 48-byte payload, the size of a failure record. An application that
defines `ss_result_bytes` above 48 gets a record of that capacity from the
ledger below 4 GiB, taken before the application starts; the fixed record then
has status `SS_RESULT_PUBLISHED` and names that record's address and size. A
failure overwrites the fixed record with a `struct ss_failure` payload, written
once for the first failure. OS operation `0x80` reads the result over USB0
(`read_result` in `apps/os/host.py`). The application has a host-side decoder
for its payload.

**Host channel.** The OS owns the USB0 exchange and its 64-byte frame header,
including the magic `0x424d494d` and the storage-state word at offset 24. The
fault, NPU, thermal and performance reports use operations 5-8; OS operations
take numbers from `0x80`. The OS fills the frame header and the application
supplies the version word, state, total, tag and payload of its own replies.

An application can define the read-only array
`ss_host_reply_limits[SS_HOST_OPERATION_COUNT]` with one maximum payload
length per application operation. A zero entry permits a header-only reply.
An image without the array uses the original limit of 1,024 bytes per
application operation. The OS reserves two frames from the ledger in an
application image. One holds the largest declared application reply and
the other holds an OS report page. An OS-only image allocates only the OS frame. Nonzero entries for
reserved OS report operations or a failed frame allocation refuse startup.

`ss_host_send` copies the payload into the frame before it returns. The host
reads the 64-byte header and its `bytes` payload, accumulating data across
USB bulk transfers. The OS result and thermal operations page their records
using the request's 16-bit `count` field. The application defines the meaning
of that field for its own operations.

## The build composes an OS core with one application

- **`sunstone-a733-os-core`**: an object library with the board composition,
  the OS services, start, supervision, thermal and watchdog code, the interrupt
  table and fault capture, and the C and C++ runtime. The SD owner
  (`sunstone-a733-os-sd`) and the storage service (`sunstone-a733-os-storage`)
  are linked into every image. The video decoder, the video encoder and SSH are
  separate object libraries.
- **`add_sunstone_application(name SOURCES ...)`** creates an object library.
  `LIBRARIES` adds linked OS services. `AREA_LIBRARIES` adds libraries to the
  application area, `RUNTIME_LIBRARIES` adds platform runtime interfaces, and
  `INCLUDE_DIRECTORIES` adds private include paths. `TASK_PRIORITY_MAX` sizes
  the priority queues. Priority levels 0–7 are always available, with support
  for declarations up to 31. Images sharing one compiled OS core must use
  the same declaration. A compute task above an owner can delay the owner's
  work on their shared core. When a supported blocking call waits for an
  owner, the caller can lend its priority.
- **Task capacity.** `SS_LINKED_TASKS(name, storage)` counts static TCBs from
  `sunstone_task_capacity.h`. `TASK_COUNT` covers application workers
  outside those contributions, including tasks awaiting retirement. The OS
  counts the main task separately. These counts size the initial scheduler
  tables, which can grow. Dynamic creation with `xTaskCreate` works in the
  init hook and in a running task. It allocates a TCB and a guarded stack.
  FreeRTOS reclaims those allocations when deletion retires the task. Static
  creation uses the supplied storage. Tasks inherit the application tag and
  take the effective application mask when created without explicit affinity.
- **`add_sunstone_image(target APPLICATION name)`** composes the image. It
  compiles `apps/os/image-tables.c` with the application's name and entry
  point, links the core, services and application, and adds application
  sources and declared `INPUTS` to build identity. `SUNSTONE_PMU_RESULT`
  requires an application. Native application sections start at
  `0x80000000` with separate permissions for code, read-only data and
  writable data. The application loads with the OS as one ELF image.
  [Application image area](application-memory-layout.md#application-image-area)

```cmake
add_sunstone_application(hello-compute
  SOURCES apps/hello-compute/main.c)
add_sunstone_image(sunstone-a733-os-hello APPLICATION hello-compute)
```

`apps/os/image-tables.c` defines, from the application's name and the services
the image links:

- **Start list:** the OS service entries, then the application's entry with
  `os_application_pins` and `os_application_start`. The pre-scheduler
  preparation pass runs `<name>_init` and creates the main task before
  the start pass checks the application entry.
- **Supervision table:** board services, then the application, then the
  supervised OS service tasks (`OS_SUPERVISED_ROWS`). The application's live
  window is the one `ss_progress_window` sets (default 1 s).
- **Interrupt routes:** each device and OS service row names its INTID,
  handler and core rule. Thermal 71 and DMA0 143 go to core 0, NPU 97 to
  the NPU core, and GPU 95 to the service core. A service enables its INTID in
  its own start.
- **Result record:** the 104-byte `ss_result_record` holds a default result.
  [Larger declarations](../../apps/os/application.c) use a separate allocation.
- **Deadline slots:** one for each task that can register a deadline owner
  (`OS_DEADLINE_OWNERS`).

## Trusted GPU peers share the application's GPU context

The image declares its peers through `ss_gpu_shares`. Each entry gives the
task name, priority, stack size, entry function `void (*)(void)` and shared
compute program. An image can declare a single peer with `ss_gpu_share`. The
OS assigns each peer a distinct worker core outside the main task's affinity
and the declared real-time partition. For an A55-only main task, the OS
prefers application A55 cores, then A76 cores, then service or dedicated
cores. A peer can therefore use an A76 even when `ss_worker_cores()` returns
zero. Startup fails if too few cores remain.

Each peer's declared stack size must be a multiple of
16 bytes and at least 1,024. A peer's priority is at most the main task's
(`os_gpu_share_admit` in `apps/os/gpu-share.c`). The unified allocator backs
the peer tasks and compute client records. Each peer waits on its worker
core's local scheduler timer; `ss_main_core()` in a peer names its core.

A peer calls `gpu_queue_context_join` after the main task creates the context.
Each task receives its own client handle, submission slot and completion
queue. The handle belongs to the task that received it. The main task controls
context creation, close, open and recovery waits. Each task keeps its job's
buffers stable until its own terminal record arrives. Concurrent writes must
use disjoint ranges or be synchronized by the tasks.

Returning from a peer entry drains the peer's owed records before marking it
finished. The main task's `ss_finish` waits for all peers, quiesces GPU work
and publishes the result. Failed isolation retains memory and prevents
successful completion. The composition supplies no isolation between trusted
tasks sharing the GPU address space. The [generic GPU compute
queue](gpu-compute-queue.md) admits application programs and region leases and
serializes work from the main task and its peers.

An application gives its deadline and retained job count when it creates the
compute context, and the driver sizes its job storage from that declaration
([compute context resources and job limits](gpu-compute-queue.md#context-resources-and-job-limits)).

## External checkouts supply their build hooks and checks

`SUNSTONE_EXTERNAL_APPLICATIONS` is a CMake list of external checkout paths.
Each checkout supplies `sunstoneos/cmake/register.cmake`, which sets
`SUNSTONE_APPLICATION_<name>_ROOT` to its port directory. The OS includes
optional `cmake/engine.cmake` before its board targets and optional
`cmake/targets.cmake` after them. When `SUNSTONE_APPLICATION` selects the
registered name, the OS includes the port's `cmake/application.cmake` and
links that application through `add_sunstone_image()`.

An empty application selection builds only OS services. The in-tree
hello-compute application uses the same interface. With an empty checkout
list, CMake looks for `apps/<name>/source.json` for the selected application.
If the record declares `application_directory`, CMake uses its `local_worktree`
for that configuration.

The integration gate accepts repeatable `--application PATH` arguments or the
semicolon-separated `SUNSTONE_EXTERNAL_APPLICATIONS` environment variable.
Each selected checkout supplies `sunstoneos/gate.json` with its name and checks:

```json
{
  "name": "example",
  "checks": {
    "example-model": ["example-model", [
      "{application}/sunstoneos/checks/model.py", "--image", "{build}/example-model.elf"
    ]]
  }
}
```

Each check declares a build target and an argument list. The gate substitutes
`{application}`, `{build}`, `{cache}`, `{qemu}` and `{evidence}`. Selected
checks build their application's image and targets in a separate build
directory; `--full` builds every selected application. Core builds clear all
external selectors. Application names and check names must be unique, and the
gate records and rechecks every selected checkout's Git state.

### Device composition hooks preserve dependency and image identity

A registered port may define the following CMake functions. The OS calls them
while composing the I2S and Bluetooth diagnostic images. `kit_root` is the
absolute SunstoneOS source directory; `build_directory` is the image's private
generated-file directory. Every output name is a caller variable set with
`PARENT_SCOPE`. A hook returns an empty list when the application's feature is
not selected.

| Hook | Contract |
| --- | --- |
| `sunstone_external_i2s(target kit_root build_directory out_sources out_inputs out_identity)` | Called after the I2S target exists. Configure application libraries, includes and options on `target`. Return application source paths, all files that affect the application image, and a stable feature-selection string. The OS adds the sources and hashes the inputs and identity string. |
| `sunstone_external_bluetooth_prepare(kit_root build_directory out_sources out_inputs out_manifest_arguments)` | Called before the Bluetooth target exists. Generate application headers under `build_directory`. Return sources, dependency paths including generated files, and arguments for the OS Bluetooth manifest generator. This phase must not modify a target. |
| `sunstone_external_bluetooth_target(target kit_root build_directory)` | Called after the Bluetooth target exists. Configure application libraries, include paths, compile definitions and link options on that target. The prepare phase must already have returned every affected input. |

Hooks receive their OS inputs through the arguments and the documented kit
functions. They must not read or write the caller's `i2s_*` or `bluetooth_*`
variables, or load an OS-side record for one named application. They use their
own source records for application provenance.

`cmake/application-kit.cmake` provides `sunstone_device_cxx(target)`, which
adds the maintained SMP C++ runtime, headers, archives and reentrancy
settings, and `sunstone_device_cxx_inputs(out_inputs)`, which returns the
runtime sources, archives and CMake files that must enter image identity. The
OS includes these helpers before invoking a device hook. The dependency
options `NEWLIB_ROOT`, `NEWLIB_SMP_ROOT`, `SUNSTONE_BT_SECURITY_DIR` and
`SUNSTONE_BT_SBC_DIR` name pinned source or toolchain roots, and
`SUNSTONE_BLUETOOTH_MSBC` selects the wideband provider.

## USB input, serial and camera classes

The USB host is an optional service: the first class call starts the Type-C
port, its power and the USB2 controller, and devices attach some time after
that. A class call whose device is not attached returns `SS_USB_NO_DEVICE` at
once, or `SS_USB_HOST_FAILED` once the host has failed. A class call does not give the application controller register access.
The USB owner task receives interrupt completions and application request
notifications, and dispatches class work in task context.

`ss_input_event` copies keyboard changes and pointer motion or button changes
into an application event. `ss_key_report` remains available for applications
that consume the eight-byte keyboard report. A full queue drops incoming events
and preserves those already queued. Applications can read the cumulative
overflow count with `ss_input_dropped`.

`ss_usb_serial_acquire` returns a read-only receive buffer.
`ss_usb_camera_acquire` returns a read-only list of frame slices. Payload bytes
stay in the OS-owned USB transfer buffers, which come from one non-cacheable
extent of the memory ledger (`apps/os/usb-memory.c`). The application releases
each lease token with the matching release call after its last read. The owner
task processes release requests before rearming the buffers. Tokens increase
across attachments. Repeated or stale releases fail.

`ss_usb_serial_write_to` borrows the application's immutable buffer. A successful
submission retains the buffer until `ss_usb_serial_write_result` reports
actual completion or failure after controller drain. Disconnect alone does not
release a pending write. `ss_usb_serial_configure_on` sets baud rate, data bits,
parity, stop bits and flow control through the upstream class driver's
bridge-specific requests, then asserts DTR and RTS, as a terminal does when it
opens a port. `ss_usb_serial_control_on` sets DTR (bit 0) and RTS (bit 1) to the
values the application gives. Control and configure share one sequence space
and one outstanding request per port. Both report through
`ss_usb_serial_config_result`.

`ss_usb_serial_identity` copies the attached device's vendor ID, product ID,
serial-number string and attachment number. The attachment number increases
on every attach, so an application can find a device by its IDs and serial
number and notice that it reset and enumerated again. A device with no serial
number, or one that refuses US English (language 0x0409), reads as an empty
string.

The main task can use `ss_usb_wait` with a relative timeout. A worker
or the main task can [wait for a change](../application-guide.md) with
`ss_usb_generation` and `ss_usb_wait_since`. Recheck the operation after
any wake. Disconnect retires unread leases and input events. Held leases
remain readable until explicit release. The demos `usb-input`, `usb-serial`
and `usb-camera` each build without external application sources. The software
ownership contract does not establish physical DMA drain or hotplug
qualification.

## Replay recorded PCM independently of I2S capture

Include [sunstone_replay.h](../../include/sunstone_replay.h) and give each
reader its own `struct ss_replay`. Call
`ss_replay_open(&reader, &format, pcm, bytes, frames, paced)` with raw samples
after any container header. Use 8,000 to 192,000 Hz, one or two interleaved
channels and signed little-endian 16-, 24- or 32-bit samples. Supply at least
one full window of `frames` within the format's frame bounds. Opening or
restarting a reader returns 1 on success and 0 on invalid input.

`ss_replay_next(&reader, &pcm_view, &bytes_read)` returns 1 with a
`const void *` into the recording and the window size in bytes. Keep the
recording unchanged while using the reader or any view. Replay allocates
no capture buffer and supplies no writable headroom. The last window can
be shorter if it meets `min_frames`. The call returns 0 at end of input
and -1 on error, leaving both outputs unchanged.

With `paced=1`, the first read starts the clock. Each read sleeps until
the cumulative frame duration has elapsed, rounded up to an absolute
microsecond deadline. Late readers catch up without accumulating drift.
With `paced=0`, reads return immediately.

## Validation and limits

- `checks/sunstone-app-abi.py`: the compiled layout of the interface and
  hello-compute at input boundaries.
- `checks/all-services.py`: the all-services image's result layout, pool
  snapshot ring, inputs and loopback echo peer.
- `checks/os-audio-replay.py`: independent readers alongside modeled I2S
  capture under AddressSanitizer, UndefinedBehaviorSanitizer and
  AArch64 instruction emulation.
- `checks/storage-fence.py`: the card write fence's edges and the slot-update
  window.
- Each `ss_*` call is a direct function call with atomic accesses and no
  exception entry. EL3 admission compares the contract's words and the build ID
  once per boot.

Layout figures and host-check results are records in [app-abi.jsonl](../evidence/app-abi.jsonl).
