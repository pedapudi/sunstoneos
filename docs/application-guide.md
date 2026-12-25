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
- **Plain calls to the OS.** The application calls FreeRTOS and `ss_*` directly.
  Device calls can submit work to an owner task or exchange data through a queue.
  Consult the header for which calls wait and which return while work is pending.

## The application uses a service by calling it

The image links a fixed set of core and optional services. The core starts
storage, thermal and board supervision during boot. The main task waits for the
volume startup pass to settle. Check `ss_storage_mounted` before relying on files
when the volume might be absent. USB0 serves the shell and host channel when the
launch permits it. The optional services prepare their software state at boot
and start device work on demand. The service rows and the board's USB host entry
define this split. [Service rows](../apps/os/os-services.h)

An optional service can refuse an open because the device is absent, the owner
failed or the requested configuration conflicts with an existing open. The USB
host classes also distinguish an unattached device from a host failure. Apply
the timeout and retry policy for the workload using the return values in the
service's header.

The image links video decode, video encode and SSH when the application lists
`sunstone-a733-os-video-decode`, `sunstone-a733-os-video-encode` or
`sunstone-a733-os-ssh` in `LIBRARIES` of `add_sunstone_application`. A
measurement build can select additional internal services.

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
station, which joins the network configured on the volume. Give each listener
and connection one owning task. A call that has nothing to give returns 0 and
arranges a task notification on index 0. Use a worker for the blocking FreeRTOS
wait in this example so the main task can continue to report progress. This task returns what it receives, one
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
        if (r < 0) {
            ss_tcp_close(peer);
            peer = NULL;
        } else if (sent < have) {
            sent += r;
        } else {
            have = r;
            sent = 0;
        }
    }
}
```

The echo server closes on any negative result. If a reply ends with the
peer’s FIN, accept it only when `ss_tcp_receive` returns `SS_TCP_EOF`.
A return of `-1` means failure, even if some bytes arrived.

`ss_tcp_connect(address, port, bytes)` opens a connection to an IPv4 address, for
the same receive, send and close. It returns at once and takes bytes before the
peer has accepted. An attempt that fails is a failed connection (-1), and without
a network it fails at once, so a task can do its work another way and try again
later. The caller limits how long it waits for a peer that does not answer.

When the peer needs end-of-stream before it can reply, queue the entire
request and call `ss_tcp_shutdown_write(peer)`. Retry on notification if it
returns 0. Once it returns 1, receive the reply and call `ss_tcp_close`.
A half-closed connection can still receive data. Further sends fail.

Use `ss_tcp_peer(peer, &address, &port, &local_port)` to identify an accepted
or outgoing connection. A return of 1 supplies host-order values. An outgoing
destination can be known before the handshake finishes. A return of 0 means
the socket is opening. Listeners and failed sockets return −1.

`ss_net_lookup(name, timeout_us)` returns the IPv4 address that the network's DNS
server has for a name, or 0; unlike the other calls it waits for its answer.

A UDP socket also belongs to one worker task. A receive that returns 0
arranges a wake when a datagram arrives. A send that returns 0 arranges a wake
when the socket finishes opening, the transmit ring has room for the entire
record, or the socket fails. Applications can set their own deadline for
retrying a blocked send. Each payload can be at most 65,507 bytes, and its
record needs eight more bytes in the transmit ring. UDP can send to multicast
addresses and receive replies on its local port. `ss_udp_open_on(port, bytes)`
binds a chosen port. With `ss_udp_open(bytes)` the OS picks a port.
Call `ss_udp_local_port` before advertising it. A positive value is the
bound port, 0 means the open is pending and −1 indicates failure. After
link loss close the failed socket and reopen it when the network returns.
[UDP API](../include/sunstone_udp.h)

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
    for (;;) {
        const long got = ss_file_read(fd, total, buffer, sizeof buffer);
        if (got < 0) ss_fail(3);
        if (got == 0) break;
        total += (uint64_t)got;
        ss_progress();
    }
    if (ss_file_close(fd) < 0) ss_fail(4);
    ss_finish(&total, sizeof total);
}
```

Before recording, call `ss_storage_space(&space)` with a `struct ss_volume_space`.
On success, `capacity_bytes` gives data capacity and `cluster_bytes` gives the
allocation unit. Check `available_known` before using `available_bytes`.
The estimate allows for buffered writes and reservations. FAT32 can report
a stale free count, so always check writes. The [console](designs/system-information.md)
shows the same information with `df`.

For an input that needs a contiguous buffer, open it and call
`ss_file_fstat(fd, &size, NULL)` to reuse the descriptor’s lookup. Acquire
writable memory with `ss_memory_acquire` and read in chunks. A file can
change between calls, so check how many bytes each read delivered.

The C and C++ heap also grows from the ledger in images with newlib.
Available extents, mapping resources and device
address limits can constrain allocation. [Multi-service example](../apps/all-services/main.c)

Allocate working memory before starting a control loop or accepting frames.
`ss_memory_acquire` zeroes and prepares the extent on the calling task's core.
CPU buffers take whole 4 KiB pages. GPU buffers take whole 2 MiB blocks for the
queue's mappings. Use `SS_MEMORY_CPU_ONLY` for buffers whose contents stay with
the CPUs. For GPU output, a cached mapping is read-only to the CPU. Non-cacheable
memory can be writable from both sides, with job completion still governing
when the CPU may read the output. Close the GPU context before releasing its
leased extents. After release the pointer is invalid to the application, even
when the kernel identity mapping remains. [Memory implementation](../apps/os/large.c)

The bench volume is writable. The card's volume is writable when its FAT32
partition starts after the card's boot area, as on every card the tools
prepare; the OS writes nowhere else on the card. `ss_storage_mounted` reports
which.

List a directory with `ss_dir_open`, `ss_dir_read` and `ss_dir_close`.
Allow 256 bytes for each name. A short buffer skips the entry and returns
`-ENAMETOOLONG`. Close every listing before removing the directory, even
after reaching its end. An open writer also reserves its filename and
parent directory. Use `ss_file_sync` to publish its data before closing it.

The flush buffer starts at 4 KiB per writer. It reaches 16 MiB only for a file
that buffers more than a 4 MiB allocation unit, so many small files can be
open at once.

## One application has many tasks

- **The main task** runs `<name>_main`. The OS creates it with the priority,
  stack and affinity that the init hook set with `ss_main_task`, or the defaults
  below, and starts it once the volume's mount has settled
  (`application_entry_ready` in [apps/os/application.c](../apps/os/application.c)).
- **The init hook**, `<name>_init`, runs once before the scheduler starts. It
  places the main task with `ss_main_task`, sets the supervision window with
  `ss_progress_window` and can create tasks. Start file and device work in
  a scheduled task. Workers created by the hook may run before the main task
  enters `<name>_main`. Use an application notification, event or queue when
  a worker needs state initialized by the main task.
- **Tasks the application creates** use the FreeRTOS creation functions or
  `ss_task_create_static_affinity_set`. The scheduler tags them as application
  tasks when the init hook or an application task creates them.
  The tag sets default affinity and lets the OS stop the tasks together.
  Let workers return from OS waits before deleting them. A pending wait
  keeps its registration on the worker’s stack.
  Dynamic task creation allocates the TCB and a stack above an unmapped guard
  page. An application that supplies a static stack owns its backing and must
  size it for its own frames and thread-local data. Application code creates
  its ordinary workers. GPU peer declarations are an exception. [Task tagging](../include/os_space.h)

**Every task has its own `thread_local` variables.** C11 `thread_local`
(`_Thread_local`) works in every task. When the kernel
creates a task, it copies the image's thread-local template (the `.tdata` and
`.tbss` sections of the whole image) to the top of the task's stack and points
the task's `TPIDR_EL0` at it, as the AArch64 TLS ABI lays it out. A task's stack
must therefore hold its own frames plus the image's thread-local size, rounded
up to the larger of 16 and the template's alignment, plus 16. An image with no
`thread_local` variable spends none.

- **Supervision.** The registered main task calls `ss_progress` within its
  window, 1 s by default. OS waits that certify an expected completion or
  deadline can cover a blocked main task. A FreeRTOS wait does not certify
  progress. Keep the main task reporting while workers compute or block on
  devices.
- **Deadline waits.** `ss_wait_until` uses an absolute timestamp in microseconds
  from `ss_counter_ticks()/24`. A worker on a core with a local deadline timer
  can use it. A worker without a local timer or registered slot uses a timeout
  rounded up past the deadline to a kernel tick. A device hint can return the
  wait early. Use the clock or the device's readiness predicate to decide when
  to continue. For periodic work, use `ss_sleep_until` with a finite deadline
  in the same units. It waits through device hints and returns 1 at or after
  the deadline. Handle a return of 0 as a failed sleep.
- **Wait on USB, UART and GPIO together.** Include [sunstone_wait.h](../include/sunstone_wait.h).
  Rebuild callers against the larger `struct ss_wait_set`. Take
  `ss_wait_snapshot(SS_WAIT_USB | SS_WAIT_SERIAL | SS_WAIT_GPIO)` once
  before checking the devices. For [CAN](can.md), USB covers gs_usb and
  SLCAN. A wired MCP2515 interrupt uses GPIO. Drain reads, check any pending
  write result and call `ss_mcp2515_wait(0)` to detect an already active
  interrupt. Wait only if it returns zero and the other devices are idle.
  Pass the snapshot and an absolute deadline to `ss_wait_set_until`.
  Recheck the devices after a wake or timeout. USB removal also wakes the
  task. Each call unregisters before it returns.
- **Device completions.** Main and workers can wait for USB changes with
  `ss_usb_wait_since`. The first task to open RAM copies owns both pages
  through retirement. Pass source offset, destination offset and length in
  bytes to `ss_dma_submit`. After a pending call, use `ss_dma_wait_until`
  and retry with the same arguments. A timeout leaves both pages with DMA.
  TCP and NPU queues wake their owning tasks. To wait for UART traffic,
  read `ss_serial_events()`, check your port and pass the saved count to
  `ss_serial_wait`. GPIO uses the same sequence with `ss_pin_events` and
  `ss_pin_wait`. A change on any port wakes all subscribers of that class.
  Workers can also call `ss_rtc_wait` after another task arms the alarm.
  Check `ss_rtc_alarm` after waking and collect the result before rearming.
- **Bluetooth events.** Use one reader for the lifetime of the LE queue.
  Call `ss_ble_event_wait_until` with an absolute deadline, then
  `ss_ble_event` to copy the event. Classic uses `ss_classic_event_wait_until`
  followed by a borrow and release. Let workers leave their waits before
  deleting them.
  [Notification indices and recipients](notifications.md)
- **The end.** Only the main task may call `ss_finish`. Any application task
  may call `ss_fail`.

## Tasks run on the cores the application selects

**Tasks can migrate between cores.** Each task runs on one core at a time. A
single affinity bit pins it to that core. An idle core can take a ready task
from another core's queue if the task's affinity mask allows it. For parallel
execution, create several workers and give them independent work. They can
share the same mask. The scheduler need not spread them evenly.

The default main task has priority 1 and a 64 KiB guarded stack. Both the
main task and workers created with `xTaskCreate` or `xTaskCreateStatic` use
the application's Cortex-A55 mask, normally cores 1–5. This mask excludes
service cores, dedicated OS cores and declared real-time cores. A worker gets
this default even when its creator is pinned.
[Default placement](../include/os_space.h) ·
[QEMU main and child masks](../checks/qemu-os/rt-cores-main.c)

Combine bits to choose a pool. This init hook lets the main task run on
core 2 or 3. Two workers share the A76 pair. Each worker needs its own
stack and task control block. Here `worker` takes jobs from a shared queue.

```c
static StackType_t stacks[2][1024];
static StaticTask_t tasks[2];
SS_LINKED_TASKS(workers, tasks);

void my_app_init(void)
{
    if (ss_main_task(2, 8192, SS_CORE(2) | SS_CORE(3)) != 0) return;
    for (unsigned i = 0; i < 2; ++i)
        if (!ss_task_create_static_affinity_set(worker, "worker", 1024, NULL,
                2, stacks[i], &tasks[i], SS_CORES_A76)) ss_fail(1);
}
```

Include [sunstone_task_capacity.h](../include/sunstone_task_capacity.h)
for `SS_LINKED_TASKS`. Cores 0–5 are Cortex-A55 and 6–7 are Cortex-A76.
An explicit mask can include A76 cores even when the worker is created
after startup. [Boot](../apps/os/thermal.c) checks the CPU clock tree
regardless of application placement.

**Core 0 is the default service core.** It carries PMIC, USB0, the
supervisor and most shared interrupt routes. The standard A733 build places
movable owners including radio, USB host, video, SSH and MicroPython on the
elastic Cortex-A55 pool. That pool excludes declared real-time cores and
excludes core 1 while the NPU queue reserves it. The network client task runs
on the effective A55 application mask. The NPU queue producer runs on the
NPU interrupt's core 1. [Service placement](designs/service-placement.md)

**Admission.** Both placement calls above require a nonempty mask of cores
0–7. A mask cannot mix declared real-time cores with other cores.
`ss_main_task` accepts priorities 1 through `configMAX_PRIORITIES - 1`
(normally 7). If this call fails in the hook, startup stops. Worker creation
returns a null handle on failure. Use `ss_bulk_core_mask()` for bulk memory
work.

**Placement queries.** In the example, `ss_main_core()` returns
`SS_MAIN_CORE_ANY`. Without real-time reservations or GPU peers,
`ss_worker_cores()` suggests cores 0, 1, 4 and 5. The hint includes A55
cores outside the main task's affinity. If the main task can run on an
A76, the hint also includes A76 cores outside that affinity. It excludes
declared real-time cores and removes GPU peer cores as peers are assigned
after init. With the default affinity on cores 1–5, the hint contains
only core 0, which also serves system interrupts. Use `ss_bulk_core_mask()`
to place bulk work. GPU peers can use free A76 cores outside the hint.
[Placement implementation](../apps/os/os.h)

**NPU queue.** Pin the producer to `SS_CORE(ss_npu_core())` after checking
that `ss_npu_core()` differs from `SS_NPU_CORE_NONE`. The queue checks the
producer's identity and current core on each operation. Other workers can
still migrate. [Queue checks](../runtime/npu_app_queue.c)

**Work distribution.** The scheduler does not weight tasks by CPU speed. With
`SUNSTONE_A733_CPU_TOPOLOGY=ON`, `ss_work_split_max()` computes per-core
ranges using measured maximum integer throughput. The application assigns
those ranges. [Capacity and calibration limits](status/cpu-topology.md)

**Priorities.** Higher priorities preempt lower ones on the same core.
Tasks at the same level share it in 1 ms slices. Standard builds provide
levels 0–7. On core 0 a worker that never blocks can starve the console
above priority 2 and the watchdog above priority 6.
When an application task blocks on a lower-priority device owner, it lends
the owner its priority. Polling a nonblocking call gives the owner no
such boost. [Service levels and priority lending](designs/scheduler-realtime.md#priorities)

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
/* Example for the memory-streaming test without the NPU. */
const struct ss_rt_cores ss_rt_cores = {
    .mask = SS_CORE(1) | SS_CORE(6) | SS_CORE(7),
};
```

`mask` selects a subset of cores 1 to 7 using `SS_CORE(n)`. Core 0 is the
service core. Leave it, dedicated OS cores and at least one A55 application
core outside `mask`. Images using the NPU queue must also leave its
interrupt core outside the reservation. The optional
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
2. **Excludes declared cores from default application placement and the elastic
   device owner pool.** Use `ss_bulk_core_mask()` for bulk workers and pin each
   real-time task explicitly. Fixed device routes still apply.
3. **Publishes the partition and measured latency bounds** in the
   system-information registry (`rt/partition`,
   `rt/class/{quiet-a55,quiet-a76,streaming-a55,streaming-a76,service}`,
   [include/sunstone_obs.h](../include/sunstone_obs.h)).

```c
const struct ss_rt_cores ss_rt_cores = {
    .mask = SS_CORE(4) | SS_CORE(6),
};

void my_app_init(void)
{
    /* The main task on a quiet A76 core, away from core 0 and bulk traffic. */
    ss_main_task(3, 8192, SS_CORE(6));
    /* A periodic control loop on a quiet A55 core. */
    ss_task_create_static_affinity_set(control_task, "control", 1024, NULL, 6,
                                       control_stack, &control_tcb, SS_CORE(4));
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
The reserved L3 way group cost the bulk cores about 4 percent of stream
throughput in that test. Use these finite-run figures to choose an initial
placement, then measure worst wakes and deadline misses with the application's
actual sensor traffic, inference jobs and console load. [Board measurements](designs/scheduler-realtime.md#board-measurement)

In a [matched CPU7 comparison](status/latency.md#cpu7-met-the-wake-target-with-a-register-workload-on-the-same-core),
a 1 kHz reader shared its core with a lower-priority task. Wake p99.99 was
17.875 µs with a 4 MiB memory stream and 5.292 µs with register arithmetic.
Four other cores streamed in both runs. To separate bulk work without
reserving L3 ways, exclude the reader’s core from the bulk workers’ affinity
masks. They can still migrate across the remaining eligible cores.

## The application ends with ss_finish

- **`ss_finish(result, bytes)`** waits for GPU peers and retires the GPU queue,
  USB host work and NPU before publishing the result. It suspends the main
  task. Join or suspend ordinary workers and close their files before calling
  it when the result depends on their completion. The OS and volume keep
  serving until the OS stops. The result record holds 48 payload bytes by
  default, or the size given by `ss_result_bytes`, and is readable over the
  USB0 host channel. [Finish implementation](../apps/os/application.c)
- **`ss_fail(detail)` and `ss_fail_value(detail, value)`** record the first
  application failure and its caller in retained RTC breadcrumbs. The current
  A733 image stops renewing WDT0 on a board failure. The runner reads the record
  after reset to FEL. [Failure return](designs/failure-return.md)
- **OS stop** on `reboot`, `reboot usb` or `halt` starts by suspending the
  application's tasks. Tasks holding an OS lock can run until they release it.
  Service owners then drain or retire their work, including flushing pending
  storage writes and unmounting the volume. A stop gives the application no
  cleanup callback. Use service closes at normal application shutdown and
  design hardware outputs to reach a safe state if the application stops.
- **Run limit.** The image has no fixed application lifetime. The bench runner's
  `--run-seconds` controls when it requests return to FEL for an unfinished run.
  A continuously running application still has to meet its progress window.

## The kit is FreeRTOS plus the ss_* calls

Applications include FreeRTOS and the SunstoneOS headers. The header comments
define each call.

| Class | Calls | Header |
| --- | --- | --- |
| Life cycle and supervision | `ss_progress`, `ss_finish`, `ss_fail`, `ss_fail_value` | [sunstone_app.h](../include/sunstone_app.h) |
| Tasks, placement, time and CPU | `ss_main_task`, `ss_progress_window`, `ss_task_create_static_affinity_set`, `ss_main_core`, `ss_worker_cores`, `ss_npu_core`, `ss_wait_until`, `ss_sleep_until`, `ss_counter_ticks`, `ss_cpu_topology*`, `ss_work_split*`, `ss_cpu_observations`, `ss_clock_ready`, `ss_clock_info`, `ss_heap_peak` | [sunstone_app.h](../include/sunstone_app.h) |
| Memory | `ss_memory_acquire`, `ss_memory_release`, `ss_pool_usage` (the OS-wide pools' in-use counts, for a leak check) | [sunstone_app.h](../include/sunstone_app.h) |
| Files on the volume | `ss_storage_mounted`, `ss_storage_space`, `ss_file_open`, `ss_file_read`, `ss_file_write`, `ss_file_close`, `ss_file_stat`, `ss_file_fstat`, `ss_file_mkdir`, `ss_file_remove`, `ss_file_rename`; POSIX-like calls and newlib `fopen` in [sunstone_fs.h](../include/sunstone_fs.h) | [sunstone_storage.h](../include/sunstone_storage.h), [SD card](sd-card.md) |
| Thermal | `ss_throttled`, `ss_thermal_status`, `ss_activity_begin`, `ss_activity_end` | [sunstone_app.h](../include/sunstone_app.h) |
| System information and logs | `ss_obs_*`, `ss_app_obs_register`, `ss_obs_publish`, `ss_obs_retire`; `ss_log_batch`, `ss_log_next` | [sunstone_obs.h](../include/sunstone_obs.h), [sunstone_log.h](../include/sunstone_log.h) |
| Host channel over USB0 | `ss_host_recv`, `ss_host_send` | [sunstone_app.h](../include/sunstone_app.h) |
| USB host classes | `ss_usb_storage_info`, `ss_usb_storage_read`, `ss_key_report`, `ss_input_open`, `ss_input_event`, `ss_usb_wait`, `ss_usb_serial_*`, `ss_usb_camera_*` | [sunstone_app.h](../include/sunstone_app.h), [copy a borrowed frame](../include/sunstone_usb_camera.h) |
| Audio | [I2S capture and playback](i2s.md), [PCM replay](../include/sunstone_replay.h) | [Finite capture and playback](../include/sunstone_app.h), [borrowed periods](../include/sunstone_audio_stream.h) |
| USB microphone | Select an attachment with `ss_usb_mic_next`, start, borrow mono PCM with `ss_usb_mic_read`, call `ss_usb_mic_release` for each period, then stop and wait for drain | [sunstone_usb_mic.h](../include/sunstone_usb_mic.h) |
| CAN | [USB, SLCAN and SPI](can.md) | [Receive records](../include/sunstone_can.h) |
| NPU | `ss_npu_open`, `ss_npu_model_*`, `ss_npu_run`, `ss_npu_register_graph`, `ss_npu_close`; the queue `ss_npu_queue_*` | [sunstone_app.h](../include/sunstone_app.h), [sunstone_npu_queue.h](../include/sunstone_npu_queue.h) |
| GPU compute | `gpu_queue_*` | [gpu_queue.h](../include/gpu_queue.h) |
| G2D | `ss_g2d_*` | [sunstone_g2d.h](../include/sunstone_g2d.h) |
| Video decoder and encoder | `ss_video_decode_*`, `ss_video_encode_*` | [select a decoder](video-decode-os.md#decode-an-h264-or-hevc-sequence), [sunstone_video_decode.h](../include/sunstone_video_decode.h), [sunstone_video_encode.h](../include/sunstone_video_encode.h) |
| RAM-copy DMA | `ss_dma_*` | [sunstone_dma.h](../include/sunstone_dma.h) |
| I2C, UART, RTC | `ss_i2c_*`, `ss_serial_*`, `ss_rtc_*` | [sunstone_i2c.h](../include/sunstone_i2c.h), [sunstone_serial.h](../include/sunstone_serial.h), [sunstone_rtc.h](../include/sunstone_rtc.h) |
| Analog inputs | `ss_adc_open`, `ss_adc_read`, `ss_adc_read_fresh`, `ss_adc_info`, `ss_adc_close` | [sunstone_adc.h](../include/sunstone_adc.h) |
| Header GPIO and PWM | `ss_gpio_*`, `ss_pwm_*`, `ss_pin_wait` | [sunstone_gpio.h](../include/sunstone_gpio.h), [sunstone_pwm.h](../include/sunstone_pwm.h) |
| Radio and Bluetooth | `ss_radio_status`, `ss_bluetooth_status`; the LE and Classic calls | [sunstone_app.h](../include/sunstone_app.h), [sunstone_ble.h](../include/sunstone_ble.h), [sunstone_classic.h](../include/sunstone_classic.h) |

The USB class calls return 1 for a result, 0 while pending, -1 on refusal or
disconnect, `SS_USB_NO_DEVICE` while no device of the class is attached, and
`SS_USB_HOST_FAILED` once the USB host has failed. The main task can call
`ss_usb_wait` with a relative timeout. A worker or the main task can read
`ss_usb_generation()` before attempting an operation. If the operation
is pending, call `ss_usb_wait_since(generation, until_us)` with that snapshot and an
absolute deadline. A change between the attempt and the wait ends the wait
immediately. Any class can wake the task, so retry the operation with the
same deadline. A timeout leaves pending requests active.

Use `ss_adc_read` for the latest codes in a periodic control loop. Use
`ss_adc_read_fresh` when you need a conversion completed after the request
on each selected channel. A timeout closes the converter. The channels
are sampled in turn. See [analog inputs](os-device-services.md#gpadc0).

Synchronous G2D and deinterlacing calls return when the device owner has
completed the request. Check each API for buffer ownership and completion events.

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

### Robotics and inference workloads

Give a periodic control task a fixed affinity and use absolute deadlines so
that late steps do not shift later periods. Keep file I/O, socket waits and
model loading in separate tasks. Allocate rings and working buffers before
starting the loop. With a finite queue, count dropped inputs and choose whether
to skip an old sample or halt the operation when the device falls behind. A
USB HID queue reports overflow through `ss_input_dropped`, and capture buffers
and GPU/NPU submissions have their own lifetime rules. [Scheduler measurements](status/scheduler.md)

For inference, make the first run reproducible with files on the bench volume.
To simulate microphone timing, open a [PCM reader](designs/app-abi.md#replay-recorded-pcm-independently-of-i2s-capture)
with `ss_replay_open` and `paced=1`. Each `ss_replay_next` sleeps until the
window is due and returns a read-only view of the recording. Compare model
outputs with the CPU reference before using GPU or NPU queues, then time compute
and end-to-end completion separately. For image and audio pipelines, keep
buffers until the API's completion or release point and measure the combined
load. When the work is mostly copying, start with one worker and reuse
resident buffers. In the [small sweep](designs/concurrent-accel.md#sustained-progress),
one A76 stream moved more data and left both accelerators faster than five
streams. Compare end-to-end time and control deadlines with the actual model
before committing a fast core to copies.

When `gpu_queue_submit` returns `GPU_QUEUE_PARKED`, keep the unsubmitted
job separate and collect each earlier job. A passive thermal trip can leave
the context open while the NPU keeps running. Check `ss_thermal_status`
for context, respect shutdown and retry only within the job’s deadline.
The [mixed test](designs/concurrent-accel.md#passive-cooling-with-live-queues)
shows how to verify fresh output after recovery.

[Capture API](../include/sunstone_app.h) ·
[Concurrent accelerator evidence](designs/concurrent-accel.md)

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

Build the example with the OS dependencies in a dedicated build directory.

```sh
build=~/.cache/sunstoneos/build/my-work/hello
"$HOME/.cache/sunstoneos/venv/bin/python3" -B tools/configure.py . "$build" -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=hello-compute
PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build "$build" --target sunstone-a733-os-hello -j8
```

`tools/configure.py` supplies the pinned OS dependency paths and refuses with the
fetch command when one is missing. The build ends with the image link check,
which prints `PASS OS image link: hello-compute ...`. To
run hello-compute's main task on a Cortex-A76 core, configure with
`-DSUNSTONE_HELLO_CLUSTER=a76`, which compiles an init hook that calls
`ss_main_task(2, 16384, SS_CORE(6))`.

### An external application

Keep your application and its build files in its own repository. For example,
save the [file reader](#inputs-and-outputs-are-files-on-the-volume) as
`sunstoneos/main.c`. The name `example` matches the entry point
`example_main`.

Give CMake the port directory in `sunstoneos/cmake/register.cmake`.

```cmake
set(SUNSTONE_APPLICATION_example_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
```

List the sources in `sunstoneos/cmake/application.cmake`.

```cmake
add_sunstone_application(example SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c")
```

From the OS repository, pass the application checkout and select its name.

```sh
build=~/.cache/sunstoneos/build/my-work/example
"$HOME/.cache/sunstoneos/venv/bin/python3" -B tools/configure.py . "$build" -DSUNSTONE_A733_OS=ON \
    -DSUNSTONE_EXTERNAL_APPLICATIONS="$HOME/git/example" -DSUNSTONE_APPLICATION=example
PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build "$build" --target sunstone-a733-os -j8
```

An empty `SUNSTONE_APPLICATION` builds the OS without an application.
[External checkouts](designs/app-abi.md#external-checkouts-supply-their-build-hooks-and-checks)
can supply additional build targets. The [image guide](os-image.md)
explains how to override a pinned checkout and clear cached paths.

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
- `--run-seconds S` is how long the runner waits before requesting
  `reboot usb` (180 s by default). WDT0 bounds a hang when supervision can no
  longer renew it.
- `--volume-mib N` sizes the volume when the application writes more than the
  32 MiB the runner leaves free for outputs.
- `--wifi NAME` places a stored Wi-Fi credential at `/sunstone/wifi/network`
  without writing it to disk; the name stays in the option ([Wi-Fi credential](board-runner.md#deliver-a-wi-fi-credential)).
- `check` needs `--state` with board words captured on a live board. `submit`
  needs `--hypothesis` and `--reference`, and `--wait` prints the outcome, the
  first failure and the decoded result. The runner decodes the result with
  `apps/<name>/host.py`, or the module given with `--decoder`.

### Inspecting a running image

Run `tools/sunstone.py usb run "info thermal"` to read thermal state over
USB0.
This tool needs the board's port lock. Use the runner's own console path when a
queued worker holds the lock. [Host tool](../tools/sunstone.py) ·
[Board runner](board-runner.md)

For SSH in an application image, link `sunstone-a733-os-ssh` and call
`ss_ssh_serve` with the configuration and any commands the application serves.
Use the checked-in `ssh-shell` application as a starting point. The SSH service
waits for Wi-Fi and the IPv4 address; the shell and SFTP access the mounted
volume. `tools/sunstone.py ssh` starts a queued returning login, and
`tools/sunstone.py boards` lists advertised SSH services on the LAN.
[SSH example](../apps/ssh-shell/main.c) · [SSH API](../include/sunstone_ssh.h) ·
[Board-tested SSH scope](status/ssh.md)

### Running from the card

A card boots the image in its newest valid boot slot, and the image reads its
inputs, configuration and radio firmware as files from the card's FAT32
partition:

1. **The slot.** `tools/card-boot.py --image ELF --link-check ... --stage2 ...`
   plans the boot bundle for one card: the flat image, the stage-2 loader and a
   slot plan whose header names the image's build ID
   ([install, update and rollback](boot-slots.md#install-update-and-rollback)).
   Check the supported install path and the current backup and write conditions
   for the target card before writing boot areas. [Card boot status](status/storage.md)
2. **The files.** `apps/os/card.py files TARGET --firmware-for ELF
   --radio-profile PROFILE --file input/NAME=FILE ...` writes the radio firmware
   and profile under `/sunstone/firmware/` and each input under `/input/`, into
   a mounted partition directory or a card image. For a [build without a radio](os-image.md#choosing-device-support),
   omit `--firmware-for` and `--radio-profile`. A Wi-Fi build without Bluetooth
   still needs the shared firmware. `tools/sunstone.py card init`
   writes the Wi-Fi credentials, SSH keys and board name.
3. **The boot.** On power-up stage 2 loads the slot and writes the contract with
   `boot_source` 1. The OS mounts the partition, starts the application, and
   serves USB0 when the boot admits it. Board evidence covers the flagged
   slot and input in the recorded power-up test. [Autonomous power-up](designs/card-boot.md#stage-4-autonomous-power-on)

## Common failure details

`ss_fail` details from the application path in
[apps/os/application.c](../apps/os/application.c):

| Detail | Cause |
| --- | --- |
| `0x750` | The board failed before `<name>_main` started. |
| `0x755` | `<name>_main` returned. |
| `0x756` | `ss_finish` from a task other than the main task, a second time, or with more bytes than the result record holds. |
| `0x757` | A deadline wait failed or finish could not retire the GPU. |
| `0x758`, `0x759` | A device wait failed. The caller's address distinguishes I2C, serial, RTC, pins and the finish path. |
| `0x75e`, `0x75f` | Finish could not quiesce the GPU queue or prove NPU retirement. |

Device calls state their own failure values in their headers.

## Limits today

- **One application per image**, with its GPU peers.
- **FAT32 writes cannot leave gaps.** Edits within a file can persist in part
  after power loss. Use `SS_FILE_TRUNCATE` to replace a file atomically
  ([sunstone_storage.h](../include/sunstone_storage.h), [sd-card.md](sd-card.md)).
- **Bench results use the result record.** The runner reads that record back.
  Use a card or a live file service to retrieve larger output files.
- **No stable ABI version for the calls.** An application compiles with the OS
  image and must be rebuilt with each OS change.
- **Applications are trusted.** The application and the OS are one trust
  domain ([memory protection](memory-protection.md)).
- **Device access depends on the service.** The shared device owner queues
  synchronous calls from application tasks. DMA, the NPU mailbox and the USB0
  application mailbox have single-request contracts. The NPU and GPU queues
  document their own producer, buffer and completion rules.
