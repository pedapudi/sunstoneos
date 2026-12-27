# Design for high and low performance modes

Status is implemented and host-tested, with separate board demonstrations for
the live [GPU](gpu-performance.md#bench-comparison) and locally stopped
[NPU](npu-lifecycle.md#compare-npu-clocks-between-local-stops). Combined
switching during recognition ([board runbook](../board-runbooks/performance-modes.md))
and physical recovery from an interrupted switch remain open. User-facing mode
tables and limits live in [docs/performance-modes.md](../performance-modes.md#the-two-modes).
Host-model records live in [docs/evidence/performance-modes.jsonl](../evidence/performance-modes.jsonl)
(`tools/evidence.py table performance-modes`).

## Table sources and DSU rule

[drivers/power/a733_perf_mode.c](../../drivers/power/a733_perf_mode.c)
([include/a733_perf_mode.h](../../include/a733_perf_mode.h)) defines the pure
table, DSU rule, planner, and switch engine. Both boards read SID word
`0x0300624c` = `0x496` (3-3) or `0x495` (3-1), selecting code 4 (`vf0400`).
Points come from `linux-orangepi` `2ac08e8c`, combining `sun60iw2p1-cpu-vf.dtsi` V0.9
(`opp-microvolt-26m-vf0400` for CPU-L `:438`/`:599`, CPU-B `:1110`/`:1340`,
DSU `:1851`/`:1989`, NPU `:2039`/`:2069`) and `sun60iw2p1.dtsi` (`vfdefault`
for GPU `:4682`/`:4736`, because the vendor tree has no GPU speed-bin map and
applies 960 mV for High and 800 mV for 600 MHz Low). Every bin other than
`vf0400` (including unprogrammed code 0) has no table entry and is refused
before any write.

Low picks the fastest table row at 800 mV for each block. The DSU point is
computed by `a733_perf_dsu` following `sunxi-dsufreq.c` (`:197`–`228`,
`:284`–`295`, `:314`–`320`, `:489`–`495`). It selects the smaller of three-quarters of the
faster cluster rounded down to 26 MHz and the fastest DSU row matching CPU-L's
voltage (falling back to the fastest row at the minimum voltage), floored at
that minimum-voltage row (910 MHz) whenever CPU-B is at or above 1488 MHz.
`a733_perf_dsu` refuses any result that is absent from the DSU table.

## Transition planning and per-block mechanisms

`a733_perf_plan` orders every switch to preserve hardware invariants.

1. **Hold changing accelerators** (`A733_PERF_HOLD`, shared 1.5 s bound
   `A733_PERF_HOLD_US`) before any write.
2. **Switch each changing accelerator** (`A733_PERF_VOLTAGE` before
   `A733_PERF_RATE` on raises, rate before voltage on lowerings, 50 ms per
   action `A733_PERF_ACCEL_US`) and **release** it (`A733_PERF_RELEASE`).
   - **GPU.** Runs through `os_gpu_perf_action` after acknowledged firmware
     idle while holding exclusive `DCDC4` and shared `PERI0`
     ([gpu-performance.md](gpu-performance.md), vendor reference in record
     `performance-modes-gpu-reference`).
   - **NPU.** Waits for client CLOSE and local stop (matching vendor
     `vipdrv_clkfreq_set`, `vip_drv_os_debug.c:411`–`461`, and
     [npu-pll.md](../npu-pll.md#two-profiles-and-the-rate-change)), then
     notifies the NPU bootstrap task (`os_npu_perf_retune` in `apps/os/npu.c`)
     to reprogram `PLL_NPU` via `ccu_nm_set_rate`. The NPU remains stopped
     until the client reopens it.
3. **Switch CPU domains** (`A733_PERF_CHANGE_CPU`, 120 ms bound
   `A733_PERF_CPU_US`) through the [CPU clock driver](../cpu-clock.md) in
   vendor order (`cpufreq-dt.c:85`–`109`), starting with DSU lowering if admitted by current
   clusters, cluster lowerings (CPU-L then CPU-B), cluster raises (CPU-B then
   CPU-L), and finally DSU raising or deferred lowering.
4. **Readback** (`A733_PERF_READ`, 150 ms per block `A733_PERF_READ_US`) of all
   five blocks to verify programmed rates and voltages.

## Safety rules and failure classes

Every switch requires a mapped bin, owned and ready blocks, fresh NORMAL
temperatures on all five sensors, an idle mailbox, valid prior readbacks on all
owned blocks, and a valid DSU table row. The engine stops at the first failure
and never rolls back completed steps automatically.

| Failure (performance architecture section 1.8) | Class | Retained |
| --- | --- | --- |
| Admission refusal or NPU still open after 1.5 s | 1 | Nothing |
| CPU driver `REFUSED` or `EXPIRED` before PLL touch | 1 | Nothing (leases released, and any raised rail covers current rate) |
| Decoded read refusal after completed provider cleanup | 1 | Nothing (block marked unreadable) |
| CPU driver `RETAINED`, NPU PLL/lock fault, GPU fault, or PMIC reap/release fault | 3 | Affected leases, locks, tokens, and pending requests. Engine enters `retained` |

## OS integration

The core 0 thermal task runs [apps/os/perf.c](../../apps/os/perf.c) inside
`os_cpu_clock_step` ([apps/os/cpu.c](../../apps/os/cpu.c)), one bounded step
after each thermal pass and 200 µs CPU clock burst.

- **Speed-bin gating.** `os_perf_enabled()` checks `os_cpu_perf_modes()`. On
  bins without a mode table, the service stays inactive, USB0 operation 8 is
  disabled, and `apps/os/cpu.c` uses its direct per-cluster raise path.
- **Boot switch.** On bin 4, `os_perf_step` waits up to 500 ms (`BOOT_WAIT_US`)
  for all five sensors at NORMAL, performs an initial `READ`, and executes a
  `SWITCH` to `A733_PERF_HIGH` on CPU-L and CPU-B (with DSU following), then
  publishes `os_cpu_clock_ready()`.
- **Readback.** Reads the eight CPU clock report words plus CCU `PLL_REF`
  (`+0x000`), `PERI0` (`+0x0a0`), `PLL_GPU0` (`+0x0e0`), GPU clock (`+0xb20`),
  `PLL_NPU` (`+0x2a0`), and NPU clock (`+0xb00`), decoded by pure helpers in
  `a733_perf_mode.c`. Takes one PMIC snapshot each for `DCDC5`, `DCDC3`,
  `DCDC4`, and `DCDC2`, each with a 150 ms deadline. After GPU open, the
  GPU owns DCDC4. An outstanding direct read must finish and release its
  lease before its stale result is discarded. A new GPU read needs a ready
  worker. Application exit closes admission and waits for the last reply.
  On failure, the supervisor only waits for the sender to finish posting.
  The worker can drain queued work even if the caller has stopped.
  Readbacks report programmed values, not measured analog voltage.
- **Thermal cancellation and closing.** A thermal level change or an
  independent CPU transition clears `read_ok` and cancels any remaining plan
  steps once an already-started action finishes. When `cpu->closing` is set,
  readbacks release shared rail leases immediately so the CPU close can take
  its exclusive leases.
- **USB0 operation 8 and report.** [apps/os/perf.h](../../apps/os/perf.h)
  defines the 16-byte command framing and 192-byte `struct os_perf_report`
  (`magic = "PRFM"`). The thermal task publishes updates under a sequence
  counter (`report_sequence`), and `os_perf_usb` retries up to four times to
  copy a consistent snapshot, assigns sequential command numbers, writes the
  atomic `mailbox`, and wakes the thermal task.
- **Terminal faults.** Any retained failure closes the command slot for
  the rest of the boot and publishes `STOPPED` with `STEP_FAILED` and
  `state = 1`. The CPU owner records `os_perf_fault_word` and stops
  servicing commands. After a GPU worker or NPU retune failure it can still
  cool the CPU and close its clocks if the shared providers are healthy
  and the performance service has no CPU request, rail lease or snapshot
  outstanding. Other terminal faults stop CPU clock changes too. Startup
  completion wakes the application once, including on refusal or early
  close. Query clock observations for the applied rates.

## Qualified host figures and checks

[Run 1794710036275696502-d69a2b9a](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/designs/performance-modes.md)
records a radio scan that failed when the service requested a mode on a chip with no matching entry. The service now stays off for an unsupported bin.

`checks/perf-mode.py` validates every table row and DSU calculation against
pinned device-tree files and runs `checks/perf-mode-model.c` and
`checks/perf-os-model.c` (covering switch order, refusals, thermal
interruption, terminal closure races, and provider faults).
`checks/npu-startup-host.c` covers stopped-NPU retuning.

Host-model figures in record `performance-modes-host-checks` measure 3 CPU requests
and 2 PMIC selector writes per full switch, 5.4 ms full switch (5.0 ms boot
switch) at 1 ms owner ticks, 30 owner ticks for boot switch with readback,
5 `PLL_NPU` writes (233 µs modeled) per NPU retune, and zero register or PMIC
accesses across 1,000 idle ticks. The 30 ms end-to-end USB command target
remains unmeasured on hardware.

## Open work

1. Run the combined High/Low/High board case in
   [docs/board-runbooks/performance-modes.md](../board-runbooks/performance-modes.md)
   (`performance-modes-board-plan`) and qualify recovery after an interrupted
   switch.
2. Add a USB0 operation 8 host sender if external host control is needed.
3. Add entries for speed bins beyond `vf0400` if non-bin-4 hardware is added.
