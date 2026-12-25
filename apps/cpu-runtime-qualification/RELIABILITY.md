# Bounded scheduling and payload checks on all eight CPUs

**Status.** Implemented in [reliability.c](reliability.c) and [reliability.h](reliability.h)
using the OS [application kit](../../include/sunstone_app.h). The workload
passed on port 3-3 in a returning OS image (queue entry
`1793513595977482947-679bf1ea` in [docs/evidence/cpu.jsonl](../../docs/evidence/cpu.jsonl),
running 4,096 rounds in 4,096 ticks over 69.236 s with matching digests, seven
secondaries OFF and normal return). No host check executes this application.
Cold-boot repeatability on the resident OS image, sustained operation and fault
recovery remain open ([CPU status](../../docs/status/cpu.md)).

## Workload design

The application uses the standard OS scheduler, CPU clock owner, thermal
service and watchdog without adding custom bring-up or clock sequences
([reference comparison](../../docs/reference-backsolve-cpu.md),
[clock failure breadcrumbs](../os/NORMAL-RETURN.md)).

- **Tasks and stacks.** Core 6 runs the main task (`ss_main_task`, priority 2,
  8 KiB stack) and cores 0–5 and 7 run seven pinned priority-2 workers (8 KiB
  static stack each, 64 KiB total). Static payload storage occupies 5 KiB with
  no dynamic allocation or shared lock.
- **Ring handoff and FP check.** Each core owns one 512-byte payload slot
  (64 `uint64_t` words) plus cache-line-separated `published` and `consumed`
  atomic counters. Across 4,096 rounds (32,768 FP checks, 16 MiB written and
  16 MiB read), each core waits for its slot to be consumed, fills deterministic
  round words, publishes with `memory_order_release`, notifies its next
  neighbor, verifies floating-point register `d8` and integer register `x19`
  across `vTaskDelay(1)` via `check_fp_context()` (`checks/fp-context.S`),
  acquires and checks its previous neighbor's payload and releases the
  consumption acknowledgment. Task notifications wake peers while the atomic
  counters remain authoritative across early or coalesced notifications.
- **Clocks, deadlines and output.** Work starts only after `ss_clock_ready()`
  and an exact check of vendor speed-bin-4 top points (`cpu_l_mhz=1794`,
  `cpu_b_mhz=2002`, `cpu_l_mv=1000`, `cpu_b_mv=1050`), verified again at
  completion. Thermal throttling (`ss_throttled()`), exceeding the 12-second
  wrap-safe tick bound (`pdMS_TO_TICKS(12000)`) or any unexpected console
  output (`platform_puts()`) stops via `ss_fail()`. Completion publishes a
  224-byte `struct reliability_result` (magic `0x31594c5243505543`, rounds,
  core mask, elapsed ticks and per-core rounds, digests and wait counts) via
  `ss_finish()`.

At 1,000 ticks/s, 4,096 rounds span at least 4.096 s. Because `apps/os/watchdog.c`
renews WDT0 from a task, a stalled scheduler tick resets the board when the
watchdog expires.

## Build

Configure a fresh build directory from the repository root with
`tools/configure.py` ([docs/build.md](../../docs/build.md)). No external
application sources are required.

```sh
build="$HOME/.cache/sunstoneos/build/cpu-reliability"
python3 tools/configure.py "$PWD" "$build" \
  -DSUNSTONE_A733_OS=ON \
  -DSUNSTONE_APPLICATION=cpu-reliability \
  -DSUNSTONE_APPLICATION_cpu-reliability_ROOT="$PWD/apps/cpu-runtime-qualification"
cmake --build "$build" --target sunstone-a733-os -j 8
```
