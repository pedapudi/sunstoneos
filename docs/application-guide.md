# Writing a SunstoneOS application

This guide is for a developer writing a first application for SunstoneOS on the
Orange Pi Zero 3W (Allwinner A733). It explains what an application is, how it
uses the OS's services and files, how its tasks are placed on cores, and how to
build it, run it on the bench and run it from a microSD card. The exact
behaviour of each call is in the header comments, and the interface's records
and build functions are in [the application interface](designs/app-abi.md).

## An application is code linked into the OS image

An application is C or C++ code that the build links into the OS image. There is
no loader and no separate executable: the application, the OS services and
FreeRTOS form one ELF image.

- **One application per image.** An image holds zero or one application. A GPU
  application may add trusted GPU peer tasks that share its GPU context and
  memory ([GPU peers](designs/app-abi.md#trusted-gpu-peers-share-the-applications-gpu-context)).
- **Entry points.** The application defines `void <name>_main(void)` and,
  optionally, `void <name>_init(void)`, with `-` in the name written as `_`,
  and declares them itself. The name is the one given to
  `add_sunstone_application`. Returning from `<name>_main` is a failure; the
  application ends with `ss_finish` or `ss_fail`.
- **One trust domain with the OS.** The application's tasks are ordinary
  FreeRTOS tasks at EL1 in the kernel's one translation table, as the OS's tasks
  are ([memory protection](memory-protection.md)). Nothing protects the OS from
  the application: a stray write can reach any OS state, and a fault in an
  application task is a fault of the OS.
- **Plain calls to the OS.** The application calls FreeRTOS and the `ss_*`
  functions directly. Each `ss_*` call is an ordinary function call that loads or
  stores shared memory with atomics and notifies the OS task that owns the
  device, which does the register work. There is no system-call trap.

## The application uses a service by calling it

Every service that the image links is available to the application. Nothing is
declared or granted: the application opens a device, or calls it, and the OS
starts the device then. The services are the rows of `OS_SERVICE_ROWS` in
[apps/os/os-services.h](../apps/os/os-services.h):

- **Core services start at boot**, before the application: the PMIC, thermal
  supervision, the CPU clock owner, the memory ledger, the SD card owner and the
  storage service (which mounts the volume), USB0 with its host channel and
  shell, and the watchdog supervisor. A core service that cannot start fails the
  boot.
- **Optional services start on the application's first open or call**: the
  NPU, I2S capture, RAM-copy DMA, the radio (Wi-Fi station and Bluetooth
  controller), the USB host (Type-C, port power and USB2 classes), the GPU
  queue, G2D, the video decoder and encoder, I2C, UART, header GPIO and PWM,
  the RTC, the crypto engine and SSH. Their tasks exist from boot; their
  hardware is touched only after the first open.

A device that is not present makes its open fail, or makes the call return its
"no device" value at once (`SS_USB_NO_DEVICE` for the USB classes). The OS does
not fail the boot for an absent device, and `<name>_main` never waits for one:
the application decides how long to keep asking. A device that only one user
can hold refuses a second, different open: a second `ss_npu_open` with another
configuration, or a capture open in another format, returns -1.

The video decoder, the video encoder and SSH have large dependencies and are
linked only when the application lists them in `LIBRARIES` of
`add_sunstone_application` (`sunstone-a733-os-video-decode`,
`sunstone-a733-os-video-encode`, `sunstone-a733-os-ssh`). Every other service is
in every image.

A few choices are stated by defining a constant that the image links:

- `const struct ss_wifi ss_wifi` ([sunstone_wifi.h](../include/sunstone_wifi.h)):
  `SS_WIFI_LOW_POWER` lets the station doze between beacons; without the
  definition the station stays awake (`SS_WIFI_LOW_LATENCY`).
- `const struct ss_rt_cores ss_rt_cores` ([sunstone_rt.h](../include/sunstone_rt.h)):
  the cores reserved for real-time tasks ([below](#separating-real-time-tasks-from-bulk-memory-work)).
- `const uint32_t ss_result_bytes`: the largest result `ss_finish` publishes,
  when it is more than 48 bytes.
- `ss_host_reply_limits` ([sunstone_app.h](../include/sunstone_app.h)): the
  largest reply payload of each host-channel operation the application serves.
- The Bluetooth profile declarations of
  [sunstone_ble.h](../include/sunstone_ble.h) and
  [sunstone_classic.h](../include/sunstone_classic.h).

### TCP connections

[sunstone_tcp.h](../include/sunstone_tcp.h) serves TCP connections over Wi-Fi:
listen, accept, receive, send and close. The first call starts the Wi-Fi
station, which joins the network configured on the volume. One task, not the
main task, owns the listener and its connections. A call that has nothing to
give returns 0 and arranges a task notification, so the task sleeps between
events and needs no polling interval. This task returns what it receives, one
connection at a time:

```c
static void echo(void *unused)
{
    (void)unused;
    struct ss_tcp *server = ss_tcp_listen(7, 4, 65536), *peer = NULL;
    char data[512];
    long have = 0, sent = 0;
    if (!server) ss_fail(1);
    for (;;) {
        if (!peer) {
            const int r = ss_tcp_accept(server, &peer);
            if (r < 0) ss_fail(2);
            if (!r) { (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY); continue; }
            have = sent = 0;
        }
        long r = sent < have ? ss_tcp_send(peer, data + sent, (size_t)(have - sent))
                             : ss_tcp_receive(peer, data, sizeof(data));
        if (!r) { (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY); continue; }
        if (r < 0) { ss_tcp_close(peer); peer = NULL; }
        else if (sent < have) sent += r;
        else { have = r; sent = 0; }
    }
}
```

`ss_tcp_connect(address, port, bytes)` opens a connection to an IPv4 address, for
the same receive, send and close. It returns at once and takes bytes before the
peer has accepted. An attempt that fails is a failed connection (-1), and without
a network it fails at once, so a task can do its work another way and try again
later. The caller limits how long it waits for a peer that does not answer.
`ss_net_lookup(name, timeout_us)` returns the IPv4 address that the network's DNS
server has for a name, or 0; unlike the other calls it waits for its answer.

[sunstone_udp.h](../include/sunstone_udp.h) has a UDP socket with the same
rules. It also sends to multicast groups, so an application can ask multicast DNS
for a host or a service: a question from an ordinary port is answered to that port
(RFC 6762 section 6.7). `ss_udp_open_on(port, bytes)` binds the local port the
application names, so it can receive datagrams sent to a known port; a port that is
taken makes the socket's first send or receive return -1.

[sunstone_mdns.h](../include/sunstone_mdns.h) advertises an application's service by
multicast DNS and DNS-SD under the board's network name, whether or not SSH
serves. `ss_mdns_advertise("_demo._tcp", port, txt, count)` returns at once and the
service is announced once the board has joined a network; `ss_mdns_status` says
whether the responder took it, and `ss_mdns_withdraw` says goodbye to it. A
browser for `_demo._tcp` then finds the instance named like the board, with the
port and text strings given. `ss_mdns_name` gives the name, which the board's
`/sunstone/name` file sets.

## Inputs and outputs are files on the volume

The storage service mounts one FAT32 volume before the application's main task
runs:

- **On the bench** the volume is a FAT32 image that the board runner builds in
  memory and uploads with the OS image. Each `--input NAME=PATH` of
  `tools/board.py` becomes `/input/NAME`
  ([the bench volume](board-runner.md#the-bench-volume)).
- **On a card boot** the volume is the card's FAT32 partition
  ([the card's files](boot-slots.md#the-cards-files)).

An application reads its inputs from files under `/input/` and writes its
outputs as files under `/output/`, with the calls of
[sunstone_storage.h](../include/sunstone_storage.h): it opens, reads and writes
by path, with nothing declared first. Paths are absolute.
Every call returns a negated `errno` value on failure. The board's private
settings under `/sunstone/wifi`, `/sunstone/bt` and the SSH identity are refused.

```c
#include "sunstone_app.h"

void example_main(void)
{
    static uint8_t buffer[65536];
    const int fd = ss_file_open("/input/data", SS_FILE_READ);
    if (fd < 0) ss_fail(2);
    uint64_t total = 0;
    for (long got; (got = ss_file_read(fd, total, buffer, sizeof buffer)) > 0;) {
        total += (uint64_t)got;
        ss_progress();
    }
    (void)ss_file_close(fd);
    ss_finish(&total, sizeof total);
}
```

An input too large for static memory is read into memory taken from the ledger:
`ss_file_stat` gives its size, `ss_memory_acquire` takes that many bytes, and
`ss_file_read` fills them (`input_load` in
[apps/all-services/main.c](../apps/all-services/main.c)). The C and C++ heap
also grows from the ledger, so `malloc` and `new` fail only when memory is used
up ([application memory layout](designs/application-memory-layout.md)).

The bench volume is writable. The card's volume is writable when its FAT32
partition starts after the card's boot area, as on every card the tools
prepare; the OS writes nowhere else on the card. `ss_storage_mounted` reports
which.

A directory is listed with `ss_dir_open`, `ss_dir_read` (name, size, whether it is
a directory) and `ss_dir_close`; `ss_file_mkdir`, `ss_file_remove`, `ss_file_rmdir`
and `ss_file_rename` change it. `ss_file_sync` makes what a writer has written
durable without closing it. An open writer costs memory in proportion to what the
file has buffered: its flush buffer starts at 4 KiB and reaches 16 MiB only for a
file that buffers more than a 4 MiB allocation unit, so many small files can be
open at once.

## One application has many tasks

- **The main task** runs `<name>_main`. The OS creates it with the priority,
  stack and affinity that the init hook set with `ss_main_task`, or the defaults
  below, and starts it once the volume's mount has settled
  (`application_entry_ready` in [apps/os/application.c](../apps/os/application.c)).
- **The init hook**, `<name>_init`, runs once before the scheduler starts. It
  places the main task (`ss_main_task`) and sets the supervision window
  (`ss_progress_window`); both calls are refused outside the hook. It may also
  create tasks.
- **Tasks the application creates**, from the init hook or from any running
  application task, with FreeRTOS (`xTaskCreate`, `xTaskCreateAffinitySet`,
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
  declared count, bounds the number of tasks. The caller's stack size, compiler
  stack-clash probing (4 KiB probe interval) and the unmapped guard page protect
  every task. The OS creates no worker task.

**Every task has its own `thread_local` variables.** C11 `thread_local`
(`_Thread_local`) works in every task. When the kernel
creates a task, it copies the image's thread-local template (the `.tdata` and
`.tbss` sections of the whole image) to the top of the task's stack and points
the task's `TPIDR_EL0` at it, as the AArch64 TLS ABI lays it out. A task's stack
must therefore hold its own frames plus the image's thread-local size, rounded
up to the larger of 16 and the template's alignment, plus 16. An image with no
`thread_local` variable spends none.

Several OS facilities belong to the main task alone:

- **Supervision.** Only the main task's `ss_progress` calls count. The main
  task must call `ss_progress` within the supervision window (1 s unless the
  init hook calls `ss_progress_window`), even while workers do the computation.
- **Deadline waits.** Every OS wait with a deadline uses a deadline-owner slot
  ([runtime/deadline.c](../runtime/deadline.c)). The image has one slot for the
  main task and one for each GPU peer (`OS_DEADLINE_OWNERS` in
  [apps/os/os-services.h](../apps/os/os-services.h)), and
  `checks/deadline-owners.py` proves from the linked image that no other
  application task can register one. Other tasks therefore must not call
  `ss_wait_until`, `ss_usb_wait`, `ss_serial_wait`, `ss_i2c_wait`,
  `ss_pin_wait` or `ss_rtc_wait`; from another task these fail
  with details `0x757` to `0x75a`. Worker tasks wait on FreeRTOS primitives
  (task notifications, queues, event groups), and the main task relays device
  events to them.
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
0, the GPU interrupt among them. The network runs inside the radio owner on core
0 ([network-task.md](network-task.md)). The NPU interrupt is routed to core 1,
which is also the core where the NPU queue's producer task must run.

**The init hook places the main task.** `ss_main_task(priority, stack_bytes,
affinity)` takes a core mask from `SS_CORE(n)`, `SS_CORES_A55` or `SS_CORES_A76`.
Without the call the main task has priority 1, below every OS task, a 64 KiB
guarded stack and the A55 cores other than core 0 (`A733_SMP_APPLICATION_MASK`).

- **One core in the affinity** fixes the main core. `ss_main_core()` returns
  it, and `ss_worker_cores()` returns every other core the application may use:
  the other Cortex-A55 cores, and from a Cortex-A76 main core every other core
  (`os_worker_cores` in [apps/os/application.c](../apps/os/application.c)).
- **Several cores** let the main task run on any of them. `ss_main_core()`
  returns `SS_MAIN_CORE_ANY` and `ss_worker_cores()` returns 0.
- **The NPU queue** needs its producer on the core `ss_npu_core()` names. A main
  task on the A55 cores runs there; one on an A76 core creates its producer task
  on that core in its init hook.
- **A76 cores.** A main task or an init-hook task on a Cortex-A76 core needs the
  A76 boot operating point, which the thermal service checks before the
  scheduler starts; a failed check refuses the application's start.

A value the OS refuses in the hook returns -1 and refuses the application's
start. `ss_main_task` refuses a priority of 0 or of `configMAX_PRIORITIES` (8)
or more.

**Priorities.** Every task of the application runs at the priority it is given,
from 0 to 7, at, between or above the OS's own levels: 2 for the network client
and the console, 3 for compute services (SSH, MicroPython, video, the NPU
client), 4 for the device owners (USB, storage, radio, I2C, GPU and the
others), 5 for audio DMA, 6 for the board watchdog and 7 for the stop's core
terminals. Larger numbers preempt smaller ones on a core, and tasks of one level
share the core in 1 ms slices. The OS lowers no application task, so ranking
above the OS is the application's responsibility, as for a real-time thread on
any RTOS. A task that computes without blocking delays every OS task below it on
its core: at 4 or above the device owners placed there (the elastic A55 cores 1
to 5 carry the radio and USB2 owners, video, SSH and MicroPython), on core 0 at
3 or above the console that receives a `reboot`, and at 6 or 7 the watchdog and
the stop. An OS call that waits for the owner serving it, made from a task above
that owner, does not wait behind middle-priority work: the owner serves it at the
caller's priority. A call that posts and returns lends nothing, so polling one
from a high priority keeps the owner off the core until the task blocks
([scheduler-realtime.md](designs/scheduler-realtime.md#priorities)).

**Affinity of other tasks.** `ss_task_create_static_affinity_set` takes a
FreeRTOS core mask and passes it through: the worker cores guide the
application, and the OS does not enforce them. A task created without an
affinity runs on the A55 cores other than core 0. Pinning a task keeps it on
that core; it does not keep core 0's services off core 0.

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
service core and cannot be declared, dedicated OS cores are excluded, and at
least one Cortex-A55 application core must remain outside `mask`. The optional
`working_set_bytes` field adds L3-resident real-time application data beyond the
OS wake working set; 0 reserves capacity for the wake working set alone.

When `ss_rt_cores` has a nonzero `mask`, the OS:

1. **Reserves private DSU L3 way groups at EL3 boot.** Core 0 and the declared
   real-time cores receive DSU scheme ID 1, and all other cores keep scheme ID 0
   ([A declared real-time core set keeps a private L3 way group](designs/scheduler-realtime.md#a-declared-real-time-core-set-keeps-a-private-l3-way-group)).
   The number of 256 KiB four-way groups is derived from the measured wake-path
   cache-line footprint plus `working_set_bytes` (1 to 3 groups; `0x1E`, `0x3C`,
   or `0x78` in `CLUSTERPARTCR_EL1`). Images that do not define `ss_rt_cores`
   leave the DSU L3 unpartitioned.
2. **Keeps bulk work, default tasks and background drivers off the declared
   cores.** Applications query `ss_bulk_core_mask()` to pin bulk memory workers
   onto the other cores, and pin each real-time task to a single declared core
   with `ss_task_create_static_affinity_set`.
3. **Publishes the partition and measured latency bounds** in the
   system-information registry (`rt/partition`,
   `rt/class/{quiet-a55,quiet-a76,streaming-a55,streaming-a76,service}`,
   [include/sunstone_obs.h](../include/sunstone_obs.h)).

```c
const struct ss_rt_cores ss_rt_cores = {
    .mask = SS_CORE(1) | SS_CORE(6),
};

void my_app_init(void)
{
    /* The main task on a quiet A76 core, away from core 0 and bulk traffic. */
    ss_main_task(3, 8192, SS_CORE(6));
    /* A periodic control loop on a quiet A55 core. */
    ss_task_create_static_affinity_set(control_task, "control", 1024, NULL, 6,
                                       control_stack, &control_tcb, SS_CORE(1));
    /* Bulk memory workers on the cores the OS reports as not real-time. */
    ss_task_create_static_affinity_set(stream_task, "bulk-stream", 1024, NULL, 1,
                                       stream_stack, &stream_tcb, ss_bulk_core_mask());
}
```

Measured busy-phase ready-to-running wake latency per core class at the top
operating points (CPU-L 1794 MHz, CPU-B 2002 MHz, DSU 1274 MHz, 128 busy wakes
per core; reported at run time under `rt/class/*`,
[wake-path cache footprint](designs/scheduler-partitioned.md#wake-path-cache-footprint-and-core-class-placement)):

| Core class | Cores when cores 1, 6 and 7 are declared | Mean / max busy wake, largest of three runs |
| --- | --- | ---: |
| Quiet Cortex-A55 | Declared A55 cores; no bulk work | 4.9 / 7.2 µs |
| Quiet Cortex-A76 | Declared A76 cores; no bulk work | 3.8 / 6.4 µs |
| Streaming Cortex-A55 | `ss_bulk_core_mask()` cores running 1 MiB memory streams | 19.4 / 24.5 µs |
| Service (core 0) | OS services and shared peripheral interrupts | 10.3 / 20.6 µs |

Without a declaration any core may share its time with bulk work; with streams
on every core the A55 cores measured 30.0 / 37.0 µs and core 0 137 / 244.8 µs.
The reserved L3 way group costs the bulk cores about 4 percent of stream
throughput ([board measurement](designs/scheduler-realtime.md#board-measurement)).

## The application ends with ss_finish

- **`ss_finish(result, bytes)`** waits for the GPU peers, retires the GPU, USB,
  storage and NPU work the application started, unmounts the volume, copies the
  result into the OS result record and suspends the main task. The record holds
  48 bytes, or `ss_result_bytes` when the application defines it. The OS keeps
  running and keeps the record readable over USB0 (operation `0x80`,
  `read_result` in [apps/os/host.py](../apps/os/host.py)). The application
  decodes its own result on the host with `apps/<name>/host.py`.
- **`ss_fail(detail)`** and `ss_fail_value(detail, value)` record the first
  failure, with the caller's address, in the result record and in the RTC
  breadcrumbs ([watchdog record](watchdog.md)).
- **A stop of the OS** (`reboot`, `reboot usb` or `halt` from the shell or the
  host) suspends every application task wherever it stands, also inside an OS
  call, as its first step; the OS's services then retire what the application
  left open (the storage service closes its open files, flushing what their
  buffers hold, and unmounts the volume clean). No call reports the stop to the
  application, and it need not finish: the result is whatever `ss_finish`
  published before, and an `ss_fail` after the stop began only suspends its
  task.
- **No run time.** Nothing in the image bounds how long the application runs:
  it has no finish time, and a wait with no deadline of its own waits until it
  completes or a stop suspends it. The host decides how long a run may take: the
  board runner sends `reboot usb` to a run whose result is not ready when its
  limit passes (`tools/board.py --run-seconds`, default 180 s,
  [the runner](board-runner.md)).

An application that runs until the board stops calls `ss_progress` within its
window and needs no stop handling: the stop suspends it. One that has a
result to keep publishes it with `ss_finish` before then.

## The kit is FreeRTOS plus the ss_* calls

Applications include FreeRTOS and the SunstoneOS headers. The header comments
define each call.

| Class | Calls | Header |
| --- | --- | --- |
| Life cycle and supervision | `ss_progress`, `ss_finish`, `ss_fail`, `ss_fail_value` | [sunstone_app.h](../include/sunstone_app.h) |
| Tasks, placement, time and CPU | `ss_main_task`, `ss_progress_window`, `ss_task_create_static_affinity_set`, `ss_main_core`, `ss_worker_cores`, `ss_npu_core`, `ss_wait_until`, `ss_counter_ticks`, `ss_cpu_topology*`, `ss_work_split*`, `ss_cpu_observations`, `ss_clock_ready`, `ss_clock_info`, `ss_heap_peak` | [sunstone_app.h](../include/sunstone_app.h) |
| Memory | `ss_memory_acquire`, `ss_memory_release`, `ss_pool_usage` (the OS-wide pools' in-use counts, for a leak check) | [sunstone_app.h](../include/sunstone_app.h) |
| Files on the volume | `ss_storage_mounted`, `ss_file_open`, `ss_file_read`, `ss_file_write`, `ss_file_close`, `ss_file_stat`, `ss_file_mkdir`, `ss_file_remove`, `ss_file_rename`; POSIX-like calls and newlib `fopen` in [sunstone_fs.h](../include/sunstone_fs.h) | [sunstone_storage.h](../include/sunstone_storage.h), [SD card](sd-card.md) |
| Thermal | `ss_throttled`, `ss_thermal_status`, `ss_activity_begin`, `ss_activity_end` | [sunstone_app.h](../include/sunstone_app.h) |
| System information and logs | `ss_obs_*`, `ss_app_obs_register`, `ss_obs_publish`, `ss_obs_retire`; `ss_log_batch`, `ss_log_next` | [sunstone_obs.h](../include/sunstone_obs.h), [sunstone_log.h](../include/sunstone_log.h) |
| Host channel over USB0 | `ss_host_recv`, `ss_host_send` | [sunstone_app.h](../include/sunstone_app.h) |
| USB host classes | `ss_storage_read`, `ss_key_report`, `ss_input_open`, `ss_input_event`, `ss_usb_wait`, `ss_usb_serial_*`, `ss_usb_camera_*` | [sunstone_app.h](../include/sunstone_app.h) |
| Audio capture | `ss_capture_open`, `ss_capture`, `ss_capture_replay_open` | [sunstone_app.h](../include/sunstone_app.h) |
| NPU | `ss_npu_open`, `ss_npu_model_*`, `ss_npu_run`, `ss_npu_register_graph`, `ss_npu_close`; the queue `ss_npu_queue_*` | [sunstone_app.h](../include/sunstone_app.h), [sunstone_npu_queue.h](../include/sunstone_npu_queue.h) |
| GPU compute | `gpu_queue_*` | [gpu_queue.h](../include/gpu_queue.h) |
| G2D | `ss_g2d_*` | [sunstone_g2d.h](../include/sunstone_g2d.h) |
| Video decoder and encoder | `ss_video_decode_*`, `ss_video_encode_*` | [sunstone_video_decode.h](../include/sunstone_video_decode.h), [sunstone_video_encode.h](../include/sunstone_video_encode.h) |
| RAM-copy DMA | `ss_dma_*` | [sunstone_dma.h](../include/sunstone_dma.h) |
| I2C, UART, RTC | `ss_i2c_*`, `ss_serial_*`, `ss_rtc_*` | [sunstone_i2c.h](../include/sunstone_i2c.h), [sunstone_serial.h](../include/sunstone_serial.h), [sunstone_rtc.h](../include/sunstone_rtc.h) |
| Header GPIO and PWM | `ss_gpio_*`, `ss_pwm_*`, `ss_pin_wait` | [sunstone_gpio.h](../include/sunstone_gpio.h), [sunstone_pwm.h](../include/sunstone_pwm.h) |
| Radio and Bluetooth | `ss_radio_status`, `ss_bluetooth_status`; the LE and Classic calls | [sunstone_app.h](../include/sunstone_app.h), [sunstone_ble.h](../include/sunstone_ble.h), [sunstone_classic.h](../include/sunstone_classic.h) |

The USB class calls return 1 for a result, 0 while pending, -1 on refusal or
disconnect, `SS_USB_NO_DEVICE` while no device of the class is attached, and
`SS_USB_HOST_FAILED` once the USB host has failed, when no device will attach; the
other headers state their own return values. A class's wait call
(`ss_usb_wait`, `ss_serial_wait` and so on) runs only in the main task. A device-owner call such as the G2D's, the deinterlacer's or the ADC's returns when it is done and may be made from any task.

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

## Building and running an application

Every command runs from the repository root. Build directories go under
`~/.cache/sunstoneos/build/`.

### An in-tree application

The worked example is [apps/hello-compute](../apps/hello-compute/main.c), which
returns the Adler-32 checksum of the file `/input/data` and reports progress
after each read. It makes no placement call, so its main task runs at priority 1
with a 64 KiB guarded stack on the Cortex-A55 cores other than core 0. An in-tree
application is registered in [cmake/a733-os.cmake](../cmake/a733-os.cmake):

```cmake
add_sunstone_application(hello-compute
  SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/hello-compute/main.c")
add_sunstone_image(sunstone-a733-os-hello APPLICATION hello-compute)
```

To add an application, add an `elseif(SUNSTONE_APPLICATION STREQUAL "<name>")`
branch with the same two calls and its sources, then configure and build:

```sh
build=~/.cache/sunstoneos/build/my-work/hello
python3 tools/configure.py . "$build" -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=hello-compute
PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build "$build" --target sunstone-a733-os-hello -j8
```

`tools/configure.py` supplies every pinned dependency path and refuses with the
fetch command when one is missing. The build ends with the image link check,
which prints `PASS OS image link: hello-compute ...`. To
run hello-compute's main task on a Cortex-A76 core, configure with
`-DSUNSTONE_HELLO_CLUSTER=a76`, which compiles an init hook that calls
`ss_main_task(2, 16384, SS_CORE(6))`.

### An external application

An application in another repository supplies `sunstoneos/cmake/register.cmake`,
which sets `SUNSTONE_APPLICATION_<name>_ROOT` to its port directory, and
`<root>/cmake/application.cmake`, which calls `add_sunstone_application`. The
OS then builds the target `sunstone-a733-os` with that application
([external checkouts](designs/app-abi.md#external-checkouts-supply-their-build-hooks-and-checks)).
Pass the checkout in `SUNSTONE_EXTERNAL_APPLICATIONS`, or through a selector
such as `MIMUS_DIR`, which [apps/mimus/source.json](../apps/mimus/source.json)
defines:

```sh
build=~/.cache/sunstoneos/build/my-work/mimus
python3 tools/configure.py . "$build" -DSUNSTONE_A733_OS=ON \
    -DMIMUS_DIR="$HOME/git/mimus-worktrees/<checkout>" -DSUNSTONE_APPLICATION=mimus
PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build "$build" --target sunstone-a733-os -j8
```

### Running on the bench

Bench runs go through the board queue in [tools/board.py](../tools/board.py);
[the board runner](board-runner.md) describes admission, uploads and recovery.
The runner uploads the image and a FAT32 volume that holds the inputs, writes
the contract that names the volume, and starts the image
([launch an OS image on the bench](board-runner.md#launch-an-os-image-on-the-bench)).

```sh
board="$HOME/.cache/sunstoneos/venv/bin/python3 -B tools/board.py"
# Host-only admission against captured board state; no USB access.
$board check "$build/sunstone-a733-os-hello.elf" --kind cpu-return --state CAPTURE.json \
    --evidence OUT --input data=input.bin
# Queue a run and wait for its result.
$board submit "$build/sunstone-a733-os-hello.elf" --kind cpu-return --port any --worker NAME \
    --input data=input.bin --hypothesis TEXT --reference PATH#ANCHOR --wait
```

- `--input NAME=PATH` puts the file at `/input/NAME`; `--input PATH` uses the
  file's own name. hello-compute reads `/input/data`.
- `--run-seconds S` is how long the runner waits before it reclaims the board
  with `reboot usb` (60 s by default). A hang is bounded by the four-second
  WDT0 that the OS restarts while it runs.
- `--volume-mib N` sizes the volume when the application writes more than the
  32 MiB the runner leaves free for outputs.
- `--wifi NAME` places a stored Wi-Fi credential at `/sunstone/wifi/network`
  without writing it to disk; the name stays in the option ([Wi-Fi credential](board-runner.md#deliver-a-wi-fi-credential)).
- `check` needs `--state` with board words captured on a live board. `submit`
  needs `--hypothesis` and `--reference`, and `--wait` prints the outcome, the
  first failure and the decoded result. The runner decodes the result with
  `apps/<name>/host.py`, or the module given with `--decoder`.

### Running from the card

A card boots the image in its newest valid boot slot, and the image reads its
inputs, configuration and radio firmware as files from the card's FAT32
partition:

1. **The slot.** `tools/card-boot.py --image ELF --link-check ... --stage2 ...`
   plans the boot bundle for one card: the flat image, the stage-2 loader and a
   slot plan whose header names the image's build ID
   ([install, update and rollback](boot-slots.md#install-update-and-rollback)).
   Writing it to a card in a board is a storage run through the board runner,
   with a backup first and coordinator approval ([card boot](designs/card-boot.md)).
2. **The files.** `apps/os/card.py files TARGET --firmware-for ELF
   --radio-profile PROFILE --file input/NAME=FILE ...` writes the radio firmware
   and profile under `/sunstone/firmware/` and each input under `/input/`, into
   a mounted partition directory or a card image. `tools/sunstone.py card init`
   writes the Wi-Fi credentials, SSH keys and board name.
3. **The boot.** On power-up stage 2 loads the slot and writes the contract with
   `boot_source` 1. The OS mounts the partition, starts the application, and
   serves USB0, so the host reaches its shell and its result record.

## Common failure details

`ss_fail` details from the application path in
[apps/os/application.c](../apps/os/application.c):

| Detail | Cause |
| --- | --- |
| `0x750` | The board failed before `<name>_main` started. |
| `0x755` | `<name>_main` returned. |
| `0x756` | `ss_finish` from a task other than the main task, a second time, or with more bytes than the result record holds. |
| `0x757` | An OS wait failed: `ss_wait_until` or `ss_usb_wait` from a task without a deadline slot. |
| `0x758` to `0x75a` | A class wait (`ss_i2c_wait`, `ss_serial_wait`, `ss_rtc_wait`, `ss_pin_wait`) from a task without a deadline slot. |

Device calls state their own failure values in their headers.

## Limits today

- **One application per image**, with its GPU peers.
- **Files are FAT32, append-only.** A file opened for writing accepts writes
  only at its end; `SS_FILE_TRUNCATE` replaces it
  ([sunstone_storage.h](../include/sunstone_storage.h), [sd-card.md](sd-card.md)).
- **Outputs on the bench stay on the board.** The runner does not read files
  under `/output/` back from the bench volume; a result reaches the host
  through the result record.
- **No stable ABI version for the calls.** An application compiles with the OS
  image and must be rebuilt with each OS change.
- **Applications are trusted.** The application and the OS are one trust
  domain ([memory protection](memory-protection.md)).
- **One client per device.** The OS assumes one application. The services on the
  shared device owner queue the calls of any task; DMA, the NPU mailbox and the
  USB0 mailbox hold one request slot and wake only the main task. Several
  applications at once would need owners that release one client's resources when
  that client stops.
