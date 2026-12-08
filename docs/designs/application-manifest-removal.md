# Making the application manifest optional, then removing it

**Status: design, for the owner's review. No code has changed.** The image
keeps one primary application and its optional GPU peer; running several
applications at once is outside this design.

Today every application has a `manifest.json` ([the application
interface](app-abi.md)). `tools/sunstone-manifest.py` turns it into the
`sunstone_manifest` section of the image and into generated tables, and host
tools read the section back. This design traces each field to the code that
reads it and to the purpose that code serves, and replaces the field with
something derived from that purpose: the application's code, the OS's own
allocator, or the host's description of one run.

## End state: no application manifest

The application manifest, its section, `struct ss_manifest` and the
generator's `emit` and `decode` commands are deleted. Each fact the manifest
carries today ends in one of three places:

- **The application's code.** Entry points, main-task attributes, the
  supervision window, the device classes it opens and their parameters, and the
  memory it allocates come from symbols and calls.
- **The OS.** Table sizes come from the unified memory ledger at the time a
  task, device or buffer is created, instead of from counts fixed at build time.
- **The host's run description.** The inputs, the devices to grant, the run
  deadline, the CPU clock grant and the result size of one finite run belong to
  the bring-up harness. They reach the image in the session, as several of them
  already do. The run description is per run and is never linked into the
  image. It applies only to finite runs: a resident application has none.

No field has a purpose that needs a build-time declaration by the application.
Two purposes have no derivation from code, and both belong to the harness:
pinning an input to known bytes (a pinned `sha256`), and refusing a run that
lacks a device the test needs (`devices.required`). Both move to the run
description.

## The manifest has 26 fields and about 240 consuming files

The counts below are tracked files outside `docs/` that name a field's
identifiers (its C field, its JSON key or a generated symbol), found with
`git grep` when this design was written. Generic names make some
counts approximate, and the union is 244 files: 79 in applications under
`apps/`, 34 in the OS under `apps/os/`, 72 checks, 25 tools, 15 headers, 5 CMake
files and 14 in `platform/`, `runtime/`, `drivers/` and `kernel/`. The manifests
themselves are 47 JSON files in `apps/`, ten QEMU fixtures in `checks/qemu-os/`,
one hand-written C manifest (`apps/gpu-queue-peer/manifest.c`), and four JSON
files and about 23 code, build and check files in the mimus port
(`sunstoneos/` on `origin/port/sunstoneos`).

Host tools read the section through `image_manifest` in
[apps/os/host.py](../../apps/os/host.py), except the image link check, the
host admission harness and the session tool's manifest comparison, which read
it directly. At run time the host needs only the
section digest, the device bits, the INPUT regions, the WORK and OUTPUT regions
with their `scratch` flag, `output_limit`, `clock_use` and the two deadlines.
Everything else is read at build time or by checks.

Purposes:

- **Harness:** the finite session the host runs over USB.
- **Isolation:** what a session may grant, or what the application's address
  space maps.
- **Sizing:** the size of a table or buffer.
- **Linking:** symbol names, linked services and interrupt routes.

| Field | Files | Main consumers and what they need it for | Purpose |
| --- | --- | --- | --- |
| `name` | 10 | Entry symbols and `<name>-app.h` (generator); registration equality (`tools/sunstone-image-link.py`); decoder lookup `apps/<name>/host.py` (`tools/board.py`) | Linking |
| `devices.required`, `devices.optional` | 18 | Admission bound and required set (`apps/os/session.c`, `apps/os/host.py`); what the session grants (`tools/session.py`); linking the headset and video decoder (`cmake/sunstone-image.cmake`); G2D and video-decoder interrupt routes (generator); Wi-Fi refusal (`tools/board.py`) | Isolation, harness, linking |
| `cpu.cluster` | 9 | Main core and GPU route (`apps/os/application.c`, generator); A76 boot-point check (`apps/os/cpu.c`) | Placement |
| `cpu.workers` | 5 | Worker-core mask (`apps/os/grants.c`); wake and waiter tables of `workers + 1` (generator); card policy (`apps/os/card.py`); mimus `MIMUS_MAX_WORKERS` (`cmake/engine.cmake` in the port) | Placement, sizing |
| `cpu.priority`, `cpu.stack_bytes` | 4 | Main-task creation (`apps/os/application.c`); static stack (generator) | Placement, sizing |
| `cpu.heap_bytes` | 11 | Linked heap or an upper-memory heap region (`cmake/sunstone-image.cmake`, generator) | Sizing |
| `cpu.clock_grants`, `cpu.perf` | 14 | Upper bound of the CPU clock grant (`apps/os/session.c`, `tools/session.py`, `apps/os/card.py`) | Isolation |
| `regions` (input) | 96 for all regions | Upload addresses, lengths and digests (`input_facts` in `apps/os/host.py`, `tools/board_images.py`, `apps/os/prepare.py`, `apps/os/card.py`); INPUTS extent check (`apps/os/session.c`); authentication before main (`apps/os/application.c`) | Harness |
| `regions` (work) | | Mapping in the application's space (`apps/os/large.c`, `platform/a733-smp-cached/memory.c`); `os_application_pins`; GPU leases and initializers (`apps/os/gpu.c`); DRAM backup (`backup_regions`) | Isolation, sizing |
| `regions` (output) | | Host readback after a run (`backup_regions`, `apps/os/cpu-return-host.py`) | Harness |
| `regions` indices | | `<NAME>_REGION_*` and `ss_grant()->regions` (40 application files) | Linking |
| `large_regions` | 18 | Card loader records (`apps/os/large.c`, `apps/os/large_sd.c`); SD loader linking (`cmake/sunstone-image.cmake`); `<NAME>_LARGE_*` | Harness, sizing, linking |
| `audio` | 13 | Capture format and buffer size (`apps/os/capture.c`); capture length bounds (`apps/os/session.c`, `apps/os/host.py`) | Sizing, harness |
| `usb.input_events` | 5 | Input queue depth (`apps/os/usb-service.c`) | Sizing |
| `usb.devices` | 12 | USB host record count, compiled into the OS core (`cmake/sunstone-image.cmake`, `apps/os/usb-memory.c`) | Sizing |
| `deadlines.run_us`, `return_reserve_us` | 24 | Session lifetime at configure time (`tools/session_lifetime.py`, `cmake/sunstone-image.cmake`); admission (`apps/os/session.c`); finish time (`apps/os/application.c`) | Harness |
| `deadlines.progress_window_us` | | Supervision window of the application row (generator, `tools/sunstone-image-link.py`) | Supervision |
| `output_limit` | 39 | Result record size (generator); result geometry and decoding (`apps/os/host.py`, `tools/board_images.py`, `apps/os/cpu-return-host.py`) | Harness, sizing |
| `host_ops` | 5 | Mailbox request range (`apps/os/application.c`) | Harness |
| `npu` | 41 | Session NPU record from `ss_application_npu` (`tools/session.py`); capacity admission (`apps/os/npu.c`); ring depth `<NAME>_NPU_IN_FLIGHT`; graph input region | Sizing, isolation |
| `gpu` | 24 | Job bound `os_gpu_job_us`; compile-time capacity checks (generator) | Sizing |
| `i2c`, `serial`, `rtc` | 4, 5, 2 | Declared buses and ports, rings and interrupt routes (`apps/os/i2c.c`, `apps/os/serial.c`, `apps/os/rtc.c`, generator) | Isolation, sizing, linking |
| `abi` | 5 | Version 1 record layout (generator) | Compatibility |
| Section digest | 67 | Binds a session to one build of the application (`apps/os/session.c`, `tools/session.py`, `apps/os/card.py`) | Harness |

## Each field is replaced from its purpose

The rule for run-time cost: no replacement adds a trap, a lock or a table scan
to a path that runs per job, per transfer or per context switch. Work moves to
image start, to a device's open call, to an allocation or to task creation, all
of which already run once per object.

**Linking.**

- `name` comes from `add_sunstone_application(<name> ...)`, which already
  names the target. The entry points stay `<name>_main` and the weak
  `<name>_init`. No run-time cost.
- Services with large dependencies (the headset with its Bluetooth stack, the
  video decoder, the SD loader) are linked because the application's CMake
  registration lists them in `LIBRARIES`, as any program links a library. Small
  services stay linked in every image, as the [one-image
  design](one-os-image.md) already does for most of them.
- Region and large-region indices are replaced by the order of inputs in the
  run description and by pointers that allocation calls return.

**Placement.**

- `cluster`, `priority` and `stack_bytes` come from a call in the init hook,
  `ss_main_task(priority, stack_bytes, cluster)`. The OS then runs the init
  hook before it creates the main task, where today it runs the hook after,
  and takes the stack from the ledger with a guard block, as it can today.
  Task creations in the hook name the application's space directly instead of
  borrowing the main task's tag. Without the call the main task gets the
  defaults below. The A76 boot-point check moves to this call and to any task
  creation with an A76 affinity. Cost: once, at start.
- `workers` stops being a count. `ss_grant()->worker_cores` lists every core of
  the cluster's order (`os_worker_cores` in
  [apps/os/grants.c](../../apps/os/grants.c)), since the application's task
  creations already choose their affinity and are not limited by the mask.
- The wake and large-region waiter tables of `workers + 1` entries become
  per-task state: the wake flag in a FreeRTOS thread-local storage slot of the
  waiting task, and the region waiters in a list whose nodes live on the waiting
  tasks' stacks. `os_wake` then reads one slot instead of scanning a table,
  inside the same critical section. Cost: lower than today.

**Memory.**

- `heap_bytes` and WORK regions are replaced by allocation from the unified
  ledger at run time, the `ss_memory_acquire` interface that
  [the application memory layout](application-memory-layout.md) and
  [unified memory](unified-memory.md) already describe. Each allocation maps
  2 MiB blocks into the application's table with the access it asks for (CPU
  read or write, GPU read or write). The heap grows through the same path.
- Mapping a block into an entry that was invalid needs a `DSB` and an `ISB` but
  no TLB invalidation, because the architecture does not cache translations
  that fault. Confidence in this rule is high; stage 3 confirms it against the
  Arm Architecture Reference Manual before relying on it. Cost: per allocation of
  2 MiB, never per access.
- GPU leases and NPU buffers name allocations instead of manifest regions. The
  fixed GPU dispatch addresses in `apps/os/dispatch.h`, which the mimus GPU path
  requires, go away. Zeroing at allocation replaces the region initializer
  section.
- `os_application_pins` is replaced by a check at allocation that the mapping
  matches the requested access.

**Devices.**

- The admission bound from `devices` is removed. Granting a device the
  application never opens isolates nothing, because applications are trusted
  and device calls already check the grant. The hardware rules stay in
  admission: one capture device, and the board workload word.
- The device's parameters move to its open call, which already exists for
  most classes. Each open takes its buffer from the ledger. Cost: at open.
  - I2C bus and rate: `ss_i2c_open`.
  - Serial baud, receive ring and trace depth: `ss_serial_open`.
  - Capture format and frame bounds: a new `ss_capture_open`.
  - NPU ring depth, slots and graph sizes: `ss_npu_queue_open` and
    `ss_npu_queue_register`.
  - GPU job bound: `gpu_queue_open`.
  - USB input queue depth: a new `ss_input_open`.
- Interrupt routes for every linked service are written at start, and each
  service enables its interrupt itself, as the G2D and video-decoder services
  already do in their start entries; a class that is opened enables it at
  open. The CPU return saves the routes the image has, as it does now.
- `usb.devices` becomes an option of the OS build, since it is already
  compiled into the shared OS core and every image of one build must agree on
  it.
- `clock_grants` and `perf` are removed. The session's CPU clock grant is the
  harness's decision, and the returning lifetime requires a grant in every case
  (`os_session_valid` in [apps/os/admission.c](../../apps/os/admission.c)).

**Supervision.**

- `progress_window_us` comes from `ss_progress_window(us)` in the init hook,
  with a default of 1 s, the value 32 of the 47 manifests use. Cost: once.

**Harness.** The remaining fields, `deadlines.run_us`,
`deadlines.return_reserve_us`, input and output regions, `large_regions`,
`output_limit`, `host_ops` and the section digest, move to the run description
and the session, as the next section describes.

## The harness separates from the application

The finite session exists so that the host can upload inputs, launch an image,
bound its run and collect a result. Each part of it changes as follows.

- **Session.** `tools/session.py build` takes the run description: inputs, the
  devices to grant and the facts that support them, `run_us`, the return
  reserve, the CPU clock grant and the capture length. It accepts these as
  options or from the application's host module, `apps/<name>/host.py`, which
  already supplies inputs and decodes results. The session header binds the
  image's build identity instead of the manifest digest. The session lifetime,
  today the configure-time constant `A733_BOARD_SUPERVISED_SECONDS`, becomes a
  session field that the host computes with the same formula
  (`tools/session_lifetime.py`). The stage-2 loader, the contract and the runner
  take it from there; this is the largest single change of the design.
- **`ss_grant()`.** It keeps the granted devices, the main and worker cores,
  the NPU core, the capture length and `finish_by_us`. Its region spans list the
  run's inputs, then its outputs, in run-description order.
- **`ss_live()`.** Unchanged. It reports device readiness and the end of a
  session, and in the resident lifetime it reports only readiness.
- **`ss_host_recv` and `ss_host_send`.** They become calls of the `usb-device`
  class. With one application per image, the application owns every request
  number from 0x00 to 0x7f except the OS reports at 0x05 to 0x08, so `host_ops`
  is not needed.
- **Inputs placed by the host.** The INPUTS extent gains each input's address.
  The host places inputs in the application window and the upper areas, as the
  generator does today. Admission checks that each input lies in those areas
  and overlaps nothing, and the OS maps it read-only into the application's
  space. The main task still authenticates every input before
  `<name>_main`. A pinned digest becomes a property of the run description.
  Card-resident inputs (today `large_regions`) become session records for the
  existing loader.
- **Outputs and result.** An output named in the run description is allocated
  and zeroed at admission and read back by the host. `ss_finish` copies the
  result into a record that the OS allocates below 4 GiB, because the runner's
  FEL reads use 32-bit addresses, and publishes its address and length in the
  return record that the host already reads. A fixed record of 104 bytes stays
  in the image so that a failure can always publish its 48-byte failure record
  without allocating. `output_limit` is not needed. Cost: one allocation at
  `ss_finish`.

## Migration in five stages

Each stage keeps every existing manifest working until the stage that deletes
the fields it replaces. Every stage ends with one board run before the next
stage starts.

### Stage 1: an application without a manifest builds and runs

`add_sunstone_application(<name> SOURCES ...)` accepts a call without
`MANIFEST`. The build then generates the manifest from the CMake name and from
defaults kept in one table in `tools/sunstone-manifest.py`, each with its
reason:

| Field | Default | Reason |
| --- | --- | --- |
| `cpu.cluster`, `cpu.workers` | `a76`, 7 | An application with no other claim may use every core; the A76 pair is the fast pair, and 25 of 47 manifests choose it. |
| `cpu.priority` | 2 | 44 of 47 manifests. |
| `cpu.stack_bytes` | 16,384 | Covers 46 of 47 manifests. |
| `cpu.heap_bytes` | 0 | 45 of 47 manifests. |
| `cpu.clock_grants` | true | The returning lifetime requires a CPU clock grant. |
| devices, regions, `large_regions`, `host_ops` | none | Nothing in the code declares them yet. |
| `deadlines.run_us` | 0 | The session lifetime bounds the run. |
| `deadlines.return_reserve_us` | 5 s | Every manifest uses 5 s. |
| `deadlines.progress_window_us` | 1 s | 32 of 47 manifests. |
| `output_limit` | 4,096 | Above the 48-byte failure record; the record costs 4 KiB of image RAM. |

An application that needs a device, a region or other values keeps its
manifest in this stage.

- **Done when:** `apps/event-waits`, whose manifest declares no device and no
  region, builds without its manifest, its session passes
  `tools/session.py check --admit`, and it returns on the board with the result
  its evidence records. Every other manifest in `apps/`, `checks/qemu-os/` and
  the mimus port generates byte-identical sections and tables.
- **Checks:** `checks/sunstone-app-abi.py` with a manifest-less case and the
  byte comparison, `checks/qemu-os-boot.py`, `checks/session-build.py`,
  `checks/deadline-owners.py` and `checks/docs-links.py`.

The owner can stop after this stage: the manifest is then optional for
applications that fit the defaults.

### Stage 2: harness facts move to the session

`tools/session.py` takes the run description; the session carries input
addresses, the lifetime and the image identity; outputs and the result use the
published record. The OS stops reading `devices` as an admission bound,
`clock_use`, input and output regions, the deadlines, `output_limit` and
`host_ops` from the manifest. For an image that still has a manifest, the
session tool derives the run description from it, so existing applications run
unchanged.

- **Applications:** the ten manifests with INPUT regions, in accel-overlap,
  cpu-npu-concurrency, gpu-fast, hello-compute, latency, npu-timing and
  storage-write-test; the two slot1-test manifests with OUTPUT regions; and
  mimus, whose host module already fixes its inputs.
- **Done when:** hello-compute builds without a manifest and returns the
  Adler-32 of an input the host placed, on the board.
- **Checks:** `checks/session-build.py`, `checks/os-session-host.py`,
  `checks/admission-preflight.py`, `checks/session-lifetime.py`,
  `checks/stage2-session.py`, `checks/runner-preservation.py`,
  `checks/board-runner.py`, `checks/card-boot.py` and
  `checks/qemu-os-boot.py`.

### Stage 3: memory comes from the ledger at run time

`ss_memory_acquire` with mapping at allocation, a growing heap, GPU leases and
NPU buffers of allocations, and allocation zeroing. WORK regions,
`heap_bytes` and the region initializers stop being read.

- **Applications:** the 21 manifests with WORK regions; in mimus, the arena and
  packed weights at literal addresses (`recorded.cc`, `paced.cc`), the GPU
  path's fixed addresses (`gpu_linear.c`, `recognition-ss.cc`, and
  `apps/os/dispatch.h` in SunstoneOS) and the fixed addresses in its checks.
- **Done when:** the mimus CPU recording and a GPU queue application reproduce
  their reference results on the board with allocated memory.
- **Checks:** `checks/ledger-nc.py`, `checks/memory-layout.py`,
  `checks/gpu-queue.c`, `checks/gpu-clients.c`, `checks/event-sd.py`, the
  large-region checks and `checks/qemu-os-boot.py`.

### Stage 4: devices take their parameters at open

Open-time parameters for capture, I2C, serial, RTC, NPU, GPU and USB input;
interrupt routes for linked services at start; heavy services linked through
the application's `LIBRARIES`; `usb.devices` as an OS build option.

- **Applications:** i2c-scan, serial-loopback, rtc-alarm, rtc-crystal,
  headset-fixture, vdec-check, the three G2D applications, the NPU and GPU
  applications, and mimus (capture, NPU encoder, GPU).
- **Done when:** each of those applications builds without a manifest, and one
  device application per class that has board evidence today repeats its result.
- **Checks:** `checks/os-audio-replay.py`, `checks/serial-loopback.py`,
  `checks/serial-ring-wrap.py`, `checks/usb-ledger-memory.py`,
  `checks/os-npu-service.py`, `checks/gpu-queue.c`,
  `checks/cpu-return-spi-table.py`, `checks/irq-general-regs.py` and
  `checks/deadline-owners.py`.

### Stage 5: main-task attributes come from code, and the manifest is deleted

This stage adds `ss_main_task` and `ss_progress_window` in the init hook,
per-task wait state and the full worker mask. It then deletes:

- the 47 manifests in `apps/`, the QEMU fixtures, and the mimus manifests and
  `checks/app-manifest.py` in the port;
- `struct ss_manifest`, the section and its linker entries, the generator's
  `emit` and `decode`, and `abi`;
- the GPU peer's manifest pointer in `ss_gpu_share`, and the mimus build's
  reading of `cpu.workers`.

- **Done when:** `git grep sunstone_manifest` finds nothing outside historical
  documents, the integration gate passes, and hello-compute, mimus, one GPU
  application and one NPU application return their reference results on the
  board.
- **Checks:** the full gate.

## Decisions for the owner

1. **Stage 1 defaults.** The design gives a manifest-less application the A76
   pair and all seven worker cores. The alternative is the A55 cluster, which
   avoids the A76 boot-point check but runs the main task on a slower core.
2. **Where the run description lives.** The design puts it in the
   application's host module (`apps/<name>/host.py`, and its equivalent in the
   mimus port), next to the input list and decoder that the module already
   provides. The alternative is command-line options only.
3. **Where to stop.** Stage 1 makes the manifest optional, and stage 2 removes
   the harness fields. Stages 3 to 5 depend on run-time mapping and open-time
   device parameters, which change the OS more than the manifest does.
