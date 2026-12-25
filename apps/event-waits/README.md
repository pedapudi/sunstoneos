# Scheduler wait fixture

This application exercises event-driven task waits under background CPU load with the periodic Translation Lookaside Buffer Invalidation (TLBI) control configuration enabled. Its main task runs on core 6 (a Cortex-A76 core), verifies the top CPU operating points (`cpu_l_mhz=1794`, `cpu_b_mhz=2002`, `cpu_l_mv=1000`, `cpu_b_mv=1050`), runs two 600 ms background-load phases across 24 worker tasks, stops all 24 workers, and publishes an 80-byte binary result.

Clock and thermal readiness publications wake the initial wait (`ss_wait_until(UINT64_MAX)`), phase boundaries use timed waits (`ss_wait_until(until)`), and the final worker's stop acknowledgment wakes the shutdown wait before counters are read.

The result records total elapsed and stopping microseconds, per-phase burst counts and busy microseconds, application wait count, stopped worker count (24), and TLBI task wakes, issued instructions, and target core. The control form (`SUNSTONE_TLBI_ISSUER=0`) must issue zero invalidations. Board runs are recorded in [finite timer and retirement evidence](../../docs/evidence/other-owner-events.jsonl). Host tests cover absolute work limits and preemption interleavings. Physical Wait-for-Interrupt (WFI) residency remains unmeasured.

## Building and running

Configure with `tools/configure.py` using these options, then build target `sunstone-a733-os`.

- `SUNSTONE_A733_OS=ON`
- `SUNSTONE_APPLICATION=event-waits`
- `SUNSTONE_APPLICATION_event-waits_ROOT` set to `apps/event-waits`
- `SUNSTONE_BG_LOAD=ON` (propagated as a compile definition to the application)
- `SUNSTONE_TLBI_ISSUER=0`, `SUNSTONE_TLBI_PERIOD_TICKS=10`, and `SUNSTONE_TLBI_CORE=5`

The OS deadline table must have capacity for all 24 background tasks plus the TLBI task even when `SUNSTONE_TLBI_ISSUER` is 0. Run the image with `tools/board.py` (no input files required) and pass `--decoder apps/event-waits/host.py`. The decoder checks both phases, all 24 stop acknowledgments, the 80-byte layout, and the zero-invalidation control form. Its reported `observed_interval_us` divides elapsed time by observed TLBI wakes, which includes sampling overhead and any skipped periods.
