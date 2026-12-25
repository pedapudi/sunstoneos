# Capture thermal readings after native recognition returns

**Status.** Implemented and host-tested (`checks/os-cpu-return-thermal.py`). Longer-input board capture remains open because the recorded longer-input attempt did not return (`cpu-return-thermal-longer-input-attempt` in [cpu-return-thermal.jsonl](../evidence/cpu-return-thermal.jsonl)).

Ordinary OS images expose thermal reports over USB operation 7. Returning CPU images complete and return to the boot ROM without starting USB, so they retain their first recognition's thermal window, reading ring, and optional wake counter in RAM. After a successful ROM return and before restoring uploaded RAM, the host reads those structures directly so physical runs preserve sensor samples across the compute interval without adding native code, copies, or latency.

## Capture layout and host verification

The thermal producer (`apps/os/thermal.c`) keeps two small metadata structures (`window` and `readings`) and an optional 48-byte wake counter (`os_thermal_wake_record`) in preserved image RAM (`0x41200000` through `0x42000000`). The sample ring itself holds up to `OS_THERMAL_ROWS` (1,168) 56-byte rows allocated from ledger DRAM below 4 GiB (`0x42200000` to `0x100000000`) before application tables are built (`os_thermal_memory`).

`apps/os/cpu-return-thermal.py` extracts addresses and struct member offsets for `window` and `readings` from the exact image's DWARF debugging data in `thermal.c` or `return-thermal.c`, and independently checks addresses and sizes against the Executable and Linkable Format (ELF) `.symtab` section (plus global symbol lookup for `os_thermal_wake_record` when present). Missing DWARF data, ambiguous symbols, or unexpected field layouts fail before board launch.

After return, the host performs two bounded read phases.

1. Read `window`, `readings`, and (when exported) the 48-byte `os_thermal_wake_record` from preserved image RAM.
2. Validate that the row pointer in `readings` is 4 KiB-aligned inside ledger DRAM below 4 GiB, that capacity equals 1,168 rows, and that `0 < count <= capacity`, then read `count * 56` bytes (up to 65,408 bytes) from that DRAM address.

The immutable `window` header fixes the starting row index and published row count when recognition ends. Even if later sensor ticks append rows before return, the decoder (`apps/os/thermal-report.py`, shared with USB capture) slices only the published count and verifies boot epoch, generation, bounds, and row ordering. Report completeness is classified independently of ROM return and RAM restoration. Incomplete thermal evidence never qualifies a run.

## Longer-input acceptance and open work

- **Host check.** `checks/os-cpu-return-thermal.py` runs the linked native emitter and window publication in frozen CPU and GPU ELF images under modeled time, board identity, and thermal policy to verify the writer-reader contract.
- **Longer-input acceptance.** One existing recording with eight workers and a matching host reference must achieve output parity, complete thermal evidence, all secondary CPUs powered off, clean ROM return, and verified boot-rail restoration. A cool run proves sampling over that finite workload without qualifying a thermal trip or sustained equilibrium.
- **Open work.** Inspect `tools/evidence.py table cpu-return-thermal` for the build recipe and hash of `cpu-return-thermal-longer-input-attempt`, fix the nonreturn cause, and rerun after confirming build identities and entry authority.
