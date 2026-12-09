# Making the application manifest optional, then removing it

**Status: decided. The migration runs in seven stages, each landed after one
board run.** The image keeps one primary application and its optional GPU
peer; running several applications at once is outside this design.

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
  the bring-up harness. They are command-line options of the session tool and
  the board runner, and reach the image in the session, as several of them
  already do. They describe one run, so no per-application file holds them and
  nothing links them into the image. A resident application has none.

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
| `cpu.cluster` | 9 | Main core (`apps/os/application.c`); the GPU interrupt's route core in `a733_irq_routes` and `os_gpu_configuration` (generator), written at boot and compared with the main core when the GPU queue starts (`apps/os/gpu.c`); A76 boot-point check (`apps/os/cpu.c`) | Placement, linking |
| `cpu.workers` | 5 | Worker-core mask (`apps/os/grants.c`); wake and waiter tables of `workers + 1`, `os_wake_capacity` and `os_large_waiter_capacity` (generator); card policy (`apps/os/card.py`); mimus `MIMUS_MAX_WORKERS` (`cmake/engine.cmake` in the port); planned: the cores that a released region's TLB invalidation reaches ([application memory layout](application-memory-layout.md), open item 2) | Placement, sizing |
| `cpu.priority`, `cpu.stack_bytes` | 4 | Main-task creation (`apps/os/application.c`); static stack (generator) | Placement, sizing |
| `cpu.heap_bytes` | 11 | Linked heap or an upper-memory heap region (`cmake/sunstone-image.cmake`, generator) | Sizing |
| `cpu.clock_grants`, `cpu.perf` | 14 | Upper bound of the CPU clock grant (`apps/os/session.c`, `tools/session.py`, `apps/os/card.py`) | Isolation |
| `regions` (input) | 96 for all regions | Upload addresses, lengths and digests (`input_facts` in `apps/os/host.py`, `tools/board_images.py`, `apps/os/prepare.py`, `apps/os/card.py`); INPUTS extent check (`apps/os/session.c`); authentication before main (`apps/os/application.c`) | Harness |
| `regions` (work) | | Mapping in the application's space (`apps/os/large.c`, `platform/a733-smp-cached/memory.c`); ledger table size `os_ledger_capacity` (generator); `os_application_pins`; GPU leases and initializers (`apps/os/gpu.c`); DRAM backup (`backup_regions`) | Isolation, sizing |
| `regions` (output) | | Host readback after a run (`backup_regions`, `apps/os/cpu-return-host.py`) | Harness |
| `regions` indices | | `<NAME>_REGION_*` and `ss_grant()->regions` (40 application files) | Linking |
| `large_regions` | 18 | Card loader records (`apps/os/large.c`, `apps/os/large_sd.c`); SD loader linking (`cmake/sunstone-image.cmake`); `<NAME>_LARGE_*` | Harness, sizing, linking |
| `audio` | 13 | Capture format and buffer size (`apps/os/capture.c`); capture length bounds (`apps/os/session.c`, `apps/os/host.py`) | Sizing, harness |
| `usb.input_events` | 5 | Input queue depth (`apps/os/usb-service.c`) | Sizing |
| `usb.devices` | 12 | USB host record count, compiled into the OS core (`cmake/sunstone-image.cmake`, `apps/os/usb-memory.c`) | Sizing |
| `deadlines.run_us`, `return_reserve_us` | 24 | Session lifetime at configure time, `A733_BOARD_SUPERVISED_SECONDS` (`tools/session_lifetime.py`, `cmake/sunstone-image.cmake`), which also sizes the thermal record table (`apps/os/thermal.c`), sits in the watchdog marker (`apps/os/cpu-return.c`) and bounds the contract deadlines (`apps/os/prepare.py`, `tools/board_images.py`); admission (`apps/os/session.c`); finish time (`apps/os/application.c`) | Harness |
| `deadlines.progress_window_us` | | Supervision window of the application row (generator, `tools/sunstone-image-link.py`) | Supervision |
| `output_limit` | 39 | Result record size, `ss_result_record` and `ss_result_capacity` (generator); result geometry and decoding (`apps/os/host.py`, `tools/board_images.py`, `apps/os/cpu-return-host.py`) | Harness, sizing |
| `host_ops` | 5 | Mailbox request range (`apps/os/application.c`) | Harness |
| `npu` | 41 | Session NPU record from `ss_application_npu` (`tools/session.py`); capacity admission (`apps/os/npu.c`); ring depth `<NAME>_NPU_IN_FLIGHT`; graph input region | Sizing, isolation |
| `npu.sequences` | | Number of joined command sequences, which travels in the session's NPU record (`tools/session.py`); each reserves one command allocation of one hardware fetch at admission, mapped read-only for the NPU behind a guard page (`apps/os/npu-queue.c`, `drivers/npu/a733_npu_runtime.c`) | Sizing |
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
  `ss_main_task(priority, stack_bytes, affinity)`. The OS then runs the init
  hook before it creates the main task, where today it runs the hook after,
  and takes the stack from the ledger with a guard block, as it can today.
  Task creations in the hook name the application's space directly instead of
  borrowing the main task's tag. Without the call the main task gets the stage
  1 defaults: it runs on any Cortex-A55 core, as every task the application
  creates without an affinity does, so an application without placement calls
  behaves like ordinary FreeRTOS code. The A76 pair is placement an application
  asks for. The A76 boot-point check moves to this call and to any task
  creation with an A76 affinity. Cost: once, at start.
- `workers` stops being a count. For a main task placed on a fixed core,
  `ss_grant()->worker_cores` lists every core of that cluster's order
  (`os_worker_cores` in [apps/os/grants.c](../../apps/os/grants.c)), since the
  application's task creations already choose their affinity and are not
  limited by the mask. The default placement grants no worker cores.
- The wake and large-region waiter tables of `workers + 1` entries become
  lists whose nodes live on the waiting tasks' stacks: a task adds its node
  when its wait begins and removes it when the wait ends. `os_wake` walks the
  nodes of the tasks that are waiting, inside the same critical section, where
  today it scans the table. The image has one FreeRTOS thread-local pointer
  (`configNUM_THREAD_LOCAL_STORAGE_POINTERS` in `include/FreeRTOSConfig.h`),
  which the deadline runtime uses, so the flag cannot live there. Cost: the
  same as today.
- The release of run-time memory needs no record of the cores that run the
  application's tasks: its TLB invalidation is the broadcast `TLBI ASIDE1IS`,
  which reaches every core (stage 4).

**Memory.**

- `heap_bytes` and WORK regions are replaced by allocation from the unified
  ledger at run time, the `ss_memory_acquire` interface that
  [the application memory layout](application-memory-layout.md) and
  [unified memory](unified-memory.md) already describe. Each allocation maps
  2 MiB blocks into the application's table with the access it asks for (CPU
  read or write, GPU read or write). The heap grows through the same path.
- An allocation changes valid entries, not invalid ones: every space maps all
  of DRAM at EL1, and the allocation gives EL0 access to blocks that were the
  kernel's EL1-only blocks. A TLB can hold such an entry under the space's ASID
  once EL1 code touched the block through the space. The rule that a
  translation which faults is never cached therefore does not apply. Each
  allocation and each release ends with one `TLBI ASIDE1IS` (stage 4). Cost:
  per allocation and per release, never per access.
- GPU leases name allocations instead of manifest regions: memory taken with a
  GPU access bit, named by its address (`gpu_queue_lease_request` in
  [include/gpu_queue.h](../../include/gpu_queue.h)). An input region marked
  gpu-read stays leasable by its address until inputs leave the manifest. The GPU's map never
  changes after the queue is created, so such memory is never released. GPU
  output is mapped read-only at EL0 and EL1 in the application's space, which
  replaces the boot tables' read-only alias of a GPU-written region. The fixed
  GPU dispatch addresses of the mimus GPU path (`apps/os/dispatch.h`, now in
  the mimus port) give way to the addresses of its allocations. The NPU's buffers
  already come from its pool at admission and are sized in stage 6. Zeroing at
  allocation replaces the region initializer section.
- `os_application_pins` is replaced by the check at allocation that the
  mapping matches the requested access (`app_space_set_access`).

**Devices.**

- The admission bound from `devices` stays until the interrupt routes leave
  the manifest. The generator routes a device's interrupt only for a declared
  device, because a line is routed only where its owner runs
  (`checks/returning-irq-owners.py`); a grant of an undeclared device would
  start an owner whose interrupt never arrives. Otherwise granting a device
  the application never opens isolates nothing, because applications are
  trusted and device calls already check the grant. The hardware rules stay in
  admission: one capture device, and the board workload word.
- The device's parameters move to its open call, which already exists for
  most classes. Each open takes its buffer from the ledger. Cost: at open.
  - I2C bus and rate: `ss_i2c_open`.
  - Serial baud, receive ring and trace depth: `ss_serial_open`.
  - Capture format and frame bounds: a new `ss_capture_open`.
  - NPU ring depth and joined sequences: `ss_npu_queue_open`, within the
    bounds the session states (slots, depth, graph sizes and sequences). The
    session states them because the NPU's memory is reserved and its page
    tables fixed at admission; see the stage 6 plan, "NPU".
  - GPU job bound: `gpu_queue_open`.
  - USB input queue depth: a new `ss_input_open`.
- Interrupt routes for every linked service are written at start, and each
  service enables its interrupt itself, as the G2D and video-decoder services
  already do in their start entries; a class that is opened enables it at
  open. The CPU return saves the routes the image has, as it does now.
- The GPU interrupt (95) is routed to one fixed core, and the GPU queue's start
  stops comparing that core with the main core (`os_gpu_queue_start_entry` in
  [apps/os/gpu.c](../../apps/os/gpu.c)). The GPU service's wake of its client
  is already safe across cores, so the route needs no run-time source.
- `usb.devices` becomes an option of the OS build, since it is already
  compiled into the shared OS core and every image of one build must agree on
  it.
- `clock_grants` and `perf` are removed. The session's CPU clock grant is the
  harness's decision, and the returning lifetime requires a grant in every case
  (`os_session_valid` in [apps/os/admission.c](../../apps/os/admission.c)).

**Supervision.**

- `progress_window_us` comes from `ss_progress_window(us)` in the init hook,
  with the stage 1 default. Cost: once.

**Harness.** The remaining fields, `deadlines.run_us`,
`deadlines.return_reserve_us`, input and output regions, `large_regions`,
`output_limit`, `host_ops` and the section digest, move to the run description
and the session, as the next section describes.

## The harness separates from the application

The finite session exists so that the host can upload inputs, launch an image,
bound its run and collect a result. Each part of it changes as follows.

- **Session.** `tools/session.py build` takes the run description: inputs, the
  devices to grant and the facts that support them, `run_us`, the return
  reserve, the CPU clock grant and the capture length, all as command-line
  options; the board runner passes them through. The session header binds the
  image's build identity instead of the manifest digest.
- **Lifetime.** The session lifetime, today the configure-time constant
  `A733_BOARD_SUPERVISED_SECONDS`, becomes a session field that the host
  computes with the same formula (`tools/session_lifetime.py`). The stage-2
  loader, the contract and the runner take it from there. The constant has
  three more consumers. The thermal record table, sized for ten rows per second
  of the lifetime, takes its rows from the ledger at admission. The watchdog
  marker that the host reads after a watchdog reset carries the session's
  lifetime, which the host already knows. The contract deadlines take the
  session field. This is the largest single change of the design.
- **`ss_grant()`.** It keeps the granted devices, the main and worker cores,
  the NPU core, the capture length and `finish_by_us`. Its region spans list the
  run's inputs, then its outputs, in run-description order, then the work
  regions of a manifest that still declares them. The manifest generator orders
  declared regions the same way, so the generated `<NAME>_REGION_<REGION>`
  constants index the spans.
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
- **Outputs and result.** An output named in the run description is taken from
  the ledger and zeroed at admission and read back by the host. The run
  description also states the result capacity (`result_bytes`). Admission
  allocates a result record of that capacity in the ledger below 4 GiB, because
  the runner's FEL reads use 32-bit addresses, and writes its address and
  length into a fixed 104-byte record in the image (status
  `SS_RESULT_PUBLISHED`), which the host already reads. The allocation happens
  at admission because `ss_finish` runs in the main task at EL0, and the OS
  builds the application's page tables, which must map the record writable,
  before the application starts. `ss_finish` copies the result into the
  published record. A failure writes its 48-byte failure record into the fixed
  record, so a failure return publishes without allocating. `output_limit` is
  not needed: for an image that still has a manifest, the session tool takes
  `result_bytes` from it.

## Migration in seven stages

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
| `cpu.cluster`, `cpu.workers` | `a55-any`, 0 | The main task runs on any Cortex-A55 core (`A733_SMP_A55_MASK`), the affinity of every task the application creates without one, and the session grants no worker cores. The grant's `main_core` is `SS_MAIN_CORE_ANY`. |
| `cpu.priority` | 2 | Below the OS's interrupt-driven service tasks (priorities 3 to 5), so they preempt the application on core 0; level with the storage tasks (the SD owner and the large-region loader), which share time with it; above priority 1, which stays free for the application's background tasks. |
| `cpu.stack_bytes` | 4,096 | No main-task stack need is measured. This is the stack FreeRTOS gives its smallest task in this build (`configMINIMAL_STACK_SIZE`, 512 eight-byte words). |
| `cpu.heap_bytes` | 0 | The field adds to the image's linked C heap; an application that states nothing uses that heap. |
| `cpu.clock_grants` | true | The returning lifetime requires a CPU clock grant (`os_session_valid` in [apps/os/admission.c](../../apps/os/admission.c)). |
| devices, regions, `large_regions`, `host_ops` | none | An application that needs them keeps its manifest until the stage that replaces them. |
| `deadlines.run_us` | 0 | A run bound is the harness's decision; 0 leaves the session lifetime as the bound. |
| `deadlines.return_reserve_us` | 5 s | The time the CPU return keeps before the session deadline (`OS_CPU_RETURN_RESERVE_US` in [apps/os/cpu-return.h](../../apps/os/cpu-return.h)). |
| `deadlines.progress_window_us` | 1 s | The window of every OS service in the supervision table. |
| `output_limit` | 48 | The smallest value that holds the failure record (`struct ss_failure`), which a failure return publishes in the output. The field leaves the manifest in stage 3. |

No existing application fits these defaults: each one that declares no device
and no region needs a fixed core or worker cores, or returns more than 48 bytes. The
stage adds `apps/no-manifest`, whose main task checks the default grant, waits
on its own deadlines and returns a 48-byte result.

- **Done when:** `apps/no-manifest` builds without a manifest, its session
  passes `tools/session.py check --admit`, its QEMU case runs its main task on
  a Cortex-A55 core and returns its result, and it returns the same result on
  the board. Every other manifest in `apps/`, `checks/qemu-os/` and the mimus
  port generates byte-identical sections and tables.
- **Checks:** `checks/sunstone-app-abi.py` with a manifest-less case and the
  byte comparison, `checks/qemu-os-boot.py`, `checks/session-build.py`,
  `checks/deadline-owners.py` and `checks/docs-links.py`.

### Stage 2: the session carries its lifetime

The session lifetime becomes a session field, `lifetime_seconds` of the board
prefix, and its consumers take it from there: the contract deadlines (EL3
admission and the runner's launcher), the session decoder's deadline bound, the
thermal record table and the radio profile bounds. The thermal record table takes
its rows from the ledger below 4 GiB at admission, before the application's
tables are built, which map the rows read-only because the application's tasks
read the first row of a recording window (`ss_activity_end`). The
runner copies them over FEL from the address in the table's head after the
return. A table for the longest lifetime, 3600 s, would need 2 MB of image RAM,
more than the latency images have free. The QEMU board maps its RAM above
256 MiB for the ledger, as the A733 maps DRAM. The watchdog marker becomes
version 3, whose lifetime word is zero; the runner reads the lifetime from the
session. `tools/session.py build` writes the derived lifetime or the one given
with `--lifetime-seconds`. The OS build no longer defines
`A733_BOARD_SUPERVISED_SECONDS`, and the configure-time lifetime computation is
removed; the other board images keep the macro as their fixed lifetime.

- **Done when:** one image returns from two sessions of different lifetimes on
  the board, and the thermal record and the watchdog marker of each match its
  session. The board queue runs the runner of the landed tree, which takes the
  lifetime from the image (for a version 3 marker, the lifetime derived from the
  image's manifest), so before this stage lands the board run
  uses the derived 60 s and shows that the image takes its lifetime from the
  session; the QEMU case `no-manifest-session-lifetime` runs the same image with
  a 97 s session. After the landing, `apps/no-manifest` records a thermal
  window around its deadlines and returned on the board from a 60 s and a 97 s
  session, with complete windows from tables of 602 and 972 rows that the
  runner copied from the ledger.
- **Checks:** `checks/session-lifetime.py`, `checks/os-lifetime-admission.py`,
  `checks/board-lifetime-admission.py`, `checks/stage2-session.py`,
  `checks/card-boot.py`, `checks/qemu-os-boot.py`,
  `checks/os-cpu-return-thermal.py`, `checks/os-gpu-untouched.py` and
  `checks/admission-preflight.py`.

### Stage 3: harness facts move to the session

`tools/session.py` takes the run description; the session carries input
addresses and the image identity; outputs and the result use the published
record. The OS keeps `devices` only as the upper bound of the grant, since the
interrupt routes still follow it, and stops reading `clock_use`, input and output regions, the deadlines, `output_limit` and
`host_ops` from the manifest. For an image that still has a manifest, the
session tool derives the run description from it, so existing applications run
unchanged.

- **Applications:** the ten manifests with INPUT regions, in accel-overlap,
  cpu-npu-concurrency, gpu-fast, hello-compute, latency, npu-timing and
  storage-write-test; the two slot1-test manifests with OUTPUT regions; and
  mimus, whose fixed inputs become session options.
- **Done when:** hello-compute builds without a manifest and returns the
  Adler-32 of an input the host placed, on the board.
- **Status:** implemented and host-checked. The session header carries the
  image's build identity (`a733_smp_build_id`), and the session carries three
  run-description extents: INPUTS (address, length and pinned digest of each
  input), OUTPUTS (address and length) and RUN (`run_us`, the return reserve and
  `result_bytes`). `tools/session.py build` takes them as options (`--input`,
  `--output`, `--run-us`, `--return-reserve-us`, `--result-bytes`, `--device`)
  and derives the rest from a manifest when the image has one. The A55
  hello-compute image has no manifest; the QEMU case `hello-without-manifest`
  returns the Adler-32 of a 64 KiB input that the host placed in the window.
  The mimus manifest is unchanged: the session tool derives its run
  description, and its fixed inputs become session options in the mimus
  repository. The board run follows the landing, because the board queue runs
  the landed runner, which reads neither the new session nor the published
  result record.
- **Checks:** `checks/session-build.py`, `checks/os-session-host.py`,
  `checks/admission-preflight.py`, `checks/stage2-session.py`,
  `checks/runner-preservation.py`, `checks/board-runner.py`,
  `checks/card-boot.py` and `checks/qemu-os-boot.py`.

### Stage 4: applications acquire and release memory at run time

**Status: done; board-qualified on port 3-3 (`1796764520102396469-ade1feb4` in
[application.jsonl](../evidence/application.jsonl)).** This stage
builds `ss_memory_acquire` and `ss_memory_release`, open item 2 of
[the application memory layout](application-memory-layout.md), whose section
"Memory requests while the application runs" describes the construction. It
needs no new ledger and no table pages beyond those the space already has. The
ledger already takes its entry storage from the memory it manages. Every space
now has its own level-2 page for each gigabyte at admission, at most the 13
pages it could need before. The ledger's record of a mapping in the
application's space marks run-time memory, so a release of the heap, the stack,
a region or the NPU pool is refused. Existing applications do not change.

- **Done when:** the board run of `apps/memory-acquire` acquires and releases
  256 MiB and 1 GiB from both clusters and records the release latency and the
  zeroing rate.
- **Checks:** `checks/app-region.py` (private tables, access changes, and the
  TLB model's stale entry without the invalidation) and `checks/qemu-os-boot.py`
  (`memory-acquire-release`, `memory-released-faults`,
  `memory-read-only-write-faults`).

### Stage 5: memory comes from the ledger at run time

**Status: done.** Board runs 1796770453175294006-59d81c0f (the mimus CPU
recording, mimus `78c585103`: reference text and checksums) and
1796770423023818110-f825f920 (`queue-add`: checksum 8840) passed on allocated
memory. The mimus run's heap peak stayed inside the linked 1 MiB, so heap
growth has QEMU evidence only (`checks/qemu-os-boot.py`). A growing
heap, GPU leases of allocations, and allocation zeroing. WORK regions,
`heap_bytes` and the region initializers stop being read: the manifest tool
refuses them.

- **Heap.** The image links 1 MiB; `sbrk` grows the heap from the ledger
  beyond it (`runtime_heap_grow`), first at the heap's end, else above it, as
  [the application memory layout](application-memory-layout.md) describes. The
  heap's large record, `runtime_heap_attach` and `heap_link_max` are gone.
- **GPU.** `a733_gpu_queue_prepare` takes the ledger's lease lookup
  (`os_large_gpu_lease`) in place of the manifest's region table. The trusted
  GPU peer runs in the owner's address space, so it reaches the owner's leases;
  its descriptor no longer lists the GPU regions it shares.
- **Host.** The runner preserves outputs and uploads only.

- **Applications:** the 21 manifests with WORK regions or a heap size; in
  mimus, the OS application's arena and packed weights, which `recorded.cc`
  and `paced.cc` placed at literal addresses, and the GPU path's arena and
  output at the fixed dispatch addresses (`gpu_linear.c`, `gpu_hook.cc`,
  `apps/os/dispatch.h` in the mimus port), which become allocations. The mimus
  targets that own all memory (bare board images, QEMU models) keep their
  literal addresses.
- **Done when:** the mimus CPU recording and a GPU queue application reproduce
  their reference results on the board with allocated memory.
- **Checks:** `checks/ledger-nc.py`, `checks/memory-layout.py`,
  `checks/gpu-queue.c`, `checks/gpu-clients.c`, `checks/event-sd.py`, the
  large-region checks and `checks/qemu-os-boot.py`.

### Stage 6: devices take their parameters at open

Open-time parameters for capture, I2C, serial, RTC, NPU, GPU and USB input;
interrupt routes for linked services at start; the GPU interrupt on a fixed
core; heavy services linked through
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

#### Plan

**Status: done.** On port 3-3, run `1796798371288670311-aaf33074` repeats the
joined-sequence result of run `1796748664211591031-22b42392` with the sequence
asked for at the open and the bounds stated by the session: the joined job
matches with no wrong byte, at 10.575 µs against 12.251 µs for a pair. Every removed field is
refused by the manifest loader (`load` in `tools/sunstone-manifest.py`), and its
words in `struct ss_manifest` are written as zero until stage 7 deletes the
struct. Each class lands in its own commit with the applications that use it.

**Memory at open.** A buffer that the application's tasks read comes from the
ledger through the memory service (`apps/os/memory.c`), which maps it into the
application's space with one `TLBI ASIDE1IS`, as it does for
`ss_memory_acquire`. The class holds it: `ss_memory_release` refuses it, and
the class's close returns it. The application's tables map 2 MiB blocks, so each open takes
whole blocks; a serial port with a 1 KiB ring holds 2 MiB. One extent per open
is the fewest parts, and the largest case, every class open at once, holds a
few tens of MiB. A buffer that only EL1 reads is kernel pages.

**Capture.**
- Open: `ss_capture_open(const struct ss_audio_format *)`, the existing format
  record (rate, channels, bits, `min_frames`, `max_frames`). The I2S DMA pool and
  stream binding stay at start, because `platform/a733/dma_pool_session.c` and
  `dma_startup.c` run only before the scheduler; the open gives the stream its
  format and buffer before the first `ss_capture`. Replay and the headset take
  the format from the open.
- Memory: 64 bytes of headroom plus `max_frames` frames (at least 8,192 bytes),
  from the ledger at open.
- Leaves: `audio`, `ss_capture_bytes`, `ss_capture_capacity`.
- Session and admission: the capture length (the audio record's
  `capture_samples`, or the headset's frames) is checked against the open's
  bounds; `apps/os/session.c` and `apps/os/host.py` stop reading `audio`.
- Checks: `checks/os-audio-replay.py`, `checks/os-image-audio.py`,
  `checks/os-session-host.py`.

**I2C.**
- Open: `ss_i2c_open(bus, rate_hz)` as now. The rate bound becomes 400 kHz,
  the I2C fast mode, in the per-bus data (`a733_i2c_bus_data`): the manual
  programs no higher rate, and no device on the header is measured.
- Memory: none. The owner task starts in every image.
- Pins: authority over each header route in the board description is handed
  over at boot, except pins that a granted device claims. The I2S grant takes
  PB5, PB6 and PB8, which excludes TWI1 (PB7, PB8); opening TWI1 is then refused.
- Leaves: `i2c`, `ss_i2c_declarations`.
- Checks: `checks/i2c-bus.py`, `checks/a733-i2c-bus.c`.

**Serial.**
- Open: `ss_serial_open(port, format)`; `struct ss_serial_format` gains
  `rx_bytes` (a power of two) and `trace` (events kept). `max_baud` goes: the open
  already refuses a rate that the 24 MHz reference cannot make within 5,000 ppm.
  The mode field replaces `normal` and `loopback`. Pins as for I2C.
- Memory: the ring and the trace, EL0-readable, from the ledger at open; the
  FIFO scratch is kernel pages.
- Leaves: `serial`, `ss_serial_declarations` and the generated rings.
- Checks: `checks/serial-loopback.py`, `checks/serial-ring-wrap.py`,
  `checks/serial-service.py`.

**RTC.**
- Open: `ss_rtc_open` as now. The owner starts in every image. Its start clears
  a stale alarm and its interrupt enable, because the RTC domain keeps both
  across resets and a level left asserted would stop the CPU return.
- Leaves: `rtc`, `ss_rtc_declared`.
- Checks: `checks/rtc-*-cases.py`, `checks/os-rtc-fault-return.py`.

**NPU.** The session states the NPU's bounds, and `ss_npu_queue_open` asks
for a depth and a number of joined sequences within them.
- Bounds: `tools/session.py build --npu BOUNDS` takes a JSON object with
  `slots`, `in_flight`, `graphs`, `links`, `graph_bytes`, `tensor_bytes`,
  `sequences`, `observe` and `graph_input`, and writes them into the
  session's NPU record. `graph_input` is the number of the run-description
  input that holds the compiled graphs (0 is the first `--input`). The
  record's `graph_region` is that number plus one, because the grant lists
  the run's inputs first. Each NPU application keeps its bounds next to its
  manifest (`npu.json`, or one file per variant, such as
  `apps/npu-graphs/npu-queue.json`). `tools/npu-app-image.py` writes them
  with the bounds it derives from the graphs.
- Admission is unchanged. It reserves the NPU's memory for the bounds and
  builds the NPU's page tables before the scheduler starts, as before.
- Open: `ss_npu_queue_open(depth, sequences, &queue)` and
  `ss_npu_queue_open_linked(depth, sequences, edges, count, &queue)`. The
  open refuses a depth above the session's `in_flight` (fault 0x701) or more
  sequences than the session's `sequences` (fault 0x70f).
  `ss_npu_queue_register_sequence` registers at most as many sequences as
  the open asked for.
- Marker: an application that uses the NPU writes `SS_APPLICATION_USES_NPU`
  once (`include/sunstone_app.h`). The macro links `ss_application_npu`, a
  single word. The runner (`tools/board_images.py`), the CPU return's
  geometry (`apps/os/cpu-return-host.py`) and `tools/session.py` read an
  image's NPU records only when the marker is present, and `--npu` is
  required exactly then. The marker goes when those tools read the session's
  NPU record instead.
- Leaves: the `npu` section, the generated `<NAME>_NPU_IN_FLIGHT` and
  `<NAME>_NPU_SEQUENCES`, and the image's copy of the bounds. Each
  application now defines its ring depth in its own code.
- Stated twice: the depth and the sequences are stated in the session's
  bounds and again at the open. The bounds exist because the NPU's memory is
  reserved and mapped at admission. The NPU's page tables are fixed from
  admission until the NPU closes, and nothing in the OS invalidates its
  translation cache ([npu-mmu.md](../npu-mmu.md)). Once NPU memory can be
  mapped while the NPU runs, the open alone sizes the ring and the
  sequences, and the session's bounds go. That work belongs to the unified
  memory stream ([unified memory](unified-memory.md)).
- Checks: `checks/npu-graphs-app.py`, `checks/npu-app-queue.py`,
  `checks/os-npu-service.py`, `checks/session-build.py`,
  `checks/npu-app-image.py`, `checks/latency-npu.py`.

**GPU.** `a733_gpu_queue_prepare` takes the ledger's lease lookup
  (`os_large_gpu_lease`) in place of the manifest's region table. The trusted
  GPU peer runs in the owner's address space, so it reaches the owner's leases;
  its descriptor no longer lists the GPU regions it shares.
- **Host.** The runner preserves outputs and uploads only.

- **Applications:** the 21 manifests with WORK regions or a heap size; in
  mimus, the OS application's arena and packed weights, which `recorded.cc`
  and `paced.cc` placed at literal addresses, and the GPU path's arena and
  output at the fixed dispatch addresses (`gpu_linear.c`, `gpu_hook.cc`,
  `apps/os/dispatch.h` in the mimus port), which become allocations. The mimus
  targets that own all memory (bare board images, QEMU models) keep their
  literal addresses.
- **Done when:** the mimus CPU recording and a GPU queue application reproduce
  their reference results on the board with allocated memory.
- **Checks:** `checks/ledger-nc.py`, `checks/memory-layout.py`,
  `checks/gpu-queue.c`, `checks/gpu-clients.c`, `checks/event-sd.py`, the
  large-region checks and `checks/qemu-os-boot.py`.

### Stage 6: devices take their parameters at open

Open-time parameters for capture, I2C, serial, RTC, NPU, GPU and USB input;
interrupt routes for linked services at start; the GPU interrupt on a fixed
core; heavy services linked through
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

#### Plan

**Status: done.** On port 3-3, run `1796798371288670311-aaf33074` repeats the
joined-sequence result of run `1796748664211591031-22b42392` with the sequence
asked for at the open and the bounds stated by the session: the joined job
matches with no wrong byte, at 10.575 µs against 12.251 µs for a pair. Every removed field is
refused by the manifest loader (`load` in `tools/sunstone-manifest.py`), and its
words in `struct ss_manifest` are written as zero until stage 7 deletes the
struct. Each class lands in its own commit with the applications that use it.

**Memory at open.** A buffer that the application's tasks read comes from the
ledger through the memory service (`apps/os/memory.c`), which maps it into the
application's space with one `TLBI ASIDE1IS`, as it does for
`ss_memory_acquire`. The class holds it: `ss_memory_release` refuses it, and
the class's close returns it. The application's tables map 2 MiB blocks, so each open takes
whole blocks; a serial port with a 1 KiB ring holds 2 MiB. One extent per open
is the fewest parts, and the largest case, every class open at once, holds a
few tens of MiB. A buffer that only EL1 reads is kernel pages.

**Capture.**
- Open: `ss_capture_open(const struct ss_audio_format *)`, the existing format
  record (rate, channels, bits, `min_frames`, `max_frames`). The I2S DMA pool and
  stream binding stay at start, because `platform/a733/dma_pool_session.c` and
  `dma_startup.c` run only before the scheduler; the open gives the stream its
  format and buffer before the first `ss_capture`. Replay and the headset take
  the format from the open.
- Memory: 64 bytes of headroom plus `max_frames` frames (at least 8,192 bytes),
  from the ledger at open.
- Leaves: `audio`, `ss_capture_bytes`, `ss_capture_capacity`.
- Session and admission: the capture length (the audio record's
  `capture_samples`, or the headset's frames) is checked against the open's
  bounds; `apps/os/session.c` and `apps/os/host.py` stop reading `audio`.
- Checks: `checks/os-audio-replay.py`, `checks/os-image-audio.py`,
  `checks/os-session-host.py`.

**I2C.**
- Open: `ss_i2c_open(bus, rate_hz)` as now. The rate bound becomes 400 kHz,
  the I2C fast mode, in the per-bus data (`a733_i2c_bus_data`): the manual
  programs no higher rate, and no device on the header is measured.
- Memory: none. The owner task starts in every image.
- Pins: authority over each header route in the board description is handed
  over at boot, except pins that a granted device claims. The I2S grant takes
  PB5, PB6 and PB8, which excludes TWI1 (PB7, PB8); opening TWI1 is then refused.
- Leaves: `i2c`, `ss_i2c_declarations`.
- Checks: `checks/i2c-bus.py`, `checks/a733-i2c-bus.c`.

**Serial.**
- Open: `ss_serial_open(port, format)`; `struct ss_serial_format` gains
  `rx_bytes` (a power of two) and `trace` (events kept). `max_baud` goes: the open
  already refuses a rate that the 24 MHz reference cannot make within 5,000 ppm.
  The mode field replaces `normal` and `loopback`. Pins as for I2C.
- Memory: the ring and the trace, EL0-readable, from the ledger at open; the
  FIFO scratch is kernel pages.
- Leaves: `serial`, `ss_serial_declarations` and the generated rings.
- Checks: `checks/serial-loopback.py`, `checks/serial-ring-wrap.py`,
  `checks/serial-service.py`.

**RTC.**
- Open: `ss_rtc_open` as now. The owner starts in every image. Its start clears
  a stale alarm and its interrupt enable, because the RTC domain keeps both
  across resets and a level left asserted would stop the CPU return.
- Leaves: `rtc`, `ss_rtc_declared`.
- Checks: `checks/rtc-*-cases.py`, `checks/os-rtc-fault-return.py`.

**NPU (not implemented; open for decision).** The reservation, its layout, the NPU's page tables and the queue's
tables move to the first open. The present before-scheduler order exists for
two facts. Nothing else may touch the runtime while it is built, and the NPU
must never fetch through tables that later change, since nothing invalidates
its translation cache. Both still hold at open. The NPU client task on core 1
is the runtime's only user, the service worker does not exist yet, and the NPU
is unpowered until its bootstrap powers it after the build. The scheduler-state
tests in `npu_runtime_prepare`, `npu_runtime_bind`, `npu_service_init_deferred`
and the service and interrupt binds (`drivers/npu/npu_service.c`,
`platform/a733/npu_irq.c`) become tests of those conditions. The tables are then
fixed until close, and `a733_npu_memory_publish` checks them before every job.
- Open (ring): `ss_npu_queue_open_with(const struct ss_npu_queue_config *,
  struct ss_npu_queue **)`. The record names the depth, the resident graphs
  (pointer and length each; handle i + 1 is graph i), the run-time tensor
  links and the number of joined sequences. The OS copies each graph and sizes
  each slot from its own graph, as the graph-region path does now. A pointer
  repeated from an earlier entry shares that graph's copy and coefficients, as
  an index copy entry does. `ss_npu_queue_open` and `ss_npu_queue_open_linked`
  go.
- Open (one job at a time): `ss_npu_open(graphs, graph_bytes, tensor_bytes)`
  sizes the reloaded slot; `ss_npu_register_graph` then admits graphs within
  those bounds.
- Memory: the largest NPU-addressable extent in one 4 GiB window, which the
  layout then trims, as now; it is taken at open and mapped into the
  application's space then. Each sequence holds one command allocation of one
  hardware fetch (524,288 bytes).
- Stays at admission and start: the session's NPU service record (owner, PCK
  client, the evidence digests and the pool placement request), the device
  state of about 100 KiB, and the bootstrap and client tasks.
- Cost: the first open adds the NPU's start-up, 4.0 ms on the board
  ([npu-startup.md](../npu-startup.md)), and the layout; per job nothing
  changes. An application that never opens the NPU never powers it.
- Leaves: the `npu` section, `ss_application_npu`, `<NAME>_NPU_IN_FLIGHT`,
  `<NAME>_NPU_SEQUENCES`, and the graph region with its index copy at admission.
  `observe` becomes a lifetime test in `ss_npu_observe`.
- Session and admission: `tools/session.py` writes the NPU record when given
  `--npu`, in place of the linked declaration; the record's declaration words
  must be zero, and the version stays 4. Admission no longer runs
  `os_npu_declaration_admitted`; the open does. When the NPU is granted, an A55
  main task with a fixed core is placed on the NPU core, since placement can no
  longer read the depth.
- Checks: `checks/os-npu-service.py`, `checks/os-npu-graphs.py`,
  `checks/npu-graphs-app.py`, `checks/npu-app-queue.py`, `checks/session-build.py`,
  `checks/board-npu-on-admission.py`, `checks/latency-npu.py`.

**GPU.**
- Interrupt 95 goes to core 0 in every GPU image, and the service worker runs
  there. `os_gpu_queue_start_entry` drops the comparison with the main core.
  Core 0 is the service core, so the GPU's interrupt work stays off cores 1 to 7.
  The cost is one cross-core wake for each completion wake of a client on
  another core: 1.94 µs more on average where it was measured
  ([service-placement.md](service-placement.md)). The handler also waits for
  core 0's masked sections and other handlers, a delay no measurement covers.
  The loader's rule that an A55-any main task takes no GPU goes with the
  comparison.
- Open: the job bound is already `job_us` of `gpu_queue_context_create`; the
  manifest's cap (`job_us_limit`) and the build-capacity asserts go.
- Leaves: `gpu`, `os_gpu_job_us`, `os_gpu_configuration`.
- Checks: `checks/gpu-queue.py`, `checks/gpu-clients.py`,
  `checks/service-placement.py`.

**USB input.**
- Open: `ss_input_open(events)`, a power of two; the queue indexes with a mask.
- Memory: events and epochs, EL0-readable, from the ledger at open.
- Leaves: `usb.input_events`, `ss_usb_input_events`.
- Checks: `checks/app-usb-service.py`, `checks/usb-keyboard-client.py`.

**`usb.devices`.** The CMake option `SUNSTONE_USB_HOST_DEVICES` (default 24, 1 to
127) replaces it, since the count is compiled into the shared OS core.
`sunstone_bind_usb_devices` and `ss_usb_devices` go. Checks:
`checks/usb-ledger-memory.py`, `checks/usb-ledger-alias.py`.

**Interrupt routes.** The generator writes a row for every service that the
image links. I2C, serial, RTC and G2D are linked in every image, and the video
decoder where it is linked. Each owner enables its line at open, or at start for
G2D and the video decoder as now. The rule "route only where the owner can run"
holds as follows:
- An owner whose controller stays unpowered or in reset until it starts cannot
  assert its line. A routed line with no running owner already occurs today for
  a declared device that a session does not grant. The mimus image routes the
  I2S line 143 and has returned from the board without the audio grant.
- Two rows follow the resident lifetime (`SUNSTONE_IMAGE_RESIDENT`, set for a
  `supervised` image): the I2S stream's row (143), in images without the
  RAM-copy DMA service, and the USB device row (188). The returning lifetime
  refuses both grants (`apps/os/grants.c`), so a returning image would have no
  owner to clear the line before the CPU return. The boot ROM also leaves the
  USB device controller running. `checks/returning-irq-owners.py` keeps
  refusing both rows in returning images.
- The radio row (194) follows `SUNSTONE_A733_OS_RADIO_SCAN`. The headset row
  (35) follows the headset library.
- The CPU return saves the rows the image has, as now.

An image then has about 23 rows where it had about 8, and dispatch scanned
them on every interrupt. `a733_irq_table_route` therefore also writes a byte
per SPI of the board (`SUNSTONE_BOARD_GIC_LINES`) that names its row, before it
routes any line, and `a733_irq_table_dispatch` reads that byte, so the added
rows cost no time per interrupt. Checks:
`checks/cpu-return-spi-table.py`, `checks/returning-irq-owners.py`,
`checks/irq-general-regs.py`, `checks/deadline-owners.py`,
`checks/a733-irq-table.c`.

**Linking through `LIBRARIES`.** headset-fixture lists
`sunstone-a733-os-headset` and vdec-check lists `sunstone-a733-os-video-decode`;
`cmake/sunstone-image.cmake` stops reading `devices`. Each library carries the
definition that puts its start entry and interrupt row in the image's tables.

**Granted devices.** Admission no longer bounds a grant by the manifest's
`devices`: it bounds it by what the image links. It tests the GPU, the headset
and the USB classes, and now the video decoder and the radio scan option; the
returning lifetime still refuses the USB device and I2S grants. `tools/session.py`
grants any `--device` class whose service the image links. A manifest's
`devices` stays as the session tool's default grant when no `--device` is
given, as stage 3 left the other harness defaults, and goes in stage 7. Checks: `checks/session-build.py`,
`checks/os-session-host.py`.

**`clock_grants` and `perf`.** These keys leave. `tools/session.py` keeps
`--clock-grant` and `--perf` as the only source, and the checks that read
`clock_use` pass the flag themselves. Checks: `checks/sunstone-app-abi.py`,
`checks/card-boot.py`, `checks/os-cpu-return.py`, `checks/os-failure-return.py`.

**Applications.** The listed applications, the other manifests that hold a
removed key (accel-overlap, latency's NPU manifest, radio-scan, usb-empty-fail,
usb-webcam, the QEMU fixtures), and in mimus the capture, the NPU encoder and
the GPU path. After the stage no manifest holds a device field. A manifest
then remains only where an application needs a stage 7 field that differs
from the stage 1 defaults, or `large_regions`:
- headset-fixture and queue-add fit the defaults and lose their manifests;
  their run deadlines and result sizes become session options (stage 3).
- The other listed applications keep `cpu` (a fixed cluster, an 8 KiB or
  larger stack, workers) or `progress_window_us` (2 s for the I2C, serial and
  RTC applications). The G2D and video-decoder applications also keep their
  card-loaded `large_regions`. mimus keeps its A76 placement and its 3 s window.
  These go in stage 7 with `ss_main_task` and `ss_progress_window`.

### Stage 7: main-task attributes come from code, and the manifest is deleted

**Status: implemented and host-gated; the board runs wait for the runner.** The
board runner prepares a session with the host tools of the bringup tree, and
those tools read the manifest section, so an image built at this stage can run on
the board only once this stage has landed. The construction:

- Placement: the init hook runs before the OS creates the main task and calls
  `ss_main_task` and `ss_progress_window` (include/sunstone_app.h). A refused
  call refuses the application's start. The main stack is the 2 MiB ledger block
  above a guard block, so the hook may ask for up to 2 MiB.
- NPU use: the host tools derive it from the image's symbols, any of
  `ss_npu_run`, `ss_npu_register_graph` and `ss_npu_queue_open_linked`
  (`NPU_ENTRY_POINTS` in tools/sunstone_abi.py). Linker garbage collection
  leaves none of them in an image whose application does not call the NPU.
- Large regions are session records (`SS_EXTENT_LARGE`,
  `tools/session.py build --large`); the EL3 decoder checks their framing and
  the ledger checks each record when it admits them.
- The image's binding, service tables and interrupt routes are one fixed source
  file, apps/os/image-tables.c, compiled with the application's name and entry.
- Host tools share tools/sunstone_abi.py for the interface numbers, the input
  placement and the large-region records.

This stage adds `ss_main_task` and `ss_progress_window` in the init hook,
waiter nodes on the waiting tasks' stacks and the full worker mask. It then
deletes:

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
