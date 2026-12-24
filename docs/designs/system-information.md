# System information for applications, the shell and MicroPython

A device owner publishes what it knows when it learns it. An application watching a
temperature, the SSH command `sensors` and a Python script all read the same signed value, unit and sample time.
Reading a rail neither acquires a lease nor starts a PMIC transaction. Operations such as sending a ping or opening
a file go to the owner through its ordinary interface. The SSH service uses the same reader interface as applications. [Shell and command sources](ssh.md#the-shell-runs-stream-commands)

## Diagnostics over USB

The USB0 console runs one command line per request on a local shell
channel. It starts in every OS image and works before Wi-Fi or SSH is
available. The host tool prints command output and returns the command's
exit status. Use the board's USB port identifier when more than one OS
device is attached. A queue worker holding the port precludes host access
through this command.

```sh
tools/sunstone.py usb --port P run help
tools/sunstone.py usb --port P run 'help wifi'
tools/sunstone.py usb --port P run 'wifi status'
tools/sunstone.py usb --port P run 'info app'
tools/sunstone.py usb --port P run df
tools/sunstone.py usb --port P run dmesg
```

`help` lists the command table and `help COMMAND` shows usage.
`wifi status` gives the latest radio state, including signal and channel
when known, address, reconnects and failures. `net` shows the selected
interface, SSH listener and sockets. On USB Ethernet it reads the latest
IPv4 lease from the USB owner. An unplugged adapter reports no address
even if the listener remains open. For Wi-Fi, both commands can request
a fresh publication and format the latest record after the radio owner
responds or the request deadline expires. Registry reads such as `info app`, `rt` and
`sensors` read published snapshots. Applications can publish health
records under their linked application namespace, so a robot controller
can expose its control-cycle or sensor state before network login.

Over USB or SSH, `df` shows the mounted FAT32 volume's capacity, cluster
size and estimated available space in bytes. It reports the card partition
on a card boot and the RAM volume on a bench boot. An unavailable volume
returns status 1. An unknown free count leaves the other figures visible.
The [estimate](../sd-card.md#the-storage-service) can be stale.

`dmesg` and plain `log` dump the retained log. Use `top -n N` for a
bounded series of samples. The host command defaults to a 10 s timeout,
adjustable with `run COMMAND --timeout SECONDS`. The local command table
has no application commands, card file commands or Python. `log -f`
requires SSH. [Console task](../../apps/os/console.c) ·
[Diagnostic commands](../../apps/os/ssh-info.c) · [Host console](../../tools/usb0_console.py)

For a responsive board, `halt` stops application work while keeping a
USB path for diagnostics, `reboot` requests the card boot, and
`reboot usb` requests the USB loader. A bus failure ends host
communication with that USB instance. A hung OS cannot execute a console
command. Recovery then depends on the watchdog and card boot gate, with
RTC breadcrumbs available for fault diagnosis.
[Stop and recovery](../board-runner.md#an-os-bench-run-ends-over-usb0) · [Watchdog](../watchdog.md)

## Objects and fields

An object has a class, an instance name and a boot-local, never-reused ID. For example, `thermal/cpub` names
a board sensor. A task or connection has its creation ID in its name (`task/42`, `socket/57`).
The task's display name can repeat. Reattaching a USB device at the same port gives it a new ID.
An application owns the subtree `app/<linked-app>/`. Registration rejects a duplicate live path.
Paths identify registry entries independently of the card's directory tree.

Each object declares its immutable schema at registration. A field has a name, type (unsigned or signed 64-bit
integer, Boolean, enumeration with named values, or length-delimited UTF-8 string), unit and meaning.
The schema distinguishes a cumulative counter, a gauge and a maximum since a stated epoch. A sample carries the
object ID, publication time in monotonic ticks, counter frequency and a presence bit for each field.
A missing reading prints as unavailable. A stale reading keeps its value and sample time. Fields sharing an owner's
freshness deadline carry that deadline. Readers can skip unfamiliar fields by name and type.

| Objects | Source and representative fields |
| --- | --- |
| `cpu/<core>`, `task/<id>` | Boot topology supplies core type (enum). The generic timer supplies counter frequency (Hz). Task registration supplies name (string), initial priority and initial affinity mask (unsigned, unitless). The scheduler supplies execution state (enum). Core 0 supplies run time (unsigned ticks), including its idle task. The other cores expose task inventory and IRQ counters. |
| `irq/<core>/<intid>`, `rt/<core>/<path>` | The interrupt port supplies entry count and outer interrupt time (ticks). A measured release path supplies sample count, worst wake and absolute period jitter (ns), and missed declared deadlines (count). Path and epoch distinguish ISR entry, task wake and benchmark phase. |
| `rt/partition`, `rt/class/{quiet-a55,quiet-a76,streaming-a55,streaming-a76,service}` | Boot partition plan supplies active state, declared real-time, quiet and bulk core masks, reserved L3 way groups and ways, programmed `CLUSTERPARTCR_EL1`, wake working-set bytes, and declared working-set bytes. Each class row supplies assigned core mask, L3 scheme and ways, measured busy-phase mean and maximum wake latency (ns, unavailable where unmeasured), wake cache-line footprint, and measurement conditions. |
| `device/<instance>`, `usb/<port-path>` | Linked services report `service=unstarted`, `requested`, `ready` or `failed`. Readiness survives close. [Boot-selectable services](../os-image.md#choosing-device-support) also report the task decision. Instance rows report admission at registration (`admitted`) and, where tracked, the last open/close phase (`state`) and fault. USB attachments have a generation, bus, port, route, class, vendor and product ID. |
| `thermal/policy` | The [thermal owner](thermal-owner-events.md#observing-cooling-during-a-workload) reports active trips, sensor coverage and cumulative time requesting each CPU cooling stage. |
| `thermal/{cpub,ddr,npu,cpul,gpu}`, `clock/<domain>`, `rail/<output>` | Thermal policy supplies temperature (signed m°C), level and freshness. Clock and rail owners publish last verified rate (Hz), source, enabled state and voltage (µV) where known. Distinguish a programmed setpoint from a measured supply voltage. |
| `mem/ledger`, `mem/heap` | Allocator publishes usable, free and metadata bytes from one accounting update. The C heap reports its break high-water mark in bytes. Heap reservations already count against the ledger. |
| `net/wifi0`, `socket/<id>`, `bt/hci0` | Radio/network owner supplies station phase, link state, traffic bytes and TCP state, acknowledged bytes and smoothed RTT (µs). Bluetooth owner supplies controller state, link count and faults. Publish link and traffic diagnostics without credentials or key material. |
| `accel/{gpu0,npu0,video-decode0,video-encode0,dma0}` | Each engine owner supplies admitted state, submissions, completions, faults and cumulative busy ticks where it observes start and completion. Count elapsed time since the first active job, including the open interval at sample time. Close the interval on the last completion. Label queued-to-complete occupancy separately where hardware execution time is unavailable. |
| `app/<linked-app>/<instance>` | The application declares field names, types and units. For example, a controller can publish completed cycles (unsigned count) and last cycle duration (unsigned ns). The shell needs no application-specific code. |

The GPU counts a direct compute submission when its queue returns a fence. A doorbell error can leave firmware
execution uncertain after that point. The queue retains the job until it observes completion or records a fault.
The Vulkan owner counts each accepted render, compute or transfer request once, including requests with several
firmware commands. At shutdown it records completed requests before marking outstanding work as faulted.

The image supplies static descriptors from its linked service/start and interrupt route tables. CPUs come from the
boot topology, tasks and sockets from creation, and USB devices from enumeration.
An optional service that has not started reports that state without probing hardware. Counts come from these sources.
Each dynamically registered object acquires its own storage. The directory, schemas, observation records and
task accounting cells live in the shared FreeRTOS heap, so they remain accessible across application address
spaces. A buffer supplied by a reader stays in that reader's address space. Registration reports exhaustion.
[Image tables](../../apps/os/image-tables.c) · [CPU topology](../../runtime/cpu_topology_app.c)

## C calls, publication and lifetime

The SDK uses plain task-context calls. An application can open a temperature once and read it into its
own buffer on each control cycle. Registration is a separate interface for publishers.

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

A cursor starts at zero. On the first call it captures the highest assigned ID. Each call copies the next matching
live entry in increasing ID order up to that mark. Deletion can leave a gap and new arrivals appear on the next walk.
A caller can find a path by enumeration. A read handle identifies one incarnation even if the name is reused.
Entries and buffers contain caller-owned bytes, with offsets for names, strings and enum labels. A short buffer
returns the required size (`-ENOSPC`) without a partial row or an advanced cursor. End of enumeration returns 0,
a copied entry returns 1, and an absent or retired ID returns `-ENOENT`.

A short directory lock serializes insertion, removal, enumeration and taking a reference at open.
Sampling a published record needs no directory lock. The writer owns a reference to registry storage. Retirement
removes the name, marks the record dead, and releases the writer's reference after its last publication.
Open readers keep the observation storage alive until close. A racing read can return its preceding complete sample
or report retirement. A reader cannot retain an owner's TCB, socket, driver pointer or application buffer.

The periodic shell reader groups its retained objects by the command's class order. Within each class it
keeps creation order. An unfiltered inventory keeps global creation order. The reader allocates the array
outside the directory lock and takes the references under the lock.
Each scan checks the creation and removal counters. When both are unchanged, it visits each row once and
reads the immutable field schema through its existing reference. Applications receive their own schema copy.
A membership change rebuilds the array. A failed allocation preserves the previous references, and an
interrupted scan preserves the last complete rate baseline. Closing a view releases its references.
[Registry](../../runtime/obs.c) · [Shell reader](../../apps/os/obs-view.c)

Task registration copies the name before scheduling. The scheduler keeps its slot storage for the whole boot.
A task reader checks admission and incarnation, loads the slot's atomic execution state, effective priority and
affinity, then repeats the identity check. It uses acquire loads throughout. Slot initialization and subsequent
field updates use release stores. Seeing any field from a later incarnation makes the old close visible to the
final check. A closed slot or mismatched incarnation returns `-ENOENT`. Readers leave scheduler storage
untouched. Idle cleanup revokes the observation record without taking a mutex. A directory operation unlinks it
and releases its storage after the last reader closes. Socket close and USB detach withdraw their own records
before freeing driver state. [Scheduler metadata and lifetime](../../kernel/scheduler/freertos_registry.c)

The OS binds a publisher to its object at registration. The application entry point derives its namespace from its
linked identity. It can update and retire only its own records. Registration copies the schema and sizes storage
from the declared field layout, including the publisher's declared string capacities. Reject invalid names, types,
units, size overflow and values that do not fit. A publish copies values without allocation. End of the application
retires its objects. These are SDK ownership rules for trusted linked applications. [Application model](../application-guide.md)

One serialized producer publishes each mutable service record under a sequence counter. It stores an odd sequence,
executes a release fence, writes atomic payload words and the sample time, then release-stores the next even sequence.
The reader acquire-loads the sequence, copies atomic words, executes an acquire fence and checks the sequence again.
Only equal even values validate the copy. This includes string bytes packed in atomic words. An interrupted writer
can finish when a higher-priority reader returns `-EAGAIN` on a collision. A higher-priority reader defers the retry to its next deadline or blocks on a change
notification after arming it and rechecking the sequence. Reads never spin on a preempted writer. [Snapshot reader and publisher](../../runtime/obs.c)

Core 0 owners publish at normal service transitions. An owner placed elsewhere writes its own snapshot at its
existing completion or service pass. In particular the radio build places the radio/network owner and its SDIO IRQ
on core 5. SSH uses the service mask. Core 0 reads these publications without requesting a sample on the other core.
The SDK reads the same memory. Snapshot consistency covers one owner publication. Task state, per-core counters and
different objects can have different sample times. A class scan carries its first and last sample times.
[CMake placement](../../cmake/service-mask.cmake) · [IRQ routes](../../apps/os/image-tables.c) · [SSH task](../../apps/os/ssh.c)

## CPU time and interrupt cost on cores 1–7

The shipping configuration charges task time on core 0. Cores 1–7 skip both switch hooks and expose their
interrupt counts, outer interrupt time and task inventory. A task that can run on an untimed core has no
whole-task CPU percentage. Its observed core 0 ticks remain available. The radio timeline samples core 0
with a private cursor. The benchmark IRQ recorder retains its diagnostic bins.
The comparison build sets `SUNSTONE_SYSINFO_NO_RT_TASK_TIME=OFF` to measure the cost of charging every core.
Full task timing exceeds the 1 µs wake allowance. With RT task timing disabled, the final interleaved
comparison has one no-reader miss. Core 1 increases by 1.583 µs across the three runs, within its
2.917 µs base spread. With `top` scanning every 10 ms, cores 2, 5 and 7 exceed the allowance. Core 2
increases by 1.167 µs against a 1.625 µs spread. Core 5 increases by 6.750 µs against 2.875 µs,
and core 7 by 1.917 µs against 0.958 µs. This profile releases core 5 through core 0's tick.
In the diagnostic with `top` active, local timers on the seven real-time
cores met the 1 µs allowance against the CPU0-tick controls. Core 5's worst
wake fell from 67.458 to 36.500 µs. Both profiles used DSU partition `0x1e`
and omitted IRQ FP saves. Shipped images leave L3 unpartitioned and save
FP state on IRQ entry. [Scheduler board measurements](../evidence/scheduler.jsonl)
[Interleaved A733 runs](../evidence/sysinfo-latency.jsonl)

[Scheduler](../../kernel/scheduler/freertos.c) · [Accounting](../../runtime/obs-account.c) · [Radio cursor](../../apps/os/core_load.c)

Each core writes one aligned accounting line containing sequence, running task ID, switch-in tick, IRQ ticks in
the current slice and outer IRQ entry tick. The task's observation record owns a cumulative tick cell for each hardware core.
The cells survive until the scheduler stops charging them and the last reader closes. Distinct writers occupy
distinct cache lines. Allocate a cell for each hardware core at task admission so that an affinity change preserves the total. IRQ rows hold count and outer ticks, indexed directly by
private ID (the GIC's 32 SGI/PPI IDs per core) or the routed SPI's table index.
The writer has its cell address from dispatch. The switch and IRQ updates require no directory search, allocation,
shared lock, atomic fetch-add or interprocessor interrupt. [Scheduler selection](../../kernel/scheduler/freertos.c) ·
[IRQ dispatch index](../../platform/a733-smp-cached/irq_table.c) · [Cache-line size](../../include/sunstone_cache_line.h)

- On switch-out, before the old task can move or retire, charge `now − switch_in − IRQ_ticks` to its cell and clear
  the running ID. On dispatch, publish the selected ID and start tick and clear the slice's IRQ ticks. This excludes
  time spent selecting a task. Initialize the first dispatch on each core. An early return from `ssKernelSwitch`
  that leaves the slice intact needs no update.
- Count each delivered IRQ. On outer entry record its tick. On outer exit charge the elapsed ticks to the outer ID and
  the current slice. Nested IRQs increment their own counts and their time is included once in the outer duration.
  Use the port's existing nesting depth. Exclude GIC special/spurious IDs. Cover timer and SGI paths as well as routed
  devices. The two short sequence updates run with local IRQs excluded, before nesting is enabled and after it
  unwinds. Keep the sequence even throughout handler execution and across scheduler service that can admit IRQs.
  [IRQ entry and exit](../../patches/freertos-smp-asm.patch) · [Partitioned IRQ exit](../../patches/freertos-partitioned-port-asm.patch)
- A reader validates the core's line, that core's task cell and its counter timestamp under the same sequence.
  For the running task it adds the live slice through the sample tick, or through outer IRQ entry while interrupted.
  Thus a task continuously running on an isolated core accrues observable time without a forced switch. For a
  migratable task, sum the per-core deltas over the reader's sampling interval. `top` computes CPU percentage as
  100 times the change in run ticks divided by elapsed counter ticks. Each reader keeps its own baseline by ID and
  starts a new interval on creation or counter reset.

The table gives the additional instructions executed on cores 1–7 in the linked A733 comparison image
with the shipping IRQ writer and task timing on core 0 only. Its ELF SHA-256 is
`38ee34334b3b9019c51fc22d136774bc65dae2fe5f8d2642ac450a7272b8fd20`. A switch tests the core number
at switch-out and at dispatch. An outer IRQ reads the virtual counter twice, once on each edge. Arm orders
reads of this counter on the same core. Each changed payload word gets a release store. A reader that sees
a new word synchronizes through its acquire fence and detects the writer's odd sequence or a later
publication. The final even release publishes all the fields together. [Counter semantics](https://support.arm.com/documentation/111180/2025-09_ASL1/AArch64-Registers/CNTVCT-EL0--Counter-timer-Virtual-Count-Register) · [IRQ writer and reader](../../runtime/obs-account.c)

| Path on cores 1–7 | Instructions | Writable 64-byte counter lines | Estimated cycles, A55 / A76 |
| --- | ---: | ---: | ---: |
| Task switch | 2 | 0 | 3 / 5 |
| Outermost private IRQ | 62 | 2 | 77 / 59 |
| Nested private IRQ | 31 | 1 | 42 / 32 |
| Outermost routed SPI | 85 | 2 | 109 / 72 |
| Nested routed SPI | 54 | 1 | 74 / 49 |

An outer IRQ writes one core line and one IRQ line. A nested IRQ increments the count in its IRQ line.
The wrapper saves registers in a 48-byte frame spanning one or two stack lines. A routed SPI also reads
two lookup lines. Core 0 charges a non-idle task switch under the port's existing IRQ exclusion. With
argument setup, its two accounting hooks execute 72 instructions, estimated at 99 warm A55 cycles.
[Scheduler guards](../../kernel/scheduler/freertos.c) · [IRQ route lookup](../../platform/a733-smp-cached/irq_table.c)

LLVM 21 `llvm-mca` models the executed instructions on each core type using
`--iterations=1 --noalias=false --call-latency=1`. The IRQ figures include the wrapper, the call and return,
and a successful lookup for each SPI. The common exception frame and existing handler work are outside this
count. Warm-cycle estimates omit cache refills, pipeline interference and the board's system-register
latencies. The board qualification compares the largest busy wake on each core, including the first wake,
over three runs per condition. [Latency criterion](scheduler-realtime.md)

## Boot and following the log

Each online core has a byte ring whose capacity comes from the image declaration. A record has byte length, core,
monotonic counter tick, per-ring sequence, level, subsystem and a variable-length payload. Boot initializes
image-reserved RAM after BSS setup, before the first instrumented OS start and before secondary writers run.
Start records use a linear prefix sized from the image's declared boot events and their encoded sizes. Seal it at
the end of startup and retain it for this boot. Runtime records wrap in the per-core rings. `dmesg` starts with
the sealed prefix and the oldest retained runtime record even on the first login hours later. Overflow or an
oversized record produces a counted gap. Earlier ROM output is outside this capture. RTC breadcrumbs continue to
carry reset-surviving progress and fault state. [Board start](../../apps/os/main.c) · [RTC breadcrumbs](../../include/sunstone_crumb.h)

An image with SSH reserves 4,096 live log bytes per core by default. The one-minute system-information workload
opens 22 SSH connections. Each first-attempt login uses 88 bytes. A peer disconnect uses 56 bytes and a TCP EOF uses
64 bytes. With the longer close on every connection and three 48-byte radio records, the minute needs 3,488 bytes
on the service core. Without SSH, the default is 288 bytes: the three milestones of a serving radio that loses its
link and gets it back (lost with the reason, up, address leased), so the reason outlives the reconnection. Images can set `SUNSTONE_LOG_BYTES_PER_CORE` or supply
their own `SS_LOG_STORAGE` declaration. [SSH workload](../../tools/ssh_sysinfo.py) · [Live records](../../include/sunstone_log_owner.h)

Readers have independent cursors. Serialize task writers on a ring with a nonblocking try-claim for one append.
A writer that cannot claim the ring increments an atomic drop counter and returns. Each cursor reports the change
since its last read separately from overwritten records. The writer brackets eviction of whole records and append with one
sequence update, copying atomic words and release-publishing oldest and end offsets. Readers validate the generation
after copying a fixed header and again after copying the record. They bound the payload by the captured committed
span and ring capacity before using the length. A lapped cursor resumes at the validated oldest
boundary and reports its missing sequence range. Ordinary IRQs only update counters. The owner logs their faults
on completion. SSH login and refusal messages enter the ring through `ssh_env.log`. [SSH service setup](../../apps/os/ssh.c)

A follower drains the retained records through a sampled head on each core, merging by (tick, core, sequence) within
that batch. A late publication appears in a later batch. It arms the core 0 publication notification and rechecks
the heads before sleeping, using the ring protocol's publish/check ordering. Remote writers need no new wake to
core 0. For remote-only activity, `log -f` schedules a refresh at the reader's requested interval even on a quiet
connection. The caller supplies the interval or uses the shell session's declared refresh period.
`top` and `watch` likewise use absolute service deadlines. A blocked SSH window pauses consumption.
Cancellation releases the cursor and deadline. [Ring wait protocol](../../network/sockring.h) · [Command deadlines](../../network/ssh/ssh.h)

## MicroPython runs in a service task on core 0

The port embeds **MicroPython v1.29.0**, MIT, commit `0fd6c573ea815774668bbb16b8e197c8822368b2`. It uses
`ports/embed`, the bytecode compiler, arbitrary-precision integers and GC. The friendly and raw REPLs and
readline come from the same tag. SunstoneOS supplies the file adapter.
The tagged source archive has SHA-256 `8072f6ad42c0e3bbfca88ed09bf8f1106ce207a39129af920f70081b8f2fe286`.
[Release](https://github.com/micropython/micropython/releases/tag/v1.29.0) ·
[Embed port](https://github.com/micropython/micropython/tree/v1.29.0/ports/embed) ·
[Source archive](https://codeload.github.com/micropython/micropython/tar.gz/refs/tags/v1.29.0)

A linked interpreter service runs one VM at a time because this port has one global VM state. Pin its task to
`SS_CORE(0)` below SSH (priority 3) and the radio/network owner (priority 4). Priority 2 satisfies that ordering.
A second `python` command gets busy while the VM is in use. Each invocation starts with fresh globals and its
channel's working directory. SSH continues stepping other channels while Python runs or collects.
[Service priorities](../../apps/os/ssh.c) · [Application placement](../application-guide.md)

| Port hook | SunstoneOS binding |
| --- | --- |
| VM and GC | At start take the image's declared heap bytes from the unified allocator, align for GC and call `gc_init` and `mp_init`. Use the task's real stack bounds. GC scans that task's stack, saved AArch64 registers and registered VM roots. All Python allocation, callbacks and GC run there with IRQs enabled. A startup allocation failure refuses the invocation. Teardown closes files and registry handles, deinitializes the VM and returns its allocation. |
| Input and output | Bind `mp_hal_stdin_rx_chr`, `mp_hal_stdout_tx_strn` and stream polling to the command endpoints. Only the interpreter task sleeps on input or room. Deliver Ctrl-C as a pending `KeyboardInterrupt` through the VM event hook, including in a compute loop. Disconnect wakes blocked I/O and cancels execution at a VM safe point, even if user code catches Ctrl-C. |
| Time | Derive `mp_hal_ticks_us` and `mp_hal_ticks_ms` from the monotonic counter using the port's wrap semantics. Sleep and timed waits use a registered service deadline. A VM event hook sees both expiry and cancellation. |
| Scripts, files and imports | `python path.py` opens the path relative to the session directory. The import/stat and file stream hooks use the SD owner binding to `ss_open/read/write/lseek/stat/close` and its directory iterator. Preserve negated errno, append/truncate semantics, served root and the card's write fence. Unsupported seeks report an error. |
| Device access | Expose typed reads through `sunstone`. Omit `machine.mem*`, interrupt masking, native emitters, inline assembly, native `.mpy` imports, FFI and arbitrary-address views such as `uctypes` and address-based `bytearray_at`. The driver owns MMIO, interrupts and device memory. Scripts receive copies of strings, fields and records. |

[GC register helper](https://github.com/micropython/micropython/blob/v1.29.0/shared/runtime/gchelper_generic.c) ·
[File API](../../include/sunstone_fs.h) · [Service deadline owners](../../apps/os/os-services.h)

`sunstone.iter(class_name)` yields (path, ID) pairs. `sunstone.schema(id)` returns field names, types, units
and enum labels. `sunstone.read(id)` returns a sample timestamp and a dictionary of present fields.
`sunstone.get(path)` performs lookup and read. `sunstone.logs(follow=False)` iterates copied log records and gaps.
A follower accepts a refresh interval for remote cores. Removed IDs raise `OSError(ENOENT)`, and a contended
sample can raise `OSError(EAGAIN)`. For example, this card script prints the last known temperature in millidegrees:

```python
import sunstone

ticks, fields = sunstone.get("thermal/cpub")
if "temperature" in fields:
    print(fields["temperature"])
```

The returning SSH fixture adds **209,456 bytes** of code and read-only data with
`SUNSTONE_MICROPYTHON=ON`. The otherwise identical AArch64 links add 181,024 bytes in `.text`,
28,432 in `.rodata`, zero in `.data` and 1,920 in `.bss` (ELF SHA-256 prefixes `347696514366` with
Python and `b8d0684ea092` without). The fixture declares a separate 256 KiB GC heap per invocation,
a 32 KiB worker stack and 256 KiB per outer stream ring. [Image declarations](../../apps/ssh-shell/main.c)

The bridge accepts a configured OpenSSH host followed by an upstream `mpremote` command.

```sh
python3 tools/mpremote_ssh.py my-board exec 'import sunstone; print(sunstone.get("thermal/cpub"))'
```

The bridge opens `ssh -T my-board python --raw`, puts a local pseudoterminal in raw mode and gives its slave path
to `mpremote connect`. SSH diagnostics stay on stderr. The interpreter enables Ctrl-C during execution through
`mp_hal_set_interrupt_char`. Ctrl-D at an empty raw prompt restarts the VM and emits the upstream soft-reset
banner on the same channel. [SSH bridge](../../tools/mpremote_ssh.py) · [mpremote transport](https://github.com/micropython/micropython/blob/v1.29.0/tools/mpremote/mpremote/transport_serial.py)

## Existing status interfaces

A compatibility wrapper preserves return values, freshness and error behavior for existing callers.
Observers read data at its source. In particular, a registry read cannot consume a fault, issue a mailbox request,
scan a live stack or open a device.

| Existing interface | Disposition and reason |
| --- | --- |
| `ss_thermal_status`, `ss_throttled` | Wrap thermal reporting at policy publication. Keep the fast throttle test. `ss_thermal_status` currently collects policy fields independently of the packed level/deadline word. [Thermal policy](../../apps/os/thermal.c) |
| `ss_radio_status`, `ss_bluetooth_status` | Keep the application lifecycle calls and their absent-service behavior. Publish phase/failure from the radio owner and HCI state from the Bluetooth owner. The radio status alone contains no TCP or station traffic counts. [Radio](../../apps/os/radio_scan.c) · [Bluetooth](../../apps/os/bluetooth.c) |
| `ss_cpu_topology_info`, `ss_cpu_topology`, `ss_cpu_observations` | Keep the placement and boot-observation APIs. Read immutable topology for CPU records. [Topology API](../../runtime/cpu_topology_app.c) |
| `ss_clock_info` | Replace text as the telemetry source. Publish from the owner values used by its formatter. Keep the existing line format for applications and fixtures that parse it. [Formatter](../../apps/os/cpu.c) · [Example consumer](../../apps/dma-events/main.c) |
| `ss_dma_owner_stats`, `ss_storage_owner_stats` | Wrap owner counters for registry readers. Keep the application's conditional reads, DMA result geometry and SD histogram for diagnostics. The read-only SD loader exposes its stats after close. [DMA contract](../../include/sunstone_dma.h) · [Storage contract](../../include/sunstone_storage.h) |
| `ss_npu_queue_status`, `ss_npu_model_info`, `ss_npu_last_fault` | Keep fence polling, model sizing and the destructive mailbox fault read. Publish model counts and fault events at the owner. Model info can itself need a mailbox round trip. [Queue](../../runtime/npu_app_queue.c) · [Mailbox](../../runtime/npu_app.c) |
| `ss_serial_info`, `ss_i2c_info`, `ss_gpio_info`, `ss_pwm_info` | Keep port and fault diagnostics. Publish from the owner when it records a change. GPIO and PWM info go through the owner command path. [Serial](../../apps/os/serial.c) · [I²C](../../apps/os/i2c.c) · [Header I/O](../../apps/os/hio.c) |
| `ss_usb_serial_stats` | Wrap per-port stats at attach/service/detach. The public header and capture/lifetime checks consume this interface. [USB serial owner](../../drivers/usb/host/serial.c) · [Capture check](../../checks/usb-serial-capture.c) |
| `struct ss_g2d_info`, `struct ss_rtc_info` | Keep the proof returned by `ss_g2d_open` and `ss_rtc_open[_with]`. These are records returned by operations. The respective owner publishes the observable fields. [G2D](../../include/sunstone_g2d.h) · [RTC](../../include/sunstone_rtc.h) |
| `ulSunstoneControlStatsRead`, `ss_latency_snapshot` | Keep synchronized benchmark reads. The control stats need caller synchronization and the latency snapshot copies per-core results. Live health needs an owner publication at a measured release/deadline. Report unavailable in images without that source. [Control contract](../../include/sunstone_control.h) · [Latency recorder](../../runtime/latency.c) |
| `core_load_take`, `ulSunstoneIrqCount` | Replace shared deltas with cumulative task/core/IRQ samples. Give the radio timeline its own cursor and preserve its record format; keep diagnostic IRQ-bin semantics for benchmark consumers. [Radio timeline producer](../../apps/os/board-radio.c) · [IRQ measurement](../../runtime/irq_count.c) |
| `stcp_info`, `ss_heap_peak`, `struct umem` | Keep the TCP-owner query, C heap high-water call and allocator. Copy socket stats while the connection is live. Publish ledger totals at committed changes. The ledger is mutable allocator state. [TCP](../../network/tcp/tcp.c) · [Heap](../../runtime/newlib.c) · [Ledger](../../include/umem.h) |

## Qualification

The local shell and setup host checks cover command dispatch and file
updates with modeled owners. The board runner exercises the physical USB0
path for halt, result collection and return to the loader. These checks
qualify those operations within their recorded runs. Status reads over
SSH and scheduler comparisons have separate evidence. The next local
qualification should read boot and application health over USB before
Wi-Fi is available, then verify that a timed-out status stream releases
the console for the next command.
[Host console check](../../checks/ssh-console.c) · [Host diagnostics check](../../checks/ssh-info.py) ·
[Board runner stop and readback](../board-runner.md#an-os-bench-run-ends-over-usb0)

The returning A733 SSH session at `68cb6a38d` exercises the registry, streams, card script and raw REPL. Its script performs
6,207 garbage collections while the host verifies 196,608 echoed bytes over Wi-Fi in 500 ms. The session
recovers its starting free memory, closes the card and returns to FEL with the rails restored.
[SSH run and card capture](../evidence/system-information.jsonl)

The scheduler fixture measures accounting and the active reader at `8b6e2ce12` against main
`b8af0e94b`, with the same workload, placement and clock points in each condition.

| Capability | Host check | Physical check |
| --- | --- | --- |
| 1. Registry, application publication and `ps`, `sensors`, `lsdev`, `free` in the existing shell | Compare shell and SDK reads against owner values. Race update, task deletion/address reuse and app teardown with two readers. Check empty and oversized declarations, short buffers and stale thermal data. | Match task IDs/names to tasks the fixture creates, five sensor rows and the cooling request to the policy sample, device rows to linked/granted services and ledger byte changes to a known reservation and release. |
| 2. Always-on task and IRQ accounting | Exercise no-switch, nested IRQ, long unbroken slice, migration and retirement against an explicit tick timeline. Inspect the production and measurement ELFs for hook coverage, instruction count, cache-line layout and masks. | Run the scheduler latency workload with no reader, base against accounting. Measure hook cycles on both core types separately from the latency comparison. Drop RT per-task timing if the comparison fails. Keep task inventory. Qualify count-only IRQs separately if that fallback is needed. |
| 3. Active `top`, RT health and accelerator utilisation | Two independent readers at different intervals recover known deltas. Overlapping jobs count one busy interval. Check that a missing deadline source or device counter stays unavailable. | Run the same accounting image with `top` reading all seven RT cores against its idle-reader control, and compare against the original base. Report actual cadence, task/IRQ rows and service-core load. Qualify only the measured reader workload. |
| 4. Streams, log, navigation and device/network commands | Drive shell and exec with OpenSSH. Exercise wrap, stalled windows, early pipe exit, a lost/oversized log record, disconnect and storage refusal. Compare a card command to the file API. Test DNS/ICMP completion, timeout and cancellation and the supervisor reboot request in a model. | Attach after boot, observe an early marker, follow a later event, read a known file through a pipe, inspect USB/clock/rail/link state, resolve a test name and receive the echo reply from the fixture peer. Check redirected bytes on an authorized data partition when the storage grant permits. |
| 5. Embedded MicroPython | Run the port with a host channel and files. Compare typed fields with the C reader, force GC with live register/stack roots, interrupt a compute loop, and check cold restart, missing raw APIs and raw-REPL transfer. Record the target link delta. | Execute a known card script that reads the same stable registry object as the shell, force GC during radio traffic, interrupt it, then attach through the host `mpremote` bridge. Check service progress, deadlines, heap return and script output. |

The scheduler comparison alternates the base and candidate three times with the reader idle, then repeats
the same sequence with the candidate reader active. Each condition uses the controls measured beside it.
The comparison tool accepts the three controls for the active reader through `--top-base`.
[Comparison tool](../../apps/latency/compare-sysinfo.py)
For each core 1 through 7 separately, take the maximum busy-phase wake across those runs, including the first wake
after the load step. The candidate must stay at or below that core's base maximum plus 1 µs. Report core 0 too.
If active reading misses, withhold that operating condition from qualification. The SSH fixture counts completed
collections and byte-verified radio transfers in the collection window. The scheduler records each core's worst
busy wake with the reader idle and with it scanning. [Scheduler latency](scheduler-realtime.md) ·
[Acceptance rule](../handoff.md#decisions-for-the-owner)
