# Reserved NPU memory and cache publication

The Neural Processing Unit (NPU) memory policy is implemented, host-checked
with separate CPU and device memory copies, and linked into the integrated OS
image ([`cmake/sunstone-os-core.cmake`](../cmake/sunstone-os-core.cmake)) that
runs on both boards ([NPU status](status/npu.md)). The
[native adapter](npu-native.md) binds its callbacks to AArch64 translation and
cache instructions, and the [FreeRTOS service](npu-service.md) serializes task
ownership. The memory layer itself performs no Memory-Mapped I/O (MMIO) and no
dynamic heap allocation.

The [interface](../include/a733_npu_memory.h) binds private NPU page tables to
caller-reserved command, input, output, weight, and scratch buffers. The
[implementation](../drivers/npu/a733_npu_memory.c) supplies memory publication
and completion maintenance for the [controller core](npu-controller.md).
Publication validates mappings and tables and flushes CPU-written data to
memory before the controller triggers hardware. Completion invalidates
device-written buffers after the controller confirms hardware completion and
full bus idle.

## Admission binds CPU, physical, and device addresses

`a733_npu_memory_init` accepts an arbitrary number of `struct a733_npu_buffer`
entries. The caller supplies an 8-byte-aligned backing table sized by
`a733_npu_memory_tables_bytes(count)` (which holds the sorted buffer array,
per-buffer group tags, and the page-table builder's region list). On the OS
path, that table lives in kernel-private metadata allocated from the memory
ledger.

Each buffer entry specifies a CPU virtual base, a 40-bit physical base, a
byte length, a 32-bit device virtual base, a role, and an optional
`page_shift` (0 or 12 for 4 KiB pages, 16 for 64 KiB pages, or 20 for 1 MiB
pages). Six buffer roles control mapping permissions and cache maintenance.

- **`A733_NPU_BUFFER_BOOTSTRAP`.** Exactly one bootstrap command stream is
  required. Mapped read-only to the device, cleaned during the bootstrap
  publication, and at least `A733_NPU_MIN_COMMAND_BYTES` (4,096 bytes) long.
- **`A733_NPU_BUFFER_COMMAND`.** Application command stream. Mapped read-only
  to the device, cleaned once during the bootstrap publication, and at least
  4,096 bytes long.
- **`A733_NPU_BUFFER_CONSTANT`.** Immutable device-read data such as neural
  descriptors and weights. Mapped read-only to the device and cleaned once
  during the bootstrap publication.
- **`A733_NPU_BUFFER_READ`.** Per-job device-read data such as model inputs.
  Mapped read-only to the device and cleaned before every job in its group.
- **`A733_NPU_BUFFER_WRITE`.** Device-writable data such as model outputs.
  Mapped read/write to the device, cleaned and invalidated before every job in
  its group, and invalidated after completion.
- **`A733_NPU_BUFFER_SCRATCH`.** Intermediate device-writable working pools
  that the CPU never reads or writes after startup. Mapped read/write to the
  device and cleaned and invalidated once during the bootstrap publication,
  with no per-job cache maintenance.

Each buffer's CPU base, physical base, length, and device base must align to
its selected page size, and all buffers inside any 16 MiB device block must use
the same page size. Device virtual addresses below `A733_NPU_MMU_LOW_RESERVED`
(`0x100000`) and inside the 512 KiB internal Static RAM (SRAM) window
(`0x400000`–`0x47ffff`) are refused. Using an in-place heapsort
(`order_buffers`), initialization verifies that all CPU ranges, physical
ranges, and device ranges are mutually disjoint and exclude the memory object,
table arena, and backing table.

Initialization verifies every CPU page of the table arena and all buffers using
the caller's `translate` callback. Each page must map to the declared physical
address with Normal Write-Back (`0xff`) and Inner Shareable (`3`) attributes,
with CPU write permission required on the table arena, `WRITE` buffers, and
`SCRATCH` buffers. Initialization then calls `a733_npu_mmu_build_disjoint` to
populate the private [MMU tables](npu-mmu.md). Any refusal zeroes the memory
object and leaves the table arena unchanged.

Internal SRAM uses a separate command-programmed window (`0x400000`) written by
the bootstrap command stream through load-state register `0x0e4e`, so it stays
unmapped in the RAM page tables. Physical routing and ownership of that SRAM
are enforced by the [startup sequencer](designs/npu-sram-route.md).

## Publication and completion retain ownership on failure

`a733_npu_memory_command` looks up a registered bootstrap or application
command buffer by its device address and returns a `struct a733_npu_command`
carrying the device base, full buffer length, and an internal pointer token.
`a733_npu_memory_publish` validates that token, role, device base, length, and
MMU image descriptor before touching any cache line.

Before cache maintenance, publication performs two integrity checks.

1. **Live CPU translation check.** For the bootstrap publication,
   `live_mappings` rechecks the table arena and every registered buffer. For an
   ordinary job publication, it rechecks only `READ` and `WRITE` buffers.
2. **Canonical page-table walk.** `canonical` walks every 16 MiB directory
   entry, every active leaf table, and every padding byte in the table arena
   against the private sorted buffer list. Any altered mapping, permission bit,
   root pointer, or nonzero padding byte faults the memory object.

The bootstrap publication cleans the page-table image and all read-only
buffers, and cleans and invalidates all `WRITE` and `SCRATCH` buffers. An
application-command publication requires an earlier successful bootstrap
publication and maintains only `READ` (clean) and `WRITE` (clean and
invalidate) buffers in the submitted command's group and shared group 0. Tables,
command streams, `CONSTANT` buffers, and `SCRATCH` buffers are skipped on
ordinary jobs. Every cache operation must complete to the Point of Coherency
(PoC), followed by a barrier before the controller triggers hardware.

After the controller proves completion or cancellation and full bus idle,
`a733_npu_memory_finish` rechecks live mappings (all buffers for bootstrap, or
`READ` and `WRITE` buffers for an ordinary job), invalidates `WRITE` buffers in
the active group and group 0, and issues a barrier.

### Session groups isolate per-job cache invalidation

When multiple models or sessions share one controller,
`a733_npu_memory_group(m, device, group)` assigns a buffer to group `1`–`255`
after initialization and before the bootstrap publication. Every buffer starts
in shared group `0`, and the bootstrap stream must remain in group `0`. A job
publication and its finish then maintain only `READ` and `WRITE` buffers in
group `0` and in the submitted command's own group. Without grouping, finishing
one session's job would invalidate another session's `WRITE` buffer while the
CPU was actively writing to it.

### Fault retention

Any validation or cache-maintenance failure latches `A733_NPU_MEMORY_FAULT`.
Subsequent lookup, publication, completion, or initialization calls refuse
immediately without invoking callbacks, retaining all buffers until external
recovery proves hardware quiescence. All callers must serialize access to a
memory object and prevent concurrent CPU writes to device-owned buffers.

## Focused evidence

The host check [`checks/npu-memory.py`](../checks/npu-memory.py) compiles and
runs [`checks/npu-memory.c`](../checks/npu-memory.c) with AddressSanitizer and
UndefinedBehaviorSanitizer against the production memory policy, MMU builder,
and controller core. It models separate CPU and device RAM copies and uses an
independent device page-table walker.

The check verifies bootstrap and job publication, event arrival before full
idle, output visibility after idle, result reap, clean shutdown, guard pages,
physical addresses above 4 GiB, directory crossings, changed CPU mappings,
corrupted table bytes and padding, per-role cache scope (`READ`, `WRITE`,
`CONSTANT`, `SCRATCH`), session-group isolation, cache-callback failures, fault
retention, and atomic admission refusals.

Run the host check from the repository root with the project Python helper or
compile directly.

```sh
python3 checks/npu-memory.py --output /tmp/npu-memory-out
```

Or compile the standalone AArch64 object target after configuring a build as
described in [build.md](build.md).

```sh
cmake --build "$HOME/.cache/sunstoneos/build/qemu-virt" --target a733-npu-memory
```

Historical object-size evidence is archived under
`~/.cache/sunstoneos/evidence/npu-memory-20261016/`. Physical cache publication
and inference are exercised across the board runs recorded in
[NPU status](status/npu.md).

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/npu-memory.md#L155-L160)
