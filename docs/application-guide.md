# Writing a SunstoneOS application

This guide is for a developer writing a first application for SunstoneOS on the
Orange Pi Zero 3W (Allwinner A733). It explains what an application is, where
it states what it needs, which calls the kit provides, how tasks and cores are
assigned, and how to build an image and run it on a board. Record layouts,
session extents and the exact behaviour of each call are in
[the application interface](designs/app-abi.md); this guide links there instead
of repeating them.

## An application is code linked into the OS image

An application is C or C++ code that the build links into the OS image. There is
no loader and no separate executable: the application, the OS services it uses
and FreeRTOS form one ELF image.

- **One application per image.** An image holds zero or one primary
  application. A GPU application may add one trusted GPU peer, a second entry
  point that shares the primary's GPU context and memory
  ([GPU peer](designs/app-abi.md#trusted-gpu-tasks-share-one-admitted-memory-map)).
- **Entry points.** The application defines `<name>_main(const struct ss_grant *)`
  and, optionally, `<name>_init(void)`, with `-` in the name written as `_`, and
  declares them itself. The name is the one given to `add_sunstone_application`.
- **One trust domain with the OS.** The application's tasks are ordinary
  FreeRTOS tasks at EL1 in the kernel's one translation table, as the OS's tasks
  are ([memory protection](memory-protection.md)). Nothing protects the OS from
  the application: a stray write can reach any OS state, and a fault in an
  application task is a fault of the OS. Device calls check the session's
  grants; they do not check memory ownership.
- **Plain calls to the OS.** The application calls FreeRTOS and the `ss_*`
  functions directly. Each `ss_*` call is an ordinary function call that loads or
  stores shared memory with atomics and notifies the owner task of the device,
  which does the register work. There is no system-call trap, so a call costs no
  exception entry or exit.

An image runs in one of three lifetimes:

- **Returning:** a finite session under the host-armed watchdog. After
  `ss_finish` or `ss_fail` the OS halts: it stops the application's devices and
  keeps serving USB0. The host reads the result over USB0, then stops the board
  with `reboot usb`, which resets it into the USB boot ROM. The board runner
  launches images this way.
- **Supervised:** a finite session that ends at the watchdog.
- **Resident:** no session end. The watchdog owner renews the watchdog while the
  supervised services make progress.

`add_sunstone_image(... LIFETIME return)` builds an image that admits only the
returning lifetime; `LIFETIME supervised` builds one that admits the supervised
and resident lifetimes and selects one from the launch contract
([lifetimes](os-image.md#lifetimes)).

## One application has many tasks

An application consists of several tasks:

- **The main task**, which the OS creates with the priority, stack and affinity
  that the init hook set with `ss_main_task`, or the defaults below. The main
  task waits until `ss_live()` returns 1, checks the SHA-256 of every input
  against the session in 4 KiB steps,
  and then calls `<name>_main`. Returning from `<name>_main` fails a bench session
  with detail `0x755`; on a card boot only that task ends and the OS goes on
  serving. A bench application ends with `ss_finish` or `ss_fail`.
- **The init hook**, `<name>_init`, which runs once before the scheduler starts.
  It places the main task (`ss_main_task`) and sets the supervision window
  (`ss_progress_window`); both calls are refused outside the hook. It may also
  create tasks.
- **Tasks the application creates**, from the init hook or from any running
  application task. The OS creates no worker task. The application creates its
  worker tasks itself with FreeRTOS (`xTaskCreate`, `xTaskCreateAffinitySet`,
  `xTaskCreateStatic`, `xTaskCreateStaticAffinitySet`) or with the kit's
  `ss_task_create_static_affinity_set`
  ([include/sunstone_app.h](../include/sunstone_app.h)), which also checks the
  Cortex-A76 boot point for a task placed there after the scheduler starts.
  Either way the new task carries the application's task tag
  (`os_space_inherit` in [include/os_space.h](../include/os_space.h)): the
  kernel runs it below the service tasks on a service core, and a task created
  without an affinity gets the application's cores. A task from `xTaskCreate`
  takes its TCB from the heap and its stack from the guarded stack allocator,
  above an unmapped guard page; `vTaskDelete` returns both. Memory, not a
  declared count, bounds the number of tasks. The stack size the caller gives
  and the guard page protect such a task; the stack-depth proof covers the OS's
  own tasks.

**Every task has its own `thread_local` variables.** C11 `thread_local`
(`_Thread_local`) works in every task. When the kernel
creates a task, it copies the image's thread-local template (the `.tdata` and
`.tbss` sections of the whole image) to the top of the task's stack and points
the task's `TPIDR_EL0` at it, as the AArch64 TLS ABI lays it out. The block
therefore uses stack bytes: a task's stack must hold its own frames plus the
image's thread-local size, rounded up to the larger of 16 and the template's
alignment, plus 16. An image with no `thread_local` variable spends none. A task
may also write `TPIDR_EL0` itself; the kernel keeps the value across switches.

Several OS facilities belong to the main task alone:

- **Supervision.** Only the main task's `ss_progress` calls count. Once the main
  task has registered as the application's supervised owner, progress reported
  from another task is ignored (`board_service_progress` in
  [apps/os/services.c](../apps/os/services.c)). The main task must therefore
  call `ss_progress` within the supervision window (1 s unless the init hook calls
  `ss_progress_window`), even while workers do the computation.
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

## Tasks run on the cores the application selects

The A733 has eight cores. Cores 0 to 5 are Cortex-A55 and cores 6 and 7 are
Cortex-A76 ([include/a733_smp_placement.h](../include/a733_smp_placement.h)).

**Core 0 is the service core.** The PMIC task, every OS service task created
without an explicit affinity and most shared peripheral interrupts run on core
0, the GPU interrupt among them. The NPU interrupt is routed to core 1, which
is also the core where the NPU queue's producer task must run. A separate design
covers letting OS services run on other cores.

**The init hook places the main task.** `ss_main_task(priority, stack_bytes,
affinity)` takes a core mask from `SS_CORE(n)`, `SS_CORES_A55` or `SS_CORES_A76`
([include/sunstone_app.h](../include/sunstone_app.h)). Without a call the main
task has priority 2, a 4096-byte stack and the A55 cores other than core 0
(`SS_CORES_A55 & ~SS_CORE(0)`, `A733_SMP_APPLICATION_MASK` in
[include/a733_smp_placement.h](../include/a733_smp_placement.h)).

- **One core in the affinity** fixes the main core. The grant's `main_core` is
  that core and `worker_cores` is the mask of every other core the application
  may use: the other Cortex-A55 cores, and from a Cortex-A76 main core every
  other core (`os_worker_cores` in [apps/os/grants.c](../apps/os/grants.c)).
- **Several cores** let the main task run on any of them. `main_core` is
  `SS_MAIN_CORE_ANY` and `worker_cores` is 0.
- **The NPU queue** needs its producer on core 1. A main task on the A55 cores
  runs on that core when the session grants the queue.
- **A76 cores.** A main task or an init-hook task on a Cortex-A76 core is never
  moved to the A55 cores: the thermal service checks the CPU boot operating
  point before the scheduler starts and refuses the start when the check fails.

A value the OS refuses in the hook returns -1 and refuses the application's start.

**Affinity.** `ss_task_create_static_affinity_set` takes a FreeRTOS core mask and
passes it through unchecked: the granted worker cores guide the application,
and the OS does not enforce them. An application task created without an
affinity runs on the A55 cores other than core 0 (`os_space_default_affinity` in
[include/os_space.h](../include/os_space.h)). Pinning a task to a core keeps the
task on that core; it does not keep OS services off that core. Core 0's
services run there whatever the application pins.

**Application tasks stay off core 0.** The network runs inside the radio owner on
core 0 ([docs/network-task.md](network-task.md)), and an application task there
competes with it for the core. The defaults above keep an application's tasks on
cores 1 to 5 ([docs/designs/service-placement.md](designs/service-placement.md)).
An affinity the application gives may include core 0, and should not for a task
that uses the network.

**Priorities.** FreeRTOS priorities in this OS run from 0 to 7
(`configMAX_PRIORITIES` is 8 in [include/FreeRTOSConfig.h](../include/FreeRTOSConfig.h)).
`ss_main_task` refuses a main-task priority of 0 or 8 or more. Most applications
use 2; the GPU owner runs at 4 (`OS_GPU_PRIORITY`).

### Separating real-time tasks from bulk memory work

Each A733 core has private L1 and L2 caches (128 KiB L2 on Cortex-A55 cores 0 to
5; 256 KiB L2 on Cortex-A76 cores 6 and 7) and shares a 1 MiB DynamIQ Shared
Unit (DSU) L3 cache. A task that streams buffers larger than its core's L2
evicts the scheduler's code and data lines between wakes. The next interrupt on
that core then stalls while refilling those lines from L3 or DRAM.

An application that runs latency-critical tasks beside bulk memory traffic
declares its real-time core set with the optional linked object `ss_rt_cores`
([include/sunstone_rt.h](../include/sunstone_rt.h)):

```c
const struct ss_rt_cores ss_rt_cores = {
    .mask = SS_CORE(1) | SS_CORE(6) | SS_CORE(7),
};
```

`mask` selects a subset of cores 1 to 7 using `SS_CORE(n)`. Core 0 is the
service core and cannot be declared as an application real-time core, dedicated
OS cores (such as core 5 when the network service owns it) are excluded, and at
least one Cortex-A55 application core must remain outside `mask`. The optional
`working_set_bytes` field adds L3-resident real-time application data beyond the
OS wake working set; 0 reserves capacity for the wake working set alone.

When `ss_rt_cores` has a nonzero `mask`, the OS:

1. **Reserves private DSU L3 way groups at EL3 boot.** Core 0 and the declared
   real-time cores receive DSU scheme ID 1, and all other cores keep scheme ID 0
   ([A declared real-time core set keeps a private L3 way group](designs/scheduler-realtime.md#a-declared-real-time-core-set-keeps-a-private-l3-way-group)).
   The number of 256 KiB four-way groups is derived from the measured wake-path
   cache-line footprint plus `working_set_bytes` (1 to 3 groups; `0x1E`, `0x3C`,
   or `0x78` in `CLUSTERPARTCR_EL1`). Every EL3 exit clears both partition
   registers. Images that do not define `ss_rt_cores` leave the DSU L3
   unpartitioned and keep all default placement masks unchanged.
2. **Keeps bulk work, default tasks, and background drivers off declared real-time cores.**
   Default application tasks, movable OS services, and background drivers exclude
   `ss_rt_core_mask()`. Applications query `ss_bulk_core_mask()` to pin bulk
   memory workers onto non-real-time cores, and pin each real-time task to a
   single declared core with `ss_task_create_static_affinity_set`.
3. **Publishes the active partition and measured latency bounds in the system-information registry.**
   Applications, MicroPython, and the shell (`rt` and `info`) read `rt/partition`
   and `rt/class/{quiet-a55,quiet-a76,streaming-a55,streaming-a76,service}` through
   [include/sunstone_obs.h](../include/sunstone_obs.h).

```c
const struct ss_rt_cores ss_rt_cores = {
    .mask = SS_CORE(1) | SS_CORE(6),
};

void my_app_init(void)
{
    /* Run the main coordinator on a quiet A76 core, away from core 0 and bulk traffic. */
    ss_main_task(3, 8192, SS_CORE(6));

    /* Pin a periodic control loop to a quiet A55 core with no streaming peers. */
    ss_task_create_static_affinity_set(
        control_task, "control", 1024, NULL, 6,
        control_stack, &control_tcb, SS_CORE(1));

    /* Confine bulk memory workers to the OS-reported non-real-time cores. */
    ss_task_create_static_affinity_set(
        stream_task, "bulk-stream", 1024, NULL, 1,
        stream_stack, &stream_tcb, ss_bulk_core_mask());
}
```

Measured board busy-phase ready-to-running wake latency bounds per core class at
the vendor top operating points (CPU-L 1794 MHz, CPU-B 2002 MHz, DSU 1274 MHz,
128 busy wakes per core; reported at runtime under `rt/class/*` and described
further in
[wake-path cache footprint and core-class placement](designs/scheduler-partitioned.md#wake-path-cache-footprint-and-core-class-placement)):

| Core class | Cores when cores 1, 6 and 7 are declared | Mean / max busy wake, largest of three runs |
| --- | --- | ---: |
| Quiet Cortex-A55 | Declared A55 cores; no bulk work | 4.9 / 7.2 µs |
| Quiet Cortex-A76 | Declared A76 cores; no bulk work | 3.8 / 6.4 µs |
| Streaming Cortex-A55 | `ss_bulk_core_mask()` cores running 1 MiB memory streams | 19.4 / 24.5 µs |
| Service (core 0) | OS services and shared peripheral interrupts | 10.3 / 20.6 µs |

Without a declaration any core may share its time with bulk work; with streams on every core the A55 cores measured
30.0 / 37.0 µs and core 0 137 / 244.8 µs. A declared core gets its latency from running no bulk work; the reserved L3
way group protects the wake path of a core that also runs other work between wakes, and costs the bulk cores about
4 percent of stream throughput
([board measurement](designs/scheduler-realtime.md#board-measurement)).

## Each need is stated in the init hook, the session or the linked code

An application carries no manifest or other description file: no `manifest.json`, no generated header and no build
option names its needs ([the removal design](designs/application-manifest-removal.md)). Where each need is stated:

- **Placement and supervision window:** the init hook (`ss_main_task`,
  `ss_progress_window`), described above.
- **Inputs, outputs, large regions, devices, run deadline, return reserve and
  result size:** the session, built by `tools/session.py build` from `--input`,
  `--output`, `--large`, `--device`, `--run-us`, `--return-reserve-us` and
  `--result-bytes`. The application names an input or output by its index in
  `ss_grant()->regions`, which lists the inputs and then the outputs in the
  order of the options, and a large region by its index in the `--large` list.
  It defines those indices itself; hello-compute reads `regions[0]`.
- **NPU use:** what the image links. The image uses the NPU when it links
  `ss_npu_run`, `ss_npu_register_graph` or `ss_npu_queue_open_linked`
  (`NPU_ENTRY_POINTS` in `tools/sunstone_abi.py`), and its session then states
  the NPU bounds with `--npu`.
- **Wi-Fi power save:** what the image links. An application that defines
  `const struct ss_wifi ss_wifi` ([sunstone_wifi.h](../include/sunstone_wifi.h))
  states whether the station favours latency or power. `SS_WIFI_LOW_LATENCY`
  keeps the station awake and is what an image without the definition gets.
- **Real-time cores and DSU L3 partitioning:** what the image links. An
  application that defines `const struct ss_rt_cores ss_rt_cores`
  ([sunstone_rt.h](../include/sunstone_rt.h)) names the cores reserved for its
  real-time tasks and an optional L3-resident working set size. Without the
  definition the DSU L3 stays unpartitioned and default affinities are unchanged.
  `SS_WIFI_LOW_POWER` lets the station doze between beacons, which saves power
  and costs latency and throughput
  ([measurements](radio-wifi.md#power-save-is-the-openers-choice-and-off-by-default)).
  The OS reads the statement when it opens the station.
- **OS services beyond the core's:** `LIBRARIES` of `add_sunstone_application`,
  such as the video decoder and encoder services and the SD card loader
  (`sunstone-a733-os-sd`), which an application links when it uses large
  regions that load from the card.

The session facts the application relies on:

- **Inputs** are uploaded by the host before launch. The host places each input
  and output on 2 MiB boundaries in the application window 0x44000000 to
  0x47000000, then in the area 0x48000000 to 0x79000000, then in upper memory
  from 0x80000000 (`tools/sunstone_abi.py`; areas in `tools/memory_layout.py`);
  admission refuses an overlap or a placement outside those areas. The main
  task checks each input's SHA-256 before `<name>_main` (detail `0x753` on a
  mismatch). A GPU-read input is any input that starts on a 2 MiB block with no
  other input or output in its blocks.
- **Outputs** are written by the application and read by the host after a
  returning run. Working memory is not declared: the application takes it with
  `ss_memory_acquire` while it runs ([include/sunstone_app.h](../include/sunstone_app.h)),
  with GPU access bits for memory a GPU address space maps, and
  `SS_MEMORY_UNCACHED` for memory the CPU and the GPU both write. Memory a GPU
  queue leases stays until the session ends. The C and C++ heap grows
  from the memory ledger beyond the 1 MiB the image links
  ([application memory layout](designs/application-memory-layout.md)), so
  `malloc` and `new` fail only when the memory is used up.
- **Large regions** are regions of upper memory, in 2 MiB multiples, that the OS
  loads from the microSD card (a FAT32 file or a first sector) or leaves
  unfilled. The application reads them with `ss_large_base`, `ss_large_status`
  and `ss_large_wait` ([large regions](designs/large-app-regions.md)).
- **Devices** are the classes `SS_DEVICE_*` in the header names, written in lower
  case with `-` on the command line (`usb-storage`, `gpu`, `g2d` and so on). A
  session grants a class only when the image links its service, and at most one
  capture device ([apps/os/session.c](../apps/os/session.c)). The image routes the
  interrupt of every linked service at start. For audio, `ss_capture_open` takes
  the capture format and the frame bounds and holds the capture buffer from the
  ledger; the session's capture length must lie within the bounds.
- **The CPU clock grant** is `--clock-grant`, and `--perf high|low` adds the
  performance-mode service. A returning session must carry the grant
  (`os_session_valid` in [apps/os/admission.c](../apps/os/admission.c)); without
  it, admission refuses the session and stops the board with code `0x169`.
- **The NPU bounds** (`--npu BOUNDS.json`, `npu_bounds` in `tools/session.py`) limit
  the ring depth and the joined sequences that the application opens with
  `ss_npu_queue_open` ([NPU resources](designs/npu-resources.md)).
- **Run bounds.** `--run-us` is the longest time from `<name>_main` to
  `ss_finish` (0, the default, leaves the session deadline less the return
  reserve). `--return-reserve-us` (default 5 s) is the time kept after the
  latest permitted `ss_finish` for the return path. By default the session
  lifetime is `max(60 s, ceil(3 s + run_us + return_reserve_us))`, and
  `--lifetime-seconds` sets another
  ([session lifetime](os-image.md#the-session-carries-its-lifetime)).
  `ss_grant()->finish_by_us` reports the finish time; `ss_finish` after it fails
  with `0x756`.
- **Result.** `--result-bytes` (default 48, the failure record's size) is the
  largest `ss_finish` payload. Admission allocates a result record of that
  capacity in the ledger below 4 GiB, and the image's fixed 104-byte record
  `ss_result_record` names its address and size, which the host reads after the
  run. `ss_finish` with more bytes than the capacity fails with `0x756`.

## The kit is FreeRTOS plus the ss_* calls

Applications include FreeRTOS and the SunstoneOS headers. The calls below are
grouped by device class; the header comments define each one.

| Class | Calls | Header |
| --- | --- | --- |
| Session and supervision | `ss_grant`, `ss_live`, `ss_progress`, `ss_finish`, `ss_fail`, `ss_fail_value` | [sunstone_app.h](../include/sunstone_app.h) |
| Tasks, time and CPU | `ss_task_create_static_affinity_set`, `ss_wait_until`, `ss_counter_ticks`, `ss_cpu_topology*`, `ss_work_split*`, `ss_cpu_observations`, `ss_clock_ready`, `ss_clock_info`, `ss_heap_peak` | [sunstone_app.h](../include/sunstone_app.h) |
| Thermal | `ss_throttled`, `ss_thermal_status`, `ss_activity_begin`, `ss_activity_end` | [sunstone_app.h](../include/sunstone_app.h) |
| System information | `ss_obs_next`, `ss_obs_open`, `ss_obs_schema`, `ss_obs_read`, `ss_obs_close` | [sunstone_obs.h](../include/sunstone_obs.h) |
| Application objects | `ss_app_obs_register`, `ss_obs_publish`, `ss_obs_retire` | [sunstone_obs.h](../include/sunstone_obs.h) |
| Boot and runtime logs | `ss_log_batch`, `ss_log_next` | [sunstone_log.h](../include/sunstone_log.h) |
| Memory | `ss_large_base`, `ss_large_status`, `ss_large_wait`, `ss_large_attach` | [sunstone_app.h](../include/sunstone_app.h), [sunstone_large.h](../include/sunstone_large.h) |
| Host channel (USB0 serves on every boot; these calls need `usb-device`) | `ss_host_recv`, `ss_host_send` | [sunstone_app.h](../include/sunstone_app.h) |
| USB host classes | `ss_storage_read`, `ss_key_report`, `ss_input_open`, `ss_input_event`, `ss_usb_wait`, `ss_usb_serial_*`, `ss_usb_camera_*` | [sunstone_app.h](../include/sunstone_app.h) |
| Audio capture | `ss_capture`, `ss_capture_replay_open` | [sunstone_app.h](../include/sunstone_app.h) |
| NPU | `ss_npu_model_*`, `ss_npu_run`, `ss_npu_close`, `ss_npu_register_graph`; the queue `ss_npu_queue_*` | [sunstone_app.h](../include/sunstone_app.h), [sunstone_npu_queue.h](../include/sunstone_npu_queue.h) |
| GPU compute | `gpu_queue_open`, `gpu_queue_context_create`, `gpu_queue_context_join`, `gpu_queue_submit*`, `gpu_queue_wait*`, `gpu_queue_close` | [gpu_queue.h](../include/gpu_queue.h) |
| G2D | `ss_g2d_open`, `ss_g2d_run`, `ss_g2d_wait`, `ss_g2d_fault`, `ss_g2d_close` | [sunstone_g2d.h](../include/sunstone_g2d.h) |
| Video decoder | `ss_video_decode_*` | [sunstone_video_decode.h](../include/sunstone_video_decode.h) |
| RAM-copy DMA | `ss_dma_*` | [sunstone_dma.h](../include/sunstone_dma.h) |
| I2C | `ss_i2c_*` | [sunstone_i2c.h](../include/sunstone_i2c.h) |
| UART | `ss_serial_*` | [sunstone_serial.h](../include/sunstone_serial.h) |
| RTC | `ss_rtc_*` | [sunstone_rtc.h](../include/sunstone_rtc.h) |
| microSD storage service (images that link `sunstone-a733-os-storage`; writable when the session grants `card-write`) | `ss_storage_mounted`, `ss_storage_files`, `ss_file_open`, `ss_file_read`, `ss_file_write`, `ss_file_close`, `ss_file_stat`, `ss_file_mkdir`, `ss_file_remove`, `ss_file_rename` | [sunstone_storage.h](../include/sunstone_storage.h), [SD card](sd-card.md#the-storage-service) |
| microSD block device (images without the storage service; writes when the session grants `card-write`) | `ss_storage_enable`, `ss_storage_open_read`, `ss_storage_region`, `ss_storage_close` and diagnostics | [sunstone_storage.h](../include/sunstone_storage.h) |
| Radio | `ss_radio_status`; the statement `ss_wifi` | [sunstone_app.h](../include/sunstone_app.h), [sunstone_wifi.h](../include/sunstone_wifi.h) |

The USB class calls return 1 for a result, 0 while pending and -1 on refusal
or disconnect; the other headers state their own return values. A class's wait
call (`ss_usb_wait`, `ss_g2d_wait` and so on) runs only in the main task.

### Reading and publishing system information

Start with a zeroed cursor. Enumerate a class such as `thermal` and open a reader by ID.
The schema gives each field's name, type and unit. A read copies a timestamped row into
the caller's buffer. On `-ENOSPC`, resize the buffer to `needed` and repeat the call.
On `-EAGAIN`, sample again. If an object disappears, close its reader and enumerate
again. Each consumer keeps its own previous sample when calculating rates.

To expose application state, register an instance with a field schema and a zeroed
writer. One task owns each writer and publishes all the fields together. For example,
instance `motor` in an application registered as `rover` appears at `app/rover/motor`.
The shell's `info` and Python's `sunstone.get` read that same object. Retire the writer
when the instance ends. [Registry and sample layout](designs/system-information.md)

### Some calls exist for the bring-up session

The finite session is the bring-up harness: the host uploads inputs, launches
the image, and collects a result. These parts of the kit serve it:

- **Inputs** are placed by the host before launch and authenticated by
  the main task.
- **`ss_grant()`** reports the session's device grant, region spans (the
  inputs with their uploaded lengths, then the outputs), the cores and the finish time.
- **`ss_live()`** returns 0 until the granted devices are ready, 1 while the
  session is live, and -1 once it has ended.
- **`ss_finish`** copies the result into the result record. In the returning
  lifetime the host reads it over USB0 once the OS has halted.
- **`ss_host_recv` and `ss_host_send`** exchange one 16-byte host request and
  its reply over USB0. Declare the maximum payload for each operation in
  `ss_host_reply_limits`. Applications without this array use the original
  1,024-byte limit. The host reads the 64-byte frame header and collects the
  payload across transfers.
  [Host channel contract](designs/app-abi.md#applications-call-the-os-through-plain-functions-that-are-safe-at-el0).

A long-running application, in the resident lifetime, uses the same entry point
and calls. Its `finish_by_us` is 0, it uses the device classes, `ss_progress`
and `ss_wait_until`, and `ss_finish` ends the application while the OS keeps the
result readable over the host channel. It typically has no inputs and no
run deadline.

## Building and running an application

Every command runs from the repository root. Build directories go under
`~/.cache/sunstoneos/build/`.

### An in-tree application

The worked example is [apps/hello-compute](../apps/hello-compute/), which
returns the Adler-32 checksum of its one input, which it reads from
`ss_grant()->regions[0]`, and reports progress while it works
([apps/hello-compute/main.c](../apps/hello-compute/main.c)). It makes no
placement call, so its main task runs at priority 2 with a 4 KiB stack on the
Cortex-A55 cores other than core 0. An in-tree application is
registered in [cmake/a733-os.cmake](../cmake/a733-os.cmake):

```cmake
add_sunstone_application(hello-compute
  SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/hello-compute/main.c")
add_sunstone_image(sunstone-a733-os-hello LIFETIME ${os_lifetime} APPLICATION hello-compute)
```

To add an application, add an `elseif(SUNSTONE_APPLICATION STREQUAL "<name>")`
branch with the same two calls and its sources. Then configure,
build and prepare a session:

```sh
build=~/.cache/sunstoneos/build/my-work/hello
python3 tools/configure.py . "$build" -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=hello-compute
PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build "$build" --target sunstone-a733-os-hello -j8
py=~/.cache/sunstoneos/venv/bin/python3
$py -B tools/session.py build "$build/sunstone-a733-os-hello.elf" --out "$build-session" \
    --input input.bin --result-bytes 16 --clock-grant
$py -B tools/session.py check "$build-session" --admit
```

To run hello-compute's main task on a Cortex-A76 core, configure with
`-DSUNSTONE_HELLO_CLUSTER=a76`. That defines `HELLO_COMPUTE_A76`, which compiles
an init hook that calls `ss_main_task(2, 4096, SS_CORE(6))`. The session needs
no change.

- `tools/configure.py` supplies every pinned dependency path and refuses with
  the fetch command when one is missing. The build ends with the image link
  check, which prints `PASS OS image link: hello-compute ...`.
- `tools/session.py build` writes the typed session for the image: one
  `--input` file for each input, in the order the application indexes them, the
  result size, the clock grant that a returning session needs, and the services
  that the image links and the facts file pins. A returning image refuses a
  session without `--clock-grant`.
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
| `0x751`, `0x752`, `0x753` | An input is missing from the session, the session ended during authentication, or its SHA-256 differs. |
| `0x755` | `<name>_main` returned in a bench session. |
| `0x756` | `ss_finish` from a task other than the main task, after the finish time, or with more bytes than the session's result capacity. |
| `0x757` | `ss_wait_until` or `ss_usb_wait` from a task without a deadline slot, or past the finish time. |

## Limits today

- **One application per image.** An image holds one primary application and at
  most one GPU peer.
- **Storage is block access and FAT32, not POSIX.** Applications read USB
  storage in 512-byte sectors (`ss_storage_read`), use the card's FAT32
  volume through the storage service or the raw card through the SD owner,
  which writes only in a session that grants `card-write`, and receive card files as large regions. The POSIX-like file calls in
  [include/sunstone_fs.h](../include/sunstone_fs.h) are append-only and allow
  eight open files. They are qualified on the board's scratch card
  (`apps/storage-fs-test`); an open for writing of a nonempty file needs
  `SS_O_APPEND` or `SS_O_TRUNC`, where POSIX would overwrite in place.
- **No stable ABI version for the calls.** The session version covers the
  session records. The `ss_*` calls are not versioned: an application compiles
  with the OS image and must be rebuilt with each OS change.
- **Applications are trusted.** The application and the OS are one trust
  domain ([memory protection](memory-protection.md)).

## Possible future changes

- **Several applications at once.** Today the OS core assumes one application:
  one `ss_application`, one grant, one main task, one result record, one host
  mailbox and one supervision row. Most device owners hold
  one request slot (G2D, video decoder, RTC, DMA, the NPU mailbox, the USB0
  mailbox) or one per bus or port (I2C, UART), wake only the main task, and
  reclaim nothing when an application ends before the session does. Running
  several applications would need per-application grants and result
  records, and owners that serve several clients and release their resources
  when one client stops.
- **OS services beyond core 0.** Today OS service tasks created without an
  affinity run only on core 0, so an application that pins its tasks to other
  cores keeps them free of those services but cannot move the services off core
  0. A separate design covers placing services on other cores when applications
  pin cores.
