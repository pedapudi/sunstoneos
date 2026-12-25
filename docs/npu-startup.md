# Start the NPU through one sequencer on the power-domain owner

The [startup sequencer](../drivers/npu/a733_npu_startup.c) powers, clocks,
routes shared Static RAM (SRAM) for, and releases the A733 Neural Processing
Unit (NPU) from reset so the [NPU service](npu-service.md) can activate. One
privileged Exception Level 1 (EL1) bootstrap task advances the sequencer until
it reaches `A733_NPU_PLATFORM_READY`, waiting on provider notifications and
deadlines between stages. The sequencer borrows the image's shared providers
(counter clock, clock lease registry, platform register lock, GPU/PCK resource
manager, rail ledger with power-authority word, and the
[power-domain owner](power-domains.md)) without constructing any of them.

## Acquire the NPU master gates before domain access

Cold startup acquires the exclusive `PLL_NPU` and NPU-local clock scopes with
their shared fabric ancestry, then acquires the NPU fabric resource mask
(`A733_GPU_RESOURCE_NPU_FABRIC`) from the shared GPU/PCK resource manager. That
resource covers Advanced High-performance Bus (AHB) master bit 6 at Clock
Control Unit (CCU) `0x020025c0` and Memory Bus (MBUS) master bit 18 at
`0x020025e0`. Both master gates open before the Power Control Kit (PCK-600) bus
enable and the first domain-4 register access, and they stay enabled for the
manager's lifetime. No release or restart closes them.

Enabling both gates from OFF takes at most two register writes, six reads, and
two acquisitions of the shared register mutex. Already-enabled gates take two
reads and no write. The acquisition adds no task, allocation, or wait, and
preserves the startup deadline.

The pinned board kernel marks both NPU master gates `CLK_IS_CRITICAL` and
enables them during clock registration before domain attachment
(`ccu-sun60iw2.c:592–595,653–656`, `ccu_gate.c:213–247`, commit
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, inventoried in
[the vendor sequence audit](reference-backsolve-npu.md#sources-and-their-gaps)).
Because the Linux helper ORs wide constants (`0x010000ff` and `0x41055800`)
that also touch unrelated device gates including the GPU, and *A733 User Manual
V1.00* sections 4.1.6.82 and 4.1.6.83 define each NPU gate as an independent
read/write bit without a key field, SunstoneOS writes only `old | NPU_bit`
under the register mutex and verifies the result. Unrelated gates remain
untouched.

A resource-manager `A733_GPU_RESOURCE_FAULT` can occur after a gate write has
already reached hardware. In that case startup retains the resource lease,
clock token, and rail token and blocks later startup or restart. An ordinary
admission refusal after a successful gate acquisition releases the software
tokens while leaving the established master gates enabled.

Startup, inference, local stop, synchronous restart, and stopped-PLL clock
switching are demonstrated on the boards ([NPU status](status/npu.md)). Cold
master-gate acquisition from an OFF state is host-tested and awaits physical
qualification. Both current boards are Security ID (SID) speed bin 4
(`vf0400`), whose vendor maximum at 800 mV is 852 MHz. Software-model counts
live in [evidence/npu-board.jsonl](evidence/npu-board.jsonl), and SRAM routing
details live in [designs/npu-sram-route.md](designs/npu-sram-route.md).

## Construction before scheduling or on first open

In the OS image, `os_npu_start` calls `a733_npu_startup_register` at boot
before the power service starts. That call registers domain-4 row ownership
with the power-domain owner and marks DCDC2 settled so the owner verifies it on
its first step. Later, when an application calls `ss_npu_open`, the bootstrap
task enters the single-constructor region (`npu_constructing()`) and calls
`a733_npu_startup_init`. Standalone or host models call `a733_npu_startup_init`
directly before starting the FreeRTOS scheduler.

`a733_npu_startup_init` copies `struct a733_npu_startup_config` and
`struct a733_npu_startup_providers` ([`include/a733_npu_startup.h`](../include/a733_npu_startup.h)).
The configuration holds the three-word fabric record (`a733_npu_platform_config`),
the owner identifier for clock, rail, and row leases, the counter-microsecond
deadline (`OS_NO_DEADLINE_US` in the OS image), and the image's PCK client
index. Initialization refuses unsupported fabric records, uninitialized
providers, or storage overlapping the configuration or provider view.

Passing `NULL` for `struct a733_npu_startup_ops` selects the native callbacks
([`a733_npu_platform_native.c`](../drivers/npu/a733_npu_platform_native.c),
the counter clock, `CNTPCT_EL0` for raw lock-spacing reads, the shared register
lock, and task-notification wake). Passing a custom ops structure lets host and
QEMU models substitute register, clock, and lock callbacks.
`a733_npu_startup_bind_task` binds the single EL1 task permitted to call step,
stop, restart, retune, and activation functions, and attaches the power-domain
row wake callback.

## One step function with counter deadlines

Each call to `a733_npu_startup_step` verifies the bound EL1 task and running
scheduler, reads the monotonic counter, and advances stages until one must wait
and returns `A733_NPU_PLATFORM_PENDING`.

1. **Tokens (`A733_NPU_STARTUP_TOKENS`).** Verify that thermal state permits
   raising clocks (`a733_clock_rise`), then acquire the clock token (exclusive
   `PLL_NPU` and NPU-local scopes, shared fabric, reference, oscillator, and
   `PERI0` if used), the shared DCDC2 rail token, and the stable GPU/PCK
   resource lease covering oscillator, PCK clock, NPU fabric master gates, and
   `PERI0` parent if used. A busy provider returns `PENDING`.
2. **Supply (`A733_NPU_STARTUP_SUPPLY`).** Load the power-authority word with
   acquire ordering and wait for `A733_POWER_DCDC2_VERIFIED` within the
   owner's supply deadline. Any PMIC transfer fault, domain-4 fault, completed
   verification without DCDC2 verified, or expired deadline refuses startup.
3. **Register pass and domain-4 request (`A733_NPU_STARTUP_PASS`).** Under one
   register-lock acquisition, run the owner's read-only domain-4 check (must
   report coherent OFF `0` or ON `8`) and the read-only register pass below.
   Release the lock, then request domain 4 ON via
   `a733_power_domain_request(&s->row, 1)`. If domain 4 was OFF, return
   `PENDING` so domain power-on completes before any `PLL_NPU` write. If domain
   4 was already ON, advance immediately to `ENABLE` while the owner adopts the
   row.
4. **Row wait (`A733_NPU_STARTUP_ROW`).** Wait for the power service to answer
   the row with `A733_POWER_ROW_ON` within `A733_POWER_PCK_BOUND_US` (10 ms)
   plus two ticks. Once ON, advance to `OPEN` if `PLL_NPU` is already locked or
   to `ENABLE` otherwise.
5. **PLL enable (`A733_NPU_STARTUP_ENABLE`).** Under the register lock, run the
   method-2 enable table ([PLL table](npu-pll.md)), verify an adopted PLL word
   unchanged, or apply the vendor retune sequence when locked at the other
   supported profile. Release the lock and wait for three consecutive `LOCK`
   reads spaced at least 3 µs apart (at most 100 reads) followed by a 20 µs
   settle ([`include/a733_pll_lock.h`](../include/a733_pll_lock.h)). In OS
   builds (`SUNSTONE_A733_OS`), the wait blocks on compare-timer deadlines
   (`sunstone_deadline_wait_until`) without holding the register lock. In
   standalone and host models, `a733_pll_lock_wait` spins on the raw counter.
6. **Open (`A733_NPU_STARTUP_OPEN`).** Under the register lock, verify `PLL_NPU`
   locked with gate controls set, open the PLL output gate (`CCU+0x2a0` bit 27),
   clear SYSCTRL `0x03000008` bit 1 with readback to route shared SRAM to the
   NPU while resets stay asserted, and apply the local open table (release AHB,
   AXI, and core resets, select `PLL_NPU` divider 1, open bus gate, open module
   gate). Record `wait_until` 2,001 µs later and return `PENDING`.
7. **Settle (`A733_NPU_STARTUP_SETTLE`).** Wait the 2 ms hardware settle after
   the open stage (matching `vip_drv_device_platform.c:1386-1387`). In OS
   builds, the step returns `PENDING` until `wait_until` so the owner arms the
   exact compare-timer deadline. In standalone models, the task blocks until
   the last tick and spins the remainder on the raw counter.
8. **Final readback (`A733_NPU_STARTUP_FINAL`).** Under the register lock,
   verify domain-4 policy and status ON, bit 1 clear, NPU resets released and
   gates open, and `PLL_NPU` locked with output gate open. Publish
   `window_open = 1` with release ordering and return `A733_NPU_PLATFORM_READY`.

### Bootstrap notification waits

When the power service answers the domain-4 row or publishes a supply result,
it invokes the row's wake callback, which notifies the bound bootstrap task. In
non-OS tick loops, `a733_npu_startup_wait_ticks` computes how many ticks to
block in `ulTaskNotifyTake`. In the OS image (`apps/os/npu.c`), the bootstrap
task uses `sunstone_deadline_wait_until` bounded by the earlier of the stage
deadline and the OS stop gate.

In the host model with the Power Management Integrated Circuit (PMIC) at
400 kHz and domain 4 initially OFF, the sequencer reaches `READY` in 4,628
modeled microseconds across 4 calls, with 61 register reads outside `LOCK`
samples (56 by the sequencer and 5 by the owner's domain check), 13 writes, and
4 lock acquisitions. With domain 4 ON at entry, `READY` follows at 4,615 µs
with the same 13 writes and no PCK-600 write
([evidence/npu-board.jsonl](evidence/npu-board.jsonl)).

### Two operating points

By default, the register pass selects the highest rate the vendor table lists
at 800 mV for the chip's SID speed bin (`0x0300624c`), which is 852 MHz on both
current boards (speed bin 4, `vf0400`). Bins requiring another voltage refuse
before any local NPU or PLL write. `a733_npu_startup_rate`, called after
`a733_npu_startup_init` and before `a733_npu_startup_bind_task`, optionally
selects 492 MHz or 852 MHz (still requiring a compatible bin for 852 MHz). See
[operating-point analysis](designs/npu-job-overhead.md#default-operating-point)
and [npu-pll.md](npu-pll.md#two-profiles-and-the-rate-change).

## The register pass precedes local NPU and PLL writes

The read-only register pass verifies every prerequisite word before writing any
NPU or PLL register.

- The 24 MHz oscillator and reference PLL via `a733_clock_ref24_valid`
  ([clock-leases.md](clock-leases.md#detected-oscillator-and-normalized-reference)).
- Shared SRAM routed to the CPU (SYSCTRL `0x03000008` bit 1 set).
- AHB, NSI, and MBUS words matching the fabric record with no update pending on
  NSI or MBUS.
- `PERI0` enabled, locked, and unmodulated, with each selected output's
  No-Auto, software enable, and effective gate set, whenever a fabric clock
  uses `PERI0`.
- Video encode (`+0xa80`) and decode (`+0xa88`) gates closed with selectors at
  most 6, and video bus (`+0xa8c`) gates closed and resets asserted.
- NPU module gate (`+0xb00`) closed with selector at most 6, bus gate (`+0xb04`
  bit 0) closed, core, AXI, and AHB resets asserted, and SRAM reset (bit 19)
  released.
- DRAM0 (`+0xc00`) enabled from `DDRPLL` with no update pending and DRAM bus
  (`+0xc0c` bit 16) on its PHY PLL, plus video and NPU autonomous clock modes
  (`+0x1b10`, `+0x1b14`, `+0x1b1c`) disabled.
- `PLL_NPU` (`+0x2a0`) either disabled (preserving inherited reserved bit 24) or
  adopted/retunable from one of the two supported profiles, with pattern and
  bias words (`+0x2a4`–`+0x2b0`) at their reset values.

The pass takes 21 reads (26 when `PERI0` is used) plus 2 more when adopting or
retuning a running PLL. An inherited ON domain (policy and status both `0x8`,
as observed at boot on port 3-3) is admitted only when the local NPU gates are
closed and resets are asserted.

### A second start adopts PLL_NPU and domain 4

Because local stop leaves `PLL_NPU` locked with its output gate open and domain
4 ON, a later startup in the same power lifetime adopts `PLL_NPU` when
`CCU+0x2a0` matches `0xf8104600` (852 MHz) or `0xf8305100` (492 MHz) apart from
inherited bit 24, with `CCU+0x1920` and `CCU+0x19a0` set. Adoption skips PLL
and gate-control writes and still verifies three consecutive `LOCK` samples. A
PLL locked at the other supported profile runs the vendor retune sequence. Any
other enabled PLL state refuses before any local write.

## Uncertain gate changes and domain requests retain ownership

An ordinary admission refusal before the domain-4 request releases the PCK,
rail, and clock software tokens while leaving established shared master gates
enabled. A resource-manager `FAULT`, or any failure at or after the domain-4
request, triggers `fault()`. That path closes `window_open`, records the first
fault in the board fault order (`a733_fault_order_take`) and RTC breadcrumbs,
and executes one bounded containment pass (`contain()`).

Containment checks whether the NPU-local clock token is held. If so, it uses
the held register lock (or acquires it with a 2,000 µs wait,
`A733_NPU_CONTAIN_US`), runs `local_stop`, and routes shared SRAM back to the
CPU if it had been routed to the NPU. The outcome is recorded in `s->contained`
(`A733_NPU_CONTAINED`, `A733_NPU_CONTAIN_NO_LOCK`, `A733_NPU_CONTAIN_WRITE`,
`A733_NPU_CONTAIN_UNOWNED`, or `A733_NPU_CONTAIN_REFUSAL`). All tokens and the
domain-4 row stay retained, further calls return `A733_NPU_PLATFORM_RETAINED`
without touching hardware, and a hardware watchdog reset (`WDT0`) or board
power cycle is required to recover.

`a733_npu_startup_retain` lets the bootstrap task invoke the same containment
and retention path when an external runtime or restart fault occurs while no
NPU job is running.

## Local stop after CLOSE

`a733_npu_startup_stop` runs on the bound bootstrap task after the controller's
`CLOSE` succeeds. It clears `window_open`, verifies the opened register state
under one register-lock acquisition, applies `local_stop` (module gate off, bus
gate off, then AHB, AXI, and core resets asserted), and routes shared SRAM back
to the CPU with readback. `PLL_NPU`, SRAM reset bit 19, domain 4, and all
tokens stay held, and the sequencer enters `A733_NPU_STARTUP_STOPPED`.

While in `A733_NPU_STARTUP_STOPPED`, the OS performance service can change the
NPU clock between 492 MHz and 852 MHz using `a733_npu_startup_retune` or
`a733_npu_startup_retune_until(s, mhz, deadline_us)`. Retuning authenticates
all retained tokens and the stopped register state, verifies the speed bin for
852 MHz, and runs the vendor rate-change sequence (output gate off, factor
write, lock enable clear and set, `LOCK` wait, output gate on) without
reopening `window_open`. It returns 1 on success (including a no-op at the
current rate), 0 on a clean pre-write refusal or busy lock, and -1 on a fault
that retains the startup.

### CLOSE and power-off establish different boundaries

`a733_npu_startup_power_off` and `a733_npu_startup_power_restart` always refuse
with `A733_NPU_PLATFORM_RETAINED`, latch failure without any MMIO or PMIC
access, record `A733_NPU_CONTAIN_REFUSAL`, and capture `off_refusal` flags
(`A733_NPU_OFF_SHARED_SUPPLY`, `A733_NPU_OFF_SHARED_SRAM`, and
`A733_NPU_OFF_SUPPLY_VERIFIED` if already observed). Two hardware facts drive
this policy.

- **Shared SRAM and boot ROM.** CPU addresses `0x00074000`–`0x000f3fff` alias
  the NPU's 512 KiB internal SRAM, which holds the boot ROM stack (`0x000f3400`)
  and FEL scratchpad (`0x000ee800`, offset `0x7a800` inside the range).
  Powering domain 4 OFF removes power from that SRAM.
- **Shared DCDC2 rail and undocumented isolation contract.** DCDC2 also
  supplies SoC logic and DRAM, and the A733 documentation does not specify a
  fabric-isolation handshake between NPU local resets and PCK-600 domain-4 OFF.

### Normal restart within one powered lifetime

`a733_npu_startup_restart` reopens a stopped NPU on the bound bootstrap task
after a clean controller `CLOSE` and local stop. It verifies `window_open == 0`,
checks that the domain-4 row is still `A733_POWER_ROW_ON`, validates the
retained clock, rail, and PCK tokens, checks domain 4 ON and the stopped
register state under the register lock, and re-enters `A733_NPU_STARTUP_ENABLE`
with `pll_adopted = 1`.

Restart never re-enters `PASS`, never acquires new tokens, never requests a
domain transition, and never extends the startup deadline. Any failure during
restart is terminal and retains all resources. In the OS image, the synchronous
NPU service uses this restart path after `ss_npu_close` to reopen the NPU on
the next `ss_npu_run`, preserving registered graphs and the loaded slot
([lifecycle design](designs/npu-lifecycle.md)). On port 3-1 and port 3-3, 20
consecutive local stop and restart cycles produced 40 exact ShuffleNetV2 and
`conv8` outputs under eight-core CPU load, including live clock changes between
852 MHz and 492 MHz between stops ([NPU status](status/npu.md)).

## Service activation

The NPU runtime constructs the deferred service with an activation callback
that runs on the bootstrap task once `a733_npu_startup_step` returns `READY`.
That callback checks `a733_npu_startup_prepared`, which returns 0 before
`READY`, 1 when `READY` with healthy clock-lease and register-lock providers,
and -1 after any failure or from another task. Before every NPU MMIO access,
[`a733_npu_runtime.c`](../drivers/npu/a733_npu_runtime.c) checks
`a733_npu_startup_window_open`.

The OS image (`apps/os/npu.c`) integrates startup in three steps.

1. At boot before the power service starts, initialize shared providers and
   call `a733_npu_startup_register` for domain 4.
2. On the application's first `ss_npu_open`, construct the runtime and service
   under `npu_constructing()`, call `a733_npu_startup_init` and optionally
   `a733_npu_startup_rate`, and call `a733_npu_startup_bind_task`.
3. Advance `a733_npu_startup_step` on the bootstrap task until `READY`, waiting
   on notifications and deadlines between calls, then call
   `npu_service_activate`.

## Checks

- [`checks/npu-startup-host.c`](../checks/npu-startup-host.c) runs the
  sequencer with the real PMIC provider, rail ledger, clock registry, GPU/PCK
  resource manager, and power-domain owner over a register model. It covers
  cold startup, cold master-gate combinations and failures, domain-4 order,
  SRAM routing order, `window_open`, local stop with routing restore,
  `--inherited-on` adoption and unsafe-state refusals, `--second-start`
  adoption with bit 24 clear and set, `--inherited-pll` drift checks, and
  `--retune` clock switches in both directions (also exercised by
  [`checks/perf-mode.py`](../checks/perf-mode.py)).
- [`checks/npu-startup.c`](../checks/npu-startup.c) runs the sequencer on two
  QEMU cores with real FreeRTOS tasks, counter clock, clock registry, rail
  ledger, and register lock, covering normal activation and readback-mismatch
  retention.
- [`checks/npu-stop-native.py`](../checks/npu-stop-native.py) runs the linked
  native allowlist adapter in Unicorn to verify local stop writes, PLL rules,
  SRAM routing rules, and PCK-600 refusals.

[pm_runtime.h](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/include/linux/pm_runtime.h#L454) · [Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/npu-startup.md#L514-L521)
