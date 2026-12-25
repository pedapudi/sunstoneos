# Shared range, deadline, MMIO, mapping and task-context helpers

Four header-only helper libraries consolidate low-level checks that many
native adapters and drivers previously duplicated. Each header provides
`static inline` functions whose names encode one exact semantic rule, so
callers with slightly different overflow, null, or memory-barrier rules use
distinct helpers instead of merging incompatible behaviors.

| Header | Mechanism |
| --- | --- |
| [a733_task_context.h](../include/a733_task_context.h) | Admission checks for the calling FreeRTOS task, covering Exception Level (EL), interrupt request (IRQ) mask, interrupt and critical nesting, scheduler state, and owner task |
| [a733_range.h](../include/a733_range.h) | Address-range validity, disjointness, and overlap, plus monotonic deadline samples and overflow-checked or saturating deadline sums |
| [a733_mmio.h](../include/a733_mmio.h) | 8-, 16-, 32-, and 64-bit memory-mapped I/O (MMIO) register accessors whose names state the exact memory barrier placement |
| [a733_mapping_check.h](../include/a733_mapping_check.h) | Stage-1 page-table translation checks (`AT S1E1R` and `AT S1E1W` through a callback) parameterized by memory attribute and shareability rules |

Cache-maintenance operations share `enum aarch64_cache_op` in
[aarch64_device_memory.h](../include/aarch64_device_memory.h), which
`aarch64_device_cache()` accepts. The neural processing unit (NPU) memory
callbacks in [a733_npu_memory.h](../include/a733_npu_memory.h) use that enum
directly. The direct memory access (DMA) controller's callback table defines
the same three operations as `enum a733_dma_cache`, and
`platform/a733/dma_native.c` maps each constant onto `enum aarch64_cache_op`
by name.

## Variants and their helpers

The *Files* columns count C source files under `drivers/`, `platform/`,
`apps/`, `boot/`, `runtime/`, and `include/` that call each helper,
excluding the four headers themselves. Remaining local copies are summarized
under [Remaining callers](#remaining-callers). Local range helpers were
classified by compiling each copy on the host and testing it against every
shared predicate over all combinations of 15 edge values (0 through 4,
`0x1000`, `0x1001`, the midpoint of the address space, and the top 4,097
addresses). A local function that matched one shared predicate on every
input combination is counted as a copy of it.

### Task context

Both task-context helpers mask IRQs while reading the port's per-core
interrupt-nesting and critical-section counters so a task cannot migrate
mid-read. The symmetric multiprocessing (SMP) port indexes per-core counter
pairs by the core number stored in `TPIDR_EL1` (Thread Pointer ID Register
at EL1), while the single-core port keeps one global pair. Both restore the
AArch64 interrupt-mask register (`DAIF`) before querying FreeRTOS.

| Variant | Meaning | Helper | Callers |
| --- | --- | --- | --- |
| EL1 and owner task | Refuses unless `CurrentEL` is EL1 and IRQs were unmasked on entry before masking. Then requires zero interrupt and critical nesting, a running scheduler, and `owner` as the current task. | `a733_task_context_owner_el1(owner)` | 9 files (the ADC, TWI, radio, PMIC, SPI, UART, and USB2 native adapters, `typec_native.c`, and `maintenance_watchdog.c`) |
| Any task, no EL check | Always masks and restores `DAIF`, then requires IRQs unmasked on entry, zero nesting, a running scheduler, and any current task. Does not read `CurrentEL`. | `a733_task_context_any_no_el_check()` | `platform/a733/shared_locks.c` |

Driver instance checks (such as `initialized`, `self == n`, or sealed
configuration checks) remain at each call site before calling the helper.

### Single ranges

For a range starting at `p` of length `n`, the *exclusive end* is `p + n`
and the *last byte* is `p + n - 1`. A range ending at the highest byte of
the address space (`UINTPTR_MAX`) has a representable last byte but no
representable exclusive end because `p + n` overflows.

| Variant | Meaning | Helper | Files | Example callers |
| --- | --- | --- | --- | --- |
| Exclusive end, zero allowed | `p` is non-NULL and `p + n` fits | `a733_span_excl` | 10 | `drivers/net/aic8800_*.c`, `drivers/storage/sunxi_sdio.c` |
| Exclusive end, nonempty | `p` is non-NULL, `n` is nonzero, and `p + n` fits | `a733_span_excl_nonempty` | 26 | `drivers/gpu/pvr_*.c`, `drivers/npu/nbg_*.c`, `platform/a733/gpu_memory.c` |
| Last byte, nonempty | `p` is non-NULL, `n` is nonzero, and `p + n - 1` fits | `a733_span_incl_nonempty` | 6 | `drivers/bluetooth/bt_acl.c` |
| Last byte, empty accepted | Zero `n` is accepted with any `p`, including NULL | `a733_span_incl_or_empty` | 2 | `drivers/bluetooth/bt_h4.c`, `drivers/uart/a733_uart.c` |
| Last byte, empty only when absent | Zero `n` is accepted only when `p` is NULL | `a733_span_incl_or_null_empty` | 1 | `drivers/spi/a733_spi.c` (32-bit length) |
| Containment | `[start, start + n)` lies inside `[base, base + bytes)` without forming overflowing sums | `a733_extent_within` | 3 | `contains` in `drivers/gpu/pvr_compute_programs.c`, `inside` in `pvr_compute_job.c`, and `drivers/npu/nbg_model.c` |

### Pairs of ranges

Pointer forms (`a733_ranges_*`) enforce a NULL-pointer rule, whereas extent
forms (`a733_extents_*`) operate on 64-bit integer addresses and treat
address 0 as an ordinary address. A *wrapping* range is one whose exclusive
end overflows the integer width.

| Variant | Meaning | Helper | Files | Example callers |
| --- | --- | --- | --- | --- |
| Disjoint, NULL and wrap refused | Both pointers are non-NULL, both ends fit, and no byte is shared (zero length allowed) | `a733_ranges_disjoint` | 53 | Native adapters, crypto engine driver, `drivers/usb/a733_typec.c`, and `bt_range_disjoint()` in `include/bt_memory.h` |
| Disjoint and nonempty | Same as above, plus both lengths must be nonzero | `a733_ranges_disjoint_nonempty` | 10 | `drivers/gpu/pvr_cccb.c`, `platform/a733/dma_startup.c` |
| Empty ranges are disjoint | Zero length is disjoint from everything, even NULL | `a733_ranges_disjoint_or_empty` | 1 | `bt_range_disjoint_empty()` in `include/bt_memory.h` |
| Optional second range | First range is required, and a NULL second range counts as absent and disjoint | `a733_ranges_disjoint_optional_second` | 1 | `drivers/net/aic8800_dispatch.c` |
| Fail-closed overlap | True when either end wraps or a byte is shared, with no NULL rule | `a733_ranges_overlap_or_wrap` (pointers), `a733_extents_overlap_or_wrap` (integers) | 7 | `drivers/display/*.c`, `drivers/pinctrl/a733_pins.c` |
| Fail-closed, empty never overlaps | Zero length never overlaps, and nonempty ranges fail closed on wrap or overlap | `a733_extents_overlap_nonempty_or_wrap` | 1 | `drivers/display/a733_dsi.c` |
| Disjoint, wrap refused, no NULL rule | Both integer ends fit and no address is shared | `a733_extents_disjoint_checked` | 2 | `drivers/display/a733_dp.c`, `drivers/gpu/a733_gpu_platform.c` |
| Intersection by distance | Integer intervals intersect, computed by subtraction without forming sums (zero length never intersects) | `a733_extents_intersect` | 7 | `drivers/npu/a733_npu_memory.c`, `drivers/spi/a733_spi.c`, `drivers/uart/a733_uart.c` |
| Disjoint, unchecked | Modular check `a + an <= b \|\| b + bn <= a` | `a733_extents_disjoint_prechecked` | 22 | `drivers/gpu/pvr_*.c`, `drivers/npu/nbg_assembly.c`, `platform/a733/gpu_memory.c` |
| Overlap, unchecked | Modular check `a < b + bn && b < a + an` | `a733_extents_overlap_prechecked` | 24 | `drivers/net/aic8800_*.c`, `drivers/dma/*.c`, `drivers/npu/nbg_*.c`, `runtime/device_memory_pool.c` |

The prechecked forms are valid only after the caller has already proved
that both exclusive ends fit (typically with a span check). On a wrapping
input, modular arithmetic can misclassify overlapping ranges as disjoint.

Thirty-five local helpers combine these predicates with driver-specific
structs, such as `outside()` in native adapters checking a caller buffer
against the adapter struct and its locks. Those wrappers stay local and
delegate to the shared predicate. Three one-line wrappers (`overlap` in
`drivers/spi/a733_spi.c` and `drivers/uart/a733_uart.c`, and `separate` in
`drivers/npu/nbg_assembly.c`) cast pointers to integers and call the shared
helper. One helper matches no shared predicate and stays local, the 32-bit
window check `range` in `platform/a733/cpu_entry_native.c`.

### Deadlines

| Variant | Meaning | Helper | Files | Example callers |
| --- | --- | --- | --- | --- |
| Admit a sample | Rejects a sample earlier than `*last` or at or after `deadline`, updating `*last` only on admission | `a733_deadline_admit(now, &last, deadline)` | 42 | `timely()` in `drivers/thermal/a733_thermal.c`, `drivers/crypto/a733_ce.c` |
| Store, then compare | Rejects only a backward sample and stores it so the caller can compare against multiple deadlines | `a733_monotonic_advance(now, &last)` followed by caller comparisons | 10 | `timely()` in `drivers/storage/a733_mmc_platform.c`, `drivers/usb/a733_usb2_platform.c` |
| Plain comparison | `now < deadline` with no stored sample or with extra state | none | 7 local | none |
| Overflow-checked sum | Computes `*out = now + delta` when the sum fits and rejects overflow | `a733_deadline_after(now, delta, &out)` | 53 | `drivers/usb/a733_typec.c`, `drivers/usb/a733_typec_pd.c`, `drivers/net/aic8800_*.c` |
| Saturating sum | Returns `now + delta`, clamping at `UINT64_MAX` on overflow so a saturated bound never expires | `a733_deadline_after_saturating(now, delta)` | 7 | `drivers/bluetooth/bt_avdtp.c`, `bt_hfp_ag.c`, `bt_rfcomm.c`, and `bt_sco.c` |

Callers sample the clock and handle clock-read errors before calling
`a733_deadline_admit()`. Any driver-specific fault recording or latched-error
checks remain in the caller.

### MMIO barrier placement

Native adapters order memory-mapped register reads and writes with AArch64
data synchronization barriers (`DSB SY`, full-system completion barrier) or
outer-shareable data memory barriers (`DMB OSHLD` and `DMB OSHST`, matching
Linux `readl` and `writel` ordering) together with a compiler memory
clobber. Each accessor name states its exact barrier placement.

| Variant | Meaning | Helper | Files | Example callers |
| --- | --- | --- | --- | --- |
| Fenced on both sides | `DSB SY`, then access, then `DSB SY` | `a733_mmio_readN_dsb_sy_both`, `a733_mmio_writeN_dsb_sy_both` | 49 | `read32` and `write32` in native adapters other than the PMIC adapter's `S_TWI0` accesses, plus `apps/*/native.c` |
| Completion after | Access, then `DSB SY` | `a733_mmio_readN_dsb_sy_after`, `a733_mmio_writeN_dsb_sy_after` | 29 | `platform/a733/dma_native.c` reads and the PMIC adapter's `S_TWI0` control write ([pmic-runtime.md](pmic-runtime.md)) |
| Linux `readl`/`writel` ordering (AArch64) | 32-bit read followed by `DMB OSHLD`, or `DMB OSHST` before 32-bit write | `a733_mmio_read32_dmb_oshld_after`, `a733_mmio_write32_dmb_oshst_before` | Available in header | Callers needing `readl`/`writel` ordering while keeping `a733_mmio_dsb_sy()` for completion before doorbells or DMA reads |
| Fenced sequence | `DSB SY` followed by multiple plain accesses, such as a read-modify-write | `a733_mmio_dsb_sy()` with plain accessors | 19 | Read-modify-write paths in native adapters |
| Plain | One `volatile` access with no barrier and no compiler memory clobber | `a733_mmio_readN`, `a733_mmio_writeN` | 20 | Accesses following `a733_mmio_dsb_sy()` |

One file may use multiple placements. The `DSB SY` forms compile for both
AArch64 and AArch32, the `DMB` forms compile for AArch64, and the plain
accessors also compile on the host. Register allowlists, mapping checks,
and lock checks stay with each caller.

### Mapping checks

Mapping checks verify that virtual addresses translate in hardware (via
`aarch64_device_translate()` executing `AT S1E1R` or `AT S1E1W`, or a host
model callback with the `a733_translate_fn` signature) to the expected
physical address, Memory Attribute Indirection Register (MAIR) attribute
byte, and shareability (`PAR_EL1.SH`, where 0 is non-shareable, 2 is outer
shareable, and 3 is inner shareable). Fifty-five files use these helpers.
A `struct a733_mapping_rule` configures four checks.

- `access` chooses `A733_MAPPING_READ`, `A733_MAPPING_WRITE`, or
  `A733_MAPPING_READ_WRITE`. Read-write translates read first and requires
  matching attribute bytes from both translations.
- `accept` lists one or two accepted MAIR attribute bytes (`0x00`
  Device-nGnRnE, `0x04` Device-nGnRE, `0x44` Normal Non-Cacheable, `0xff`
  Normal Write-Back), each paired with an accepted shareability bitmask
  (`A733_SH_NON`, `A733_SH_OUTER`, `A733_SH_INNER`, or `A733_SH_ANY`).
- `same_shareability` requires read and write shareability to match on a
  read-write check.
- `compare_physical` requires the translated physical address to equal the
  expected physical address.

| Rule family | Rule | Example callers |
| --- | --- | --- |
| Device registers, read and write | `READ_WRITE`, `{0x00, ANY}`, identity | `at` in `typec_native.c` |
| Device registers, write, outer shareable | `WRITE`, `{0x00, OUTER}`, identity | `device` in `drivers/video/a733_video_unit.c` |
| Device registers, one direction | `READ` or `WRITE`, `{0x00, ANY}`, identity | `platform/a733/maintenance_watchdog.c` `mappings` |
| NPU device registers | `{0x00, ANY}` or `{0x04, ANY}`, given physical address | `device_mapping` in `platform/a733/npu_native.c` |
| Write-back pools and images | `WRITE` or `READ`, `{0xff, INNER}`, identity | `memory_reservations.c`, `a733_dma_pool.c` `image`, `gpu_reserved.c` `private_image` |
| Normal-NC pool | `READ_WRITE`, `{0x44, OUTER \| INNER}`, same SH, identity | `memory_uncached.c` |
| USB2 buffers | `WRITE`, given attribute with `OUTER \| INNER` for `0x44` and `ANY` otherwise, identity | `mappings` in `drivers/usb/a733_usb2_native.c` |
| GPU output spans | `WRITE`, `{0xff, ANY}` or `{0x44, ANY}`, physical address not compared | `output_span` in `platform/a733/gpu_backend.c` |

Three walk functions cover single addresses, strided ranges, and full page
ranges.

- `a733_mapping_check()` translates one address.
- `a733_mapping_check_stride()` checks `cpu`, `cpu + step`, `cpu + 2 * step`,
  and so on below `cpu + bytes`. With an unaligned start address and a
  4,096-byte step, a trailing partial page is checked only if a stride step
  lands inside it. Pool initializers, USB2 buffer checks, and crypto
  descriptor checks use this walk.
- `a733_mapping_check_pages()` checks every 4 KiB page touched by
  `[cpu, cpu + bytes)`, starting at `cpu` and advancing to each subsequent
  page base through the final byte's page. Because all addresses in one
  4 KiB page share identical attributes, starting at `cpu` gives the same
  result as aligning down.

The NPU memory manager translates through its own callback
`a733_npu_memory_ops.translate` (which carries a context pointer for host
models) and validates each result with `a733_mapping_translation_ok()`.

## Migration rule

Replace a local helper only with a shared function whose behavior matches
for every possible input. Before migrating a copy, verify five details.

1. For ranges, check inclusive versus exclusive end, zero-length handling,
   NULL handling, wrap handling, and argument order. Most predicates are
   symmetric, so argument order matters only for
   `a733_ranges_disjoint_optional_second()` and `a733_extent_within()`. A
   local helper taking `uint32_t` lengths or addresses matches a 64-bit
   helper only over 32-bit values.
2. For deadlines, check whether `*last` advances on an expired sample and
   keep driver-specific fault recording at the call site.
3. For MMIO, preserve the exact barrier placement and compiler memory
   clobber. Weakening a barrier is a separate change that requires board
   qualification.
4. For mapping checks, verify translation order, accepted attributes,
   shareability mask, physical-address comparison, and page-walk behavior.
5. For task context, verify whether `CurrentEL` is checked, whether the
   current task is compared against a specific owner, and which instance
   checks run beforehand.

Follow four rules when applying the migration.

- When semantics match a shared helper, call it and remove the local copy.
  Keep a one-line wrapper only when binding a caller-specific argument such
  as an owner struct field.
- When semantics match no shared helper, keep the local copy. Add a new
  shared helper only when at least two callers need the same rule, give it a
  name stating the difference, and add test cases to
  [shared-helpers.c](../checks/shared-helpers.c).
- Keep migration semantics-preserving. Moving a caller to a stricter or
  looser check (for example replacing a prechecked disjointness test with
  `a733_ranges_disjoint()`, which adds NULL and wrap rejection) is a
  separate behavioral change requiring justification and module tests.
- Rebuild every target compiling the edited file and compare disassembly of
  the changed functions against the previous build. Register allocation,
  branch layout, and assertion `__LINE__` values may shift, while barrier
  instructions and the ordering of `DAIF`, `TPIDR_EL1`, and scheduler calls
  must remain identical. Run the focused checks listed by
  `python3 checks/check-index.py --changed FILE`.

## Callers

The table counts, per directory, C files calling at least one function from
each header (snapshot taken before the standalone images were retired on
2026-12-13). A file calling multiple headers is counted once in *Files*.

| Group | Files | task | range | deadline | mmio | mapping |
| --- | --- | --- | --- | --- | --- | --- |
| drivers/audio | 2 | 0 | 1 | 0 | 1 | 0 |
| drivers/bluetooth | 10 | 0 | 3 | 9 | 0 | 0 |
| drivers/camera | 1 | 0 | 1 | 1 | 0 | 0 |
| drivers/clock | 2 | 0 | 2 | 2 | 0 | 0 |
| drivers/crypto | 7 | 0 | 7 | 5 | 1 | 0 |
| drivers/display | 5 | 0 | 5 | 5 | 0 | 0 |
| drivers/dma | 7 | 0 | 4 | 2 | 1 | 0 |
| drivers/gpu | 26 | 0 | 23 | 4 | 3 | 0 |
| drivers/i2c | 2 | 1 | 2 | 1 | 1 | 0 |
| drivers/net | 13 | 1 | 12 | 8 | 1 | 0 |
| drivers/npu | 13 | 0 | 10 | 3 | 2 | 2 |
| drivers/pinctrl | 2 | 0 | 1 | 0 | 1 | 0 |
| drivers/power | 5 | 1 | 4 | 4 | 1 | 0 |
| drivers/rtc | 1 | 0 | 0 | 1 | 0 | 0 |
| drivers/spi | 3 | 1 | 2 | 2 | 1 | 0 |
| drivers/storage | 7 | 0 | 7 | 4 | 0 | 0 |
| drivers/thermal | 2 | 0 | 1 | 1 | 1 | 0 |
| drivers/uart | 3 | 1 | 2 | 1 | 1 | 0 |
| drivers/usb | 8 | 1 | 4 | 6 | 2 | 1 |
| drivers/video | 7 | 0 | 1 | 6 | 1 | 1 |
| drivers/watchdog | 1 | 0 | 0 | 1 | 0 | 0 |
| runtime/ | 1 | 0 | 1 | 0 | 0 | 0 |
| platform/ | 21 | 4 | 14 | 3 | 9 | 12 |
| include/ | 4 | 0 | 3 | 1 | 0 | 1 |
| apps/* (40 applications) | 63 | 0 | 4 | 25 | 28 | 37 |
| Total | 216 | 10 | 114 | 95 | 55 | 54 |

The four headers under `include/` that call the helpers are `bt_memory.h`
(`bt_range_disjoint()` and `bt_range_disjoint_empty()`),
`a733_camera_common.h`, `a733_dma_controller.h`, and `a733_gpu_mapping.h`.

## Remaining callers

The table below counts remaining local implementations by directory group
(groups with zero entries are omitted). The range columns scan static
helpers named `apart`, `contains`, `cpu_range`, `disjoint`, `distinct`,
`independent`, `inside`, `outside`, `overlap`, `overlaps`, `range`,
`separate`, `span`, and `valid_span`. Inline expressions such as the overlap
test in `nbg_relocate()` (`drivers/npu/nbg_relocation.c`) are excluded.
Each column tracks one category.

- *task* counts local task-context copies.
- *range* counts local range helpers that match a shared helper exactly.
- *unmatched* counts local range helpers matching no shared helper.
- *comp.* counts object-specific range helpers that take structs or combine
  multiple ranges (most delegate to a shared predicate internally).
- *sums* counts inline `x > UINT64_MAX - y` time-overflow guards.
- *mmio files* and *mmio sites* count files and statements using
  `DSB SY`-ordered volatile accesses directly.
- *AT* counts direct `aarch64_device_translate()` calls outside the shared
  mapping-check walks.
- *cache* counts direct uses of `enum a733_dma_cache` and its constants.

| Group | task | range | unmatched | comp. | sums | mmio files | mmio sites | AT | cache |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| drivers/audio | 0 | 0 | 0 | 0 | 2 | 0 | 0 | 0 | 0 |
| drivers/bluetooth | 0 | 0 | 0 | 4 | 4 | 0 | 0 | 0 | 0 |
| drivers/crypto | 0 | 0 | 0 | 4 | 0 | 0 | 0 | 0 | 0 |
| drivers/display | 0 | 0 | 0 | 0 | 1 | 0 | 0 | 0 | 0 |
| drivers/dma | 0 | 0 | 0 | 0 | 1 | 0 | 0 | 0 | 5 |
| drivers/gpu | 0 | 0 | 0 | 9 | 0 | 0 | 0 | 0 | 0 |
| drivers/net | 0 | 0 | 1 | 5 | 4 | 0 | 0 | 0 | 0 |
| drivers/npu | 0 | 0 | 2 | 0 | 0 | 0 | 0 | 0 | 0 |
| drivers/power | 0 | 0 | 0 | 2 | 0 | 0 | 0 | 0 | 0 |
| drivers/storage | 1 | 0 | 0 | 2 | 0 | 1 | 3 | 0 | 0 |
| drivers/usb | 0 | 1 | 0 | 1 | 0 | 1 | 3 | 0 | 0 |
| drivers/video | 0 | 0 | 0 | 1 | 0 | 0 | 0 | 0 | 0 |
| platform/ | 0 | 5 | 1 | 1 | 3 | 9 | 16 | 1 | 5 |
| boot/ | 0 | 1 | 0 | 0 | 0 | 2 | 9 | 0 | 0 |
| apps/* | 0 | 0 | 0 | 4 | 11 | 1 | 4 | 2 | 3 |
| Total | 1 | 7 | 4 | 35 | 27 | 14 | 35 | 3 | 13 |

The remaining local copies that match a shared helper fall into five groups.

- **Task context.** `current()` in `drivers/storage/a733_mmc_platform_native.c`
  matches `a733_task_context_owner_el1()` after its instance check.
- **Ranges.** `separate()` in `drivers/usb/a733_usb_platform.c`,
  `platform/a733/cpu_entry.c`, `cpu_start.c`, and `cpu_continue.c` match
  `a733_ranges_disjoint()`. `overlap()` in `platform/a733/cpu_coherence.c`
  matches `a733_ranges_overlap_or_wrap()`. `disjoint()` in
  `platform/a733/cpu_entry_native.c` and `boot/a733/stage2/loader.c` match
  `a733_extents_disjoint_prechecked()`.
- **Deadlines.** `timely()` in `drivers/usb/a733_usb_platform.c` matches
  `a733_deadline_admit()` while keeping its fault recording at the call
  site, and `later()` in `apps/os/board-radio.c` matches
  `a733_deadline_after_saturating()`. Inline samplers under other names
  (such as `clock_ok()` in `drivers/uart/a733_uart.c`, `time_ok()` in
  `drivers/audio/a733_i2s_platform.c`, operation samplers in `apps/os/ce.c`,
  and checks in `drivers/net/aic8800_*.c`) are not tallied in the table,
  and several combine fault recording or extra state tests in the same
  expression.
- **MMIO.** The AArch32 `rd` and `wr` accessors in `platform/*/launch.c`
  place `DSB SY` after the access. Other ordered accesses remain in
  `drivers/usb/a733_usb_platform_native.c`,
  `drivers/storage/a733_mmc_platform_native.c`, the SMP platform,
  interrupt-table and observer USB units under `platform/`,
  `apps/storage-read-single-core/monitor.c`, and the stage-2 loader and
  admission code under `boot/a733/stage2/`.
- **Mapping checks.** Direct translation calls remain in
  `apps/storage-read-single-core/runtime.c`.

`enum a733_dma_cache` is part of the DMA controller callback interface and
stays there. Because these counts were gathered before the standalone images
were retired on 2026-12-13, some listed files are no longer in the tree.
Inspect each copy in the current checkout before editing it.

## Checks

[checks/shared-helpers.py](../checks/shared-helpers.py) runs the host and
cross-compiled test suite in [checks/shared-helpers.c](../checks/shared-helpers.c)
without a board, QEMU, or a running scheduler.

```sh
~/.cache/sunstoneos/venv/bin/python checks/shared-helpers.py --output /absolute/new/directory
```

- The host build compiles at `-O0` and `-O2` with
  `-fsanitize=address,undefined -fno-sanitize-recover=all`. It checks every
  range predicate against a 128-bit reference formula over the 15 edge
  values and tests adjacent ranges, NULL pointers, zero lengths, ranges
  ending at `UINTPTR_MAX`, and sums overflowing `UINT64_MAX`. Deadline,
  plain MMIO, and mapping-check tests use a translation model that records
  every translated address and access direction.
- `clang --target=aarch64-none-elf` compiles the task-context and MMIO
  probes twice, once with the pinned single-core FreeRTOS SRE port and once
  with the patched eight-core SMP port. The script disassembles both
  outputs and verifies every barrier placement, the entry checks before
  `msr DAIFSet, #2`, the `TPIDR_EL1` read between IRQ masking and `DAIF`
  restoration, and the scheduler calls after `DAIF` is restored.
- `clang --target=arm-none-eabi -march=armv8-a` compiles the MMIO probes
  for AArch32 and verifies the same barrier placements.
