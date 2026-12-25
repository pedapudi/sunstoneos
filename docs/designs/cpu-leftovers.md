# Design: no repeated table publication, and a host reader for the fault report

**Status.** Implemented and host-tested, open on hardware
([evidence/cpu-leftovers.jsonl](../evidence/cpu-leftovers.jsonl)). Assumes
familiarity with AArch64 data-cache maintenance and
[cpu-table-walks.md](cpu-table-walks.md).

This design records two independent changes.

1. Removing redundant `DC CVAC` publication of the translation-table section
   from `a733_cached_prepare()` (`platform/a733-smp-cached/continue.c`).
2. Adding the host USB0 fault-report reader `fetch()` in
   [tools/fault-report.py](../../tools/fault-report.py) for the 1,160-byte
   previous-boot report ([fault-capture.md](../fault-capture.md)).

## Part 1: table maintenance

`a733_cached_prepare()` runs on core 0 at EL3 with MMU and caches off before
any secondary is released. As detailed in
[cpu-table-walks.md](cpu-table-walks.md#ownership-and-data-flow),
`a733_cached_memory_prepare()` flushes `__tables_start`–`__tables_end` with
`DC CIVAC` and `DSB SY` before writing descriptors with Device stores, and each
core later flushes and checksums the EL1 tables at Non-secure EL1 before
enabling `SCTLR_EL1.M`.

`continue.c` therefore calls `a733_cpu_coherence_publish()` (`DC CVAC`) only on
code (`0x41000000`), initial RAM (`0x41200000`–`__bss_end`) and any application
image area, issuing zero `DC CVAC` lines on `__tables_start`. Between the
pre-write `DC CIVAC` and publication, core 0 is the sole active core, no DMA
master is admitted and `SCTLR_EL3` M, C and I are clear, so Device stores
allocate no cache line. Every eight-core boot exercises that same rule when
secondaries read `a733_cached_records` written by core 0 without cache
maintenance.

**Open risk.** Core 0 runs no Non-secure cache maintenance on the EL1 table
pages before releasing secondaries, and no pinned Arm manual proves that
MMU-off `DC CIVAC` broadcasts across cores. A dirty Non-secure line left in
core 0's caches by boot firmware could therefore write back after a secondary's
checksum passed. The Non-secure dirty-line experiment in
[cold-entry.md](../cold-entry.md) closes this risk.

`checks/cpu-table-walks.py` verifies that the pre-write flush precedes the
table builder and that `a733_cached_prepare()` publishes zero table lines.
`checks/a733-cpu-coherence.py` covers `enable_el1` flush and checksum refusals.

## Part 2: fault-report host reader

`a733_fault_boot()` populates `a733_fault_previous` on core 0 at EL3 before
`continue.c` publishes `0x41200000`–`__bss_end`, and nothing writes it
afterward. On USB0 operation 5 (`apps/os/usb0.c`), the device copies the
1,160-byte report into its frame buffer and transmits it with no frame header,
sending a refusal frame if `flags`, `count`, `offset` or `argument` is nonzero.
Because the buffer is immutable, the USB0 task reads it without a lock or cache
maintenance.

[tools/fault-report.py](../../tools/fault-report.py) exports one function,
`fetch(device, same, deadline, retain, ..., op=5, size=1160)`.

- Writes the 16-byte request `struct.pack('<BBHIQ', op, 0, 0, 0, 0)` to bulk
  OUT endpoint `0x02` once.
- Reads bulk IN endpoint `0x81`, rounding each requested read up to a 512-byte
  multiple, appending into a single `bytearray` until `size` bytes arrive.
- Invokes `same()` before every transfer and before `retain(raw)`, bounding
  each transfer timeout to the remaining deadline clamped to `1..500 ms`.
- Passes one read-only `memoryview` to `retain(raw)` and returns it, copying
  each report byte once on the host.
- Raises on an empty fragment, oversized payload, identity change, transport
  error or expired deadline without retrying (retrying after a partial response
  would mix frames).
- Reuses the same function with `op=6, size=104` for the fixed NPU report.

The module imports no USB library and exposes no CLI. Callers supply an
already-claimed device and decode bytes with `decode_report()` in
`tools/fault-decode.py`. `checks/fault-report.py` tests `fetch()` across 1-,
29- and 512-byte fragments, constant agreement with `apps/os/usb0.c` and
`tools/fault-decode.py`, all error conditions and static import restrictions.

## Qualified figures

All figures come from host models and do not measure physical cache latency.

| Figure | Result | Evidence |
| --- | --- | --- |
| Table-section `DC CVAC` in `a733_cached_prepare()` | 0 lines (down from 321 in base diagnostic) | `cpu-leftovers.jsonl`: `cpu-leftovers-table-publication` |
| Base diagnostic table-line maintenance per boot | 1,345 lines | same |
| `a733_cached_prepare()` code size | 260 bytes | same |
| Host report exchange (512-byte fragments) | 1 request, 3 reads, 0 retries, 1 copy per byte | `cpu-leftovers.jsonl`: `cpu-leftovers-fault-report-reader` |

Removing 321 maintenance lines saves roughly 0.05 ms per boot assuming 70
cycles per line at 494 MHz.
