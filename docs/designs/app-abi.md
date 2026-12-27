# SunstoneOS application interface and OS core build

**Status** — Implemented for one linked application with optional trusted
graphics processing unit (GPU) peers, or for an OS-only image. The
application binary interface (ABI) check compiles `hello-compute` and the
host record layouts for both host and 64-bit Arm (AArch64) targets and runs
checksum and progress cases against a host model. Physical board evidence
covers default placement, finite file and accelerator workloads, and
selected shutdown paths.
[Application status and evidence](../status/application.md)

The next lifecycle check is a physical board stop while ordinary
application workers and active device owners are still running. An empty
USB port cannot verify retirement of a controller with transfers in flight.
[Open return qualification](../status/application.md#open-work)

An application links statically into the OS image. Its optional init hook
configures main-task placement and supervision, CMake selects which
services link into the image, and runtime API calls activate optional
hardware on first use. The main task waits for the initial FAT32 volume
mount attempt before entering `<name>_main`. Applications reach OS services
through plain `ss_*` C functions. The OS core contains no application logic,
and external applications such as the Mimus speech recognizer build against
this kit ([layering audit](../layering-audit.md)).
[The application guide](../application-guide.md) walks through writing,
building, and running an application.

## The kit

- `include/sunstone_app.h` declares the application calls and the init-hook
  functions that configure the main task.
- `include/sunstone_storage.h` declares FAT32 volume file operations and
  bench access to the physical microSD card.
  [Read-only comparisons](../sd-card.md#5-read-protocol) use
  `ss_card_open_read_only()` without card write approval.
- `include/sunstone_host.h` defines the USB0 host frame and result record
  layouts shared by the OS and host tools (applications do not parse them).
- `apps/os/os-services.h` defines the master service table
  (`OS_SERVICE_ROWS`), marking each service as core (hardware starts at
  boot) or optional (hardware starts at first open).
- `tools/sunstone_abi.py` provides service-row parsing, memory placement
  helpers, and neural processing unit (NPU) entry symbols for host tools.
- `apps/hello-compute/` is the minimal in-tree example that returns the
  Adler-32 checksum of `/input/data`.
- `checks/sunstone-app-abi.py` compiles `hello-compute` for the host and
  for `aarch64-none-elf` and exercises input boundaries.

## The application states its needs in code

- **Name and entry points.** `add_sunstone_application()` registers an
  application name matching `[a-z][a-z0-9-]*`. The application defines
  `void <name>_main(void)` and optionally `void <name>_init(void)` (with
  each hyphen written as an underscore) and declares both prototypes.
- **Main task.** `<name>_init` may call
  `ss_main_task(priority, stack_bytes, affinity)` and
  `ss_progress_window(window_us)`. Defaults are priority 1, a 64 KiB
  guarded stack, the effective Cortex-A55 application mask (normally cores
  1 through 5), and a 1 s supervision window. Valid arguments require
  priority 1 through `configMAX_PRIORITIES - 1`, an 8-byte-multiple stack
  size of at least `configMINIMAL_STACK_SIZE * sizeof(StackType_t)` bytes
  (4,096 bytes), a nonempty core mask within cores 0 through 7 that stays
  wholly inside or wholly outside any declared real-time core set, and a
  nonzero supervision window. Any refusal inside `<name>_init` stops
  application startup even if the hook ignores the return value.
- **Workers.** `ss_main_core()` returns the pinned main core or
  `SS_MAIN_CORE_ANY` for a multi-core mask. `ss_worker_cores()` suggests
  Cortex-A55 cores outside main's affinity (plus remaining Cortex-A76 cores
  when main can run on an A76), excluding declared real-time cores and
  assigned GPU peer cores. Applications create and place their own workers,
  and NPU queue producers must pin to `ss_npu_core()`. See
  [apps/os/application.c](../../apps/os/application.c).
- **Devices.** Each device service receives its sizing parameters at open
  time and allocates from the memory ledger then. `ss_npu_open(&config)`
  sizes NPU slots, queue depth, and graph bounds, `ss_capture_open(&format)`
  sizes the audio capture buffer for `max_frames`, `ss_input_open(events)`
  sizes the USB input queue, and `ss_usb_serial_open()` and
  `ss_usb_camera_open()` size retained buffers. A conflicting second open
  of a single-consumer device is refused.
- **Linked constants.** Applications optionally define `ss_result_bytes`
  (largest result above 48 bytes), `ss_host_reply_limits` (per-operation
  USB0 reply limits), `ss_wifi`, `ss_usb_ethernet`, `ss_rt_cores`,
  `ss_gpu_shares`, and Bluetooth profile tables.

The OS derives image composition from the CMake registration and linked
symbols, while runtime calls supply device sizing parameters.

## Services start at boot or at first use

`OS_SERVICE_ROWS` defines each service's start entry, lifecycle class, and
deadline-owner count. `apps/os/main.c` also creates board tasks directly.
The optional `USB_HOST` service groups the Type-C, port-power, and USB2
tasks, and `RADIO` covers the board radio owner and network client.

- **Boot.** Pre-scheduler start hooks reserve pins and register owners.
  The four [boot-selectable groups](../os-image.md#choosing-device-support)
  (`display`, `camera`, `pcie`, `deinterlace`) defer task creation until
  the storage worker reads `boot.txt`. If task creation fails, the OS logs
  the error and leaves that device closed. Core services include thermal,
  memory ledger, Secure Digital (SD), storage, and console, alongside the
  power management integrated circuit (PMIC), USB0, and supervisor tasks.
  Failure to construct a required owner aborts boot, including optional
  owners whose start entry allocates a task (such as SSH). See
  [apps/os/start.c](../../apps/os/start.c).
- **Optional hardware activation.** The first internal `os_service_open()`
  transitions a service from closed to starting and wakes its owners. Later
  calls report starting, ready, or failed, and public APIs expose readiness
  and device absence via their own return codes. See
  [apps/os/services.c](../../apps/os/services.c).
- **Startup triggers.** Any USB class call starts `USB_HOST`, and any
  network call can start `RADIO`. Linked Bluetooth profile declarations can
  trigger Bluetooth and radio startup during boot. SSH starts serving on
  `ss_ssh_serve()`. SSH and the video codecs are separate object libraries
  linked via `LIBRARIES`, and the Translation Lookaside Buffer invalidate
  (TLBI) diagnostic has its own build option.
- **Supervision.** An optional service's supervision window begins at its
  first open. Because radio and network startup read firmware and profiles
  from the mounted volume, their supervision windows begin at the later of
  service open and storage settlement. See
  [apps/os/os-services.h](../../apps/os/os-services.h).
- **Main entry.** Storage settles whether the volume mounts or fails. Main
  entry checks storage settlement and liveness, while CPU clocks, Wi-Fi
  association, and USB enumeration report readiness through their own APIs.

## Inputs and outputs are files

The storage service attempts to mount the boot source's FAT32 volume before
`<name>_main` starts ([apps/os/storage.c](../../apps/os/storage.c)).

- On a bench boot, it mounts the in-RAM FAT32 image placed in DRAM by the
  board runner using a RAM block backend, at the base address and size
  named in the launch contract
  ([the bench volume](../board-runner.md#the-bench-volume)).
- On a microSD card boot, it mounts the card's FAT32 data partition
  ([the card's files](../boot-slots.md#the-cards-files)).

Inputs live under `/input/` and outputs under `/output/`. To hold a large
file in contiguous memory, call `ss_memory_acquire()`, which takes whole
4 KiB pages (or 2 MiB blocks when a GPU access bit is set) from the memory
ledger. The calling task zeroes and maps the extent in the shared Exception
Level 1 (EL1) page table. Mappings stay read-write except write-back GPU
output, which is mapped read-only on the CPU so dirty cache lines cannot
clobber GPU writes. Perform allocations outside deadline-sensitive loops to
keep zeroing and page-table work out of real-time budgets.
`ss_memory_release()` requires the exact base pointer and returns
`SS_MEMORY_BUSY` while any GPU context or media driver holds a lease.
Retire all device leases before reusing or releasing a buffer. See
[runtime memory](application-memory-layout.md#memory-requests-while-the-application-runs).

The [microSD write fence](../sd-card.md#9-write-admission) confines file
writes to a FAT32 partition starting at sector 139,264 or later. After
useful work, the main task can call `ss_card_boot_confirm()` to make a
[trial image](../boot-slots.md#try-a-candidate-on-a-working-image) the
default. A heartbeat or successful return from main cannot confirm it.

## The contract and the boot record

The bench runner or stage-2 card loader writes `struct a733_smp_contract`
version 3 ([platform/a733-smp-cached/boot.h](../../platform/a733-smp-cached/boot.h)).
Alongside identity, timing, and watchdog words, it supplies `boot_source`
(1 for card, 2 for bench), `volume_base`, and `volume_bytes` (zero on card
boot). Exception Level 3 (EL3) admission (`apps/os/admission.c`) validates
magic, version, size, image build ID, generation and its bitwise complement,
boot source, watchdog words matching the boot source,
deadlines, Allwinner FEL recovery and redirect words, and volume bounds. It
then writes the immutable boot record read at EL1 via `os_boot()`
(`apps/os/os-boot.h`). Watchdog behavior follows `boot_source`. A hang on a
card boot reboots from the card, whereas a hang on a bench boot returns to
FEL ([card boot](card-boot.md)).

On a trial boot the last three words of the 224-byte contract identify
the attempt, slot and inverse attempt. EL3 matches the attempt, slot,
generation and watchdog restart tick against the loader report before
retaining the card identity and header digests.

## Host tools read the image

- **Host tools** read the registered application name and linked symbols
  from the Executable and Linkable Format (ELF) binary to locate results
  and detect NPU ABI use ([apps/os/host.py](../../apps/os/host.py)).
- **The image link check** (`tools/sunstone-image-link.py`) verifies that
  the linked start list, service table, and interrupt routes match the
  registration, and rejects any application object referencing symbols
  outside its own objects, `ss_*` calls, FreeRTOS, and the C and C++
  standard libraries.

## Applications call the OS through plain functions

The application and OS share one EL1 trust domain and one page table
([memory protection](../memory-protection.md)). Application code calls
FreeRTOS and `ss_*` directly. Device APIs run through owner tasks and may
copy payloads, block for completion, or lend the caller's priority to the
owner. Checks on GPU client handles, memory release, and result publication
protect operation lifetimes within that shared trust domain.

| Call | Behaviour |
| --- | --- |
| `ss_progress()` | Report main-task liveness to the supervisor. |
| `ss_throttled()` | Fast thermal load hint (1 while throttling or faulted). |
| `ss_clock_ready()` | Returns 1 once the CPU clock owner finishes startup clock scaling. Query clock observations for applied rates. |
| `ss_capture(sequence, &pcm, &bytes)` | Returns Inter-IC Sound (I2S) pulse-code modulation (PCM) samples in the format passed to `ss_capture_open()`, with 64 writable bytes before the buffer for an in-place WAV header. Call `ss_capture_close()` after the final read to release the buffer and permit another format or playback. |
| `ss_host_recv(&request, wait_us)`, `ss_host_send(&reply)` | Single-request USB0 mailbox for a 16-byte request in the application range and its reply (bounded by `ss_host_reply_limits`). The USB0 owner wakes the waiting task and admits the next request only after the previous reply finishes transferring. |
| `ss_usb_storage_info(index, &unit)`, `ss_usb_storage_read(id, lba, count, data, bytes)` | Enumerate [readable USB logical units](../usb2-host.md) and read adjacent blocks by unit ID (IDs expire on detach). Set `bytes` to `count * unit.block_bytes` and repeat the identical call while it returns 0. |
| `ss_key_report(&report)` | Read the next 8-byte boot-protocol keyboard report. |
| `ss_npu_open(&config)` | Reserves NPU tables and buffers from the memory ledger and powers on the NPU. Repeat with identical arguments while it returns 0. Returns 1 on success or `-1` on failure. |
| `ss_npu_run(model, input, input_bytes, output, output_bytes, timeout_us)` | Submit and poll a registered graph via shared memory and atomics. Returns 0 while pending, 1 after output copy, `-2` refused, `-3` NPU MMU fault (recoverable after reset), or `-1` unavailable or failed. |
| `ss_npu_close()` | Submit and poll `CLOSE` after reading the last output. Close before calling `ss_finish()`. |
| `ss_finish(result, bytes)` | Callable only from the main task. Waits for GPU peers, retires GPU, USB, and NPU work, publishes the result record, and suspends the main task. |
| `ss_fail(detail)`, `ss_fail_value(detail, value)` | Records the first board failure and caller address in RTC breadcrumbs and suspends the caller. During an OS stop, suspends without adding a failure. |

`include/sunstone_app.h` also declares CPU topology, work splitting, CPU
observations, thermal status, counter ticks, activity markers, clock and
heap telemetry, memory allocation, NPU graph registration, fault readout,
and diagnostic NPU observer calls.

`ss_fail()` invokes `board_fail_at()` with the application failure group,
detail code, and caller return address, issuing Supervisor Call (`SVC`)
`0x5c0e` so the record survives a watchdog reset
([watchdog breadcrumbs](../watchdog.md#rtc-words-retain-progress-and-the-first-failure)).
`checks/harness.py` steps past that `SVC` in host models without exception
vectors.

The USB0 owner serves OS control requests independently of the application
mailbox, so a pending application reply never blocks OS reports.

**Main task.** Created using the placement set by `<name>_init` (or the
defaults), the main task waits for volume mount settlement, runs opted-in
task constructors, releases GPU peers, and calls `<name>_main`. Returning
from `<name>_main` triggers failure detail `0x755`.

**Critical workers.** A worker can register an independent supervision
watch using static `struct ss_worker_watch` storage via
`ss_worker_watch_arm(&watch, window_us)`, saving the nonzero token. Call
`ss_worker_progress(&watch, token)` periodically and
`ss_worker_watch_disarm(&watch, token)` before exiting. Static storage
ensures that an unexpected exit leaves valid diagnostic state. The
supervisor checks watches independently of main task waits or completion,
stopping watchdog renewal if an elapsed gap exceeds `window_us` at a
supervisor pass (stop reason 8, token, and age). Periodic sampling cannot
catch a transient stall shorter than the pass interval.

**Application completion and OS stop.** `ss_finish()` keeps the volume
mounted for SSH and the console. Join or stop ordinary workers and close
their files before calling `ss_finish()`. Workers left running may continue
after result publication, and the main task no longer needs to call
`ss_progress()`. During an OS stop, tagged application tasks suspend once
they release any OS locks, and device owners then run their stop steps
including storage unmount. Stopping succeeds even without an application
result. See [apps/os/application.c](../../apps/os/application.c) and
[apps/os/cpu-return.c](../../apps/os/cpu-return.c).

**Result record.** `struct ss_result` (`include/sunstone_host.h`) holds
`magic`, `version`, `bytes` (header plus payload capacity), `epoch`,
`reserved` (zero), `status`, and `payload_bytes`, followed by payload bytes.
The image's fixed symbol `ss_result_record` holds 104 bytes (the 56-byte
header plus 48 payload bytes). When an application defines `ss_result_bytes`
above 48, the OS allocates a larger result record from the ledger below
4 GiB before startup, sets the fixed record's status to
`SS_RESULT_PUBLISHED`, and stores the allocated address and byte size in
the fixed payload. Board failures are recorded in the retained real-time
clock (RTC) breadcrumbs rather than overwriting `ss_result_record`. Host
tools read results over USB0 via OS operation `0x80` (`read_result` in
`apps/os/host.py`) and decode the payload with the application's decoder.

**Host channel.** The OS owns USB0 and its 64-byte frame header
(`struct ss_host_frame`), carrying magic `0x424d494d` and storage state at
offset 24. OS reports use operations `0x05` through `0x08`, and general OS
operations start at `0x80`. For application operations, the OS populates
the frame header while the application supplies `version`, `state`, `total`,
`tag`, and payload bytes.

An application may define the read-only array
`ss_host_reply_limits[SS_HOST_OPERATION_COUNT]` setting the maximum payload
bytes for each application operation (0 allows header-only replies).
Without this array, every application operation defaults to 1,024 bytes.
Application images reserve two frames from the memory ledger (one sized for
the largest declared application reply and one for OS reports), while
OS-only images reserve only the OS frame. Nonzero entries for reserved OS
report slots (`0x05` through `0x08`) or allocation failure abort startup.

`ss_host_send()` copies the reply payload before returning. The host reads
the 64-byte header followed by `bytes` payload across USB bulk transfers.
OS result and thermal operations page their data using the request's 16-bit
`count` field, while applications define `count` for their own operations.

## The build composes an OS core with one application

- **`sunstone-a733-os-core`** is an object library containing board setup,
  OS services, startup, supervision, thermal and watchdog logic, interrupt
  routing, fault capture, and the C and C++ runtime. Every image links the
  SD owner (`sunstone-a733-os-sd`) and storage service
  (`sunstone-a733-os-storage`). Video decode, video encode, and SSH are
  optional object libraries.
- **`add_sunstone_application(name SOURCES ...)`** creates an application
  object library. `LIBRARIES` selects optional OS service libraries,
  `AREA_LIBRARIES` places object or static libraries into the application
  image area at `0x80000000`, `RUNTIME_LIBRARIES` adds static platform
  runtime libraries, and `INCLUDE_DIRECTORIES` adds private headers.
  `TASK_PRIORITY_MAX` raises the priority limit above the default 0 through
  7 (up to 31), and images sharing one compiled OS core must agree on that
  value. A compute task above an owner's priority can delay the owner on a
  shared core, while blocking synchronous calls lend caller priority to the
  owner.
- **Task capacity.** `SS_LINKED_TASKS(name, storage)` registers static TCB
  arrays (`include/sunstone_task_capacity.h`), and `TASK_COUNT` declares
  additional application tasks outside static declarations (including tasks
  awaiting deletion). The main task is counted automatically. Initial
  scheduler tables are sized from this sum and can grow dynamically.
  `xTaskCreate()` works in `<name>_init` and in scheduled tasks, allocating
  a TCB and guarded stack reclaimed after task deletion. Static creation
  uses caller-supplied storage. Created tasks inherit the application tag
  and default Cortex-A55 application mask.
- **`add_sunstone_image(target APPLICATION name)`** compiles
  `apps/os/image-tables.c` with the application name and entry point, links
  core, services, and application, and hashes application sources and
  declared `INPUTS` into the build identity. `SUNSTONE_PMU_RESULT` requires
  an application. Application sections start at `0x80000000` with separate
  permissions for code, read-only data, and writable data inside one ELF
  image ([application image area](application-memory-layout.md#application-image-area)).

```cmake
add_sunstone_application(hello-compute
  SOURCES apps/hello-compute/main.c)
add_sunstone_image(sunstone-a733-os-hello APPLICATION hello-compute)
```

`apps/os/image-tables.c` generates five image-specific tables from the
application name and linked services.

- **Start list** holding each linked OS service's pin and start hooks,
  followed by `os_application_pins` and `os_application_start`. Pre-scheduler
  preparation runs `<name>_init` and creates the main task before the start
  pass validates the application entry.
- **Supervision table** holding the five board tasks, the application entry
  (using `ss_progress_window()`, default 1 s), and supervised OS tasks
  (`OS_SUPERVISED_ROWS`).
- **Interrupt routes** naming each linked device's interrupt ID (INTID),
  handler, and target core. Thermal (INTID 71) and DMA0 (INTID 143) route
  to core 0, NPU (INTID 97) to the NPU core, and GPU (INTID 95) to the
  service core. Each service enables its INTID on start or open.
- **Result record** reserving the 104-byte `ss_result_record` (larger
  declarations allocate separately in
  [apps/os/application.c](../../apps/os/application.c)).
- **Deadline slots** sized by `OS_DEADLINE_OWNERS`, giving one precise-wait
  slot to each registering task.

## Trusted GPU peers share the application's GPU context

To add GPU submitter tasks, define `ss_gpu_shares` with a pointer to
the peer records and their count. Omit the declaration for zero peers.
Each record supplies a task name, priority, stack size, entry
`void (*)(void)` and shared compute program. See the
[one-peer example](../../apps/gpu-lifecycle/main.c).

The OS places each peer on its own core outside main's affinity
and any real-time core reservation, preferring application A55 cores, then
A76 cores, then service or dedicated cores for an A55-only main task. A
peer can therefore receive an A76 core even when `ss_worker_cores()` returns
0. Startup fails if too few cores remain.

Each peer's stack must be a multiple of 16 bytes and at least 1,024 bytes,
and its priority cannot exceed the main task's priority
(`os_gpu_share_admit` in `apps/os/gpu-share.c`). Peer stacks and compute
client records come from the unified allocator. Peers use their own core's
local scheduler timer, and `ss_main_core()` inside a peer returns that
peer's core.

After the main task creates the GPU compute context, each peer calls
`gpu_queue_context_join()` to obtain its private client handle, submission
slot, and completion queue. Handles belong to the calling task, while the
main task owns context creation, open, close, and recovery waits. Tasks
must keep submitted buffers stable until their own terminal completion
record arrives and must synchronize or partition concurrent writes.

When a peer's entry function returns, the OS drains its outstanding records
before marking it done. `ss_finish()` waits for every peer, quiesces GPU
work, and publishes the result. Failed isolation retains memory and blocks
normal completion. Trusted peers share one GPU address space with no
inter-peer isolation. See the [generic GPU compute queue](gpu-compute-queue.md)
and [context resources and job limits](gpu-compute-queue.md#context-resources-and-job-limits).

## External checkouts supply their build hooks and checks

`SUNSTONE_EXTERNAL_APPLICATIONS` is a CMake list of external repository
paths. Each checkout provides `sunstoneos/cmake/register.cmake`, setting
`SUNSTONE_APPLICATION_<name>_ROOT` to its port directory. The OS includes
optional `cmake/engine.cmake` before board targets and optional
`cmake/targets.cmake` after them. When `SUNSTONE_APPLICATION` selects that
name, CMake includes `cmake/application.cmake` and links the application
with `add_sunstone_image()`.

An empty `SUNSTONE_APPLICATION` builds an OS-only image. When
`SUNSTONE_EXTERNAL_APPLICATIONS` is empty, CMake checks
`apps/<name>/source.json` and, if `application_directory` is present, loads
the recorded revision from `local_worktree` for that configure pass only.

The integration gate accepts repeatable `--application PATH` flags or a
semicolon-separated `SUNSTONE_EXTERNAL_APPLICATIONS` environment variable.
Each checkout supplies `sunstoneos/gate.json` listing its name and checks.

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

Each entry names a build target and command-line arguments, expanding
`{application}`, `{build}`, `{cache}`, `{qemu}`, and `{evidence}`. Selected
checks build in an isolated build directory, `--full` builds every selected
application, and core builds clear all external selectors. Application and
check names must be unique, and the gate records and re-verifies every
selected checkout's Git state.

### Device composition hooks preserve dependency and image identity

Registered external ports may define three optional CMake hooks called when
composing I2S and Bluetooth diagnostic images. `kit_root` is the absolute
SunstoneOS source directory, `build_directory` is the image's private
generated-file directory, and all `out_*` variables are returned via
`PARENT_SCOPE` (empty when the feature is inactive).

| Hook | Contract |
| --- | --- |
| `sunstone_external_i2s(target kit_root build_directory out_sources out_inputs out_identity)` | Called after the I2S target exists. Configures application libraries, includes, and flags on `target`, returning application sources, all files affecting the image, and a stable feature-selection string hashed into image identity. |
| `sunstone_external_bluetooth_prepare(kit_root build_directory out_sources out_inputs out_manifest_arguments)` | Called before the Bluetooth target exists. Generates application headers under `build_directory` without modifying targets, returning sources, all dependency paths including generated headers, and manifest generator arguments. |
| `sunstone_external_bluetooth_target(target kit_root build_directory)` | Called after the Bluetooth target exists. Configures libraries, includes, compile definitions, and link flags on `target` using inputs already reported by the prepare hook. |

Hooks receive OS inputs solely through their arguments and documented kit
helpers. They must not touch caller `i2s_*` or `bluetooth_*` variables or
load OS-side records for a single named application, keeping provenance in
their own source records.

`cmake/application-kit.cmake` provides `sunstone_device_cxx(target)` (which
attaches the SMP C++ runtime, headers, archives, and reentrancy settings)
and `sunstone_device_cxx_inputs(out_inputs)` (returning the runtime files
that must enter build identity). `NEWLIB_ROOT`, `NEWLIB_SMP_ROOT`,
`SUNSTONE_BT_SECURITY_DIR`, and `SUNSTONE_BT_SBC_DIR` select pinned roots,
including the SBC library for wideband speech. The Bluetooth build includes
the mSBC codec wrapper in `drivers/bluetooth/bt_msbc.c`.

## USB input, serial and camera classes

The USB host starts lazily on the first class call, bringing up Type-C,
port power, and the USB2 controller while devices enumerate asynchronously.
A class call for an unattached device returns `SS_USB_NO_DEVICE`
immediately, or `SS_USB_HOST_FAILED` if the host has faulted. Class calls
never expose controller registers to applications. The USB owner task
handles interrupt completions and application notifications in task context.

`ss_input_event()` copies keyboard and pointer events into caller memory,
and `ss_key_report()` returns raw 8-byte boot-keyboard reports. A full
queue drops incoming events while preserving queued ones, exposing the
cumulative overflow count via `ss_input_dropped()`.

`ss_usb_serial_acquire()` borrows a read-only receive buffer, and
`ss_usb_camera_acquire()` borrows a read-only array of frame slices backed
by one OS-owned non-cacheable ledger extent (`apps/os/usb-memory.c`).
Applications release each lease token explicitly after reading so the owner
can rearm transfer buffers. Tokens increase monotonically across
attachments, and duplicate or stale releases fail.

`ss_usb_serial_write_to()` borrows an immutable application buffer until
`ss_usb_serial_write_result()` reports completion, cancellation, or failure
after controller drain (unplug alone does not release a pending write).
`ss_usb_serial_configure_on()` sets baud rate, framing, and flow control
via the upstream bridge driver and asserts Data Terminal Ready (DTR) and
Request to Send (RTS), while `ss_usb_serial_control_on()` updates DTR
(bit 0) and RTS (bit 1) directly. Configure and control share one sequence
space, one in-flight request per port, and `ss_usb_serial_config_result()`.

`ss_usb_serial_identity()` reports vendor ID, product ID, serial-number
string, and attachment number (which increments on every attach so resets
and re-enumerations are observable). Missing serial strings or devices
refusing US English (`0x0409`) yield an empty string.

The main task can block with `ss_usb_wait()`, and any task can wait on
`ss_usb_generation()` and `ss_usb_wait_since()` before retrying under the
same deadline. Disconnect drops unread leases and input events while
leaving already-borrowed leases readable until released. The in-tree demos
`usb-input`, `usb-serial`, and `usb-camera` build with no external
sources. Software ownership tests do not by themselves establish physical
DMA drain or hotplug qualification.

## Replay recorded PCM independently of I2S capture

Include [sunstone_replay.h](../../include/sunstone_replay.h) with one
caller-owned `struct ss_replay` per reader. Call
`ss_replay_open(&reader, &format, pcm, bytes, frames, paced)` on raw
samples after any container header, using 8,000 to 192,000 Hz, one or two
interleaved channels, signed little-endian 16-, 24-, or 32-bit samples, and
at least one full window of `frames` inside `[min_frames, max_frames]`.
`ss_replay_open()` returns `1` on success and `0` on invalid input.

`ss_replay_next(&reader, &pcm_view, &bytes_read)` returns `1` with a
read-only slice pointing directly into the caller's recording, allocating
no capture buffer and supplying no writable headroom. Keep the recording
unchanged while using the reader or any returned slice. The final slice may
be shorter if it has at least `min_frames` frames. It returns `0` at end of
file and `-1` on error without modifying outputs.

With `paced = 1`, the first call records the start counter tick and each
call sleeps via `ss_sleep_until()` until the cumulative frame duration has
elapsed (rounded up to microseconds so late readers catch up without drift).
With `paced = 0`, reads return immediately.

## Validation and limits

- `checks/sunstone-app-abi.py` verifies the compiled ABI layouts and runs
  `hello-compute` across input boundaries.
- `checks/all-services.py` checks the all-services result record, pool
  snapshot ring, inputs, and loopback echo peer.
- `checks/os-audio-replay.py` exercises independent PCM readers alongside
  modeled I2S capture under AddressSanitizer, UndefinedBehaviorSanitizer,
  and AArch64 instruction emulation.
- `checks/storage-fence.py` tests the microSD write-fence boundaries and
  the boot-slot update window.
- Every `ss_*` call executes as a direct function call using atomics with
  no exception trap. EL3 admission validates the launch contract and build
  ID once at boot.

Layout figures and host-check results are recorded in
[app-abi.jsonl](../evidence/app-abi.jsonl).
