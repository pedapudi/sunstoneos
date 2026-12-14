# SunstoneOS application interface and OS core build

**Status: implemented.** One primary application with an optional fixed GPU
peer, or no application. Host-tested; the board-qualified application paths are
in [the application status](../status/application.md).

An application on SunstoneOS is code linked into the OS image. It places its
main task and states its supervision window in its init hook, and each
session states the inputs, outputs, devices and deadlines of one run. The OS
builds its start list, supervision table and interrupt routes from the
application's name and the services the image links, and admits a session only
when the image can serve what the session grants. Applications reach the OS
through `ss_*` functions. The OS core contains no application; external
applications such as the mimus speech recognizer build against this kit
([layering audit](../layering-audit.md)).
[The application guide](../application-guide.md) explains how to write,
build and run an application against this interface.

An image holds zero or one primary application. A primary GPU application may
declare trusted GPU peer tasks. Each peer receives a GPU-only grant and uses
the primary's program and memory map. The primary application owns the session,
inputs, results and host operations.

## The kit

- `include/sunstone_app.h`: the grant, the application calls and the init-hook
  calls that place the main task.
- `include/sunstone_session.h`: the session, host frame and result layouts.
- `tools/sunstone_abi.py`: reads the interface numbers from the headers and
  tells host tools what an image links: its entry points, its application name
  and whether it uses the NPU.
- `apps/hello-compute/`: an application in this repository that returns the
  Adler-32 checksum of its input.
- `checks/sunstone-app-abi.py`: compiles hello-compute for the host and for
  `aarch64-none-elf` and runs it at input boundaries. Application-specific
  input and runtime-bound assertions live in each application repository.
- The CPU-return launch path for any application: `apps/os/prepare.py` builds
  the SRAM launcher, launch request and contract, `apps/os/cpu-return-host.py`
  reads the return layout and performs one returning run, and
  `tools/dev-run.py` builds the typed session for the image and runs it. Its
  default image is hello-compute built with the CPU-return lifetime.

An application gives its deadline and retained job count when it creates the
compute context. The driver sizes its job storage from that declaration.
The legacy queue's remaining record bounds are in the compute design.
[Compute context resources and job limits](gpu-compute-queue.md#context-resources-and-job-limits)

## The application and the session state what a run needs

The application's code states its identity and placement:

- **Name and entry points.** The registration names the application
  (`add_sunstone_application`, a lowercase letter followed by `[a-z0-9-]`). The application
  defines `<name>_main(const struct ss_grant *)` and optionally
  `<name>_init(void)`, with `-` written as `_`, and declares them itself.
- **Main task.** The init hook calls `ss_main_task(priority, stack_bytes,
  affinity)` and `ss_progress_window(window_us)`. Without the calls the main
  task has priority 2, a 4 KiB stack and the affinity `SS_CORES_A55`, and the
  supervision window is 1 s. One core in the affinity fixes the main core. The
  worker cores are then every other core the application may use: the other
  Cortex-A55 cores, and from a Cortex-A76 main core every other core
  (`os_worker_cores` in [apps/os/grants.c](../../apps/os/grants.c)). Several
  cores let the main task run on any of them, and the grant's `main_core` is
  `SS_MAIN_CORE_ANY` with no worker cores. The OS creates no worker task; the
  application creates its own and chooses their affinity. The OS admits
  main task priorities below the image's `configMAX_PRIORITIES`. An application with a main
  task or a task on a Cortex-A76 core is never moved to the A55 cores: its
  start is refused when the CPU boot-point check fails. The heap grows from
  the ledger ([application-memory-layout.md](application-memory-layout.md)).
- **NPU.** The image uses the NPU when it links `ss_npu_run`,
  `ss_npu_register_graph` or `ss_npu_queue_open_linked`
  (`NPU_ENTRY_POINTS` in `tools/sunstone_abi.py`). With the NPU queue, a main
  task on the A55 cores runs on the queue's core.
- **Capture format.** The application gives `ss_capture_open` the sample rate,
  channels, sample bits and the minimum and maximum frames of one capture.
- **USB input queue.** The application gives `ss_input_open` the event queue's
  depth, a power of two of at most 2^31, and the open takes the queue from the
  unified ledger.

The session states the run (`tools/session.py build`): the inputs the host
uploads, the outputs the host reads back, the large regions, the devices to
grant, the run deadline, the return reserve and the result size. Each input
and output has an address that the host places and a length. The host places
them on 2 MiB boundaries in the application window `0x44000000`-`0x47000000`,
then in the slot 1 area `0x48000000`-`0x79000000`, then in upper memory from
`0x80000000`. The grant's `regions` span table lists the inputs, then the
outputs, in run-description order, and the application names a region by its
index. The session grants a device only when the image links its service. USB0
and its host channel require the `usb-device` grant, and the other USB classes
name USB2 host peripherals. At most one capture device is granted. Thermal
supervision is always present, and the NPU client is selected by its service
record. The CPU clock grant is the session's, and a returning session must
carry it. Large regions are session records (`SS_EXTENT_LARGE`,
[large regions](large-app-regions.md)).

The session carries its lifetime; by default the session tool derives it from
the run deadline and the return reserve
([os-image.md](../os-image.md#the-session-carries-its-lifetime)). The OS refuses a
session whose lifetime does not hold them.

**The NPU core.** `struct ss_grant.npu_core` names the core whose task may use the NPU queue (`SS_NPU_CORE_NONE`, `0xffffffff`, when the session grants none). The OS fills it
from `os_npu_queue_core()` (`apps/os/npu.h`), the same function that the queue's own test calls (`apps/os/npu-queue.c`). An
application on the A55 cores is placed on that core and submits from its main task; one with its main task on an A76 core keeps its cores,
must have that core among its worker cores (the placement call is refused otherwise), and creates its producer task there in its init hook,
with `ss_task_create_static_affinity_set` (include/sunstone_app.h), which creates the task in the application's address space; a direct FreeRTOS creation in the hook is refused with detail 0x7a1. The task that opens the queue is its producer.

`struct ss_grant.regions` is a pointer to `region_count` spans, which the
image tables size from the session (`ss_grant_spans`). An input is the host's
upload; the main task authenticates it against the session's SHA-256 before
`<name>_main`. Admission refuses an input or output outside the placement
areas or overlapping another. Admission takes an output's memory and zeroes
it, and the host reads it back after the run. An input in the application
window has a writable mapping, so the trusted application must not write it;
upper memory maps an input read-only.

## Host tools and admission read the image

- **Host tools** read the application's name, the symbols that tell what the
  image links, and the image identity from the ELF image
  (`image_info` in [apps/os/host.py](../../apps/os/host.py)). The session
  tool takes the inputs, outputs and options of the run from its arguments and
  the device rules from the image's linked services. The upload step places
  the inputs and the return step reads the outputs and the result.
- **The image link check** (`tools/sunstone-image-link.py`) compares the start
  list, service table and interrupt routes of the linked image with the
  registration. It also refuses an application object that references a symbol
  outside its own sources, the `ss_*` calls, FreeRTOS and the C and C++
  libraries.
- **OS admission** runs once, before the start hooks. It compares the session
  header's image identity with the build's identity, so a session prepared for
  another build of the image is refused. It then checks the session against
  what the image links.

## The session is a board prefix and typed extents

The host stages the encoded session at `0x41f00000`, below the monitor at
`0x42000000`. The session must also fit the linked read-only copy in the OS.
EL3 authenticates the complete span and publishes its length with the copy.

| Offset | Bytes | Contents |
| --- | --- | --- |
| 0 | 592 | `struct a733_board_session`, the board prefix |
| 592 | 64 | `struct ss_session_header`: magic, version, total bytes, extent count, granted device bitmap, flags, the image's build identity |
| 656 | variable | Extents: an 8-byte `{type, bytes}` header and its payload, each padded to 8 bytes |

Extent types (`include/sunstone_session.h`):

- **OS service extents**, found by type: thermal facts (1), audio receive
  facts (2, whose `capture_samples` is the capture length), NPU client facts
  (3), the CPU clock grant (4), the JPEG session (5), the USB memory
  reservation (6) and the adopted DMA0 service facts (7).
- **The run description**: INPUTS (16), an address, length and SHA-256 for
  each input; OUTPUTS (17), an address and length for each output; RUN (18),
  the run deadline, the return reserve and the result size; and LARGE (19),
  one record for each large region. Inputs and outputs are in run-description
  order.

**Stage-2 loader.** The loader includes no OS header and performs these steps:

- check that the slot's session extent length equals the header's `bytes` and
  fits the staging range and contains the 656-byte prefix and header (refusal detail 1);
- check the prefix magic, version, generation and lease, which the contract
  copies (detail 2), and the header magic and version;
- check the SID digest when the header's `SS_SESSION_BIND_SID` flag is set
  (detail 4);
- stamp the prefix epoch, overwriting any stored value, then bind the length
  and SHA-256 into the contract.

It reads no extent and no workload number, and does not write into the CPU
grant. A malformed grant or extent therefore enters the image, where contract
admission stops with status 1, detail 1 while WDT0 is armed, so recovery is
the watchdog reset. The card writer runs the same session check offline, so a
card with a malformed grant is refused before it is written.

**OS admission** checks:

- the board prefix with the board validator, and the header magic, version,
  length and image identity (the header's digest equals the build's identity);
- that the extents are in bounds and padded, and that each type appears at
  most once;
- every OS service extent with its validator. For the CPU grant, admission
  copies the extent, stamps the prefix epoch into the copy when the grant
  names clusters, and calls `a733_cpu_clock_grant_load`; a grant without
  clusters keeps the zero epoch that the function requires;
- that every granted device has a service in the image (a device without its
  linked service is refused) and that the grant holds at most one capture
  device;
- that an image without the USB class services grants no mouse, serial or
  camera device and grants a keyboard only with USB storage;
- that a grant without USB storage has no capture device, no radio service and the
  `SS_SESSION_BIND_SID` flag (the recorded mode without storage, which the
  loader binds to the board's SID words);
- that the audio extent has a nonzero `capture_samples` (the application's
  capture format bounds it when the application opens the capture);
- that every input and output lies in a placement area, on a 2 MiB boundary in
  upper memory, and overlaps no other, and that the large records are well
  formed;
- for finite lifetimes, that the session lifetime leaves the run deadline and
  the return reserve.

The board prefix keeps a `workload` word that must agree with the device
grant (`apps/os/session.c`). It is 0 for storage, 4 for storage with keyboard, 2 for
no storage, 0 for any USB class device in an image with the class services,
and 1 in an image with the radio service. Applications derive their mode from
the grant, not from this word.

## Applications call the OS through plain functions that are safe at EL0

FreeRTOS tasks on SunstoneOS run at EL0 unless the image selects EL1, and EL0
tasks call kernel functions directly; kernel data, stacks and heap are mapped
read-write at EL0 ([memory protection](../memory-protection.md)). Each call
is an atomic store or load in shared memory, with an EL1 owner task doing the
device work. A system-call trap for each call would add an exception entry and
exit and would isolate nothing while EL0 can write kernel data. Applications
are trusted code, and the calls check no ownership; device calls enforce
grants.

| Call | Behaviour |
| --- | --- |
| `ss_grant()` | Immutable record of the grant: devices, main core, worker cores, region spans (inputs, then outputs; the inputs' actual lengths), capture length and the finish-by time. |
| `ss_live()` | 1 when the session is live and the granted devices are ready, 0 while they are starting, -1 once the session has ended. |
| `ss_progress()` | One atomic store into the application's supervision record. |
| `ss_throttled()` | Thermal load hint. |
| `ss_clock_ready()` | 1 once the CPU clock owner has finished the grant's requests, or when the image grants no CPU operating points. |
| `ss_capture(sequence, &pcm, &bytes)` | PCM in the format given to `ss_capture_open`, with `capture_frames` exact for I2S. (The retired headset device's segments used it too; a headset's audio now arrives as Bluetooth Classic events.) The 64 bytes before the samples belong to the caller, so an application writes a WAV header in place without a copy. |
| `ss_host_recv(&request, wait_us)`, `ss_host_send(&reply)` | A mailbox for one 16-byte request in the application's range and its reply. The application's declaration bounds each reply's payload. The USB0 owner wakes the waiting task and passes the next request after the previous reply transfers. |
| `ss_storage_read(sector, data)`, `ss_key_report(&report)` | One 512-byte read from the USB storage leaf, and the next boot-keyboard report, both served by the OS USB2 owner. |
| `ss_npu_model_count()`, `ss_npu_model_info(index, &model)`, `ss_npu_model_find(name, &index)` | Discover immutable image-linked model names, tensor counts and concatenated byte sizes. Find resolves a semantic name to the image-local index. |
| `ss_npu_run(model, input, input_bytes, output, output_bytes, timeout_us)` | Submit and poll one image-linked NPU model through ordinary memory and atomics. Identical repeated calls return 0 while pending, 1 after copied output, -2 for refused work, or -1 when unavailable or failed. |
| `ss_npu_close()` | Submit and poll CLOSE after the final consumed result. The application must close before finishing. |
| `ss_finish(result, bytes)` | Copies the result into the OS result record and ends the application. A returning lifetime then returns to the host; the resident lifetime keeps the record readable over the host channel. |
| `ss_fail(detail)`, `ss_fail_value(detail, value)` | Record the first application failure and end the session. In the returning lifetime the board then stops every core and returns to the ROM with the failure record ([failure return](failure-return.md)); other lifetimes end at the watchdog. An application that owns an NPU client closes it when `ss_live()` turns -1. |

The header also declares calls for large-region access (`ss_large_*`), CPU
topology, work splitting and observations (`ss_cpu_topology*`,
`ss_work_split*`, `ss_cpu_observations`), thermal status, counter ticks,
activity, clock and heap-peak telemetry, NPU graph registration, fault
information and the NPU diagnostic observer. The header comments define them.

The NPU service is selected by the image. Application buffers remain borrowed
until the request completes; a failed request retains them for that session.
Unknown model indices and incorrect byte extents are refused before posting a
request. Input and output are concatenated tensors in model order, each
direction at most one MiB. `timeout_us`, at most one second, bounds hardware
SUBMIT. The session bounds the mailbox and LOAD; OS send and collect each use
a two-second wait bound. [The SDK diagnostic](../../apps/npu-sdk/README.md)
records the owner, failure-race and privilege checks and their physical
limits.

`ss_fail()` calls `board_fail_at()` with the application failure group, the
detail and the caller's return address. SVC `0x5c0e` preserves that record
through watchdog reset and through the failure return. [The watchdog
record](../watchdog.md#rtc-words-retain-progress-and-the-first-failure)
defines the fields. `checks/harness.py` steps over that SVC in function-level
models without exception vectors.

The mailbox keeps application code out of the EL1 USB0 owner: a fault or block
in application code cannot stop the OS fault and thermal reports.

**Main task.** The OS creates the main task from the placement that the init
hook set, or the default. Before it calls
`<name>_main`, the task waits for `ss_live() == 1` and authenticates every
input in 4 KiB steps with progress reports. The CPU clock wait is the
application's. Returning from `<name>_main` is a failure.

**Result record.** `struct ss_result` holds magic, version, record size,
epoch, generation, status and payload length, followed by the payload.
Admission allocates the record, 56 bytes plus the session's result capacity, in
the ledger below 4 GiB, where the runner's 32-bit FEL reads reach. The image's
fixed 104-byte record, the symbol `ss_result_record`, has status
`SS_RESULT_PUBLISHED` and names that record's address and size; a failure
overwrites it with the failure record. OS operation `0x80` reads the result. The application has
a host-side decoder for its payload. A failed result carries a `struct
ss_failure` payload written once for the first failure.

**Host channel.** The OS owns the USB0 exchange and its 64-byte frame header,
including the magic `0x424d494d` and the storage-state word at offset 24. The
fault, NPU, thermal and performance reports use operations 5-8; OS operations
take numbers from `0x80`. The OS fills the frame header; the application
supplies the version word, state, total, tag and payload of its own replies.

An application can define the read-only array
`ss_host_reply_limits[SS_HOST_OPERATION_COUNT]` with one maximum payload
length per application operation. A zero entry permits a header-only reply.
An image without the array uses the original SDK limit of 1,024 bytes per
application operation. Admission reserves one frame in the memory ledger for
the largest declared application reply or OS report page. It refuses
nonzero entries for the OS reports and fails startup if the frame cannot fit
in memory.

`ss_host_send` copies the payload into the frame before it returns. The host
reads the 64-byte header and its `bytes` payload, accumulating data across
USB bulk transfers. The OS result and thermal operations page their records
using the request's 16-bit `count` field. The application defines the meaning
of that field for its own operations.

## The build composes an OS core with one application

- **`sunstone-a733-os-core`**: an object library with the board composition
  (the board sources without the board's USB0 exchange, USB2 client,
  identity hook, admission and supervised boot). It also contains the OS services, admission,
  start, supervision, thermal and watchdog code, the interrupt table and fault
  capture, and the C and C++ runtime. Each device service (I2S capture,
  GPU, the video decoder and encoder) and each selectable OS service (radio station, NPU client) is
  a separate object library.
- **`add_sunstone_application(name SOURCES ... [LIBRARIES ...] [INPUTS ...] [TASK_PRIORITY_MAX n] [TASK_COUNT n])`**:
  an object library of the application's sources, compiled with the core's
  flags. `LIBRARIES` lists the OS services that the application links beyond
  the core's, such as the video decoder and encoder. `TASK_PRIORITY_MAX`
  declares the highest task priority the application uses. The image sizes
  the priority queues for that declaration and the standard levels 0 to 7.
  The scheduler's single 32-bit priority bitmap can represent levels 0 to 31.
  Use `SS_LINKED_TASKS(name, storage)` from `sunstone_task_capacity.h` beside
  a static task control block or array to include its capacity in the image.
  `TASK_COUNT` covers application workers outside those contributions,
  including tasks awaiting retirement. The OS counts the main task separately.
  These counts size the scheduler's tables at boot; they are not a limit. An
  application may also create tasks with `xTaskCreate`, from its init hook or
  any task: the TCB comes from the heap, the stack from the guarded stack
  allocator above an unmapped guard page, and the scheduler's tables grow when
  they are full, so memory bounds the number of tasks. `vTaskDelete` returns
  both. The caller's stack size and the guard page protect such a task; the
  stack-depth proof (`tools/task-stack-depth.py`) covers the OS's own tasks.
- **`add_sunstone_image(target LIFETIME supervised|return APPLICATION name)`**:
  the image. It compiles `apps/os/image-tables.c` with the application's name
  and entry point, links the core, the device services and the application,
  and adds the application sources to the build identity. An image is a choice
  of lifetime and application; a supervised image also admits resident
  sessions. The session grants the OS services, the NPU among them.

```cmake
add_sunstone_application(hello-compute
  SOURCES apps/hello-compute/main.c)
add_sunstone_image(sunstone-a733-os-hello LIFETIME return APPLICATION hello-compute)
```

`apps/os/image-tables.c` defines, from the application's name and the services
the image links:

- **Start list:** the OS service entries, then the application's entry with
  `os_application_task_privileged`, `os_application_pins` and
  `os_application_start`. `os_application_pins` checks the mappings of the
  session's inputs and outputs. The OS creates the main task before the
  scheduler starts and then calls `<name>_init`.
- **Supervision table:** board services, then the application's service, then
  the OS services. The application's row holds window 0; the live window is
  `os_application_window_us`, which `ss_progress_window` sets (default 1 s).
- **Interrupt routes:** each device and OS service row names its INTID,
  handler and core rule. Thermal 71 and I2S DMA 143 go to core 0, NPU 97 to
  the NPU core, and GPU 95 to the service core. The return path saves these
  routes and no others.
- **Result record and span table:** the fixed 104-byte `ss_result_record`, and
  the grant's `ss_grant_spans`, sized for the most inputs and outputs a session
  holds.
- **Deadline slots:** one for each task that can register a deadline owner.

## Trusted GPU tasks share one admitted memory map

The image declares its peers through `ss_gpu_shares`. Each entry gives the
task name, priority, stack size, entry function and shared compute program.
An image can declare a single peer with `ss_gpu_share`. Admission requires a
GPU grant and a fixed main core. It assigns each peer a distinct worker core
from the primary application's grant and uses the declared stack size,
which must be a multiple of 16 bytes. The unified allocator backs
the peer tasks and compute client records. Each peer waits on its worker
core's local scheduler timer and receives a GPU-only grant without worker cores.

A peer calls `gpu_queue_context_join` after the primary creates the context.
Each task receives its own client handle, submission slot and completion
queue. The handle belongs to the task that received it. The primary controls
context creation, close, open and recovery waits. Each task keeps its job's
buffers stable until its own terminal record arrives. Concurrent writes must
use disjoint ranges or be synchronized by the tasks.

Returning from a peer entry drains the peer's owed records before marking it
finished. The primary's `ss_finish` waits for all peers within the admitted
absolute deadline, quiesces GPU work and publishes the result.
Resident completion also quiesces the GPU before suspending. Failed isolation
retains memory and prevents successful completion. The composition supplies no
isolation between trusted applications sharing the GPU address space. The
[generic GPU compute queue](gpu-compute-queue.md) admits application programs
and region leases and serializes work from the primary and its peer.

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

### Session hooks validate and publish bounded inputs

A port that supplies a session header for the storage-derived launch path
defines `SUNSTONE_APPLICATION_SESSION`, which enables the boot hook
`sunstone_application_session_prepare(const uint8_t *session, uint64_t deadline)`.
The hook may be a macro or a static inline function visible through that
header. The OS calls it after publishing the immutable session and before
cached CPU startup. The deadline uses the architectural counter's tick units.

The hook validates its application fields and completes publication of
admitted application inputs before the deadline. It returns nonzero on success
and zero on refusal or publication failure; zero stops boot with code `0x309`.
It starts no device work and grants no storage writes. Without the selector,
boot runs only the common OS session path.

An application-specific SRAM request additionally defines
`A733_APPLICATION_REQUEST_MAGIC` and `sunstone_application_wire_valid(session)`.
The launcher checks that request identity and validator before entry
(`platform/a733-storage-launch/launch.c`). The validator returns nonzero only
for a supported, bounded immutable session; its failure uses the launcher's
ordinary refusal path.

### Preparation takes an explicit application admission callback

The Bluetooth preparation functions accept the keyword callback
`application_admission(record, profile, manifest, image_hash, cache, frozen)`.
The OS first validates the common session, profile, firmware spans, provider
identities and evidence. The 832-byte application profile then requires the
callback, which validates application-specific memory reservations, input
extents and hashes, and raises on refusal; returning normally means success.
It must not communicate with a device.

The cache maps admitted absolute evidence paths to immutable bytes. When
`frozen` is true, the callback uses only those cached bytes and refuses a
missing input. When false, it may read a declared input, verify its digest and
retain its bytes in the cache. The same callback goes to `prepare()` and
`validate_bundle()`. The OS refuses an extended application profile without a
callback.

CPU-return clock validation requires the explicit keyword `input_reservation`
naming the application's reviewed DDR record. The generic validator supplies
no application field name.

## USB input, serial and camera services

Applications request `usb-keyboard`, `usb-mouse`, `usb-serial` and
`usb-camera` independently in their session. Every OS image links these
services; the session's device bits grant them, with the USB host. A class grant does not grant USB
controller register access. The USB owner task receives interrupt completions
and application request notifications, and dispatches class work in task
context.

`ss_input_event` copies keyboard changes and pointer motion or button changes
into an application event. `ss_key_report` remains available for applications
that consume the eight-byte keyboard compatibility report. An application can
consume events only for its granted classes. A full queue drops incoming events
and preserves those already queued. Applications can read the cumulative
overflow count with `ss_input_dropped`.

`ss_usb_serial_acquire` returns a read-only receive buffer.
`ss_usb_camera_acquire` returns a read-only list of frame slices. Payload bytes
stay in the OS-owned USB transfer buffers. The application releases each lease
token with the matching release call after its last read. The owner task
processes release requests before rearming the buffers. Tokens increase across
attachments. Repeated or stale releases fail. The camera owner validates
each shared release request against its own outstanding token and retains a
frame while gathering it for JPEG decode.

`ss_usb_serial_write` borrows the application's immutable buffer. A successful
submission retains the buffer until `ss_usb_serial_write_result` reports
actual completion or failure after controller drain. Disconnect alone does not
release a pending write. `ss_usb_serial_configure` sets baud rate, data bits,
parity, stop bits and flow control through the upstream class driver's
bridge-specific requests; the serial demo configures 1,000,000 baud, eight
data bits, no parity and one stop bit before receiving. Configure then asserts
DTR and RTS, as a terminal does when it opens a port.

`ss_usb_serial_control` sets DTR (bit 0) and RTS (bit 1) to the values the
application gives, with CDC `SET_CONTROL_LINE_STATE` or the bridge's own
request. Devices use these lines for more than flow control: the ESP32 boot
loader, for example, enters download mode on a DTR and RTS sequence. Control
and configure share one sequence space and one outstanding request, and both
report through `ss_usb_serial_config_result`.

`ss_usb_serial_identity` copies the attached device's vendor ID, product ID,
serial-number string and attachment number. The attachment number increases
on every attach, so an application can find a device by its IDs and serial
number and notice that it reset and enumerated again. The host task reads the
serial number in US English (language 0x0409) when the device attaches, and
reports the device to the application only after that read. A device with no
serial number, or one that refuses that language, reads as an empty string.

Class calls return one for a result, zero while pending and minus one on
refusal or disconnect. `ss_usb_wait` sleeps until a class completion or
timeout; interrupt completions and owner-task publications wake the
application. Disconnect retires queued unread leases and input events; held
leases remain readable until explicit release. The demos `usb-input`,
`usb-serial` and `usb-camera` each build without
external application sources. The first returns its first input event, the
second echoes one receive buffer and returns the receive and transmit byte counts. The third checksums a frame in place, releases it and returns its
sequence, byte count, checksum and dimensions. The software ownership contract
does not establish physical DMA drain or hotplug qualification.

`SUNSTONE_A733_OS_USB_JPEG=ON` adds one hardware MJPEG decode to the camera
demo. The session supplies JPEG extent type 5, a complete 856-byte
`a733_jpeg_session` with version 4 and the matching board prefix, which binds
reviewed electrical, initial-isolation, memory and supervised recovery
evidence. Fixture and reference hashes are zero because the camera supplies
runtime content. The OS validates the vendor's 624 MHz operating point at
800 mV and distinct resource owners before accepting the extent.

`ss_usb_camera_decode` retains the frame lease while the OS gathers its slices
once into the decoder's contiguous input. The OS reuses the native JPEG
platform, IOMMU setup, command executor and retained output checks, and returns
packed active planar Y, Cb and Cr bytes in a private retained buffer. It
permits one decode per image; completion retains the decoder resources and does
not establish DMA drain or authorize a return to ROM.

USB class images reserve a 16 MiB non-cacheable pool at
`0x47000000..0x48000000`. Session extent type 6 carries four little-endian
64-bit words (version 1, physical base `0x47000000`, size `0x01000000` and
application alias base `0x7a000000`) followed by a 32-byte reservation-evidence
hash. The extent identifies reviewed physical ownership and remote-writer
exclusion for the additional RAM range under the board's memory authority; the
boot-image DDR record alone does not establish that authority. The sealed
session validates the extent before the MMU maps the pool.

The USB host's first 5 MiB allocation starts at the pool base. Only its shared
payload pages, at offsets `0x40000..0x440000`, have a read-only application
alias. Controller rings, contexts, scratch space and later JPEG allocations
remain inaccessible through that alias. The OS identity mapping permits writes;
both aliases use identical non-cacheable attributes. The native serial owner
translates a retained receive view back to its OS address for a zero-copy echo
transfer. A trusted application may process only its own completed leases;
grants control service admission and give no per-class confidentiality against
an application that guesses another payload address.

## Recorded PCM can use the capture interface without a device

An application can open an audio format and use an authenticated input
without requesting a capture device. The image reserves capture storage from
the maximum frame count of the format. `ss_capture_replay_open(region, offset,
frames, paced)` selects raw PCM in that region. The offset can skip a container
header; the service does not parse containers or convert samples.

The source format is the opened sample rate, channel count and signed
little-endian sample width. Replay accepts one or two channels and 16-, 24- or
32-bit containers. The region length after the offset contains whole frames,
and the requested window fits the source, capture storage and the format's frame
bounds. A granted I2S device excludes replay. Opening replay changes
no device ownership and is allowed once per image lifetime.

One application task then calls `ss_capture` with consecutive sequences
starting at 1. Success returns one copied window in the ordinary capture
buffer, with 64 writable bytes before the PCM. Input bytes remain unchanged.
Repeating a completed sequence returns the same output. Requesting the next
sequence releases the earlier output; stale sequences are refused even while
pacing is pending. EOF returns -1 without changing the output arguments. A
shorter final window succeeds only when it meets the format's minimum frame
count.

With `paced=1`, the first request starts a recording clock. A window becomes
available after its cumulative frame duration, rounded up to the architectural
counter tick. Later windows follow that same clock, so a late consumer catches
up without adding drift. Calls return 0 while waiting; applications use
`ss_progress` and `ss_usb_wait` between polls. A counter regression retains a
failed replay. With `paced=0`, copied windows are available immediately.

## Validation and limits

- `checks/sunstone-app-abi.py`: the compiled layout of the interface and
  hello-compute at input boundaries.
- `checks/os-audio-replay.py`: the production capture implementation compiled
  without I2S support, under AddressSanitizer,
  UndefinedBehaviorSanitizer and AArch64 instruction emulation. No host check
  executes the linked instructions of a generic application with this capture
  path.
- Admission costs one comparison of the image identity per boot. Input
  authentication hashes each input in 4 KiB steps in the main task
  (14.2 MB for the mimus inputs). Each `ss_*` call is a direct function call
  with atomic accesses and no exception entry.

Layout figures and host-check results are records in [app-abi.jsonl](../evidence/app-abi.jsonl).

## Open work

1. Time the staged recorded run from entry to the first recognition, and the
   host's 16 KiB transcript collection (16 reads), on the board; both
   predictions are recorded as not run.
2. Map inputs in the application window read-only; only upper memory does.
