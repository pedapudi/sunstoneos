# Resident CPU and accelerator performance service

Status is **implemented and host-tested** in the resident OS profile (eight recognition workers, Cortex-A76 cores, GPU, ShuffleNet model 3, host record `resident-performance-host-validation` in [`docs/evidence/resident-performance.jsonl`](../evidence/resident-performance.jsonl)). Coordinated resident mode switching, cold-boot recovery, and live thermal transitions on hardware remain **open** (individual bench GPU and NPU clock switches are tracked in [GPU status](../status/gpu.md) and [NPU status](../status/npu.md)).

## Architecture and command path

The thermal task executes `os_cpu_clock_step` and `os_perf_step`, and USB0 operation 8 accepts mode requests and returns the 192-byte status report ([performance modes](performance-modes.md)) without adding any task or queue. `apps/os/cpu.c` runs the performance boot path, defaulting to `HIGH` (top speed-bin operating points in `os_cpu_perf_modes`) and switching to vendor `LOW` points on explicit request while requiring the current boot epoch (`os_boot()`) so stale USB commands cannot act after reboot. Recognition waits for `os_cpu_clock_ready`.

## Stopped NPU retuning

After the finite 60-second NPU workload finishes and enters local stop, it retains its NPU domain-4 row, clock, rail, PCK, and memory tokens until OS stop so the stopped provider can serve later frequency changes.

`a733_npu_startup_retune_until(startup, mhz, deadline_us)` applies a per-command deadline across five PLL writes and bounded lock polling (the legacy retune wrapper uses the original startup deadline). The bound bootstrap task must call it in `STOPPED` with the register window closed. Even for a same-rate request, it verifies monotonic time (`last_now`), all retained tokens, the domain-4 row, and stopped hardware state before touching any register, keeping the module gated and reset asserted throughout. Expired or invalid requests fail cleanly before writes, whereas post-write uncertainty retains resources and faults the board.

The thermal owner passes the absolute rate deadline through `os_npu_perf_retune` using release/acquire ordering on a single-slot request/response handshake. Thermal supervision detects a stalled bootstrap via fixed transition deadlines without requiring artificial idle heartbeats.

## Operating points and thermal precedence

The CPU clock owner admits any valid operating point up to `a733_cpu_clock_top` with no transition-count cap, lowering points on thermal throttle and restoring them once all five sensors read fresh `NORMAL`. Mode switches require fresh `NORMAL` readings. `THROTTLE` cancels pending plans once the active bounded step completes, `CRITICAL` stops the OS, and GPU thermal policy stays inside the GPU owner. Uncertain transitions invoke `board_fail`, stop watchdog renewal, and retain resources for cold recovery without automatic rollback writes.

## Host figures and open work

Host and modeled-native validation (`resident-performance-host-validation`) covers 13 provider, 21 producer-authority, and 6 native cases (the OS mailbox path has no host check).

| Metric | Value |
| --- | --- |
| Image growth over fixed-point CPU/GPU/NPU build | +28,512 B code, +1,536 B BSS (732,848 B free in 2 MiB code map, 888,832 B device-pool headroom) |
| Reused monitor | 32,456 B of 32 KiB |
| Modeled 852-to-492 MHz retune after 70 s | 5 writes, 65 register reads, 11 clock reads, 236 µs |
| Same-rate retune | 0 writes, 7 register reads, 5 clock reads |

Open board work is qualifying live coordinated mode switches, thermal recovery, and cold retirement on hardware.
