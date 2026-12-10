# System information for applications, the shell and MicroPython

**Proposed for approval.** A device owner publishes what it knows when it learns it. An application watching a
temperature, the SSH command `sensors` and a Python script all read the same signed value, unit and sample time.
Reading a rail neither acquires a lease nor starts a PMIC transaction. Operations such as sending a ping or opening
a file go to the owner through its ordinary interface. The registry, the new commands and the interpreter are
designs. The existing SSH engine already runs commands. [Shell and command sources](ssh.md#the-shell-runs-stream-commands)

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
| `cpu/<core>`, `task/<id>` | Boot topology supplies core type (enum). The generic timer supplies counter frequency (Hz). Task registration supplies name (string), initial priority and initial affinity mask (unsigned, unitless). The scheduler supplies execution state (enum). Per-core slices supply run time (unsigned ticks), including idle tasks. |
| `irq/<core>/<intid>`, `rt/<core>/<path>` | The interrupt port supplies entry count and outer interrupt time (ticks). A measured release path supplies sample count, worst wake and absolute period jitter (ns), and missed declared deadlines (count). Path and epoch distinguish ISR entry, task wake and benchmark phase. |
| `device/<instance>`, `usb/<port-path>` | Linked service declaration, grant and owner supply class, admitted/open/fault state and last fault code. The USB host publishes attachment generation, bus/port, descriptor class, vendor and product IDs at enumeration. A linked controller and a device attached to it are different objects. |
| `thermal/{cpub,ddr,npu,cpul,gpu}`, `clock/<domain>`, `rail/<output>` | Thermal policy supplies temperature (signed m°C), level and freshness. Clock and rail owners publish last verified rate (Hz), source, enabled state and voltage (µV) where known. Distinguish a programmed setpoint from a measured supply voltage. |
| `mem/ledger`, `mem/heap`, `mem/large-<index>` | Allocator publishes usable, free and metadata bytes from one accounting update. The C heap reports its break high-water mark in bytes. Session regions report capacity in bytes and loader state. Heap and region reservations already count against the ledger. |
| `net/wifi0`, `socket/<id>`, `bt/hci0` | Radio/network owner supplies station phase, link state, traffic bytes and TCP state, acknowledged bytes and smoothed RTT (µs). Bluetooth owner supplies controller state, link count and faults. Publish link and traffic diagnostics without credentials or key material. |
| `accel/{gpu0,npu0,video-decode0,video-encode0,dma0}` | Each engine owner supplies admitted state, submissions, completions, faults and cumulative busy ticks where it observes start and completion. Count elapsed time since the first active job, including the open interval at sample time. Close the interval on the last completion. Label queued-to-complete occupancy separately where hardware execution time is unavailable. |
| `app/<linked-app>/<instance>` | The application declares field names, types and units. For example, a controller can publish completed cycles (unsigned count) and last cycle duration (unsigned ns). The shell needs no application-specific code. |

The image supplies static descriptors from its linked service/start and interrupt route tables. CPUs come from the
boot topology, regions from the session, tasks and sockets from creation, and USB devices from enumeration.
An ungranted service can report its admission state without probing hardware. Counts come from these sources.
Each dynamically registered object acquires its own storage. Allocation failure is reported at registration.
[Image tables](../../apps/os/image-tables.c) · [CPU topology](../../runtime/cpu_topology_app.c)

## C calls, publication and lifetime

The proposed SDK uses plain task-context calls. An application can open a temperature once and read it into its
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
Task registration copies the name before scheduling. Task execution state already has an atomic field in the
scheduler. To sample it, take the directory lock, check that the entry is live and pin its scheduler handle and
incarnation before unlocking. A closed handle or mismatched incarnation returns `-ENOENT`. Copy the field and release
the pin before returning. Scheduler deletion closes pin admission. Deferred cleanup withdraws the entry under its
directory lock before freeing or reusing the handle storage. Socket close and USB detach
withdraw their publications before freeing their own state.
[Scheduler pin, close and drain contract](../../kernel/scheduler/freertos_registry.h)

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
notification after arming it and rechecking the sequence. Reads never spin on a preempted writer. [Sequence protocol in core_load.c](../../apps/os/core_load.c)

Core 0 owners publish at normal service transitions. An owner placed elsewhere writes its own snapshot at its
existing completion or service pass. In particular the radio build places the radio/network owner and its SDIO IRQ
on core 5. SSH uses the service mask. Core 0 reads these publications without requesting a sample on the other core.
The SDK reads the same memory. Snapshot consistency covers one owner publication. Task state, per-core counters and
different objects can have different sample times. A class scan carries its first and last sample times.
[CMake placement](../../cmake/service-mask.cmake) · [IRQ routes](../../apps/os/image-tables.c) · [SSH task](../../apps/os/ssh.c)

## CPU time and interrupt cost on cores 1–7

The existing radio and SSH-shell images wrap the switch and IRQ handlers. On a secondary core the switch wrapper
already executes `ISB; MRS CNTVCT_EL0` when the TCB changes, then discards the result. Its IRQ wrapper forwards
directly. Core 0 searches fixed task and IRQ arrays and shares the last-report cursor with its consumer.
A separate IRQ measurement build increments a per-core counter with a relaxed store and merges high IDs into its
last bin. Neither layout sizes a system-wide registry. [Wrappers](../../apps/os/core_load.c) ·
[Image link options](../../cmake/a733-os.cmake) · [Diagnostic IRQ counts](../../runtime/irq_count.c)

Each core writes one aligned accounting line containing sequence, running task ID, switch-in tick, IRQ ticks in
the current slice and outer IRQ entry tick. The task's observation record owns a cumulative tick cell for each eligible core.
The cells survive until the scheduler stops charging them and the last reader closes. Distinct writers occupy
distinct cache lines. Reserve cells before admitting a new affinity and retain earlier
cells until retirement so migration preserves the total. IRQ rows hold count and outer ticks, indexed directly by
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

The table estimates **added accounting work** from a core with no instrumentation. “Lines” counts distinct writable
64-byte telemetry lines. Selecting a task also reads its accounting address from the scheduler descriptor. An SPI
needs the existing route index, whose lookup can touch another read-only line. The cost assumes these addresses
are already available. It excludes the scheduler's own data, instruction fetches and stack spills.
The cycle estimates use LLVM 21 `llvm-mca` for one execution of each straight-line update, with operands addressed,
`-noalias=false`, and separate Cortex-A55 and Cortex-A76 models.

| Event | Added work | Lines | Estimated cycles, A55 / A76 |
| --- | --- | ---: | ---: |
| Switch out and dispatch | Two ordered counter reads. Charge and stop the old slice, then start the new one. | 2 (core and outgoing task) | 40 / 36 |
| Outer IRQ, entry and exit | Two ordered counter reads. Count the IRQ, add elapsed ticks to the slice and the IRQ row. | 2 (core and ID) | 52 / 45 |
| Nested IRQ | Count by ID with a relaxed load, add and store. | 1 | 8 / 9 |

Each timed update models eight instructions for sequence open, fence, timestamp and sequence close
(`ldr/add/str/dmb ish/isb/mrs/add/stlr`). Charging the outgoing slice adds seven instructions and dispatch adds two,
using paired loads/stores for adjacent words. IRQ entry adds four and exit adds nine. The model gives 25 + 15
and 21 + 15 cycles for a switch, respectively. Board barrier latency, pointer loads, routing branches, any additional
masking, cache refills and invalidations from readers require measurement. Even a read from core 0 can make the next
store by core 6 reclaim its line. The physical criterion applies with and without active readers.

## Boot and following the log

Each online core has a byte ring whose capacity comes from the image declaration. A record has byte length, core,
monotonic counter tick, per-ring sequence, level, subsystem and a variable-length payload. Boot initializes
image-reserved RAM after BSS setup, before the first instrumented OS start and before secondary writers run.
Start records use a linear prefix sized from the image's declared boot events and their encoded sizes. Seal it at
the end of startup and retain it for this boot. Runtime records wrap in the declared remainder. `dmesg` starts with
the sealed prefix and the oldest retained runtime record even on the first login hours later. Overflow or an
oversized record produces a counted gap. Earlier ROM output is outside this capture. RTC breadcrumbs continue to
carry reset-surviving progress and fault state. [Board start](../../apps/board/main.c) · [RTC breadcrumbs](../../include/sunstone_crumb.h)

Readers have independent cursors. Serialize task writers on a ring with a nonblocking try-claim for one append.
A writer that cannot claim the ring increments an atomic drop counter and returns. Each cursor reports the change
since its last read separately from overwritten records. The writer brackets eviction of whole records and append with one
sequence update, copying atomic words and release-publishing oldest and end offsets. Readers validate the generation
after copying a fixed header and again after copying the record. They bound the payload by the captured committed
span and ring capacity before using the length. A lapped cursor resumes at the validated oldest
boundary and reports its missing sequence range. Ordinary IRQs only update counters. The owner logs their faults
on completion. Wire the SSH engine's optional `ssh_env.log` into this path. The board service currently leaves it
unset. [SSH service setup](../../apps/os/ssh.c)

A follower drains the retained records through a sampled head on each core, merging by (tick, core, sequence) within
that batch. A late publication appears in a later batch. It arms the core 0 publication notification and rechecks
the heads before sleeping, using the ring protocol's publish/check ordering. Remote writers need no new wake to
core 0. For remote-only activity, `log -f` schedules a refresh at the reader's requested interval even on a quiet
connection. The caller supplies the interval or uses the shell session's declared refresh period.
`top` and `watch` likewise use absolute service deadlines. A blocked SSH window pauses consumption.
Cancellation releases the cursor and deadline. [Ring wait protocol](../../network/sockring.h) · [Command deadlines](../../network/ssh/ssh.h)

## MicroPython runs in a service task on core 0

Use upstream **MicroPython v1.29.0**, MIT, commit `0fd6c573ea815774668bbb16b8e197c8822368b2`. Start with
`ports/embed`, which builds the interpreter into an existing C program. Enable the bytecode compiler, integer
arithmetic wide enough for the registry counters, GC, and the shared friendly and raw REPL code. Build the REPL,
readline and filesystem glue from the same tag. The embed package alone contains the core and GC helper.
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
| Scripts, files and imports | `python path.py` opens the path relative to the session directory. The import/stat and file stream hooks use the SD owner binding to `ss_open/read/write/lseek/stat/close` and its directory iterator. Preserve negated errno, append/truncate semantics, served root and session write grant. Unsupported seeks report an error. |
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

Estimate roughly **250 KiB of linked code and read-only data** for planning. Upstream gives 256 kB as a compact
compiler/runtime example. AArch64 code, enabled modules, interned strings and the file adapter change that figure.
Measure the difference in `.text` and `.rodata` between otherwise identical images at the first target link.
Report stack, writable image data and GC heap separately. [Upstream footprint](https://micropython.org/)

For `mpremote`, offer `ssh -T board python --raw` as an authenticated, byte-transparent exec channel. The host
can bridge its stdin/stdout to a local raw pseudoterminal and pass the slave path to `mpremote connect port:<path>`.
The bridge keeps SSH diagnostics on stderr and disables echo, newline translation and software flow control.
In raw mode the interpreter receives control bytes unchanged. It enables Ctrl-C during execution through
`mp_hal_set_interrupt_char`. Ctrl-D at an empty raw prompt restarts the VM and emits the upstream soft-reset
banner on the same channel. Check raw paste, EOF and reconnect before advertising this transport. [mpremote transport](https://github.com/micropython/micropython/blob/v1.29.0/tools/mpremote/mpremote/transport_serial.py)

## Existing status interfaces

A compatibility wrapper preserves return values, grants, freshness and error behavior for existing callers.
Observers read data at its source. In particular, a registry read cannot consume a fault, issue a mailbox request,
scan a live stack or open a device.

| Existing interface | Disposition and reason |
| --- | --- |
| `ss_thermal_status`, `ss_throttled` | Wrap thermal reporting at policy publication. Keep the fast throttle test. `ss_thermal_status` currently collects policy fields independently of the packed level/deadline word. [Thermal policy](../../apps/os/thermal.c) |
| `ss_radio_status`, `ss_bluetooth_status` | Keep the application lifecycle calls and their absent-service behavior. Publish phase/failure from the radio owner and granted HCI state from the Bluetooth owner. The radio status alone contains no TCP or station traffic counts. [Radio](../../apps/os/radio_scan.c) · [Bluetooth](../../apps/os/bluetooth.c) |
| `ss_cpu_topology_info`, `ss_cpu_topology`, `ss_cpu_observations` | Keep the placement and boot-observation APIs. Read immutable topology for CPU records. [Topology API](../../runtime/cpu_topology_app.c) |
| `ss_clock_info` | Replace text as the telemetry source. Publish from the owner values used by its formatter. Keep the existing line format for applications and fixtures that parse it. [Formatter](../../apps/os/cpu.c) · [Example consumer](../../apps/dma-events/main.c) |
| `ss_dma_owner_stats`, `ss_storage_owner_stats` | Wrap owner counters for registry readers. Keep the application's conditional reads, DMA result geometry and SD histogram for diagnostics. The read-only SD loader exposes its stats after close. [DMA contract](../../include/sunstone_dma.h) · [Storage contract](../../include/sunstone_storage.h) |
| `ss_npu_queue_status`, `ss_npu_model_info`, `ss_npu_last_fault` | Keep fence polling, model sizing and the destructive mailbox fault read. Publish model counts and fault events at the owner. Model info can itself need a mailbox round trip. [Queue](../../runtime/npu_app_queue.c) · [Mailbox](../../runtime/npu_app.c) |
| `ss_large_status` | Keep region readiness for application control flow. Mirror state and capacity by session index. [Large region service](../../apps/os/large.c) |
| `ss_serial_info`, `ss_i2c_info`, `ss_gpio_info`, `ss_pwm_info` | Keep port and fault diagnostics. Publish from the owner when it records a change. GPIO and PWM info go through the owner command path. [Serial](../../apps/os/serial.c) · [I²C](../../apps/os/i2c.c) · [Header I/O](../../apps/os/hio.c) |
| `ss_usb_serial_stats` | Wrap per-port stats at attach/service/detach. The public header and capture/lifetime checks consume this interface. [USB serial owner](../../drivers/usb/host/serial.c) · [Capture check](../../checks/usb-serial-capture.c) |
| `struct ss_g2d_info`, `struct ss_rtc_info` | Keep the proof returned by `ss_g2d_open` and `ss_rtc_open[_with]`. These are records returned by operations. The respective owner publishes the observable fields. [G2D](../../include/sunstone_g2d.h) · [RTC](../../include/sunstone_rtc.h) |
| `ulSunstoneControlStatsRead`, `ss_latency_snapshot` | Keep synchronized benchmark reads. The control stats need caller synchronization and the latency snapshot copies per-core results. Live health needs an owner publication at a measured release/deadline. Report unavailable in images without that source. [Control contract](../../include/sunstone_control.h) · [Latency recorder](../../runtime/latency.c) |
| `core_load_take`, `ulSunstoneIrqCount` | Replace shared deltas with cumulative task/core/IRQ samples. Give the radio timeline its own cursor and preserve its record format; keep diagnostic IRQ-bin semantics for benchmark consumers. [Radio timeline producer](../../apps/board/radio.c) · [IRQ measurement](../../runtime/irq_count.c) |
| `stcp_info`, `ss_heap_peak`, `struct umem` | Keep the TCP-owner query, C heap high-water call and allocator. Copy socket stats while the connection is live. Publish ledger totals at committed changes. The ledger is mutable allocator state. [TCP](../../network/tcp/tcp.c) · [Heap](../../runtime/newlib.c) · [Ledger](../../include/umem.h) |

## Delivery and qualification

Each stage has a host check and a planned physical test. Use the same returning SSH image configuration and workload
inputs for comparisons. Record build IDs, core placement, clock points, reader interval, workload and predictions
before submission. A task's CPU time and the cost of observing it are separate qualification decisions.

| Stage | Host check | Board test and expected result |
| --- | --- | --- |
| 1. Registry, application publication and `ps`, `sensors`, `lsdev`, `free` in the existing shell | Compare shell and SDK reads against owner values. Race update, task deletion/address reuse and app teardown with two readers. Check empty and oversized declarations, short buffers and stale thermal data. | One SSH run. Match task IDs/names to tasks the fixture creates, five thermal rows to the policy sample, device rows to linked/granted services and ledger byte changes to a known reservation and release. Stage 1 needs no new RT timing hooks. |
| 2. Always-on task and IRQ accounting | Exercise no-switch, nested IRQ, long unbroken slice, migration and retirement against an explicit tick timeline. Inspect the production and measurement ELFs for hook coverage, instruction count, cache-line layout and masks. | Run the scheduler latency workload with no reader, base against accounting. Measure hook cycles on both core types separately from the latency comparison. Drop RT per-task timing if the comparison fails. Keep task inventory. Qualify count-only IRQs separately if that fallback is needed. |
| 3. Active `top`, RT health and accelerator utilisation | Two independent readers at different intervals recover known deltas. Overlapping jobs count one busy interval. Check that a missing deadline source or device counter stays unavailable. | Run the same accounting image with `top` reading all seven RT cores against its idle-reader control, and compare against the original base. Report actual cadence, task/IRQ rows and service-core load. Qualify only the measured reader workload. |
| 4. Streams, log, navigation and device/network commands | Drive shell and exec with OpenSSH. Exercise wrap, stalled windows, early pipe exit, a lost/oversized log record, disconnect and storage refusal. Compare a card command to the file API. Test DNS/ICMP completion, timeout and cancellation and the supervisor reboot request in a model. | One SSH run. Attach after boot, observe an early marker, follow a later event, read a known file through a pipe, inspect USB/clock/rail/link state, resolve a test name and receive the echo reply from the fixture peer. Check redirected bytes on an authorized data partition when the storage grant permits. |
| 5. Embedded MicroPython | Run the port with a host channel and files. Compare typed fields with the C reader, force GC with live register/stack roots, interrupt a compute loop, and check cold restart, missing raw APIs and raw-REPL transfer. Record the target link delta. | One SSH run. Execute a known card script that reads the same stable registry object as the shell, force GC during radio traffic, interrupt it, then attach through the host `mpremote` bridge. Check service progress, deadlines, heap return and script output. |

For each scheduler comparison in stages 2 and 3, “run” means the prescribed set of **three runs per condition**.
For each core 1 through 7 separately, take the maximum busy-phase wake across those runs, including the first wake
after the load step. The candidate must stay at or below that core's base maximum plus 1 µs. Report core 0 too.
If active reading misses, withhold that operating condition from qualification. Code inspection cannot establish
cache interference or GC's effect on higher-priority services. Open measurements are the unloaded and observed RT
costs, interpreter footprint and service progress during GC. [Scheduler latency](scheduler-realtime.md) ·
[Acceptance rule](../handoff.md#decisions-for-the-owner)
