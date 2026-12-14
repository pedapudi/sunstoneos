# SunstoneOS application interface and OS core build

**Status: implemented.** One application with optional trusted GPU peers, or
no application. Host-tested; the board-qualified application paths are in
[the application status](../status/application.md).

An application on SunstoneOS is code linked into the OS image. It places its
main task and states its supervision window in its init hook, and it uses a
service by calling it: the OS starts the service's hardware at the first open or
call. Its inputs and outputs are files on the volume that the OS mounts before
the application starts. The OS builds its start list, supervision table and
interrupt routes from the application's name and the services the image links.
Applications reach the OS through `ss_*` functions. The OS core contains no
application; external applications such as the mimus speech recognizer build
against this kit ([layering audit](../layering-audit.md)).
[The application guide](../application-guide.md) explains how to write, build
and run an application against this interface.

## The kit

- `include/sunstone_app.h`: the application calls and the init-hook calls that
  place the main task.
- `include/sunstone_storage.h`: the file calls on the volume.
- `include/sunstone_host.h`: the host frame and result layouts, which the OS
  and host tools share. Applications do not read them.
- `apps/os/os-services.h`: the service table (`OS_SERVICE_ROWS`), each service
  marked core (started at boot) or optional (started at first open).
- `tools/sunstone_abi.py`: reads the interface numbers from the headers and
  tells host tools what an image links: its entry points, its application name
  and whether it uses the NPU.
- `apps/hello-compute/`: an application in this repository that returns the
  Adler-32 checksum of the file `/input/data`.
- `checks/sunstone-app-abi.py`: compiles hello-compute for the host and for
  `aarch64-none-elf` and runs it at input boundaries.

## The application states its needs in code

- **Name and entry points.** The registration names the application
  (`add_sunstone_application`, a lowercase letter followed by `[a-z0-9-]`). The
  application defines `void <name>_main(void)` and optionally
  `void <name>_init(void)`, with `-` written as `_`, and declares them itself.
- **Main task.** The init hook calls `ss_main_task(priority, stack_bytes,
  affinity)` and `ss_progress_window(window_us)`. Without the calls the main
  task has priority 2, a 4 KiB stack and the Cortex-A55 cores other than core 0,
  and the supervision window is 1 s. `ss_main_core()`, `ss_worker_cores()` and
  `ss_npu_core()` report the placement (`os_worker_cores` in
  [apps/os/application.c](../../apps/os/application.c)). The OS creates no
  worker task; the application creates its own and chooses their affinity. The
  heap grows from the ledger ([application-memory-layout.md](application-memory-layout.md)).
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

Nothing else describes a run. No manifest, no generated header and no host
record names what the application uses.

## Services start at boot or at first use

`OS_SERVICE_ROWS` in [apps/os/os-services.h](../../apps/os/os-services.h) lists
each service with its start entry, its class and its deadline-owner count. The
board's own tasks (PMIC, USB0, Type-C, port power, USB2, the radio owner and
network client, the watchdog supervisor) are created in `apps/os/main.c`; the
USB host and the radio among them form the optional services `USB_HOST` and
`RADIO`.

- **Core services** (thermal, the memory ledger, the SD owner, the storage
  service, the console, the PMIC, USB0, the supervisor) start at boot. A core
  service that fails to start fails the boot.
- **Optional services** create their tasks at boot and touch their hardware only
  after `os_service_open` (`apps/os/services.c`), which the service's first
  application call makes. `os_service_open` is idempotent. A service whose
  hardware is absent fails its open and never the boot.
- **Supervision** requires progress only from services that have started. A
  supervised task's window starts at its service's open.
- **The application's start** waits for nothing but the volume's mount settling,
  which settles with or without a volume (`application_entry_ready` in
  `apps/os/application.c`). A USB class call whose device is not attached
  returns `SS_USB_NO_DEVICE` at once.

The video decoder, the video encoder and SSH are object libraries an image links
only when the application lists them in `LIBRARIES`; every other service is in
every image.

## Inputs and outputs are files

The storage service mounts one FAT32 volume before the main task runs
(`apps/os/storage.c`):

- on a bench boot, the FAT32 image the runner placed in DRAM, through a RAM block
  backend; the contract names its base and size
  ([the bench volume](../board-runner.md#the-bench-volume));
- on a card boot, the FAT32 partition of the microSD card
  ([the card's files](../boot-slots.md#the-cards-files)).

Inputs are files under `/input/`, outputs files under `/output/`. A large input
is read into memory from `ss_memory_acquire`. On the card the OS writes only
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

- **Host tools** read the application's name, the symbols that tell what the
  image links, and the image's build ID from the ELF image (`image_info` in
  [apps/os/host.py](../../apps/os/host.py)).
- **The image link check** (`tools/sunstone-image-link.py`) compares the start
  list, service table and interrupt routes of the linked image with the
  registration. It also refuses an application object that references a symbol
  outside its own sources, the `ss_*` calls, FreeRTOS and the C and C++
  libraries.

## Applications call the OS through plain functions

The application and the OS are one trust domain. The application's tasks are
ordinary FreeRTOS tasks at EL1 in the kernel's one translation table, as the
OS's tasks are ([memory protection](../memory-protection.md)); an application
calls FreeRTOS and the OS directly, with no supervisor call. Each call is an
atomic store or load in shared memory, with an owner task doing the device
work. Applications are trusted code, and the calls check no ownership.

| Call | Behaviour |
| --- | --- |
| `ss_progress()` | One atomic store into the application's supervision record. |
| `ss_stop_requested()` | 1 once the OS stops (`reboot`, `reboot usb`, `halt`); the main task's waits return when it begins. |
| `ss_throttled()` | Thermal load hint. |
| `ss_clock_ready()` | 1 once the CPU clock owner has raised the clusters to the speed bin's top operating points, whatever the result. |
| `ss_capture(sequence, &pcm, &bytes)` | PCM in the format given to `ss_capture_open`. The 64 bytes before the samples belong to the caller, so an application writes a WAV header in place without a copy. |
| `ss_host_recv(&request, wait_us)`, `ss_host_send(&reply)` | A mailbox for one 16-byte request in the application's range and its reply. The application's declaration bounds each reply's payload. The USB0 owner wakes the waiting task and passes the next request after the previous reply transfers. |
| `ss_storage_read(sector, data)`, `ss_key_report(&report)` | One 512-byte read from a USB storage device, and the next boot-keyboard report, both served by the OS USB2 owner. |
| `ss_npu_open(&config)` | Sizes and allocates the NPU's tables and buffers from the ledger, then powers the NPU. Repeat until 1; every other NPU call answers "unavailable" before. |
| `ss_npu_run(model, input, input_bytes, output, output_bytes, timeout_us)` | Submit and poll one registered graph through ordinary memory and atomics: 0 while pending, 1 after copied output, -2 refused, -1 unavailable or failed. |
| `ss_npu_close()` | Submit and poll CLOSE after the final consumed result. |
| `ss_finish(result, bytes)` | Retires the application's GPU, USB, storage and NPU work, copies the result into the OS result record and ends the application. The OS keeps running and the record stays readable over the host channel. |
| `ss_fail(detail)`, `ss_fail_value(detail, value)` | Record the first application failure with the caller's address and fail the board. |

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

The mailbox keeps application code out of the EL1 USB0 owner: a fault or block
in application code cannot stop the OS fault and thermal reports.

**Main task.** The OS creates the main task from the placement that the init
hook set, or the default. The task waits until the volume's mount has settled,
runs the application's opted-in task constructors, releases the GPU peers and
calls `<name>_main`. Returning from `<name>_main` is a failure (detail `0x755`).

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
take numbers from `0x80`. The OS fills the frame header; the application
supplies the version word, state, total, tag and payload of its own replies.

An application can define the read-only array
`ss_host_reply_limits[SS_HOST_OPERATION_COUNT]` with one maximum payload
length per application operation. A zero entry permits a header-only reply.
An image without the array uses the original limit of 1,024 bytes per
application operation. The OS reserves one frame in the memory ledger for the
largest declared application reply or OS report page. It refuses nonzero
entries for the OS reports and fails startup if the frame cannot fit in memory.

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
- **`add_sunstone_application(name SOURCES ... [LIBRARIES ...] [INPUTS ...] [TASK_PRIORITY_MAX n] [TASK_COUNT n])`**:
  an object library of the application's sources, compiled with the core's
  flags. `LIBRARIES` lists the OS services that the application links beyond
  the core's. `TASK_PRIORITY_MAX` declares the highest task priority the
  application uses; the image sizes the priority queues for it and the standard
  levels 0 to 7. Use `SS_LINKED_TASKS(name, storage)` from
  `sunstone_task_capacity.h` beside a static task control block or array to
  include its capacity in the image. `TASK_COUNT` covers application workers
  outside those contributions, including tasks awaiting retirement. The OS
  counts the main task separately. These counts size the scheduler's tables at
  boot; they are not a limit. An application may also create tasks with
  `xTaskCreate`, from its init hook or any task: the TCB comes from the heap,
  the stack from the guarded stack allocator above an unmapped guard page, and
  the scheduler's tables grow when they are full, so memory bounds the number of
  tasks. `vTaskDelete` returns both. The caller's stack size and the guard page
  protect such a task; the stack-depth proof (`tools/task-stack-depth.py`)
  covers the OS's own tasks.
- **`add_sunstone_image(target LIFETIME supervised|return APPLICATION name)`**:
  the image. It compiles `apps/os/image-tables.c` with the application's name
  and entry point, links the core, the services and the application, and adds
  the application sources to the build identity. The OS has one lifetime; the
  `LIFETIME` value enters only the build identity, and `SUNSTONE_PMU_RESULT`
  requires `return`.

```cmake
add_sunstone_application(hello-compute
  SOURCES apps/hello-compute/main.c)
add_sunstone_image(sunstone-a733-os-hello LIFETIME return APPLICATION hello-compute)
```

`apps/os/image-tables.c` defines, from the application's name and the services
the image links:

- **Start list:** the OS service entries, then the application's entry with
  `os_application_pins` and `os_application_start`. The OS runs `<name>_init` and creates the main task
  before the scheduler starts.
- **Supervision table:** board services, then the application, then the
  supervised OS service tasks (`OS_SUPERVISED_ROWS`). The application's live
  window is the one `ss_progress_window` sets (default 1 s).
- **Interrupt routes:** each device and OS service row names its INTID,
  handler and core rule. Thermal 71 and DMA0 143 go to core 0, NPU 97 to
  the NPU core, and GPU 95 to the service core. A service enables its INTID in
  its own start.
- **Result record:** the fixed 104-byte `ss_result_record`.
- **Deadline slots:** one for each task that can register a deadline owner
  (`OS_DEADLINE_OWNERS`).

## Trusted GPU peers share the application's GPU context

The image declares its peers through `ss_gpu_shares`. Each entry gives the
task name, priority, stack size, entry function `void (*)(void)` and shared
compute program. An image can declare a single peer with `ss_gpu_share`. The
OS admits a peer when the main task has one fixed core and worker cores; it
assigns each peer a distinct worker core, preferring one outside the declared
real-time cores, and uses the declared stack size, which must be a multiple of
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
hello-compute application uses the same interface. Optional compatibility
variables come from records in `apps/*/source.json` that contain
`application_directory`; provenance-only records define no selector. The
selector is the uppercase directory name with hyphens replaced by underscores,
followed by `_DIR`; `MIMUS_DIR` selects the external mimus checkout. An OS-side
source record may carry a `dashboard` object with `title` and `document` for
the progress view (`tools/progress.py`).

The integration gate accepts repeatable `--application PATH` arguments or the
semicolon-separated `SUNSTONE_EXTERNAL_APPLICATIONS` environment variable, and
the optional compatibility variables. Each selected checkout supplies
`sunstoneos/gate.json` with its name and checks:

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

### Standalone device images keep their own session hooks

The standalone I2S, camera, HDMI and storage-maintenance images are not OS
images: they keep their own board session and launcher. A port that supplies a
session header for their storage-derived launch path defines
`SUNSTONE_APPLICATION_SESSION`, which enables the boot hook
`sunstone_application_session_prepare(const uint8_t *session, uint64_t deadline)`.
The hook may be a macro or a static inline function visible through that
header. The image calls it after publishing its immutable session and before
cached CPU startup. The deadline uses the architectural counter's tick units.
The hook validates its application fields and completes publication of its
inputs before the deadline. It returns nonzero on success and zero on refusal
or publication failure; zero stops boot with code `0x309`. It starts no device
work and grants no storage writes.

An application-specific SRAM request additionally defines
`A733_APPLICATION_REQUEST_MAGIC` and `sunstone_application_wire_valid(session)`.
The launcher checks that request identity and validator before entry
(`platform/a733-storage-launch/launch.c`).

The Bluetooth preparation functions of the standalone Bluetooth image
(`apps/bluetooth/prepare.py`) accept the keyword callback
`application_admission(record, profile, manifest, image_hash, cache, frozen)`,
which validates application-specific memory reservations, input extents and
hashes and raises on refusal. It must not communicate with a device. When
`frozen` is true, the callback uses only the cached bytes and refuses a missing
input; when false, it may read a declared input, verify its digest and retain
its bytes in the cache.

## USB input, serial and camera classes

The USB host is an optional service: the first class call starts the Type-C
port, its power and the USB2 controller, and devices attach some time after
that. A class call whose device is not attached returns `SS_USB_NO_DEVICE` at
once. A class call does not give the application controller register access.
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

`ss_usb_serial_write` borrows the application's immutable buffer. A successful
submission retains the buffer until `ss_usb_serial_write_result` reports
actual completion or failure after controller drain. Disconnect alone does not
release a pending write. `ss_usb_serial_configure` sets baud rate, data bits,
parity, stop bits and flow control through the upstream class driver's
bridge-specific requests, then asserts DTR and RTS, as a terminal does when it
opens a port. `ss_usb_serial_control` sets DTR (bit 0) and RTS (bit 1) to the
values the application gives. Control and configure share one sequence space
and one outstanding request, and both report through
`ss_usb_serial_config_result`.

`ss_usb_serial_identity` copies the attached device's vendor ID, product ID,
serial-number string and attachment number. The attachment number increases
on every attach, so an application can find a device by its IDs and serial
number and notice that it reset and enumerated again. A device with no serial
number, or one that refuses US English (language 0x0409), reads as an empty
string.

Class calls return one for a result, zero while pending and minus one on
refusal or disconnect. `ss_usb_wait` sleeps until a class completion or
timeout. Disconnect retires queued unread leases and input events; held leases
remain readable until explicit release. The demos `usb-input`, `usb-serial`
and `usb-camera` each build without external application sources. The software
ownership contract does not establish physical DMA drain or hotplug
qualification.

## Recorded PCM can use the capture interface without a device

`ss_capture_replay_open(format, pcm, bytes, frames, paced)` delivers recorded
raw PCM from the application's memory (for example a file under `/input/` read
after its container header) through `ss_capture`, with no device. The source
format is the given sample rate, channel count and signed little-endian sample
width; replay accepts one or two channels and 16-, 24- or 32-bit containers.
`frames` is the window size within the format's frame bounds. The memory must
stay unchanged while replay is used. Replay excludes an open I2S capture.

One application task then calls `ss_capture` with consecutive sequences
starting at 1. Success returns one copied window in the ordinary capture
buffer, with 64 writable bytes before the PCM. Repeating a completed sequence
returns the same output. Requesting the next sequence releases the earlier
output; stale sequences are refused even while pacing is pending. EOF returns
-1 without changing the output arguments. A shorter final window succeeds only
when it meets the format's minimum frame count.

With `paced=1`, the first request starts a recording clock. A window becomes
available after its cumulative frame duration, rounded up to the architectural
counter tick. Later windows follow that same clock, so a late consumer catches
up without adding drift. Calls return 0 while waiting. With `paced=0`, copied
windows are available immediately.

## Validation and limits

- `checks/sunstone-app-abi.py`: the compiled layout of the interface and
  hello-compute at input boundaries.
- `checks/all-services.py`: the all-services image's layout, inputs and task
  stacks.
- `checks/os-audio-replay.py`: the production capture implementation compiled
  without I2S support, under AddressSanitizer, UndefinedBehaviorSanitizer and
  AArch64 instruction emulation.
- `checks/storage-fence.py`: the card write fence's edges and the slot-update
  window.
- Each `ss_*` call is a direct function call with atomic accesses and no
  exception entry. EL3 admission compares the contract's words and the build ID
  once per boot.

Layout figures and host-check results are records in [app-abi.jsonl](../evidence/app-abi.jsonl).
