# Code generation flags of the OS image

OS compilation separates strict-alignment units (boot, EL3 and direct MMIO
code) from relaxed-alignment units (ordinary EL1 and application code running
on Normal write-back RAM). [cmake/codegen-align.cmake](../../cmake/codegen-align.cmake)
holds the strict list, [cmake/sunstone-os-core.cmake](../../cmake/sunstone-os-core.cmake)
sets shared flags (`-march=armv8.1-a+lse`, `-falign-functions=16`,
`-fstack-clash-protection` with 4 KiB probes and `-mgeneral-regs-only` on OS
units while allowing NEON/FP in applications) and
[checks/codegen-alignment.py](../../checks/codegen-alignment.py) verifies the
resulting `compile_commands.json` and `alignment-classes.json`.

Relaxed and application units compile with `-mtune=cortex-a55` because six of
the eight A733 cores are in-order Cortex-A55 cores while the two Cortex-A76
cores schedule instructions out of order. Strict boot and device units omit
`-mtune=cortex-a55` because its loop unrolling adds 9% more instructions
(206,545 versus 189,587 in the encoder image's strict units) with no measured
gain. The strict memory routines `runtime/memory.c` and `runtime/memmove.c` are
the sole exception. Tuning speeds them up 1.7× in `apps/memcpy-bench`
(8.0 versus 4.7 GB/s aligned and 1.0 versus 0.6 GB/s with differing alignments).

## Why alignment matters

When the Memory Management Unit (MMU) is off, every AArch64 data access behaves
as Device memory, and Device accesses fault on unaligned addresses. Once the
MMU maps DRAM as Normal memory (write-back or non-cacheable) with
`SCTLR_EL1.A` clear, Cortex-A55 and Cortex-A76 handle unaligned accesses in
hardware. Compiling Normal-RAM code with `-mstrict-align` forces the compiler
to synthesize loads and stores byte by byte and split wide copies of unknown
alignment. Across the 80 NPU graphs of the encoder, admission inspection runs
9.2 million instructions relaxed versus 13.7 million strict.

## The strict list

`SUNSTONE_STRICT_ALIGN` in `cmake/codegen-align.cmake` lists regular
expressions for units that keep `-mstrict-align`, so any unlisted unit defaults
to `-mno-strict-align`. A unit belongs on the strict list if it runs before the
MMU is enabled or at EL3 (`platform/`, `arch/`, generated boot and continuation
units, `apps/os/admission.c`, `apps/os/dma-open.c`, `storage_digest*`), or if
it touches Device registers through ordinary pointers or memory routines
(`*_native`, `drivers/(board|clock|crypto|dram|gpu|i2c|pinctrl|power|thermal|usb)/`,
NPU hardware units, `runtime/memory.c`, `runtime/memmove.c`, TinyUSB and
register-touching OS tasks). Volatile accessors in `include/a733_mmio.h` stay
naturally aligned inside relaxed units because the compiler never widens or
splits volatile accesses.

## The memory routines

Relaxed C and C++ units force-include
[include/sunstone_relaxed_memory.h](../../include/sunstone_relaxed_memory.h),
redirecting `memcpy`, `memmove` and `memset` to `ss_memcpy_unaligned`,
`ss_memmove_unaligned` and `ss_memset_unaligned`
([runtime/memory_unaligned.c](../../runtime/memory_unaligned.c)). In C++,
assembler labels perform the redirection because `<cstring>` undefines macros.
Strict units and compiler-synthesized copies (such as `std::copy`, `std::fill`
or large struct assignments) link `runtime/memory.c` and `runtime/memmove.c`,
which fall back to byte copies when alignments differ.
`tools/sunstone-image-link.py` records which objects call each variant in
`link-check.json`.

## Every core must have `SCTLR_EL1.A` clear

`apps/os/continue.S` clears `SCTLR_EL1.A` on every core, and
`a733_cached_el1()` (`platform/a733-smp-cached/continue.c`) reads `SCTLR_EL1`
back before any task runs, stopping with detail `0x207` if bit `A` is set.

## What the check requires

`checks/codegen-alignment.py` verifies four invariants on an OS build directory.

- Every relaxed and application unit carries `-mtune=cortex-a55`, and only the
  `tuned_strict` memory routines carry it among strict units.
- Every strict unit ends with `-mstrict-align`, and every relaxed unit ends
  with `-mno-strict-align` and force-includes `sunstone_relaxed_memory.h`.
- No function in a relaxed unit is reachable by direct calls from the EL3 root
  `a733_smp_boot`. Indirect calls through function pointers are not traced, so
  any unit reached that way must be added to `SUNSTONE_STRICT_ALIGN` manually.
- Mutating the build record (dropping `-mstrict-align` or adding
  `-mno-strict-align` on a strict unit) fails the check.

## Stores in address order

Cortex-A55 detects sequential full-line stores at rising addresses and switches
to no-write-allocate streaming, avoiding DRAM read-for-ownership fetches.
`runtime/memory_unaligned.c` therefore writes strictly in ascending address
order without rewriting head or tail bytes. A 1/2/4/8-byte alignment ladder
brings the destination to a 16-byte boundary, followed by 64-byte loops and a
32-down-to-1-byte tail ladder. In `apps/memcpy-bench`, writing 176 cold rows of
382 bytes took 120 ns per row in rising order versus 219 ns with overlapping
head/tail stores and 342 ns with strict routines. In the encoder position
window, rising-order stores ran 5.2 ms faster than strict routines whereas
overlapping stores ran 5.3 ms slower. `checks/memory-unaligned.py` enforces
rising-address order for copies above 64 bytes and fills above 32 bytes.

## Measurements

On the board (A55 at top granted clock), relaxed alignment and rising-order
routines cut total encoder time from 656.3 ms to 610.3 ms. Admission
preparation fell from 83.9 ms to 58.0 ms (layout 51.6 to 31.8 ms, copy 14.6 to
10.7 ms, decode 7.0 to 4.9 ms), the position window fell from 26.7 ms to
21.5 ms and the application's table-driven CRC fell from 172.8 ms to 140.9 ms.
In `apps/memcpy-bench` at 1,794 MHz compared against tuned strict routines,
misaligned copies ran 5–6× faster for 1 KiB–256 KiB and 3× faster from DRAM,
aligned copies ran 1.1–1.2× faster in cache and equal from DRAM, and 4 KiB
`memset` ran 1.6× faster aligned and 2.4× faster at a 3-byte offset.
