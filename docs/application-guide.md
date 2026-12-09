# Writing a SunstoneOS application

This guide is for a developer writing a first application for SunstoneOS on the
Orange Pi Zero 3W (Allwinner A733). It explains what an application is, what
each manifest field does, which calls the kit provides, how tasks and cores are
assigned, and how to build an image and run it on a board. Record layouts,
session extents and the exact behaviour of each call are in
[the application interface](designs/app-abi.md); this guide links there instead
of repeating them.

## An application is code linked into the OS image

An application is C or C++ code that the build links into the OS image together
with a manifest, a JSON file that states what the application needs. There is
no loader and no separate executable: the application, the OS services it uses
and FreeRTOS form one ELF image.

- **One application per image.** An image holds zero or one primary
  application. A GPU application may add one trusted GPU peer, a second entry
  point that shares the primary's GPU context and memory
  ([GPU peer](designs/app-abi.md#two-trusted-gpu-applications-share-one-admitted-memory-map)).
- **Entry points.** The application defines `<name>_main(const struct ss_grant *)`
  and, optionally, `<name>_init(void)`, with `-` in the name written as `_`. The
  generated header `<name>-app.h` declares both.
- **Its own address space.** Application tasks run at EL0 with their own
  translation table. Each task carries the table's TTBR0 value in its FreeRTOS
  application tag, and the context switch installs it
  ([include/os_space.h](../include/os_space.h)). The application's own regions
  above 0x48000000 are mapped only in its space. Below that address, every space
  keeps the kernel's mappings, and kernel data, stacks and heap are writable at
  EL0 ([memory protection](memory-protection.md)).
- **Trusted.** Because EL0 can write kernel data, the address space keeps
  applications apart from upper-memory buffers that are not theirs but does not
  protect the OS from the application. Device calls check the session's grants;
  they do not check memory ownership.
- **Plain calls to the OS.** The application calls `ss_*` functions. Each call is
  an ordinary function call that loads or stores shared memory with atomics and
  notifies the EL1 owner task of the device, which does the register work. There
  is no system-call trap, so a call costs no exception entry or exit.

An image runs in one of three lifetimes:

- **Returning:** a finite session under the host-armed watchdog. After
  `ss_finish` the OS stops every core and hands the board back to the USB boot
  ROM, and the host reads the result. The board runner launches images this way.
- **Supervised:** a finite session that ends at the watchdog.
- **Resident:** no session end. The watchdog owner renews the watchdog while the
  supervised services make progress.

`add_sunstone_image(... LIFETIME return)` builds an image that admits only the
returning lifetime; `LIFETIME supervised` builds one that admits the supervised
and resident lifetimes and selects one from the launch contract
([lifetimes](os-image.md#lifetimes)).

## One application has many tasks

An application consists of several tasks:

- **The main task**, which the OS creates from the manifest's `priority` and
  `stack_bytes` on the main core. The main task waits until `ss_live()` returns
  1, checks the SHA-256 of every INPUT region against the session in 4 KiB steps,
  and then calls `<name>_main`. Returning from `<name>_main` fails the session
  with detail `0x755`; the application ends with `ss_finish` or `ss_fail`.
- **The init hook**, `<name>_init`, which runs once before the scheduler starts.
  Tasks created there must use `ss_task_create_static_affinity_set`
  ([include/sunstone_app.h](../include/sunstone_app.h)). A direct FreeRTOS
  creation inside the hook has no space to take and fails the session with
  detail `0x7a1`.
- **Tasks the application creates**, from the init hook or from any running
  application task. The manifest's `workers` field grants worker cores; it does
  not create tasks. The application creates its worker tasks itself, with
  `ss_task_create_static_affinity_set` or, from a running application task,
  with a direct FreeRTOS creation call. Either way the new task inherits the
  application's address space through its task tag (`os_space_inherit` in
  [include/os_space.h](../include/os_space.h)).

Several OS facilities belong to the main task alone:

- **Supervision.** Only the main task's `ss_progress` calls count. Once the main
  task has registered as the application's supervised owner, progress reported
  from another task is ignored (`board_service_progress` in
  [apps/os/services.c](../apps/os/services.c)). The main task must therefore
  call `ss_progress` within the manifest's `progress_window_us`, even while
  workers do the computation.
- **Deadline waits.** Every OS wait with a deadline runs through a
  deadline-owner slot ([runtime/deadline.c](../runtime/deadline.c)). The image
  sizes the slot table by `OS_DEADLINE_OWNERS`
  ([apps/os/os-services.h](../apps/os/os-services.h)), which gives the
  application one slot for its main task, plus one for the GPU peer.
  `checks/deadline-owners.py` disassembles the gate's images, follows every task
  creation, including `ss_task_create_static_affinity_set` calls reached from
  the application's init hook and main task, and requires the number of tasks
  that can reach `sunstone_deadline_register` to equal the slot count. A task
  that the application creates must therefore never register a deadline owner.
  In practice, it must not call the waits that use the slot:
  `ss_wait_until`, `ss_usb_wait`, `ss_serial_wait`, `ss_i2c_wait`,
  `ss_g2d_wait` and `ss_rtc_wait`. From any task other than the main task,
  these fail the session with details `0x757` to `0x75a`. Worker tasks wait on
  FreeRTOS primitives instead, such as task notifications, queues or event
  groups, and the main task relays device events to them.
- **Completions.** USB, storage, NPU, DMA and CPU-clock completions wake the main
  task (`os_application_wake_main` in
  [apps/os/application.c](../apps/os/application.c)).
- **The end.** Only the main task may call `ss_finish` (detail `0x756`
  otherwise). Any task may call `ss_fail`.
- **Large-region waits.** `ss_large_wait` keeps one waiter entry per
  application task, `workers + 1` entries in all, and returns -1 when every
  entry is in use.

## Tasks run on the cores the manifest's cluster selects

The A733 has eight cores. Cores 0 to 5 are Cortex-A55 and cores 6 and 7 are
Cortex-A76 ([include/a733_smp_placement.h](../include/a733_smp_placement.h)).

**Core 0 is the service core.** The PMIC task, every OS service task created
without an explicit affinity and most shared peripheral interrupts run on core
0. Two interrupts are routed elsewhere: the NPU interrupt to core 1, which is
also the core where the NPU queue's producer task must run, and the GPU
interrupt to core 6 for an A76 application or core 2 otherwise. A separate design covers letting OS
services run on other cores.

**The main core comes from the manifest's `cluster`**
(`os_application_prepare` in [apps/os/application.c](../apps/os/application.c)):

| Cluster | Main core | Worker cores granted, in order |
| --- | --- | --- |
| `a76` | 6 | 7, 2, 3, 4, 5, 0, 1 |
| `a55` | 2 | 3, 4, 5, 0, 1 |
| `a55` with the NPU queue declared | 1 | 2, 3, 4, 5, 0 |
| `a55-any` (the default without a manifest) | any of 0 to 5 (`SS_MAIN_CORE_ANY`) | none |

`workers` takes the first entries of the right-hand column
(`os_worker_cores` in [apps/os/grants.c](../apps/os/grants.c)), and
`ss_grant()->worker_cores` reports them as a bit mask. An A76 application is
never moved to the A55 cores: the thermal service checks the CPU boot operating
point before the scheduler starts and refuses the start when the check fails.

**Affinity.** `ss_task_create_static_affinity_set` takes a FreeRTOS core mask and
passes it through unchecked: the granted worker cores guide the application,
and the OS does not enforce them. An application task created without an
affinity may run on any A55 core, core 0 included (`os_space_default_affinity` in
[include/os_space.h](../include/os_space.h)). Pinning a task to a core keeps the
task on that core; it does not keep OS services off that core. Core 0's
services run there whatever the application pins.

**Priorities.** FreeRTOS priorities in this OS run from 0 to 7
(`configMAX_PRIORITIES` is 8 in [include/FreeRTOSConfig.h](../include/FreeRTOSConfig.h)).
The manifest generator accepts a main-task priority from 1 to 30, but the OS
refuses to start an application whose priority is 8 or more. Most applications
use 2; the GPU owner runs at 4 (`OS_GPU_PRIORITY`).

## The manifest states the application's needs at build time

`tools/sunstone-manifest.py` validates `manifest.json` at configure time,
places unpinned regions, and generates the `sunstone_manifest` section, the
application's header and the image tables: the start list, the supervision row,
interrupt routes, region tables and table sizes
([how the build uses it](designs/app-abi.md#the-build-composes-an-os-core-with-one-application)).
Host tools read the section back from the linked image to build the session,
upload inputs and read the result. A
[separate design](designs/application-manifest-removal.md) makes the manifest
optional and then removes it.

An application registered without `MANIFEST` gets a default manifest that
`tools/sunstone-manifest.py default` writes from its name and the `DEFAULTS`
table: no device, region or host operation; the main task at priority 2 with a
4 KiB stack on any Cortex-A55 core (cluster `a55-any`) and no worker cores; a
CPU clock grant; a 5 s return reserve, a 1 s progress window and a 48-byte
result. [apps/no-manifest](../apps/no-manifest/main.c) is such an application.
An application that needs anything else keeps its manifest.

Each field serves one or more of these purposes:

- **Harness:** the finite bring-up session, run from the host over USB.
- **Isolation:** what the session may grant, or what the application's address
  space maps.
- **Sizing:** the size of a table or buffer in the image.
- **Linking:** symbol names, linked services and interrupt routes.
- **Placement:** the core and priority of the main task.
- **Supervision:** how often the main task must report progress.

The smallest manifest, [hello-compute's](../checks/qemu-os/hello-manifest.json), which the QEMU checks build (the board image of hello-compute has none and takes its input from the session):

```json
{
  "name": "hello-compute",
  "devices": {"required": [], "optional": []},
  "cpu": {"clock_grants": true, "cluster": "a55", "workers": 0, "priority": 2, "stack_bytes": 4096},
  "regions": [
    {"name": "input", "kind": "input", "access": ["read"], "bytes": 1048576}
  ],
  "deadlines": {"run_us": 2000000, "return_reserve_us": 5000000, "progress_window_us": 1000000},
  "output_limit": 64
}
```

### Identity, cores and memory

- **`name`** (linking). Required; 1 to 15 characters `[a-z0-9-]`, starting with
  a letter. It names the entry points, the generated header
  `<name>-app.h` and the start and supervision rows. The image link check
  (`tools/sunstone-image-link.py`) requires it to equal the CMake registration,
  and `tools/board.py` looks for the result decoder in `apps/<name>/host.py`.
  A mismatch with the C entry point is a link error.
- **`cpu.cluster`** (placement). `a55` (default) or `a76`; see the core table
  above. Read by `os_application_prepare` and the generator's GPU interrupt
  route. An A76 application whose boot-point check fails does not start.
- **`cpu.workers`** (sizing and placement). Default 0; at most 7 for `a76` and 5
  for `a55`. It sets `ss_grant()->worker_cores` and sizes the OS wake and
  large-region waiter tables at `workers + 1` entries
  (`c_tables` in `tools/sunstone-manifest.py`). The card-boot policy
  (`apps/os/card.py`) compares it with the card's policy. Too small a value
  leaves `ss_large_wait` without a waiter entry for the extra tasks.
- **`cpu.priority`** (placement). Required; FreeRTOS priority of the main task.
  The OS refuses 8 and above (see priorities above).
- **`cpu.stack_bytes`** (sizing). Required; 1,024 bytes to 1 MiB, a multiple of
  16. The generated tables reserve the main task's stack, or the OS takes it from
  the application memory ledger with an unmapped guard block below it
  ([include/os_space.h](../include/os_space.h), `os_large_main_stack`). An
  overflow into the guard block faults; an overflow of a static stack corrupts
  whatever lies below it.
- The C and C++ heap has no manifest field. The image links 1 MiB, and the heap
  grows from the memory ledger beyond it while the application runs
  ([application memory layout](designs/application-memory-layout.md)), so
  `malloc` and `new` fail only when the memory is used up.
- **`cpu.clock_grants`, `cpu.perf`** (isolation). Default false. They are the
  upper bound of the CPU clock grant: a session may carry operating-point
  changes only if `clock_grants` is true, and the performance-mode service only
  if `perf` is also true (`os_session_decode_why` in
  [apps/os/session.c](../apps/os/session.c)). A returning session must carry a
  CPU clock grant (`os_session_valid` in [apps/os/admission.c](../apps/os/admission.c)),
  so an application run by the board runner declares `clock_grants` and its
  session is built with `--clock-grant`. Without the grant, admission refuses
  the session and stops the board with code `0x169`.

### Regions

- **`regions`** (harness, isolation and linking). Up to 255 entries, each with
  `name`, `kind`, `access`, `bytes` and an optional `address` and `sha256`.
  - **Kinds.** An `input` region is uploaded by the host before launch and is
    read-only for the CPU. An `output` region is written by the application and
    read by the host after a returning run; its size is a multiple of 4 KiB.
    Working memory is not declared: the application takes it with
    `ss_memory_acquire` while it runs ([include/sunstone_app.h](../include/sunstone_app.h)),
    with GPU access bits for memory a GPU queue leases.
  - **Access.** `read`, `write`, `gpu-read`, `gpu-write` and `scratch`.
    `scratch` excludes an output region from the runner's DRAM backup.
    A GPU-accessible region is placed on a 2 MiB boundary.
  - **Placement.** The generator places an unpinned region at the lowest free
    2 MiB boundary in the application window 0x44000000 to 0x47000000, then in
    the area 0x48000000 to 0x79000000, then in upper memory from 0x80000000
    (`assign` in `tools/sunstone-manifest.py`; areas in `tools/memory_layout.py`).
    It refuses overlapping regions and regions outside those areas.
  - **Use in code.** The generated header defines
    `<NAME>_REGION_<REGION>` indices into `ss_grant()->regions`, whose spans
    carry the actual INPUT lengths.
  - **Digests.** A pinned `sha256` requires the session to carry an input with
    that digest. Without one, the session supplies the digest. Either way the
    main task checks it before `<name>_main` (detail `0x753` on a mismatch).
  - **Readers.** The host reads INPUT addresses and lengths to upload inputs and
    the WORK and OUTPUT ranges to back them up (`input_facts` and
    `backup_regions` in `apps/os/host.py`). The OS checks the mappings in
    `os_application_pins` and maps regions at or above 0x48000000 into the
    application's space ([apps/os/large.c](../apps/os/large.c)).
- **`large_regions`** (harness and sizing). Regions of upper memory, in 2 MiB
  multiples and together at most 11 GiB, that the OS loads from the microSD card
  (a FAT32 `file` or a `first_sector`, with an optional `sha256`) or leaves
  unfilled. Declaring any links the SD loader (`cmake/sunstone-image.cmake`).
  The header defines `<NAME>_LARGE_<REGION>`; the application reads them with
  `ss_large_base`, `ss_large_status` and `ss_large_wait`
  ([large regions](designs/large-app-regions.md)).

### Devices

- **`devices.required`, `devices.optional`** (isolation and linking). Device
  names from `SS_DEVICE_*` in [include/sunstone_app.h](../include/sunstone_app.h),
  written in lower case with `-`: `usb-storage`, `usb-keyboard`, `audio-i2s`,
  `audio-headset`, `gpu`, `usb-mouse`, `usb-serial`, `usb-camera`, `radio`,
  `usb-device`, `g2d` and `video-decode`. A session must grant every required
  device and may grant any subset of the optional ones, with at most one capture
  device. Admission refuses a session that grants an undeclared device
  ([apps/os/session.c](../apps/os/session.c)). The build links the headset and
  video-decoder services and routes the G2D and video-decoder interrupts only
  when the manifest lists them. `tools/session.py` grants only devices whose
  facts it holds and reports a required device it cannot grant as an error.
- **`audio`** (sizing and harness). Rate, channels, sample bits and the minimum
  and maximum frames of one capture. Required with a capture device; also used
  by recorded-PCM replay. It sizes the capture buffer, and admission refuses a
  capture length outside `min_frames` to `max_frames`.
- **`usb.input_events`** (sizing). Depth of the USB input event queue, a power of
  two; default 1,024. Only with `usb-keyboard` or `usb-mouse`.
- **`usb.devices`** (sizing). Number of USB device records, 1 to 127; default 24.
  Only with a USB host device.
- **`gpu`** (sizing). `job_us`, the longest GPU job, is required when the GPU is
  required. `clients`, `depth`, `leases`, `bindings`, `argument_bytes` and
  `program_bytes` are compared with the build's GPU queue capacities at compile
  time ([capacities](designs/gpu-compute-queue.md#capacities-come-from-the-applications-declaration)).
- **`npu`** (sizing and isolation). `slots`, `in_flight` and `graphs` are
  required; `links`, `graph_bytes`, `tensor_bytes`, `graph_region` and `observe`
  are optional. The session grants the NPU service only to an application that
  declares it. The image links the declaration as `ss_application_npu` for the
  host's session tool, and the header defines `<NAME>_NPU_IN_FLIGHT`, the depth of
  the application's NPU ring ([NPU resources](designs/npu-resources.md)).
- **`i2c`** (isolation, sizing and linking). A list of `{bus, max_rate_hz}` for
  the header buses `twi0` to `twi3` and `s_twi2`, at 1 kHz to 400 kHz. The image
  routes and grants only declared buses.
- **`serial`** (isolation, sizing and linking). A list of UARTs (`uart2` to
  `uart6`, `s_uart0`, `s_uart1`) with `max_baud`, `normal` and/or `loopback`, and
  optional `rx_bytes` (default 1,024) and `trace`. The image reserves each
  port's receive ring and routes its interrupt ([serial class](designs/serial-class.md)).
- **`rtc`** (isolation and linking). `true` routes the RTC alarm interrupt and
  allows `ss_rtc_open`.

### Session and result

- **`deadlines.run_us`** (harness). Longest time from `<name>_main` to
  `ss_finish`; 0 (default) leaves the session deadline less the return reserve.
- **`deadlines.return_reserve_us`** (harness). Required. Time kept after the
  latest permitted `ss_finish` for the return path. Every manifest in this tree
  uses 5 s.
- The session carries its lifetime. By default `tools/session.py` writes
  `max(60 s, ceil(3 s + run_us + return_reserve_us))`, and `--lifetime-seconds`
  sets another ([session lifetime](os-image.md#the-session-carries-its-lifetime),
  `tools/session_lifetime.py`). `ss_grant()->finish_by_us` reports the
  resulting finish time; `ss_finish` after it fails with `0x756`.
- **`deadlines.progress_window_us`** (supervision). Required. The longest
  permitted gap between the main task's `ss_progress` calls. A longer gap stops
  the watchdog renewal and ends the session.
- **`output_limit`** (harness). Largest `ss_finish` payload, at least 48 bytes.
  `tools/session.py` writes it into the session as the run's result capacity
  (`--result-bytes` sets another; an application without a manifest gets 48).
  Admission allocates a result record of that capacity in the ledger below
  4 GiB, and the image's fixed 104-byte record `ss_result_record` names its
  address and size, which the host reads after the run. A failed run writes
  its 48-byte failure record into the fixed record. `ss_finish` with more bytes
  than the capacity fails with `0x756`.
- **`host_ops`** (harness). `{first, count}`, the request numbers of the
  application's host mailbox, inside 0x00 to 0x7f and outside 0x05 to 0x08,
  which the OS keeps for its reports. Default none.
- **`abi`** (compatibility). `1` keeps the 552-byte version 1 record with at
  most eight regions; omit it otherwise.

## The kit is FreeRTOS plus the ss_* calls

Applications include FreeRTOS and the SunstoneOS headers. The calls below are
grouped by device class; the header comments define each one.

| Class | Calls | Header |
| --- | --- | --- |
| Session and supervision | `ss_grant`, `ss_live`, `ss_progress`, `ss_finish`, `ss_fail`, `ss_fail_value` | [sunstone_app.h](../include/sunstone_app.h) |
| Tasks, time and CPU | `ss_task_create_static_affinity_set`, `ss_wait_until`, `ss_counter_ticks`, `ss_cpu_topology*`, `ss_work_split*`, `ss_cpu_observations`, `ss_clock_ready`, `ss_clock_info`, `ss_heap_peak` | [sunstone_app.h](../include/sunstone_app.h) |
| Thermal | `ss_throttled`, `ss_thermal_status`, `ss_activity_begin`, `ss_activity_end` | [sunstone_app.h](../include/sunstone_app.h) |
| Memory | `ss_large_base`, `ss_large_status`, `ss_large_wait`, `ss_large_attach` | [sunstone_app.h](../include/sunstone_app.h), [sunstone_large.h](../include/sunstone_large.h) |
| Host channel (USB0, `usb-device`) | `ss_host_recv`, `ss_host_send` | [sunstone_app.h](../include/sunstone_app.h) |
| USB host classes | `ss_storage_read`, `ss_key_report`, `ss_input_event`, `ss_usb_wait`, `ss_usb_serial_*`, `ss_usb_camera_*` | [sunstone_app.h](../include/sunstone_app.h) |
| Audio capture | `ss_capture`, `ss_capture_replay_open` | [sunstone_app.h](../include/sunstone_app.h) |
| NPU | `ss_npu_model_*`, `ss_npu_run`, `ss_npu_close`, `ss_npu_register_graph`; the queue `ss_npu_queue_*` | [sunstone_app.h](../include/sunstone_app.h), [sunstone_npu_queue.h](../include/sunstone_npu_queue.h) |
| GPU compute | `gpu_queue_open`, `gpu_queue_context_create`, `gpu_queue_context_join`, `gpu_queue_submit*`, `gpu_queue_wait*`, `gpu_queue_close` | [gpu_queue.h](../include/gpu_queue.h) |
| G2D | `ss_g2d_open`, `ss_g2d_run`, `ss_g2d_wait`, `ss_g2d_fault`, `ss_g2d_close` | [sunstone_g2d.h](../include/sunstone_g2d.h) |
| Video decoder | `ss_video_decode_*` | [sunstone_video_decode.h](../include/sunstone_video_decode.h) |
| RAM-copy DMA | `ss_dma_*` | [sunstone_dma.h](../include/sunstone_dma.h) |
| I2C | `ss_i2c_*` | [sunstone_i2c.h](../include/sunstone_i2c.h) |
| UART | `ss_serial_*` | [sunstone_serial.h](../include/sunstone_serial.h) |
| RTC | `ss_rtc_*` | [sunstone_rtc.h](../include/sunstone_rtc.h) |
| microSD owner (write-capable images) | `ss_storage_enable`, `ss_storage_open_read`, `ss_storage_region`, `ss_storage_close` and diagnostics | [sunstone_storage.h](../include/sunstone_storage.h) |
| Radio | `ss_radio_status` | [sunstone_app.h](../include/sunstone_app.h) |

The USB class calls return 1 for a result, 0 while pending and -1 on refusal
or disconnect; the other headers state their own return values. A class's wait
call (`ss_usb_wait`, `ss_g2d_wait` and so on) runs only in the main task.

### Some calls exist for the bring-up session

The finite session is the bring-up harness: the host uploads inputs, launches
the image, and collects a result. These parts of the kit serve it:

- **INPUT regions** are placed by the host before launch and authenticated by
  the main task.
- **`ss_grant()`** reports the session's device grant, region spans with the
  uploaded INPUT lengths, the cores and the finish time.
- **`ss_live()`** returns 0 until the granted devices are ready, 1 while the
  session is live, and -1 once it has ended.
- **`ss_finish`** copies the result into the result record. In the returning
  lifetime the host reads it after the board returns to the boot ROM.
- **`ss_host_recv` and `ss_host_send`** form a mailbox for one 16-byte request
  and its reply of up to 1,024 bytes over USB0, with a host program on the other
  end.

A long-running application, in the resident lifetime, uses the same entry point
and calls. Its `finish_by_us` is 0, it uses the device classes, `ss_progress`
and `ss_wait_until`, and `ss_finish` ends the application while the OS keeps the
result readable over the host channel. It typically has no INPUT regions and no
run deadline. The [manifest removal design](designs/application-manifest-removal.md#the-harness-separates-from-the-application)
describes how the harness parts separate from the application.

## Building and running an application

Every command runs from the repository root. Build directories go under
`~/.cache/sunstoneos/build/`.

### An in-tree application

The worked example is [apps/hello-compute](../apps/hello-compute/), which
returns the Adler-32 checksum of its input region. An in-tree application is
registered in [cmake/a733-os.cmake](../cmake/a733-os.cmake):

```cmake
add_sunstone_application(hello-compute
  SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/hello-compute/main.c"
  MANIFEST "${hello_manifest}")
add_sunstone_image(sunstone-a733-os-hello LIFETIME ${os_lifetime} APPLICATION hello-compute)
```

To add an application, add an `elseif(SUNSTONE_APPLICATION STREQUAL "<name>")`
branch with the same two calls, its sources and, unless the defaults fit, its
manifest. Then configure,
build and prepare a session:

```sh
build=~/.cache/sunstoneos/build/my-work/hello
python3 tools/configure.py . "$build" -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=hello-compute
PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build "$build" --target sunstone-a733-os-hello -j8
py=~/.cache/sunstoneos/venv/bin/python3
$py -B tools/session.py build "$build/sunstone-a733-os-hello.elf" --out "$build-session" \
    --input input.bin --clock-grant
$py -B tools/session.py check "$build-session" --admit
```

- `tools/configure.py` supplies every pinned dependency path and refuses with
  the fetch command when one is missing. The build ends with the image link
  check, which prints `PASS OS image link: hello-compute ...`.
- `tools/session.py build` writes the typed session for the image's manifest:
  one `--input` file per INPUT region, in manifest order, and the services that
  the manifest declares and the facts file pins.
- `tools/session.py check --admit` runs the image's own admission code on the
  host. It prints `admitted: true`, or the refusal detail and the decoding step
  that refused.

### An external application

An application in another repository supplies `sunstoneos/cmake/register.cmake`,
which sets `SUNSTONE_APPLICATION_<name>_ROOT` to its port directory, and
`<root>/cmake/application.cmake`, which calls `add_sunstone_application`. The
OS then builds the target `sunstone-a733-os` with that application
([external checkouts](designs/app-abi.md#external-checkouts-supply-their-build-hooks-and-checks)).
Pass the checkout in `SUNSTONE_EXTERNAL_APPLICATIONS`, or through a selector
such as `MIMUS_DIR`, which [apps/mimus/source.json](../apps/mimus/source.json)
defines. For the mimus speech recognizer:

```sh
build=~/.cache/sunstoneos/build/my-work/mimus
python3 tools/configure.py . "$build" -DSUNSTONE_A733_OS=ON \
    -DMIMUS_DIR="$HOME/git/mimus-worktrees/<checkout>" -DSUNSTONE_APPLICATION=mimus
PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build "$build" --target sunstone-a733-os -j8
```

Without `-DMIMUS_DIR`, `tools/configure.py` takes the checkout named by
`local_worktree` in that record. The port may also supply
`cmake/engine.cmake`, `cmake/targets.cmake` and `sunstoneos/gate.json`, whose
checks the integration gate runs.

### Running on a board

Images run through the board queue in [tools/board.py](../tools/board.py); the
[board runner](board-runner.md) describes admission, uploads and recovery.

```sh
board="$HOME/.cache/sunstoneos/venv/bin/python3 -B tools/board.py"
# Host-only admission against captured board state; no USB access.
$board check "$build/sunstone-a733-os-hello.elf" --kind cpu-return --template "$build-session/template" \
    --state CAPTURE.json --evidence OUT
# Queue a run and wait for its result.
$board submit "$build/sunstone-a733-os-hello.elf" --kind cpu-return --port any --worker NAME \
    --template "$build-session/template" --hypothesis TEXT --reference PATH#ANCHOR --wait
```

- `check` needs `--state` with board words captured on a live board; without
  them it refuses with "Offline application preparation requires --state with
  captured words."
- `submit` queues the run for the daemon. `--hypothesis` states the predicted
  result, and `--reference` names the documentation heading that derives it.
  `--wait` prints the outcome, the first failure and the decoded result.
- The runner decodes the result with `apps/<name>/host.py` for an in-tree
  application, or the module given with `--decoder`.

### Common failure details

`ss_fail` details from the application path in
[apps/os/application.c](../apps/os/application.c):

| Detail | Cause |
| --- | --- |
| `0x750` | The session ended or never became live before `<name>_main`. |
| `0x751`, `0x752`, `0x753` | An INPUT region is missing from the session, the session ended during authentication, or its SHA-256 differs. |
| `0x755` | `<name>_main` returned. |
| `0x756` | `ss_finish` from a task other than the main task, after the finish time, or with more bytes than the session's result capacity. |
| `0x757` | `ss_wait_until` or `ss_usb_wait` from a task without a deadline slot, or past the finish time. |
| `0x7a1` | A direct FreeRTOS task creation in `<name>_init`. |

## Limits today

- **One application per image.** An image holds one primary application and at
  most one GPU peer.
- **The manifest is required.** Every application needs a `manifest.json`
  ([removal design](designs/application-manifest-removal.md)).
- **Storage is block access and FAT32, not POSIX.** Applications read USB
  storage in 512-byte sectors (`ss_storage_read`), reach the microSD card
  through the SD owner in write-capable images, and receive card files as
  large regions. The POSIX-like file calls in
  [include/sunstone_fs.h](../include/sunstone_fs.h) are append-only, allow eight
  open files, and are host-tested only: no OS image links them.
- **No stable ABI version beyond the manifest layout.** `SS_MANIFEST_VERSION`
  (2) and the session version cover the records. The `ss_*` calls are not
  versioned: an application compiles with the OS image and must be rebuilt
  with each OS change.
- **Applications are trusted.** EL0 can write kernel data
  ([memory protection](memory-protection.md)).

## Possible future changes

- **Several applications at once.** Today the OS core assumes one application:
  one `ss_application`, one grant, one main task, one result record, one host
  mailbox, one address space and one supervision row. Most device owners hold
  one request slot (G2D, video decoder, RTC, DMA, the NPU mailbox, the USB0
  mailbox) or one per bus or port (I2C, UART), wake only the main task, and
  reclaim nothing when an application ends before the session does. Running
  several applications would need per-application grants, spaces and result
  records, and owners that serve several clients and release their resources
  when one client stops.
- **OS services beyond core 0.** Today OS service tasks created without an
  affinity run only on core 0, so an application that pins its tasks to other
  cores keeps them free of those services but cannot move the services off core
  0. A separate design covers placing services on other cores when applications
  pin cores.
