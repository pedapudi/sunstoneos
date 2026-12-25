# System information for applications, the shell and MicroPython

SunstoneOS uses a publish-subscribe telemetry registry so every observer
sees the same data without touching hardware. Each device owner publishes
snapshots as state changes. An application polling a temperature sensor,
the Secure Shell (SSH) command `sensors`, and a MicroPython script all read
the same signed integer value, unit, and monotonic timestamp. Reading a
voltage rail never takes a lease or starts a power management integrated
circuit (PMIC) transaction. Active operations such as opening a file or
sending a packet still go through the owner's normal C API. The SSH shell
uses the same C reader calls as applications.
[Shell and command sources](ssh.md#the-shell-runs-stream-commands)

## Diagnostics over USB

The USB0 diagnostic console executes one command line per request over a
local shell channel. It starts in every OS image and works even without
Wi-Fi or SSH. `tools/sunstone.py` streams output to stdout and returns the
command's exit status. Pass `--port P` when more than one SunstoneOS board
is attached. A queued bench worker holding that port lock blocks direct
host access through this tool.

```sh
tools/sunstone.py usb --port P run help
tools/sunstone.py usb --port P run 'help wifi'
tools/sunstone.py usb --port P run 'wifi status'
tools/sunstone.py usb --port P run 'info app'
tools/sunstone.py usb --port P run df
tools/sunstone.py usb --port P run dmesg
```

`help` prints available commands and `help COMMAND` shows usage.
`wifi status` reports current station state, signal strength, channel, IPv4
address, reconnects, and failures. `net` reports the active network
interface, SSH listener, and open sockets. On USB Ethernet, `net` reads the
latest IPv4 lease from the USB owner (an unplugged adapter reports no
address even if the listener remains open). On Wi-Fi, `wifi status` and
`net` can request a fresh snapshot from the radio owner and format the
latest record once it answers or its deadline expires. Registry queries
such as `info app`, `rt`, and `sensors` read published snapshots directly,
so a robotics controller can expose control-cycle health before network
login.

Over USB0 or SSH, `df` displays the mounted FAT32 volume's total capacity,
cluster size, and estimated free bytes (the microSD partition on card boot
or the RAM image on bench boot). An unmounted volume exits with status 1,
and an unknown free count leaves capacity and cluster size visible
([stale estimate note](../sd-card.md#the-storage-service)).

`dmesg` and `log` print retained log entries, and `top -n N` prints a
bounded sample series. `run COMMAND --timeout SECONDS` overrides the
default 10 s command timeout. The local USB0 console excludes application
SSH commands, card file commands, `log -f`, and MicroPython.
[Console task](../../apps/os/console.c) ·
[Diagnostic commands](../../apps/os/ssh-info.c) ·
[Host console](../../tools/usb0_console.py)

On a responsive board, `halt` stops application work while keeping USB0
alive for diagnostics, `reboot` restarts from the microSD card, and
`reboot usb` resets into Allwinner's FEL USB loader. A USB transport error
ends communication with that instance. A deadlocked OS cannot answer
console commands and recovers via the watchdog and real-time clock (RTC)
breadcrumbs.
[Stop and recovery](../board-runner.md#an-os-bench-run-ends-over-usb0) ·
[Watchdog](../watchdog.md)

## Objects and fields

Every registry object has a class, an instance name, and a boot-local
64-bit ID that is never reused. For example, `thermal/cpub` names a board
temperature sensor, while dynamic tasks and sockets embed their creation ID
(`task/42`, `socket/57`) because display names can repeat. Reattaching a
USB device on the same physical port assigns a new ID. Applications publish
under `app/<linked-app>/`, and duplicate live paths are rejected. Registry
paths are independent of FAT32 filesystem paths.

Each object registers an immutable schema describing each field's name,
type (`u64`, `i64`, `bool`, named `enum`, or length-delimited UTF-8
`string`), unit, meaning, and kind (gauge, cumulative counter, or maximum
since a stated epoch). Every sample carries the object ID, monotonic
counter ticks, counter frequency, and a presence bit per field. Unset
fields print as unavailable, stale readings retain their previous value and
timestamp, and fields sharing an owner freshness bound expose that
deadline. Readers skip unrecognized fields by name and type.

| Objects | Source and representative fields |
| --- | --- |
| `cpu/<core>`, `task/<id>` | Boot topology provides core type (`enum`), and the generic timer provides counter frequency (Hz). Task registration provides name (`string`), initial priority, and initial affinity mask. The scheduler supplies execution state (`enum`). Core 0 supplies run time (ticks), including its idle task, while cores 1 through 7 expose task inventory and interrupt request (IRQ) counters. |
| `irq/<core>/<intid>`, `rt/<core>/<path>` | Interrupt port supplies entry count and outer IRQ duration (ticks). Measured release paths supply sample count, worst wake latency, absolute period jitter (ns), and missed deadlines. Path and epoch separate interrupt service routine (ISR) entry, task wake, and benchmark phase. |
| `rt/partition`, `rt/class/{quiet-a55,quiet-a76,streaming-a55,streaming-a76,service}` | Boot partition plan publishes active state, real-time, quiet, and bulk core masks, reserved DynamIQ Shared Unit (DSU) L3 way groups and ways, `CLUSTERPARTCR_EL1`, wake working-set bytes, and declared working-set bytes. Class rows publish assigned masks, L3 scheme and ways, measured busy-phase mean and maximum wake latency (ns), wake cache-line footprint, and measurement conditions. |
| `device/<instance>`, `usb/<port-path>` | Linked services report `service=unstarted`, `requested`, `ready`, or `failed` (readiness survives device close). [Boot-selectable services](../os-image.md#choosing-device-support) also report their `boot.txt` task decision. Instance rows report admission (`admitted`) and tracked open/close `state` and `fault`. USB rows report attachment generation, bus, port, route, class, vendor ID, and product ID. |
| `thermal/policy` | The [thermal owner](thermal-owner-events.md#observing-cooling-during-a-workload) reports active trips, sensor coverage, and cumulative time spent requesting each CPU cooling stage. |
| `thermal/{cpub,ddr,npu,cpul,gpu}`, `clock/<domain>`, `rail/<output>` | Thermal policy reports temperature (signed m°C), level, and freshness. Clock and rail owners report last verified rate (Hz), parent source, enable state, and voltage (µV), distinguishing programmed setpoints from measured voltages. |
| `mem/ledger`, `mem/heap` | The memory ledger publishes usable, free, and metadata bytes atomically. The C heap reports its high-water mark in bytes (already accounted inside ledger reservations). |
| `net/wifi0`, `socket/<id>`, `bt/hci0` | Network owner reports Wi-Fi phase, link state, traffic bytes, TCP state, acknowledged bytes, and smoothed round-trip time (RTT, µs). Bluetooth owner reports controller state, link count, and faults. No credentials or key material are published. |
| `accel/{gpu0,npu0,video-decode0,video-encode0,dma0}` | Each accelerator owner publishes admitted state, submissions, completions, faults, and cumulative busy ticks where observable, counting elapsed time from first active job (including an open interval at sample time) through final completion, and labeling queued-to-complete occupancy separately when raw hardware execution time is unavailable. |
| `app/<linked-app>/<instance>` | Application-defined fields, types, and units (for example, completed control cycles and last cycle duration in ns). The shell displays them with no application-specific code. |

The GPU increments direct compute submissions when its queue issues a
fence (a doorbell error after that point can leave firmware execution
uncertain while the queue holds the job until completion or fault). The
Vulkan owner counts each accepted render, compute, or transfer request once
even when it spans multiple firmware commands, recording completed requests
before marking remaining work faulted at shutdown.

Static descriptors derive from linked service and interrupt tables, CPUs
from boot topology, tasks and sockets from creation, and USB devices from
enumeration. An unopened optional service publishes its unstarted status
without probing hardware. Dynamic registry entries, schemas, records, and
task accounting cells allocate from the shared FreeRTOS heap so they stay
accessible across tasks, while reader buffers stay in caller memory.
Exhaustion returns an error at registration.
[Image tables](../../apps/os/image-tables.c) ·
[CPU topology](../../runtime/cpu_topology_app.c)

## C calls, publication and lifetime

Applications use plain task-context calls from `include/sunstone_obs.h`
(open a sensor once and read into a local buffer on each control step),
while publishers register and update records through a separate writer
handle.

```c
typedef uint64_t ss_obs_id;
struct ss_obs_cursor { ss_obs_id after, last; };
struct ss_obs_buf { void *data; size_t capacity, needed; };
struct ss_obs_entry { ss_obs_id id; struct ss_obs_buf path; };

int ss_obs_next(struct ss_obs_cursor *, const char *class_name, struct ss_obs_entry *);
int ss_obs_open(ss_obs_id id, struct ss_obs_reader *);
int ss_obs_schema(struct ss_obs_reader *, struct ss_obs_buf *);
int ss_obs_read(struct ss_obs_reader *, struct ss_obs_buf *);
void ss_obs_close(struct ss_obs_reader *);

int os_obs_register(const struct ss_obs_def *, struct ss_obs_writer *);
int ss_app_obs_register(const char *instance, const struct ss_obs_schema *, struct ss_obs_writer *);
int ss_obs_publish(struct ss_obs_writer *, const struct ss_obs_sample *);
void ss_obs_retire(struct ss_obs_writer *);
```

Start with a zeroed cursor. The first `ss_obs_next()` latches the highest
current ID and walks live matching entries in ascending ID order up to that
mark (deletions leave gaps, and new objects appear on the next walk). An
open reader pins one exact incarnation even if a path name is reused. Every
caller buffer receives self-contained bytes with internal byte offsets for
names, strings, and enum labels. An undersized buffer returns `-ENOSPC`
with `needed` set, writing no partial row and leaving the cursor unchanged.
`ss_obs_next()` returns `1` on an entry and `0` at end of walk. An absent
or retired ID returns `-ENOENT`.

A short directory lock serializes insertion, removal, enumeration, and
reference acquisition at open. Reading a published record takes no
directory lock. Writers hold a reference until retirement unlinks the path
and drops the writer reference, while open readers keep storage alive until
`ss_obs_close()`. A concurrent read returns either the previous complete
snapshot or `-ENOENT`, and readers never retain pointers to task control
blocks (TCBs), sockets, drivers, or application buffers.

The shell's periodic reader groups retained objects by command class order
(creation order within each class, or global creation order when
unfiltered), allocating arrays outside the directory lock and taking
references under it. Each scan checks creation and removal counters to
skip rebuilding when membership is unchanged. Failed reallocations retain
the previous references, and interrupted scans preserve the last complete
rate baseline. Closing a view drops all references.
[Registry](../../runtime/obs.c) ·
[Shell reader](../../apps/os/obs-view.c)

Task registration copies the task name before scheduling, and scheduler
slot storage persists for the whole boot. Readers verify admission and
incarnation with acquire loads before and after loading atomic execution
state, effective priority, and affinity (paired with release stores on slot
updates), returning `-ENOENT` on closed slots or incarnation mismatches.
Idle cleanup revokes task records without taking a mutex, and socket close
and USB detach withdraw their records before freeing driver state.
[Scheduler metadata and lifetime](../../kernel/scheduler/freertos_registry.c)

The OS binds each publisher to its registered object. `ss_app_obs_register()`
prefixes the linked application name automatically so an application can
update and retire only its own subtree. Registration copies the schema and
sizes storage from declared field capacities, rejecting invalid names,
types, units, overflow, or oversized values. Publication copies values
without allocating memory, and application teardown retires its objects.
[Application model](../application-guide.md)

Mutable service records use a lock-free sequence lock (seqlock) with one
serialized producer. The writer stores an odd sequence number, issues a
release fence, writes atomic payload words and timestamp (including packed
string bytes), and release-stores the next even sequence. Readers
acquire-load the sequence, copy payload words, issue an acquire fence, and
recheck the sequence, accepting the snapshot only when both values are
equal and even. If a higher-priority reader interrupts a writer mid-update,
the reader returns `-EAGAIN` immediately instead of spinning, deferring to
its next deadline or waiting on a change notification.
[Snapshot reader and publisher](../../runtime/obs.c)

Core-0 owners publish during normal service transitions, while owners on
other cores publish on their own service passes. With the default elastic
pool (`SUNSTONE_A733_ELASTIC_POOL=ON`), heavy movable owners such as radio,
SSH, and MicroPython run on the elastic Cortex-A55 pool with interrupts
routed to core 0 (disabling `SUNSTONE_A733_ELASTIC_POOL` places the radio
owner and its SDIO IRQ on core 5). Readers read published memory directly
without sending cross-core requests. Consistency holds per single-owner
publication, whereas separate objects carry independent timestamps (class
scans report their first and last timestamps).
[CMake placement](../../cmake/service-mask.cmake) ·
[IRQ routes](../../apps/os/image-tables.c) ·
[SSH task](../../apps/os/ssh.c)

## CPU time and interrupt cost on cores 1–7

Shipping builds (`SUNSTONE_SYSINFO_NO_RT_TASK_TIME=ON`) charge per-task CPU
time only on core 0, while cores 1 through 7 skip task-switch accounting
hooks and still report IRQ counts, outer IRQ duration, and task inventory.
A task eligible to run on cores 1 through 7 therefore has no whole-task CPU
percentage, while its observed core-0 ticks remain readable. Setting
`SUNSTONE_SYSINFO_NO_RT_TASK_TIME=OFF` enables full multi-core timing for
measurement comparisons, which exceeds the 1 µs wake-latency allowance.
In the interleaved A733 comparison with RT task timing disabled, core 1
rose by 1.583 µs with no active reader (within its 2.917 µs base spread).
With `top` scanning every 10 ms under CPU0-tick release, cores 2, 5, and 7
exceeded the 1 µs allowance (increases of 1.167 µs vs 1.625 µs spread,
6.750 µs vs 2.875 µs, and 1.917 µs vs 0.958 µs). Switching the seven
real-time cores to local timers met the 1 µs allowance even with `top`
running, dropping core 5's worst wake from 67.458 µs to 36.500 µs (those
comparison profiles used DSU partition `0x1e` and omitted IRQ floating-point
saves, whereas default images leave L3 unpartitioned and save floating-point
state on IRQ entry).
[Scheduler board measurements](../evidence/scheduler.jsonl) ·
[Interleaved A733 runs](../evidence/sysinfo-latency.jsonl) ·
[Scheduler](../../kernel/scheduler/freertos.c) ·
[Accounting](../../runtime/obs-account.c) ·
[Radio cursor](../../apps/os/core_load.c)

Each core writes one cache-line-aligned accounting struct holding its
sequence counter, running task ID, switch-in tick, IRQ ticks in the current
slice, and outer IRQ entry tick. Each task record owns one cumulative tick
cell per hardware core (allocated at task admission so core migration
preserves totals and retained until the scheduler and last reader finish).
IRQ rows hold count and outer ticks indexed directly by private ID (32
Software Generated Interrupt and Private Peripheral Interrupt, SGI/PPI, IDs
per core) or routed Shared Peripheral Interrupt (SPI) table index. Because
each writer receives its cell pointer at dispatch, switch and IRQ updates
need no directory lookup, allocation, shared lock, atomic read-modify-write,
or interprocessor interrupt.
[Scheduler selection](../../kernel/scheduler/freertos.c) ·
[IRQ dispatch index](../../platform/a733-smp-cached/irq_table.c) ·
[Cache-line size](../../include/sunstone_cache_line.h)

- On switch-out, before the task can migrate or retire, the scheduler
  charges `now - switch_in - IRQ_ticks` to its cell and clears the running
  ID. On dispatch, it publishes the next ID and start tick and zeroes slice
  IRQ ticks (excluding selection overhead). An early return from
  `ssKernelSwitch` that keeps the same slice skips the update.
- Every non-spurious delivered IRQ (including timer, SGI, and routed SPIs)
  increments its count. Outermost entry records the entry tick, and
  outermost exit charges elapsed ticks to that IRQ ID and the current task
  slice. Nested IRQs increment their own counts while their duration is
  charged once inside the outer IRQ. Sequence updates run with local IRQs
  masked before nesting opens and after it unwinds, keeping the sequence
  even across handler execution.
  [IRQ entry and exit](../../patches/freertos-smp-asm.patch) ·
  [Partitioned IRQ exit](../../patches/freertos-partitioned-port-asm.patch)
- Readers validate the core line, task cell, and timestamp under one
  sequence, adding the active slice up to sample time (or outer IRQ entry
  while interrupted) so a non-preempted task on an isolated core accrues
  live run time. For migratable tasks, `top` sums per-core deltas over its
  interval and divides by elapsed counter ticks times 100.

The table lists additional instructions executed on cores 1 through 7 in
the linked A733 comparison image (shipping IRQ writer, core-0-only task
timing, ELF SHA-256
`38ee34334b3b9019c51fc22d136774bc65dae2fe5f8d2642ac450a7272b8fd20`). Task
switches test only the core ID. Outermost IRQs read `CNTVCT_EL0` twice
(ordered on the same core), release-store changed words, and publish with
the final even sequence.
[Counter semantics](https://support.arm.com/documentation/111180/2025-09_ASL1/AArch64-Registers/CNTVCT-EL0--Counter-timer-Virtual-Count-Register) ·
[IRQ writer and reader](../../runtime/obs-account.c)

| Path on cores 1–7 | Instructions | Writable 64-byte counter lines | Estimated cycles, A55 / A76 |
| --- | ---: | ---: | ---: |
| Task switch | 2 | 0 | 3 / 5 |
| Outermost private IRQ | 62 | 2 | 77 / 59 |
| Nested private IRQ | 31 | 1 | 42 / 32 |
| Outermost routed SPI | 85 | 2 | 109 / 72 |
| Nested routed SPI | 54 | 1 | 74 / 49 |

An outer IRQ touches one core line and one IRQ line, a nested IRQ touches
its IRQ line, the wrapper saves a 48-byte stack frame, and a routed SPI
reads two lookup lines. On core 0, charging a non-idle task switch executes
72 instructions (estimated 99 warm A55 cycles). Estimates come from LLVM 21
`llvm-mca` (`--iterations=1 --noalias=false --call-latency=1`) excluding
cache misses, pipeline contention, and system-register latencies. Board
qualification compares the worst busy wake per core (including the first
wake after a load step) across three runs per condition
([latency criterion](scheduler-realtime.md)).

## Boot and following the log

Each online core has a lock-free byte ring whose capacity is set at build
time. Every log record stores length, core ID, monotonic counter tick,
per-ring sequence number, severity level, subsystem ID, and payload bytes.
Boot initializes log RAM after zeroing `.bss`, before secondary cores
start. Early startup messages write into a sealed linear prefix sized from
declared boot events, while runtime messages wrap in the per-core rings, so
`dmesg` always shows the boot sequence followed by the oldest retained
runtime records even hours after boot. Overflow or an oversized message
increments a gap counter. Boot ROM serial output lies outside this buffer,
and RTC breadcrumbs continue to carry reset-surviving failure records.
[Board start](../../apps/os/main.c) ·
[RTC breadcrumbs](../../include/sunstone_crumb.h)

Images linking SSH default to 4,096 live log bytes per core (covering the
one-minute system-information workload of 22 SSH logins at 88 B each,
disconnects at 56–64 B, and three 48 B radio records, totaling 3,488 B on
the service core). Images without SSH default to 288 bytes per core (enough
for three radio reconnect milestones so a disconnect reason survives
reconnection). Override with `SUNSTONE_LOG_BYTES_PER_CORE` or a custom
`SS_LOG_STORAGE` declaration.
[SSH workload](../../tools/ssh_sysinfo.py) ·
[Live records](../../include/sunstone_log_owner.h)

Readers keep independent cursors. Writers serialize per ring with a
nonblocking try-claim (dropping and counting on contention), bracket whole
evictions and appends inside one seqlock update, and release-publish oldest
and end offsets. Readers verify generation before and after copying, bound
payload length against ring capacity, and resynchronize lapped cursors at
the oldest valid boundary while reporting skipped sequence ranges. Ordinary
IRQs increment counters without logging, and SSH authentication events log
via `ssh_env.log` ([SSH service setup](../../apps/os/ssh.c)).

A log follower (`log -f`) samples all core ring heads and merges records by
`(tick, core, sequence)`. It arms the core-0 publication notification and
rechecks heads before sleeping, and schedules a periodic refresh timer to
pick up remote-core activity without adding cross-core interrupts. `top`
and `watch` use absolute deadlines in the same way. Backpressure on an SSH
channel pauses log draining, and cancellation frees the cursor and timer.
[Ring wait protocol](../../network/sockring.h) ·
[Command deadlines](../../network/ssh/ssh.h)

<a id="micropython-runs-in-a-service-task-on-core-0"></a>
## MicroPython runs in a service task

The interpreter embeds **MicroPython v1.29.0** (MIT license, commit
`0fd6c573ea815774668bbb16b8e197c8822368b2`, archive SHA-256
`8072f6ad42c0e3bbfca88ed09bf8f1106ce207a39129af920f70081b8f2fe286`) using
`ports/embed`, bytecode compilation, arbitrary-precision integers, garbage
collection (GC), friendly and raw Read-Eval-Print Loops (REPLs), readline,
and SunstoneOS's FAT32 file adapter.
[Release](https://github.com/micropython/micropython/releases/tag/v1.29.0) ·
[Embed port](https://github.com/micropython/micropython/tree/v1.29.0/ports/embed) ·
[Source archive](https://codeload.github.com/micropython/micropython/tar.gz/refs/tags/v1.29.0)

Because `ports/embed` uses one global virtual machine (VM) state, the
service runs one `python` command at a time and returns busy to concurrent
invocations. In `apps/os/python-service.c`, the interpreter task `os-python`
runs at `OS_PRIORITY_PYTHON` (priority 3, matching `OS_PRIORITY_SSH` and
strictly below `OS_PRIORITY_BOARD_RADIO` at priority 4) on the elastic
Cortex-A55 pool (`os_elastic_affinity()`). Each invocation starts with
fresh globals in the SSH session's working directory, while SSH continues
servicing other channels while Python runs or garbage-collects.
[Python service](../../apps/os/python-service.c) ·
[Service priorities](../../apps/os/os-services.h) ·
[Application placement](../application-guide.md)

| Port hook | SunstoneOS binding |
| --- | --- |
| VM and GC | Allocates the image's declared GC heap from the unified allocator at start, initializes GC with real task stack bounds, and scans task stack, saved AArch64 registers, and VM roots with IRQs enabled. Refuses startup if allocation fails. Teardown closes files and registry handles, tears down the VM, and returns the heap. |
| Input and output | Binds `mp_hal_stdin_rx_chr`, `mp_hal_stdout_tx_strn`, and polling to SSH command pipes. Only `os-python` blocks on I/O. Delivers Ctrl-C as `KeyboardInterrupt` even inside compute loops, and cancels execution at a VM safe point on disconnect even if user code catches Ctrl-C. |
| Time | Derives `mp_hal_ticks_us` and `mp_hal_ticks_ms` from the monotonic 24 MHz counter and uses a registered service deadline for sleeps, waking on expiry or cancellation. |
| Scripts, files and imports | Opens `python path.py` relative to the session working directory and routes imports, `stat`, and file streams through `ss_open/read/write/lseek/stat/close` and directory iteration, preserving negated `errno`, append/truncate behavior, served root, and the microSD write fence. |
| Device access | Exposes typed read-only snapshots through the `sunstone` module. Omits `machine.mem*`, interrupt masking, native emitters, inline assembly, native `.mpy` imports, Foreign Function Interface (FFI), `uctypes`, and `bytearray_at`. Drivers keep sole MMIO and DMA ownership. |

[GC register helper](https://github.com/micropython/micropython/blob/v1.29.0/shared/runtime/gchelper_generic.c) ·
[File API](../../include/sunstone_fs.h) ·
[Service deadline owners](../../apps/os/os-services.h)

Inside MicroPython, `sunstone.iter(class_name)` yields `(path, id)` pairs,
`sunstone.schema(id)` returns field metadata, `sunstone.read(id)` returns
`(ticks, fields_dict)`, `sunstone.get(path)` looks up and reads in one
call, and `sunstone.logs(follow=False)` iterates copied log records and
gaps (with an optional refresh interval for remote cores). Retired IDs
raise `OSError(ENOENT)` and contended snapshots raise `OSError(EAGAIN)`.

```python
import sunstone

ticks, fields = sunstone.get("thermal/cpub")
if "temperature" in fields:
    print(fields["temperature"])
```

Enabling `SUNSTONE_MICROPYTHON=ON` on the returning SSH fixture adds
**209,456 bytes** of code and read-only data (181,024 B `.text`, 28,432 B
`.rodata`, 0 B `.data`, 1,920 B `.bss`, comparing ELF SHA-256 prefixes
`347696514366` and `b8d0684ea092`). `apps/ssh-shell/main.c` configures a
256 KiB GC heap per invocation, a 32 KiB worker stack, and 256 KiB per
outer stream ring.

Run upstream `mpremote` commands over SSH through the local pseudoterminal
bridge (`tools/mpremote_ssh.py`).

```sh
python3 tools/mpremote_ssh.py my-board exec 'import sunstone; print(sunstone.get("thermal/cpub"))'
```

The bridge opens `ssh -T my-board python --raw`, places a local
pseudoterminal in raw mode, and hands its slave path to `mpremote connect`,
keeping SSH diagnostics on stderr. `mp_hal_set_interrupt_char` enables
Ctrl-C during execution, and Ctrl-D at an empty raw prompt performs a soft
VM reset on the same channel.
[SSH bridge](../../tools/mpremote_ssh.py) ·
[mpremote transport](https://github.com/micropython/micropython/blob/v1.29.0/tools/mpremote/mpremote/transport_serial.py)

## Existing status interfaces

Compatibility wrappers keep return codes, freshness, and error semantics
unchanged for existing callers while observers read snapshots at the
source. Registry reads never consume a latched fault, issue a hardware
mailbox command, scan a live stack, or open a closed device.

| Existing interface | Disposition and reason |
| --- | --- |
| `ss_thermal_status`, `ss_throttled` | Wrap thermal reporting at policy publication while keeping the fast throttle check. `ss_thermal_status` currently reads policy fields independently of the packed level/deadline word. [Thermal policy](../../apps/os/thermal.c) |
| `ss_radio_status`, `ss_bluetooth_status` | Keep lifecycle calls and absent-service behavior. Radio and Bluetooth owners publish phase, HCI state, and link diagnostics without credentials. [Radio](../../apps/os/radio_scan.c) · [Bluetooth](../../apps/os/bluetooth.c) |
| `ss_cpu_topology_info`, `ss_cpu_topology`, `ss_cpu_observations` | Keep placement and boot-observation APIs. CPU registry records read immutable topology. [Topology API](../../runtime/cpu_topology_app.c) |
| `ss_clock_info` | Publish structured fields directly from the clock owner values while preserving the existing text formatter for parsers. [Formatter](../../apps/os/cpu.c) · [Example consumer](../../apps/dma-events/main.c) |
| `ss_dma_owner_stats`, `ss_storage_owner_stats` | Wrap owner counters for registry readers while keeping conditional reads, DMA geometry, and SD histograms. [DMA contract](../../include/sunstone_dma.h) · [Storage contract](../../include/sunstone_storage.h) |
| `ss_npu_queue_status`, `ss_npu_model_info`, `ss_npu_last_fault` | Keep fence polling, model sizing, and destructive mailbox fault reads. Owner publishes model counts and fault events directly. [Queue](../../runtime/npu_app_queue.c) · [Mailbox](../../runtime/npu_app.c) |
| `ss_serial_info`, `ss_i2c_info`, `ss_gpio_info`, `ss_pwm_info` | Keep port and fault diagnostics, publishing changes at the owner. GPIO and PWM queries go through the owner command path. [Serial](../../apps/os/serial.c) · [I²C](../../apps/os/i2c.c) · [Header I/O](../../apps/os/hio.c) |
| `ss_usb_serial_stats` | Wrap per-port stats on attach, service, and detach for public header and capture checks. [USB serial owner](../../drivers/usb/host/serial.c) · [Capture check](../../checks/usb-serial-capture.c) |
| `struct ss_g2d_info`, `struct ss_rtc_info` | Keep operation proof records returned by `ss_g2d_open()` and `ss_rtc_open[_with]()` while each owner publishes observable fields. [G2D](../../include/sunstone_g2d.h) · [RTC](../../include/sunstone_rtc.h) |
| `ulSunstoneControlStatsRead`, `ss_latency_snapshot` | Keep synchronized benchmark reads. Live health relies on owner publication at measured deadlines and reports unavailable otherwise. [Control contract](../../include/sunstone_control.h) · [Latency recorder](../../runtime/latency.c) |
| `core_load_take`, `ulSunstoneIrqCount` | Replace shared deltas with cumulative task, core, and IRQ samples. Keep the radio timeline's private cursor and benchmark IRQ-bin format. [Radio timeline producer](../../apps/os/board-radio.c) · [IRQ measurement](../../runtime/irq_count.c) |
| `stcp_info`, `ss_heap_peak`, `struct umem` | Keep TCP query, C heap high-water call, and allocator. Copy live socket stats and publish ledger totals on committed changes. [TCP](../../network/tcp/tcp.c) · [Heap](../../runtime/newlib.c) · [Ledger](../../include/umem.h) |

## Qualification

Host console and setup tests cover command dispatch and settings updates
with modeled owners, while the board runner exercises physical USB0 halt,
result readback, and return to FEL. Separate records cover SSH telemetry
and scheduler latency comparisons. Next local USB qualification should read
boot and application health before Wi-Fi starts and confirm that a
timed-out streaming command frees the console for the next command.
[Host console check](../../checks/ssh-console.c) ·
[Host diagnostics check](../../checks/ssh-info.py) ·
[Board runner stop and readback](../board-runner.md#an-os-bench-run-ends-over-usb0)

The returning A733 SSH session at commit `68cb6a38d` exercised the
registry, streams, card script, and raw REPL, running 6,207 garbage
collections while the host verified 196,608 echoed bytes over Wi-Fi in
500 ms before restoring starting free memory, closing the card, and
returning to FEL with rails restored.
[SSH run and card capture](../evidence/system-information.jsonl)

The scheduler comparison fixture measured accounting and active `top` at
`8b6e2ce12` against `b8af0e94b` under identical workload, placement, and
clock points.

| Capability | Host check | Physical check |
| --- | --- | --- |
| 1. Registry, application publication, and `ps`, `sensors`, `lsdev`, `free` | Compare shell and C SDK reads against owner values. Race updates, task deletion/reuse, and app teardown with two readers. Check empty/oversized schemas, short buffers, and stale thermal rows. | Match task IDs and names to fixture tasks, five sensor rows and cooling state to policy samples, device rows to linked services, and ledger changes to known allocations and releases. |
| 2. Always-on task and IRQ accounting | Exercise no-switch, nested IRQ, unbroken slice, migration, and retirement against an explicit tick timeline. Inspect production and measurement ELFs for hook coverage, instruction count, cache-line layout, and masks. | Run scheduler latency with no reader (base vs accounting) and measure hook cycles on A55 and A76 separately. Omit RT per-task timing if the 1 µs allowance fails while keeping task inventory. |
| 3. Active `top`, RT health, and accelerator utilization | Two readers at different intervals recover exact deltas. Overlapping jobs count one busy interval. Missing sources report unavailable. | Run the accounting image with `top` scanning all seven RT cores against its idle-reader control and original base, qualifying only the measured reader cadence. |
| 4. Streams, log, navigation, and device/network commands | Drive shell and `exec` via OpenSSH, testing ring wrap, stalled windows, early pipe exit, dropped/oversized logs, disconnect, storage refusal, DNS/ICMP timeouts, and supervisor reboot. | Attach after boot, observe boot prefix and live events, pipe a file, inspect USB/clock/rail/link state, resolve DNS, and receive ICMP echo from the fixture peer. |
| 5. Embedded MicroPython | Compare typed Python reads with C reads, force GC with live stack/register roots, interrupt compute loops, test soft restart, confirm raw MMIO APIs are absent, and test raw REPL. Record link-size delta. | Run a card script reading the same object as the shell, force GC during radio traffic, interrupt it, and attach via `mpremote_ssh.py`, confirming progress, deadlines, heap return, and output. |

The comparison script alternates base and candidate three times with the
reader idle and repeats three times with the reader active (passing active
controls via `--top-base` in
[apps/latency/compare-sysinfo.py](../../apps/latency/compare-sysinfo.py)).
For each core 1 through 7 independently, the candidate's worst busy wake
across the three runs (including the first wake after the load step) must
stay within 1 µs of that core's base maximum, with core 0 reported
separately. Any active-reader mode that misses that criterion is withheld
from qualification.
[Scheduler latency](scheduler-realtime.md) ·
[Acceptance rule](../handoff.md#decisions-for-the-owner)
