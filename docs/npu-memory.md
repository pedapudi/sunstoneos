# Reserved NPU memory and cache publication

The NPU memory policy is **implemented** and passes a host check with separate
CPU and device memory. It compiles for AArch64. The [native adapter](npu-native.md)
also passes a FreeRTOS emulator check. The [service](npu-service.md) supplies
serialized task ownership. Board integration and physical memory transfers remain
unimplemented or untested. The policy performs no MMIO and is excluded from
default builds.

The [interface](../include/a733_npu_memory.h) binds private device page tables to
reserved command, input, output, weight, and scratch allocations. The
[implementation](../drivers/npu/a733_npu_memory.c) supplies memory publication
and completion operations for the [controller core](npu-controller.md).
Publication makes CPU-written data visible to the device before submission.
Completion makes device-written data visible to the CPU after the controller
confirms completion and bus idle.

## Admission binds CPU, physical, and device addresses

Initialization copies up to 64 buffer descriptions and sorts them by device
address. Each description includes CPU and physical bases, a device virtual
base, length, and role. Exactly one bootstrap command allocation is required.
Other roles are application commands, device-readable data that may change
between jobs (READ, such as a job input), constant device-readable data
(CONSTANT, such as descriptors and weights), and device-readable/writable data
(WRITE).

Buffer bases and lengths must align to 4 KiB. Device addresses fit 32 bits;
physical addresses fit 40 bits. CPU, physical, and device ranges must each be
disjoint, including read-only aliases. Command allocations cover the fetch window the
controller is told (the allocation size, at most 524,280 bytes; see `docs/reference-backsolve-npu.md`, "Command allocation
sized by the graph"). Device address zero and the internal-SRAM
window at `0x400000..0x47ffff` remain unmapped.

The caller supplies dedicated, pinned RAM with stable mappings and no aliases
outside the registry. Initialization checks every covered CPU page against its
declared physical address. The translation callback must verify read permission,
Normal write-back memory attributes (`0xff`), and inner shareability (`3`).
Tables and device-written buffers also require CPU write permission.
These checks cannot establish that memory belongs exclusively to the caller;
the platform must enforce allocation ownership.

The private [MMU builder](npu-mmu.md) creates 4 KiB device mappings from the copied
buffer descriptions. The table arena is excluded from payload mappings, including
unused arena capacity. Initialization checks metadata overlap and all mappings
before building tables. Refusal leaves the memory object and arena unchanged.

The broader MMU builder supports larger pages and read-only physical aliases.
This publication policy currently accepts only disjoint buffers with 4 KiB pages.
Internal SRAM uses a separate command-programmed address window in the reference
driver. Its `mmu_map_vip_sram` function reserves device addresses but does not
populate RAM page-table entries for SRAM. The device bootstrap writes that base
through load-state register `0x0e4e`; the native bootstrap already supplies
`0x400000`. This source evidence supports keeping the window absent from ordinary
RAM tables. It does not establish physical routing, access permissions, retention,
or isolation. Those properties still require qualification.

## Publication and completion retain ownership on failure

Command lookup returns the registered allocation's device base, full readable
length, and a token identifying its private description. Publication checks
that token and the bootstrap or application-command role. It rejects substituted
addresses, lengths, tokens, and MMU-image descriptions.

Before cache maintenance, publication rechecks all CPU translations, including
the entire reserved table capacity. It then walks the CPU table image and
compares every used entry and padding byte against the private registry.
The walk detects extra mappings, altered permissions or addresses, incorrect
root pointers, and modified absent entries. It does not rely on a checksum.

The bootstrap publication cleans the table image and every device-readable
allocation, and cleans and invalidates every device-written allocation.
An application-command publication requires an earlier successful bootstrap
publication of the same memory object. It cleans only READ allocations and
cleans and invalidates only WRITE allocations. The tables, command streams and
CONSTANT allocations must not change after initialization and the bootstrap
publication, so a job publication skips their maintenance; the table walk and
translation checks above still run for every job. A CPU write to a CONSTANT
allocation after the bootstrap publication is never made visible to the device.
The cache callback
must complete maintenance to the point of coherency, where CPU and device
accesses observe the same memory, and use a supported maintenance stride.
A final barrier orders publication before controller submission.

After the controller proves an event or cancellation acknowledgment and full
bus idle, completion rechecks the live CPU mappings. It invalidates every
device-written allocation and orders CPU visibility.

A service that runs several clients' models on one controller groups the
allocations by session. `a733_npu_memory_group` assigns an allocation to group
1–255 after initialization and before the bootstrap publication; allocations
start in shared group 0 and the bootstrap stream must stay there. A job
publication then maintains only READ and WRITE allocations of group 0 and of
the submitted command's own group, and its completion invalidates only those
WRITE allocations. Without this, one session's completion would invalidate
another session's working pool while that session's client is clearing it,
and the invalidation would discard the client's dirty lines. The bootstrap
publication and its completion still maintain every allocation. Objects that
never assign a group keep the behavior described above. The controller still
requires result consumption before releasing a job; the memory policy's IDLE
state alone does not authorize reuse.

A validation or cache-operation failure latches a memory fault. Subsequent
publication, completion, command lookup, and initialization calls refuse the
instance without invoking callbacks. Partial cache maintenance retains the
entire session. External recovery must prove device quiescence before disposal.

The memory object, tables, command streams, CONSTANT payloads and allocation
descriptions remain private and immutable through successful controller close.
All buffers remain reserved for that session. READ and WRITE payload bytes may
change only when controller ownership permits CPU access. Callers must serialize operations and prevent
other CPU or device access during publication and execution.

The policy validates memory relationships, not command semantics. A native model
loader and privileged service must still validate commands, relocations,
register permissions, and termination. The native adapter supplies CPU
translation/cache callbacks and bounded timekeeping. The service supplies task
ownership; board power/clocks and watchdog recovery remain integration requirements.

## Focused evidence

The [host check](../checks/npu-memory.c) connects the real controller core,
MMU builder, and memory policy to a register model with separate CPU/device
copies. An independent device table walker resolves the published mappings.
The modeled operation copies and transforms bytes; it does not emulate NPU
commands or establish numerical inference support.

The check covers:

- Bootstrap and application submission, event arrival before bus idle, output
  visibility after idle, result consumption, shutdown, and neighboring guards.
- Physical addresses above 4 GiB, directory crossings, the final virtual page,
  read-only commands, unmapped pages, and disposal of caller metadata.
- Changed CPU mappings, missing permissions, wrong memory attributes,
  substituted commands or images, and corrupted table entries or padding.
- Cache maintenance scope: the bootstrap publication covers the tables and all
  four buffers; a later job publication covers only the READ input and WRITE
  output, or only the output when the input is CONSTANT. A job publication
  before any bootstrap publication is refused.
- Session groups: a job publication and completion leave another group's WRITE
  allocation and its CPU contents untouched, and maintain it once it joins the
  command's group. Group zero, a group above 255, the bootstrap stream, an
  unknown address, a faulted object and any assignment after the bootstrap
  publication are refused.
- Failure at each publication cache operation, failed completion maintenance,
  retained faults, and refusal without further callbacks.
- Atomic admission refusal for aliases, SRAM overlap, address overflow,
  invalid roles, insufficient command/table capacity, and invalid alignment.

The AddressSanitizer/UndefinedBehaviorSanitizer host run passes, followed by
the AArch64 target compile. No physical device request occurred. The original
evidence is under `~/.cache/sunstoneos/evidence/npu-memory-20261016/`; the
session-group cases were added later and pass with the same command. The
deleted [shared-session QEMU checks](history/npu-session-runtime-20261214.md) exercised the groups with the
native cache operations.

The AArch64 object has SHA-256
`28eaae0b88e5df8271b5396d382a3eb04e423e51116779448f3cc1a608b1124e`.
It contains 3,880 bytes of code and constants and no static data. It references
the MMU builder, `memcpy`, and `memset`. These are object measurements;
the service's separate measurements are in its implementation record. Physical
publication latency remains unmeasured.

Reproduce the focused host check with:

```sh
clang-21 -std=c11 -O1 -g -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -Iinclude \
  checks/npu-memory.c drivers/npu/a733_npu_memory.c \
  drivers/npu/a733_npu_mmu.c drivers/npu/a733_npu_controller.c \
  -o /tmp/npu-memory-check
/tmp/npu-memory-check
```

After configuring the AArch64 toolchain as described in [build.md](build.md),
compile the isolated object with:

```sh
cmake -S . -B "$HOME/.cache/sunstoneos/build/qemu-virt"
cmake --build "$HOME/.cache/sunstoneos/build/qemu-virt" --target a733-npu-memory
```
