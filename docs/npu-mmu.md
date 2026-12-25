# Native NPU page-table construction

The Neural Processing Unit (NPU) Memory Management Unit (MMU) builder is
implemented, host-tested with an independent page-table walker, and linked into
the integrated OS image ([`cmake/sunstone-os-core.cmake`](../cmake/sunstone-os-core.cmake))
that runs on both boards ([NPU status](status/npu.md)). Injected descriptor and
command address MMU faults have been exercised and recovered on hardware. The
builder itself performs offline table construction only and makes no
Memory-Mapped I/O (MMIO) accesses.

The A733 NPU operates in a private 32-bit device virtual address space,
independent of the CPU stage-1 page tables and system Direct Memory Access
(DMA) controllers. The builder translates command, weight, scratch, and tensor
buffers from device virtual addresses to 40-bit physical RAM addresses. See the
[NPU overview](npu.md) for the surrounding driver and application runtime.

## Address translation and table placement

The [interface](../include/a733_npu_mmu.h) accepts caller-supplied
`struct a733_npu_region` arrays describing physical ranges, device virtual
addresses, page sizes, and write permissions. The
[builder](../drivers/npu/a733_npu_mmu.c) writes a 4 KiB page directory and
compact second-level leaf tables into a caller-owned arena, performing no heap
allocation and no OS calls.

| Property | Implemented behavior |
| --- | --- |
| Device virtual addresses | 32 bits, with addresses below `A733_NPU_MMU_LOW_RESERVED` (`0x100000`) always unmapped |
| Physical addresses | 40 bits, including addresses above 4 GiB |
| Page sizes | 4 KiB (`12`), 64 KiB (`16`), 1 MiB (`20`), and 16 MiB (`24`) |
| Page directory | 256 entries covering 16 MiB each, stored in the first 4 KiB of the arena |
| Table arena | 4 KiB-aligned CPU and physical bases, capacity aligned to 64 bytes |
| Upper physical address constraint | Directory and all leaf tables must share physical bits 39–32 |
| Permissions | Read-only (`writable = 0`) or readable/writable (`writable = 1`) |
| Missing entries | Non-present, exception-enabled sentinel value `2` |
| Region count | Unbounded (sized by the caller's input array) |
| Maximum arena | `A733_NPU_MMU_MAX_BYTES` (4,198,400 bytes, one 4 KiB directory plus 256 × 16 KiB leaf tables) |

Each 16 MiB directory slot selects a single page size for its entire range, so
the builder refuses regions that mix page sizes inside one 16 MiB block.
Second-level tables occupy `max(64, entries * 4)` bytes, packed sequentially
after the 4 KiB directory.

Each present leaf entry stores physical bits 31–12 directly, physical bits
39–32 in entry bits 11–4, present and exception bits in bits 1–0 (`3`), and
write permission in bit 2 (`4`). `a733_npu_mmu_build` fills `result->pd_entry`
with `((physical >> 12) << 4) | 1`, the value programmed into the NPU
page-directory register (`+0x3b4`) by the controller.

Two entry points share the same table generator.

- `a733_npu_mmu_build` accepts regions in any order and checks pairwise for
  device overlaps and writable physical aliases.
- `a733_npu_mmu_build_disjoint` is the linear-time entry point used by
  [`a733_npu_memory.c`](../drivers/npu/a733_npu_memory.c) after heapsort has
  already ordered regions by device address and proved physical disjointness.

Reserving device addresses below `0x100000` matches the vendor driver (which
reserves low pages through the internal SRAM window) and ensures unpatched
small pointer words in neural descriptors fault cleanly instead of mapping RAM.

## Ownership and refusal behavior

The caller must supply a pinned, exclusively owned arena that the NPU cannot
access during construction, and must keep the input region array stable for the
duration of the call. The builder cannot detect unadvertised CPU aliases or
verify that a physical address belongs to usable RAM.

Device virtual ranges cannot overlap. Physical aliases are permitted by
`a733_npu_mmu_build` only when both mappings are read-only. Payload mappings
cannot expose any byte of the reserved table arena, including unused tail
capacity. The arena, region array, and output `struct a733_npu_mmu_image` must
occupy disjoint CPU ranges.

All validation completes before the builder writes a single byte to the arena
or result. Invalid alignment, permissions, address overflow, low-address
violations, mixed page sizes within a 16 MiB slot, disallowed aliases, or
insufficient arena capacity return `0` without modifying either output.
Successful construction returns `1` and writes only `result->bytes` of the
arena.

Rebuilding a table offline never invalidates translations cached in a running
NPU. Before activating or changing tables on hardware, the
[memory policy](npu-memory.md) and [controller](npu-controller.md) serialize
ownership, clean the table image to the Point of Coherency, program `+0x3b4`
and `+0x388`, and run the bootstrap stream containing the Translation Lookaside
Buffer (TLB) flush. The internal SRAM virtual window (`0x400000`–`0x47ffff`) is
configured separately by bootstrap register `0x0e4e` and stays unmapped in RAM
page tables. The 40-bit device virtual-address mode is not implemented because
the A733 feature database specifies 32-bit device virtual addresses.

## Reference and adaptation

The table encoding follows the pinned board kernel (`linux-orangepi` commit
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`) under
`bsp/drivers/npu/aw_nna_vip/vip2/`.

| File | SHA-256 | Relevant implementation |
| --- | --- | --- |
| `memory/vip_drv_mmu.c` | `4f6cd9705c915682f15653ba369cc7e3674cc20a886d650b64da29fdfbf04723` | Page encoding, same-upper-byte constraint, directory alignment |
| `memory/vip_drv_mmu.h` | `970d1cc4f3f2a78224363d690b7b3e83c440267cbca299023c940304e749334d` | Table geometry, page sizes, entry flags |
| `vip_drv_hardware.c` | `c02d81df77869f2b2b3c9b96cb8390723fee3bc03b1acf3740b3ce6ebec0983f` | Page-directory register encoding |

The native implementation preserves the upstream MIT license notice and
replaces Linux allocation paths with offline caller-owned arenas and strict
admission checks.

## Focused evidence

[`checks/npu-mmu.py`](../checks/npu-mmu.py) compiles and runs
[`checks/npu-mmu.c`](../checks/npu-mmu.c) under AddressSanitizer and
UndefinedBehaviorSanitizer. The check walks generated directory and leaf tables
independently of the builder, covering every upper physical-address byte, the
final byte of the 32-bit virtual space, all four page sizes, 2,000-region
tables, low-reserved (`< 0x100000`) refusal, noncontiguous backing, read-only
sharing, guard pages, compact storage, and atomic refusal on every malformed
input.

Run the host check from the repository root.

```sh
python3 checks/npu-mmu.py --output /tmp/npu-mmu-out
```

Compile the standalone AArch64 object target after configuring a build as
described in [build.md](build.md).

```sh
cmake --build "$HOME/.cache/sunstoneos/build/qemu-virt" --target a733-npu-mmu
```

Historical object-size evidence is archived under
`~/.cache/sunstoneos/evidence/npu-mmu-20261016/`. Hardware translation and
MMU-exception recovery results are recorded in [NPU status](status/npu.md).

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/npu-mmu.md#L111-L116)
