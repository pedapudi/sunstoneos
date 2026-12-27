# Writing a SunstoneOS application

This guide is for a developer writing a first application for SunstoneOS on
the Orange Pi Zero 3W (Allwinner A733). It covers how an application links
into the OS image, how tasks call device services and read or write files,
how tasks are placed across cores, and how to build and run images on the
bench or from a microSD card. Consult the headers for argument and return conventions.
See [the application interface](designs/app-abi.md) for
the binary records and CMake build functions.

## An application is code linked into the OS image

An application is C or C++ source code statically linked into the OS image.
There is no dynamic loader or separate user executable. The application,
device owners, and FreeRTOS compile into one Executable and Linkable Format
(ELF) binary.

- **One application per image.** An image contains zero or one application.
  A graphics processing unit (GPU) application may also declare trusted GPU
  peer tasks that share its GPU context and memory
  ([GPU peers](designs/app-abi.md#trusted-gpu-peers-share-the-applications-gpu-context)).
- **Entry points.** An application named `my-app` in
  `add_sunstone_application` defines `void my_app_main(void)` and optionally
  `void my_app_init(void)` (replacing each hyphen with an underscore) and
  declares both prototypes itself. In C++, give these functions `extern "C"`
  linkage. Returning from `<name>_main` is treated
  as a failure. End normal runs with `ss_finish()` or abort with `ss_fail()`.
- **One trust domain with the OS.** Application tasks run as ordinary
  FreeRTOS tasks at Exception Level 1 (EL1, the kernel privilege level) in
  the kernel's single page table ([memory protection](memory-protection.md)).
  Hardware does not isolate the OS from application code, so a stray write
  can corrupt kernel memory and an unhandled fault in an application task
  fails the whole board.
- **Direct C calls to the OS.** Application tasks call FreeRTOS and `ss_*`
  functions directly without system-call traps. Device calls submit work to
  an owner task or exchange data through queues. Check each header to see
  whether a call blocks until completion or returns immediately while
  hardware runs.

## The application uses a service by calling it

Every image links a fixed set of core and optional services. Core services
start storage, thermal monitoring, and board supervision during boot. The
main task waits for the initial storage mount attempt to finish before
entering `<name>_main`. Call `ss_storage_mounted()` before opening files if
the volume might be absent. USB0 serves the diagnostic shell and host
channel when the boot mode permits it. Optional services initialize software
state at boot and power on their hardware at first open. See
[service rows](../apps/os/os-services.h) for the full list.

An optional service can reject an open if the hardware is absent, the owner
has faulted, or the requested parameters conflict with an existing open.
USB host classes also separate an unattached device (`SS_USB_NO_DEVICE`)
from a failed USB host (`SS_USB_HOST_FAILED`). Choose timeouts and retry
policies using the return codes documented in each header.

Video decode, video encode, and Secure Shell (SSH) are optional object
libraries. Add `sunstone-a733-os-video-decode`,
`sunstone-a733-os-video-encode`, or `sunstone-a733-os-ssh` to `LIBRARIES`
in `add_sunstone_application()` to link them.

An application configures several image-wide policies by defining optional
linked constants in one of its source files.

- `const struct ss_wifi ss_wifi` ([sunstone_wifi.h](../include/sunstone_wifi.h))
  selects `SS_WIFI_LOW_POWER` (allowing the Wi-Fi station to doze between
  beacons) instead of the default `SS_WIFI_LOW_LATENCY`.
- `const unsigned ss_usb_ethernet = 1`
  ([sunstone_tcp.h](../include/sunstone_tcp.h)) routes TCP, UDP, and SSH
  sockets through the first attached USB Communications Device Class
  Ethernet Control Model (CDC ECM) adapter instead of Wi-Fi (requiring
  `SUNSTONE_RADIO=ON` for the shared network stack).
- `const struct ss_rt_cores ss_rt_cores` ([sunstone_rt.h](../include/sunstone_rt.h))
  reserves dedicated real-time cores and private L3 cache ways
  ([below](#separating-real-time-tasks-from-bulk-memory-work)).
- `const uint32_t ss_result_bytes` sizes the result record passed to
  `ss_finish()` when the payload exceeds the default 48 bytes.
- `ss_host_reply_limits` ([sunstone_app.h](../include/sunstone_app.h)) sets
  the maximum reply payload per application USB0 host-channel operation.
- Bluetooth profile tables in [sunstone_ble.h](../include/sunstone_ble.h)
  and [sunstone_classic.h](../include/sunstone_classic.h) declare Low Energy
  (LE) and Classic services.

### TCP connections

[sunstone_tcp.h](../include/sunstone_tcp.h) provides nonblocking TCP listen,
accept, connect, send, receive and write-shutdown calls. Closing a socket
waits for the network task to reclaim it. The first network call starts
the selected link. Use one worker for a listener and all the connections
it accepts. When a data operation would block, it returns `0`
and arms a FreeRTOS task notification on index 0 so the worker can sleep in
`ulTaskNotifyTake()`. The worker below echoes bytes on one connection at a
time.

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

The echo task closes on any negative return. When a protocol expects an
orderly peer `FIN`, accept the reply only when `ss_tcp_receive()` returns
`SS_TCP_EOF` (`-2`). A return of `-1` signals a connection failure even if
earlier bytes arrived.

`ss_tcp_connect(address, port, bytes)` starts an outgoing IPv4 connection
and returns a handle or `NULL` if the request cannot start. The socket can
queue data before the handshake finishes. A missing network can cause
subsequent operations to return `-1`. Close the handle on failure or when
your own connect deadline expires.

When a peer waits for end-of-stream before sending its reply, queue the
full request and call `ss_tcp_shutdown_write(peer)`. Retry on notification
while it returns `0`. Once it returns `1`, read the response and call
`ss_tcp_close(peer)`. A half-closed socket keeps receiving data while
rejecting further sends.

Call `ss_tcp_peer(peer, &address, &port, &local_port)` to read peer and
local ports in host byte order. It returns `1` once assigned (including
before an outgoing handshake finishes), `0` while opening, and `-1` on a
listener or failed socket. `ss_net_lookup(name, timeout_us)` resolves an
IPv4 hostname through Domain Name System (DNS), blocking up to `timeout_us`
and returning `0` on failure.

Each UDP socket ([sunstone_udp.h](../include/sunstone_udp.h)) likewise
belongs to one worker task. A receive returning `0` arms notification index
0 for the next datagram. A send returning `0` arms it for open completion,
sufficient transmit-ring space for the entire datagram (up to 65,507
payload bytes plus an 8-byte record header), or socket failure.
`ss_udp_open_on(port, bytes)` binds a specific port, while
`ss_udp_open(bytes)` lets the OS pick one. Query `ss_udp_local_port()`
before advertising an OS-picked port (positive bound port, `0` while
opening, `-1` on failure). After link loss, close the failed socket and
reopen it once the network returns.

[sunstone_mdns.h](../include/sunstone_mdns.h) advertises an application
service via multicast DNS (mDNS) and DNS Service Discovery (DNS-SD) under
the board's hostname (`/sunstone/name`) even without SSH.
`ss_mdns_advertise("_demo._tcp", port, txt, count)` returns immediately and
publishes once the board joins a network. `ss_mdns_status()` reports
acceptance, `ss_mdns_withdraw()` sends a goodbye record, and
`ss_mdns_name()` reads the active hostname.

## Inputs and outputs are files on the volume

The storage service attempts to mount one FAT32 filesystem volume before
`<name>_main` starts.

- **On the bench**, the volume is an in-RAM FAT32 image assembled and
  uploaded by `tools/board.py`. Each `--input NAME=PATH` argument appears
  at `/input/NAME` ([the bench volume](board-runner.md#the-bench-volume)).
- **On a microSD card boot**, the volume is the card's FAT32 data partition
  ([the card's files](boot-slots.md#the-cards-files)).

Applications read inputs under `/input/` and write outputs under `/output/`
using [sunstone_storage.h](../include/sunstone_storage.h) with absolute
paths and no prior manifest declaration. Failed calls return negated `errno`
values (`-ENODEV` when unmounted). Access to private board settings under
`/sunstone/wifi`, `/sunstone/bt`, and the SSH identity directory is refused.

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

Before large writes, call `ss_storage_space(&space)` to inspect
`capacity_bytes`, `cluster_bytes`, and (when `available_known` is nonzero)
`available_bytes`. Because FAT32 free-space counts can be stale, still
check every write return value. The [console](designs/system-information.md)
displays the same figures with `df`.

To load a file into one contiguous buffer, open it, call
`ss_file_fstat(fd, &size, NULL)`, reserve memory with `ss_memory_acquire()`,
and read in chunks while checking each returned byte count.

In images with newlib, the C and C++ heap grows automatically from the OS
memory ledger. Remaining free extents, page-table slots, and device direct
memory access (DMA) address widths can constrain large allocations. See
[apps/all-services/main.c](../apps/all-services/main.c) for a multi-service
example.

Allocate working buffers before starting a control loop or accepting frames.
`ss_memory_acquire()` zeroes and maps the extent on the calling task's core,
rounding up to 4 KiB pages for CPU buffers or 2 MiB blocks for GPU queue
buffers. For writable CPU scratch space, use
`SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY` so zeroing can
stay in coherent CPU caches. Check for `SS_MEMORY_OK` (zero) before using
the returned address. For write-back GPU output, the CPU
mapping is read-only so dirty CPU cache lines cannot overwrite GPU results.
Non-cacheable GPU memory (`SS_MEMORY_UNCACHED`) allows both CPU and GPU
writes while job completion still defines when CPU reads are valid. Close
the GPU context before passing the original base to `ss_memory_release()`.
On `SS_MEMORY_BUSY`, keep the allocation until the device releases it.
After a successful release, discard the pointer even if the kernel keeps
the identity mapping. See [apps/os/large.c](../apps/os/large.c).

The bench volume is always writable. A microSD volume is writable whenever
its FAT32 partition starts at or after sector 139,264 (past the boot area),
which holds for every card prepared by the project tools. The OS never
writes outside that fence. `ss_storage_mounted()` returns `2` for writable,
`1` for read-only, or a negative status on mount failure.

Enumerate directories with `ss_dir_open()`, `ss_dir_read()`, and
`ss_dir_close()`. Supply a 256-byte name buffer so every FAT32 filename
fits with its null terminator. A shorter buffer skips the entry and returns
`-ENAMETOOLONG`. Close open directory descriptors before calling
`ss_file_rmdir()`, even after reaching end of listing. An open writer also
keeps its file and parent directory busy. Call `ss_file_sync()` to make
buffered writes durable before closing. Each writer's flush buffer starts at
4 KiB and grows up to 16 MiB only when buffering beyond a 4 MiB allocation
unit, so many small files can stay open simultaneously.

## One application has many tasks

- **The main task** runs `<name>_main`. The OS creates it using the
  priority, stack size, and core affinity set by `ss_main_task()` in
  `<name>_init` (or the defaults below) and starts it once the volume mount
  attempt settles (`application_entry_ready` in
  [apps/os/application.c](../apps/os/application.c)).
- **The init hook**, `<name>_init`, runs once before the scheduler starts.
  It may call `ss_main_task()` and `ss_progress_window()`, and may create
  worker tasks. Keep file and device calls in scheduled tasks. Workers
  created in `<name>_init` can start running before `<name>_main` begins, so
  use a FreeRTOS notification, event group, or queue whenever a worker
  depends on state initialized by `<name>_main`.
- **Application workers** are created with standard FreeRTOS creation calls
  or `ss_task_create_static_affinity_set()`. Any task created in
  `<name>_init` or by an application task inherits the application tag,
  which sets its default affinity and lets OS shutdown suspend all
  application tasks together. Wait for workers to return from OS waits
  before deleting them, because a blocked wait stores a registration node on
  the worker's stack. Dynamic creation (`xTaskCreate`) allocates both the
  task control block (TCB) and a stack above an unmapped 4 KiB guard page.
  Static creation uses caller-owned backing that must include room for call
  frames and thread-local data. GPU peer declarations are the one exception
  created by the OS. See [include/os_space.h](../include/os_space.h).

**Every task has its own `thread_local` variables.** C11 `thread_local`
(`_Thread_local`) works in every task. At task creation, the kernel copies
the image's thread-local template (`.tdata` and `.tbss`) to the top of the
task stack and sets `TPIDR_EL0` according to the AArch64 Thread-Local
Storage (TLS) ABI. Size static stacks to hold call frames plus the
thread-local template rounded up to `max(16, alignment)` plus 16 bytes.
Images with no `thread_local` variables pay zero stack overhead.

- **Supervision.** The main task must call `ss_progress()` within its
  supervision window (1 s by default, configurable with
  `ss_progress_window()`). Blocking OS calls with certified deadlines cover
  the main task while blocked, whereas raw FreeRTOS waits (`ulTaskNotifyTake`,
  `xQueueReceive`, `vTaskDelay`) do not. Keep the main task reporting while
  workers block on FreeRTOS primitives. A critical worker can also arm its
  own independent watchdog check with `ss_worker_watch_arm()`,
  `ss_worker_progress()`, and `ss_worker_watch_disarm()`.
- **Deadline waits.** `ss_wait_until(absolute_us)` sleeps until an absolute
  monotonic timestamp in microseconds. Use `ss_now_us()` to read this clock.
  Workers on cores with local deadline timers wake on that
  precise timer, while unregistered workers on cores without one round up
  past the deadline to a kernel tick. Device hints can wake
  `ss_wait_until()` early, so always recheck the clock or readiness
  condition. For periodic loops, call `ss_sleep_until(absolute_us)`, which
  ignores device hints and returns `1` at or after the deadline (handle `0`
  as a failed sleep).
- **Waiting on devices and UTC updates.** Include
  [sunstone_wait.h](../include/sunstone_wait.h). Take a snapshot with
  `ss_wait_snapshot(SS_WAIT_USB | SS_WAIT_SERIAL | SS_WAIT_GPIO)` before
  polling your devices. Include `SS_WAIT_TIME` to wake when the UTC generation
  changes. The deadline stays on the monotonic clock.
  For Controller Area Network ([CAN](can.md)),
  `SS_WAIT_USB` covers `gs_usb` and SLCAN adapters, while `SS_WAIT_GPIO`
  covers a wired MCP2515 interrupt pin. Drain reads, check pending write
  results, and call `ss_mcp2515_wait(0)` to detect an already-asserted
  interrupt line. Sleep in `ss_wait_set_until(snapshot, deadline_us)` only
  when all sources are idle. Handle `-1` as a wait failure before testing
  the returned bits. Recheck devices on a change or timeout (`0`). USB
  removal also wakes the task. Each call removes its registrations before
  returning. Take a fresh snapshot for the next attempt and keep the
  original deadline.
- **Device completions.** Any task can wait for USB changes using
  `ss_usb_generation()` and `ss_usb_wait_since()`. For RAM-copy DMA, the
  first task to open the service owns both pages through retirement. Pass
  source offset, destination offset, and byte count to `ss_dma_submit()`,
  wait with `ss_dma_wait_until()` when pending, and retry with identical
  arguments. Leave both pages untouched until `ss_dma_complete()` returns
  `1`, then inspect the result and reap before reuse. TCP, UDP, and
  neural processing unit (NPU) queues wake their owning tasks directly. For
  Universal Asynchronous Receiver-Transmitter (UART) ports, sample
  `ss_serial_events()`, check the port, and wait with `ss_serial_wait()`.
  General-purpose input/output (GPIO) uses `ss_pin_events()` and
  `ss_pin_wait()`. Any change in a class wakes all waiters in that class.
  Workers can wait on a real-time clock (RTC) alarm armed by another task
  with `ss_rtc_wait()`, then check `ss_rtc_alarm()` before rearming.
- **Bluetooth events.** Use one reader task for the lifetime of the
  Bluetooth LE queue, calling `ss_ble_event_wait_until()` followed by
  `ss_ble_event()`. Use `ss_ble_event_wake()` when another task queues
  local work for the reader. Classic Bluetooth uses `ss_classic_event_wait_until()`
  followed by a borrow-and-release pair. Always let workers exit their
  waits before deleting them. See
  [notification indices and recipients](notifications.md).
- **Completion.** Only the main task may call `ss_finish()`. Any
  application task may call `ss_fail()` or `ss_fail_value()`.

## Tasks run on the cores the application selects

**Tasks can migrate between cores.** Each task executes on one core at a
time. Setting one bit in its affinity mask pins it to that core, while
setting multiple bits allows an idle core in that mask to pull the ready
task from another core's queue. To run work in parallel, spawn multiple
workers with independent inputs. Workers sharing a mask are not guaranteed
to spread evenly at every instant.

By default, the main task starts at priority 1 with a 64 KiB guarded stack
on the effective Cortex-A55 application mask (normally cores 1 through 5).
Workers created with `xTaskCreate()` or `xTaskCreateStatic()` also receive
this default mask, even when their creator is pinned elsewhere. The default
mask excludes service cores, dedicated OS cores, and declared real-time
cores. See [include/os_space.h](../include/os_space.h) and
[checks/qemu-os/rt-cores-main.c](../checks/qemu-os/rt-cores-main.c).

Combine `SS_CORE(n)` bits to build a custom core mask. The example below
allows the main task to run on core 2 or 3 and places two worker tasks on
the two Cortex-A76 cores (cores 6 and 7), each with its own static stack
and TCB.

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

Include [sunstone_task_capacity.h](../include/sunstone_task_capacity.h) for
`SS_LINKED_TASKS`. Cores 0 through 5 are Cortex-A55 efficiency cores and
cores 6 and 7 are Cortex-A76 performance cores. Explicit masks can target
A76 cores both in `<name>_init` and after startup. Boot clock bring-up
([apps/os/thermal.c](../apps/os/thermal.c)) validates the CPU clock tree
regardless of task placement.

**Core 0 is the default service core.** It runs the power management
integrated circuit (PMIC) owner, USB0, the watchdog supervisor, and most
shared peripheral interrupts. Standard A733 images run heavy movable owners
(radio, USB host, video codecs, 2D graphics accelerator G2D, SSH, and
MicroPython) on the elastic Cortex-A55 pool (cores 1 through 5 minus
declared real-time cores and minus core 1 while the NPU queue reserves it).
The network client task uses the effective A55 application mask, and the
NPU queue producer runs on the NPU interrupt core (normally core 1). See
[service placement](designs/service-placement.md).

**Admission rules.** Both `ss_main_task()` and
`ss_task_create_static_affinity_set()` require a nonempty mask within cores
0 through 7 and forbid mixing declared real-time cores with non-real-time
cores in one mask. `ss_main_task()` accepts priority 1 through
`configMAX_PRIORITIES - 1` (normally 7) and a 8-byte-multiple stack of at
least 4,096 bytes. If `ss_main_task()` fails in `<name>_init`, application
startup stops. Worker creation returns `NULL` on refusal. Use
`ss_bulk_core_mask()` for memory-intensive background workers.

**Placement queries.** In the two-core main example above, `ss_main_core()`
returns `SS_MAIN_CORE_ANY`. Without real-time reservations or GPU peers,
`ss_worker_cores()` suggests cores 0, 1, 4, and 5 (all A55 cores outside
the main affinity, plus remaining A76 cores if main can run on an A76,
minus real-time and assigned GPU peer cores). With the default main
affinity on cores 1 through 5, `ss_worker_cores()` returns only core 0,
which also serves system interrupts. Prefer `ss_bulk_core_mask()` for bulk
workers. GPU peers can use free A76 cores outside `ss_worker_cores()`. See
[apps/os/os.h](../apps/os/os.h).

**NPU queue producer placement.** Pin the NPU queue producer task to
`SS_CORE(ss_npu_core())` after confirming `ss_npu_core() != SS_NPU_CORE_NONE`.
Only this task may submit or collect work. Other tasks can wake it and
remain free to migrate. See
[runtime/npu_app_queue.c](../runtime/npu_app_queue.c).

**NPU dispatch.** The queue defaults to normal priority. To reserve high
or low priority slots, call `ss_npu_queue_partition()` before submitting
the first job. Each priority has its own FIFO. A running job finishes
before the NPU selects the highest priority ready job.

Pass [`ss_npu_queue_submit_until()`](../include/sunstone_npu_queue.h)
a priority, an absolute start cutoff in `ss_now_us()` units (zero disables it)
and a timeout in microseconds from device start. If submission returns
`SS_NPU_QUEUE_EXPIRED`, ownership and the output fence stay unchanged.

After submission, `ss_npu_queue_wait_until()` returns zero if the fence is
still pending at the wait deadline. Keep the fence and leave buffers alone.
A queued job can expire before dispatch or lose a prerequisite. On
`SS_NPU_QUEUE_EXPIRED` or `SS_NPU_QUEUE_CANCELLED`, discard the result.
As on success, call `ss_npu_queue_acquire_handle()` after the group's last
use to regain CPU access and `ss_npu_queue_release()` in FIFO order to
return queue capacity. See [dispatch and ownership](designs/scheduler-dispatch.md).

**Incoming requests during inference.** A task that receives new input
can publish its descriptor to an application queue, then call
`ss_npu_queue_wake(q)`. The producer calls `ss_npu_queue_wait_any(q, until_us)`
to wait for a request or a completion on any FIFO. Check for failure
(−1) or timeout (0) before testing the result bits.

- On `SS_NPU_EVENT_WAKE`, drain the application queue. Several requests
  can share one wake. Keep a request locally if its FIFO is full.
- On `SS_NPU_EVENT_DONE`, check outstanding fences and release retired
  receipts in each FIFO. An unreleased completion keeps the wait ready.

Handle both bits when both are set. A wake cannot break a single-fence
wait. Stop senders before closing the queue.

**Heterogeneous work splitting.** The FreeRTOS scheduler treats all cores as
equal-speed CPUs. When built with `SUNSTONE_A733_CPU_TOPOLOGY=ON`, call
`ss_work_split_max()` to divide a loop count across cores in proportion to
measured peak integer throughput. See
[CPU topology status](status/cpu-topology.md).

**Priorities.** Higher-priority tasks preempt lower-priority tasks on the
same core, and equal-priority tasks share a core in 1 ms time slices.
Standard builds provide priorities 0 through 7. On core 0, a spinning task
above priority 2 starves the console, and one above priority 6 starves the
watchdog supervisor. When an application task blocks inside a synchronous
call to a lower-priority device owner, the OS lends the caller's priority
to the owner. Polling a nonblocking API in a loop gives the owner no
priority boost. CPU priority does not select a GPU context or an NPU
queue. Both compute APIs use [the same priorities](../include/sunstone_accel_priority.h).
Choose `SS_ACCEL_NORMAL` (the default), `SS_ACCEL_LOW` or `SS_ACCEL_HIGH`
at GPU context creation or NPU submission. See
[end-to-end scheduling](designs/scheduler-dispatch.md) and
[service levels and priority lending](designs/scheduler-realtime.md#priorities).

### Separating real-time tasks from bulk memory work

Each A733 core has private L1 and L2 caches (128 KiB L2 on Cortex-A55 cores
0 through 5, and 256 KiB L2 on Cortex-A76 cores 6 and 7), and all eight
cores share a 1 MiB DynamIQ Shared Unit (DSU) L3 cache. A task streaming
arrays larger than its L2 cache evicts scheduler code and data from L3
between wakes, stalling the next real-time interrupt while lines refill from
DRAM.

An application that mixes latency-sensitive control loops with bulk memory
streams can reserve quiet cores by defining `ss_rt_cores`
([include/sunstone_rt.h](../include/sunstone_rt.h)).

```c
/* Example for the memory-streaming test without the NPU. */
const struct ss_rt_cores ss_rt_cores = {
    .mask = SS_CORE(1) | SS_CORE(6) | SS_CORE(7),
};
```

Set `mask` to a subset of cores 1 through 7 using `SS_CORE(n)`. Keep core
0, dedicated OS cores, at least one Cortex-A55 application core, and (when
using the NPU queue) the NPU interrupt core outside `mask`. The optional
`working_set_bytes` field adds L3-resident real-time application data on
top of the OS wake-path footprint (0 reserves only the wake-path footprint).

When `ss_rt_cores.mask` is nonzero, the OS applies three isolations.

1. **Private DSU L3 cache ways at EL3 boot.** Core 0 and the declared
   real-time cores receive DSU partition scheme ID 1, while remaining cores
   keep scheme ID 0
   ([private L3 way group](designs/scheduler-realtime.md#a-declared-real-time-core-set-keeps-a-private-l3-way-group)).
   The OS reserves 1 to 3 four-way 256 KiB groups (`0x1E`, `0x3C`, or
   `0x78` in `CLUSTERPARTCR_EL1`) based on the wake-path footprint plus
   `working_set_bytes`. Images without `ss_rt_cores` leave L3 unpartitioned.
2. **Placement exclusion.** Default application tasks and the elastic
   device-owner pool stay off declared real-time cores. Pin real-time tasks
   explicitly and assign bulk workers to `ss_bulk_core_mask()`. Fixed
   interrupt routes remain unchanged.
3. **Runtime reporting.** The system-information registry publishes the
   active partition and measured bounds under `rt/partition` and
   `rt/class/{quiet-a55,quiet-a76,streaming-a55,streaming-a76,service}`
   ([include/sunstone_obs.h](../include/sunstone_obs.h)).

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

The table lists measured busy-phase ready-to-running wake latency by core
class at peak operating points (CPU-L 1,794 MHz, CPU-B 2,002 MHz, DSU
1,274 MHz, 128 busy wakes per core, reported under `rt/class/*` and
documented in
[wake-path cache footprint](designs/scheduler-partitioned.md#wake-path-cache-footprint-and-core-class-placement)).

| Core class | Cores when cores 1, 6 and 7 are declared | Mean / max busy wake, largest of three runs |
| --- | --- | ---: |
| Quiet Cortex-A55 | Declared A55 cores with no bulk work | 4.9 / 7.2 µs |
| Quiet Cortex-A76 | Declared A76 cores with no bulk work | 3.8 / 6.4 µs |
| Streaming Cortex-A55 | `ss_bulk_core_mask()` cores running 1 MiB memory streams | 19.4 / 24.5 µs |
| Service (core 0) | OS services and shared peripheral interrupts | 10.3 / 20.6 µs |

Without `ss_rt_cores`, running streams on every core raised A55 wake
latency to 30.0 / 37.0 µs and core 0 to 137 / 244.8 µs. Reserving the L3
way group reduced bulk stream throughput by roughly 4 percent in that run.
Treat these finite-run numbers as a starting point and measure worst-case
wakes under your real sensor, inference, and console load. See
[board measurements](designs/scheduler-realtime.md#board-measurement).

In a [matched CPU7 comparison](status/latency.md#cpu7-met-the-wake-target-with-a-register-workload-on-the-same-core),
sharing a core with a lower-priority 4 MiB memory stream pushed a 1 kHz
reader's p99.99 wake latency to 17.875 µs, compared to 5.292 µs alongside
register arithmetic (with four other cores streaming in both runs). Even
without L3 way partitioning, excluding the control core from bulk workers'
affinity masks keeps bulk streams from evicting its private L2 cache.

## The application ends with ss_finish

- **`ss_finish(result, bytes)`** waits for GPU peers and retires the GPU
  queue, USB host work, and NPU before copying up to 48 payload bytes (or
  `ss_result_bytes` if declared) into the OS result record and suspending
  the main task. Join or stop ordinary workers and close their files first
  when the result depends on them. The OS and mounted volume stay active
  until the OS is stopped, and the host reads the result over USB0. See
  [apps/os/application.c](../apps/os/application.c).
- **`ss_fail(detail)` and `ss_fail_value(detail, value)`** record the first
  application failure and caller address in retained RTC breadcrumbs and
  stop renewing the WDT0 watchdog so the board resets to Allwinner's FEL
  USB loader, where the runner reads the breadcrumbs. See
  [failure return](designs/failure-return.md).
- **OS stop** (`reboot`, `reboot usb`, or `halt`) suspends all tagged
  application tasks first (tasks holding an OS lock finish releasing it),
  then drains and retires each device owner including flushing storage
  writes and unmounting FAT32. Application code receives no shutdown
  callback, so close devices on normal completion and configure hardware
  outputs to fail safe when stopped.
- **Run limit.** An OS image has no built-in run duration. On the bench,
  `tools/board.py --run-seconds` determines when the runner sends
  `reboot usb`. Long-running applications must continue calling
  `ss_progress()` inside their supervision window.

## The kit is FreeRTOS plus the ss_* calls

Applications include FreeRTOS headers alongside the SunstoneOS public
headers below. Each header documents exact preconditions and return values.

| Class | Calls | Header |
| --- | --- | --- |
| Life cycle and supervision | `ss_progress`, `ss_worker_watch_*`, `ss_worker_progress`, `ss_finish`, `ss_fail`, `ss_fail_value` | [sunstone_app.h](../include/sunstone_app.h) |
| Tasks, placement, time and CPU | `ss_main_task`, `ss_progress_window`, `ss_task_create_static_affinity_set`, `ss_main_core`, `ss_worker_cores`, `ss_npu_core`, `ss_wait_until`, `ss_sleep_until`, `ss_now_us`, `ss_counter_ticks`, `ss_cpu_topology*`, `ss_work_split*`, `ss_cpu_observations`, `ss_clock_ready`, `ss_clock_info`, `ss_heap_peak` | [sunstone_app.h](../include/sunstone_app.h) |
| Memory | `ss_memory_acquire`, `ss_memory_release`, `ss_pool_usage` (in-use counts of OS-wide pools for leak checks) | [sunstone_app.h](../include/sunstone_app.h) |
| Files on the volume | `ss_storage_mounted`, `ss_storage_space`, `ss_file_open`, `ss_file_read`, `ss_file_write`, `ss_file_close`, `ss_file_stat`, `ss_file_fstat`, `ss_file_mkdir`, `ss_file_remove`, `ss_file_rename`. Use these calls from applications. The storage owner holds the mounted filesystem. | [sunstone_storage.h](../include/sunstone_storage.h), [SD card](sd-card.md) |
| Thermal | `ss_throttled`, `ss_thermal_status`, `ss_activity_begin`, `ss_activity_end` | [sunstone_app.h](../include/sunstone_app.h) |
| System information and logs | `ss_obs_*`, `ss_app_obs_register`, `ss_obs_publish`, `ss_obs_retire`, `ss_log_batch`, `ss_log_next` | [sunstone_obs.h](../include/sunstone_obs.h), [sunstone_log.h](../include/sunstone_log.h) |
| Host channel over USB0 | `ss_host_recv`, `ss_host_send` | [sunstone_app.h](../include/sunstone_app.h) |
| USB host classes | `ss_usb_storage_info`, `ss_usb_storage_read`, `ss_key_report`, `ss_input_open`, `ss_input_event`, `ss_usb_wait`, `ss_usb_serial_*`, `ss_usb_camera_*` | [sunstone_app.h](../include/sunstone_app.h), [copy a borrowed frame](../include/sunstone_usb_camera.h) |
| Audio | [Inter-IC Sound (I2S) capture and playback](i2s.md), [pulse-code modulation (PCM) replay](../include/sunstone_replay.h) | [Finite capture and playback](../include/sunstone_app.h), [borrowed periods](../include/sunstone_audio_stream.h) |
| USB microphone | Select an attachment with `ss_usb_mic_next`, start capture, borrow mono PCM with `ss_usb_mic_read`, release each period with `ss_usb_mic_release`, then stop and wait for drain | [sunstone_usb_mic.h](../include/sunstone_usb_mic.h) |
| CAN | [USB, SLCAN and SPI](can.md) | [Receive records](../include/sunstone_can.h) |
| NPU | `ss_npu_open`, `ss_npu_model_*`, `ss_npu_run`, `ss_npu_register_graph`, `ss_npu_close`, and the queue `ss_npu_queue_*` | [sunstone_app.h](../include/sunstone_app.h), [sunstone_npu_queue.h](../include/sunstone_npu_queue.h) |
| GPU compute | `gpu_queue_*` | [gpu_queue.h](../include/gpu_queue.h) |
| G2D | `ss_g2d_*` | [sunstone_g2d.h](../include/sunstone_g2d.h) |
| Video decoder and encoder | `ss_video_decode_*`, `ss_video_encode_*` | [select a decoder](video-decode-os.md#decode-an-h264-or-hevc-sequence), [sunstone_video_decode.h](../include/sunstone_video_decode.h), [sunstone_video_encode.h](../include/sunstone_video_encode.h) |
| RAM-copy DMA | `ss_dma_*` | [sunstone_dma.h](../include/sunstone_dma.h) |
| SPI, I2C, UART, RTC | `ss_spi_*`, `ss_i2c_*`, `ss_serial_*`, `ss_rtc_*` | [sunstone_spi.h](../include/sunstone_spi.h), [sunstone_i2c.h](../include/sunstone_i2c.h), [sunstone_serial.h](../include/sunstone_serial.h), [sunstone_rtc.h](../include/sunstone_rtc.h) |
| Analog inputs | `ss_adc_open`, `ss_adc_read`, `ss_adc_read_fresh`, `ss_adc_info`, `ss_adc_close` | [sunstone_adc.h](../include/sunstone_adc.h) |
| Header GPIO and PWM | `ss_gpio_*`, `ss_pwm_*`, `ss_pin_wait` | [sunstone_gpio.h](../include/sunstone_gpio.h), [sunstone_pwm.h](../include/sunstone_pwm.h) |
| Radio and Bluetooth | `ss_radio_status`, `ss_bluetooth_status`, plus LE and Classic calls | [sunstone_app.h](../include/sunstone_app.h), [sunstone_ble.h](../include/sunstone_ble.h), [sunstone_classic.h](../include/sunstone_classic.h) |

### Device ownership and timeouts

Use `ss_now_us()` for absolute deadlines. A wait timeout or disconnect
can leave a transfer active. Keep its buffers alive through completion.

| Resource | How to end the operation |
| --- | --- |
| I2C message list and buffers | The submitting task collects the result or the bus closes successfully. |
| UART transmit buffer | `ss_serial_write_result()` returns `1` or a successful close cancels the write. Check the result status for a partial transfer. |
| USB serial transmit buffer | Call `ss_usb_serial_write_result(sequence, &actual)` until it returns a nonzero result, even after requesting cancellation. |
| USB camera frame or serial receive buffer | Release each borrowed token even after unplug. Copy the data before release if another task needs it later. |
| Video encoder input and output | Reap each picture before reusing its spans. Keep both allocations through close. On `SS_VIDEO_ENCODE_RETAINED`, stop waiting and leave both untouched until reboot. |

Use `ss_gpio_claim()` or `ss_i2c_claim()` when a library must avoid closing
a resource that was already open. A matching ordinary open can succeed
without adding a reference. An SPI claim also restricts transfers and
close to the claiming task. Close a claimed SPI port even after timeout.

USB calls can return `SS_USB_NO_DEVICE` for an absent device or
`SS_USB_HOST_FAILED` for host failure. Check each call's positive results.
For example, `ss_usb_camera_modes()` returns the total mode count, which
can exceed the supplied capacity. For USB alone, take `ss_usb_generation()`
before each attempt and pass that value to `ss_usb_wait_since()` if the
call returns pending. Any USB class can wake the task.

For analog inputs (GPADC0), call `ss_adc_read()` to copy the latest
conversion codes immediately inside a periodic control loop, or
`ss_adc_read_fresh()` to wait for a newly completed conversion on every
selected channel. A timeout closes the converter, and channels sample
sequentially. See [analog inputs](os-device-services.md#gpadc0).

Synchronous G2D and deinterlacer calls block until the device owner
completes the job. Check each API header for buffer lifetime and completion
semantics.

### Reading and publishing system information

To read OS telemetry from C, initialize a `struct ss_obs_cursor` to zero,
enumerate a class such as `"thermal"` with `ss_obs_next()`, and open a
reader handle by ID with `ss_obs_open()`. Query field names, types, and
units once via `ss_obs_schema()`, then copy timestamped rows with
`ss_obs_read()`. On `-ENOSPC`, grow the caller buffer to `buf.needed` and
retry. On `-EAGAIN` (concurrent writer update), sample again. If an object
is retired (`-ENOENT`), close the reader and re-enumerate. Compute rates by
retaining each consumer's previous sample.

To publish application telemetry, register an instance with
`ss_app_obs_register()`, passing a field schema and a zeroed writer struct.
Assign one task per writer and publish all fields together via
`ss_obs_publish()`. Instance `"motor"` in an application registered as
`"rover"` appears at `app/rover/motor`, readable through the shell's `info`
command and MicroPython's `sunstone.get()`. Call `ss_obs_retire()` when the
instance stops. See [registry and sample layout](designs/system-information.md).

### Robotics and inference workloads

Pin periodic control loops to dedicated cores and step them with absolute
deadlines (`ss_sleep_until()`) so one late cycle does not shift subsequent
periods. Keep file I/O, network sockets, and model loading in separate
tasks, and allocate ring buffers and working memory before starting the
loop. On finite queues, track overflow counts (such as `ss_input_dropped()`
for USB Human Interface Device, HID, events) and decide explicitly whether
to drop stale samples or halt.

Start inference development with reproducible files on the bench volume. To
replay recorded audio with realistic microphone cadence, open a
[PCM reader](designs/app-abi.md#replay-recorded-pcm-independently-of-i2s-capture)
with `ss_replay_open(..., paced=1)`. Each `ss_replay_next()` sleeps until
that window is due and returns a read-only pointer into the recording.
Verify model accuracy against the CPU reference before moving onto GPU or
NPU queues, and measure compute time separately from end-to-end latency.
Hold media buffers until the API's release or completion boundary. When
work is memory-bandwidth bound, start with one worker reusing resident
buffers. In the [small sweep](designs/concurrent-accel.md#sustained-progress),
one Cortex-A76 memory stream moved more data while leaving both
accelerators faster than five concurrent streams. Measure end-to-end time
and control deadlines with your real model before dedicating a fast core to
memory copies.

If `gpu_queue_submit()` returns `GPU_QUEUE_PARKED`, keep the unsubmitted
job separate and drain earlier submitted jobs. A passive thermal trip can
pause GPU submissions while the context stays open and the NPU continues
running. Inspect `ss_thermal_status()`, respect critical shutdown, and
retry only within the job's deadline. The
[mixed cooling test](designs/concurrent-accel.md#passive-cooling-with-live-queues)
demonstrates verifying fresh output after thermal recovery.

[Capture API](../include/sunstone_app.h) ·
[Concurrent accelerator evidence](designs/concurrent-accel.md)

## Building and running an application

Run every command from the SunstoneOS repository root, placing build
directories under `~/.cache/sunstoneos/build/`.

### An in-tree application

The minimal in-tree example is [apps/hello-compute](../apps/hello-compute/main.c),
which computes the Adler-32 checksum of `/input/data` and calls
`ss_progress()` after each chunk. Because it defines no init hook, its main
task runs at priority 1 with a 64 KiB guarded stack on Cortex-A55 cores 1
through 5. It is registered in [cmake/a733-os.cmake](../cmake/a733-os.cmake).

```cmake
add_sunstone_application(hello-compute
  SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/hello-compute/main.c")
add_sunstone_image(sunstone-a733-os-hello APPLICATION hello-compute)
```

Configure and build the example in its own build directory.

```sh
build=~/.cache/sunstoneos/build/my-work/hello
"$HOME/.cache/sunstoneos/venv/bin/python3" -B tools/configure.py . "$build" -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=hello-compute
PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build "$build" --target sunstone-a733-os-hello -j8
```

`tools/configure.py` fills in all pinned dependency paths and prints the
exact `tools/fetch-sources.py` command if any dependency is missing. The
build runs `tools/sunstone-image-link.py` automatically at the end, printing
`PASS OS image link: hello-compute ...`. To place `hello-compute` on a
Cortex-A76 core instead, configure with `-DSUNSTONE_HELLO_CLUSTER=a76`,
which enables an init hook calling `ss_main_task(2, 16384, SS_CORE(6))`.

### An external application

Keep application code and build hooks in a separate repository. For
example, save the [file reader](#inputs-and-outputs-are-files-on-the-volume)
as `sunstoneos/main.c`, using the registered name `example` to match
`example_main`.

Point CMake to the port directory in `sunstoneos/cmake/register.cmake`.

```cmake
set(SUNSTONE_APPLICATION_example_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
```

Declare the application sources in `sunstoneos/cmake/application.cmake`.

```cmake
add_sunstone_application(example SOURCES "${CMAKE_CURRENT_LIST_DIR}/../main.c")
```

From the SunstoneOS checkout, pass the external repository path and select
the application name.

```sh
build=~/.cache/sunstoneos/build/my-work/example
"$HOME/.cache/sunstoneos/venv/bin/python3" -B tools/configure.py . "$build" -DSUNSTONE_A733_OS=ON \
    -DSUNSTONE_EXTERNAL_APPLICATIONS="$HOME/git/example" -DSUNSTONE_APPLICATION=example
PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build "$build" --target sunstone-a733-os -j8
```

Passing an empty `-DSUNSTONE_APPLICATION=` builds an OS-only image.
[External checkouts](designs/app-abi.md#external-checkouts-supply-their-build-hooks-and-checks)
can also register custom build targets and gate checks, and
[os-image.md](os-image.md) explains how to override pinned checkouts and
clear cached CMake lists.

### Running on the bench

Bench runs go through the board queue (`tools/board.py`), which enforces
admission, uploads the ELF image and an in-RAM FAT32 volume holding
`--input` files, writes the launch contract, and manages recovery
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

- `--input NAME=PATH` places `PATH` at `/input/NAME`, while `--input PATH`
  keeps the file's basename. `hello-compute` reads `/input/data`.
- `--run-seconds S` sets how long the runner waits before requesting
  `reboot usb` (180 s by default). WDT0 bounds hangs if supervision stops
  renewing it.
- `--volume-mib N` expands the bench FAT32 volume beyond the default 32 MiB
  free space for applications writing larger outputs.
- `--wifi NAME` injects a stored Wi-Fi credential at
  `/sunstone/wifi/network` without writing secrets to disk
  ([Wi-Fi credential](board-runner.md#deliver-a-wi-fi-credential)).
- `check` runs offline against captured board state (`--state`). `submit`
  requires `--hypothesis` and `--reference`, and `--wait` prints the
  outcome, first failure (if any), and decoded result from
  `apps/<name>/host.py` or `--decoder`.

For a returning image that reports thermal activity, wait for
`ss_clock_ready() && !ss_throttled()` before `ss_activity_begin()`. Keep
reporting progress while waiting and bound the wait. Call
`ss_activity_end(success)` before `ss_finish()`. The runner needs a sample
at or before the start of the interval. It rejects an absent or incomplete
window even if the application returned valid output.
See the [latency example](../apps/latency-cost/native.c).

### Inspecting a running image

Run `tools/sunstone.py usb run "info thermal"` to query telemetry over
USB0. This command acquires the port lock, so use the runner's console path
when a queued board job owns the port. See [tools/sunstone.py](../tools/sunstone.py)
and [board-runner.md](board-runner.md).

To add SSH to an application, list `sunstone-a733-os-ssh` in `LIBRARIES`
and call `ss_ssh_serve()` with your settings and custom commands (see
[apps/ssh-shell/main.c](../apps/ssh-shell/main.c) and
[include/sunstone_ssh.h](../include/sunstone_ssh.h)). The SSH listener can
survive loss of the network address. After reconnect, check the address
and listener with `net` on USB0 and run a fresh SSH command at the reported
address. Use `tools/sunstone.py ssh` for a queued bench SSH session
and `tools/sunstone.py boards` to discover advertised boards on the local
network. See [board-tested SSH scope](status/ssh.md).

### Running from the card

A microSD card boots the image in its newest valid boot slot and serves
inputs, settings, and radio firmware from its FAT32 data partition.

1. **Plan and install the boot slot.** Run
   `tools/card-boot.py --image ELF --link-check ... --stage2 ...` to build
   the flat image, stage-2 loader, and slot header referencing the image's
   build ID ([install, update and rollback](boot-slots.md#install-update-and-rollback)).
   Verify card backup and write rules before touching boot sectors
   ([card boot status](status/storage.md)).
2. **Populate volume files.** Run
   `apps/os/card.py files TARGET --firmware-for ELF --radio-profile PROFILE --file input/NAME=FILE ...`
   to copy radio firmware and profile under `/sunstone/firmware/` and inputs
   under `/input/` into a mounted directory or card image. Omit
   `--firmware-for` and `--radio-profile` for a
   [radio-free build](os-image.md#choosing-device-support) (Wi-Fi builds
   without Bluetooth still need the shared firmware). Run
   [`tools/sunstone.py card init`](designs/board-setup.md#what-a-user-does)
   to add an SSH public key and optionally a board name and Wi-Fi profile.
3. **Boot the card.** On power-up, stage 2 loads the active slot and writes
   the boot contract with `boot_source = 1`. The OS mounts the FAT32
   partition, starts the application, and serves USB0 when admitted. See
   [autonomous power-up](designs/card-boot.md#stage-4-autonomous-power-on).

## Common failure details

The application runtime in [apps/os/application.c](../apps/os/application.c)
records these `ss_fail()` detail codes in the RTC first-failure breadcrumb.

| Detail | Cause |
| --- | --- |
| `0x750` | The board failed before `<name>_main` started. |
| `0x755` | `<name>_main` returned instead of calling `ss_finish()` or `ss_fail()`. |
| `0x756` | `ss_finish()` was called from a non-main task, called twice, or passed more bytes than the result record holds. |
| `0x757` | A deadline wait failed or `ss_finish()` could not retire the GPU. |
| `0x758`, `0x759` | A device wait failed. The recorded caller address distinguishes I2C, serial, RTC, GPIO pins, and finish waits. |
| `0x75e`, `0x75f` | `ss_finish()` could not quiesce the GPU queue or confirm NPU retirement. |

Individual device services document their own failure codes in their headers.

## Limits today

- **One application per image**, alongside optional declared GPU peers.
- **No sparse FAT32 writes.** Writing past end-of-file cannot leave holes,
  and in-place overwrites can persist partially on power loss. Open with
  `SS_FILE_TRUNCATE` to replace a file atomically on sync or close
  ([sunstone_storage.h](../include/sunstone_storage.h), [sd-card.md](sd-card.md)).
- **Bench result size.** The bench runner reads back the result record
  automatically. Use a microSD card or a live SSH or SFTP session to collect
  larger output files.
- **Source-level compatibility only.** There is no versioned binary ABI
  between OS and application, so applications recompile whenever the OS
  changes.
- **Single trust domain.** Application code and the kernel share EL1
  privileges and one address space ([memory protection](memory-protection.md)).
- **Service-specific concurrency.** Shared device owners serialize
  synchronous calls in queue order. RAM-copy DMA, the NPU mailbox, and the
  USB0 application mailbox enforce single-request contracts, while the NPU
  and GPU queues enforce their own producer, buffer, and completion rules.
