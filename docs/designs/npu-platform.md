# NPU cold boot, recovery, and power management

**Status.** Startup, local stop, synchronous restart, stopped-PLL retuning,
interrupt-driven completion, per-job cancellation, and resident-queue internal
clock gating are implemented and host-tested, with board qualification for the
current OS image scopes tracked in [NPU status](../status/npu.md). Physical
power-domain shutdown remains unsupported by board policy, and active-timeout
recovery under concurrent load, cold master-gate qualification, and card-booted
graph packs remain open.

This design covers the Neural Processing Unit (NPU) startup sequencer
([`a733_npu_startup.c`](../../drivers/npu/a733_npu_startup.c)), the fabric
clock validator ([`a733_npu_platform.c`](../../drivers/npu/a733_npu_platform.c)),
the native register allowlist
([`a733_npu_platform_native.c`](../../drivers/npu/a733_npu_platform_native.c)),
the engine controller
([`a733_npu_controller.c`](../../drivers/npu/a733_npu_controller.c)), and the
service worker ([`npu_service.c`](../../drivers/npu/npu_service.c)). It follows
the performance rules in
[docs/performance-architecture.md](../performance-architecture.md). Register
offsets and bitfields live in [npu-startup.md](../npu-startup.md) and
[npu-pll.md](../npu-pll.md). Earlier host-model budget records live in
[the NPU platform evidence](../evidence/npu-platform.jsonl).

## The OS image configures the NPU on first open

At OS boot, `os_npu_start` in [`apps/os/npu.c`](../../apps/os/npu.c) calls
`a733_npu_startup_register` to claim the NPU's domain-4 row in the
[power-domain owner](../power-domains.md) before the power service begins
running. It then creates the bootstrap and client tasks and leaves them blocked.
No NPU clock, reset, register mapping, or device memory is active until an
application calls `ss_npu_open` with a `struct ss_npu_config` declaration
([`include/sunstone_app.h`](../../include/sunstone_app.h)).

On first open, the bootstrap task allocates the runtime structure and the NPU
device-memory pool from the OS memory ledger below the 4 GiB physical boundary,
constructs the runtime and service while holding the single-constructor guard
(`npu_constructing()`), initializes the startup sequencer, and runs the startup
stages. A failed open before any hardware write leaves the rest of the OS
running and marks the NPU absent for the boot.

<a id="startup-is-the-only-sequencer"></a>

## Startup is the only hardware sequencer

`a733_npu_startup_step` advances one stage machine on the bound Exception Level
1 (EL1) bootstrap task. Each call runs stages until one must wait on a shared
provider, a hardware event, or a deadline, and returns
`A733_NPU_PLATFORM_PENDING` only when blocked.

1. **Tokens.** Check that thermal admission allows raising clocks
   (`a733_clock_rise`), then acquire the exclusive `PLL_NPU` and NPU-local
   clock scopes along with shared fabric ancestry, a shared DCDC2 rail token,
   and one stable GPU/PCK resource lease covering the oscillator, PCK-600
   clock, NPU fabric master gates (AHB master bit 6 and MBUS master bit 18),
   and `PERI0` parent if selected.
2. **Supply.** Wait for the power-authority word to report that DCDC2 is
   verified at 800 mV. Startup issues no Power Management Integrated Circuit
   (PMIC) transfer of its own.
3. **Register pass.** Under one acquisition of the shared platform register
   lock, with read-only access, verify the 24 MHz reference clock, shared
   Static RAM (SRAM) routed to the CPU, the AHB, NSI, and MBUS words against
   the fabric record with no Dynamic Frequency Scaling (DFS) update pending,
   `PERI0` outputs when selected, closed video encode and decode gates with
   asserted bus resets, closed NPU module and bus gates with core, AXI, and AHB
   resets asserted and SRAM reset released, DRAM0 clocked from `DDRPLL` with
   the DRAM bus on its PHY PLL, autonomous clock modes off, `PLL_NPU` either
   disabled or already locked with its output gate open at one of the two
   supported rates, and the four `PLL_NPU` tuning words at reset values. Any
   mismatch refuses startup before any local NPU or PLL write.
4. **Domain 4.** Request power domain 4 ON from the power-domain owner through
   the registered row. When domain 4 is OFF, startup waits for the owner's ON
   answer before touching `PLL_NPU`. When domain 4 is already ON, the owner
   adopts it without a PCK-600 write while startup proceeds to `PLL_NPU`.
5. **`PLL_NPU`.** Under the register lock, apply the method-2 enable table with
   readback, verify an adopted PLL word unchanged, or run the vendor retune
   table if the PLL is locked at the other supported rate. Release the register
   lock and wait for three consecutive `LOCK` observations spaced at least 3 µs
   apart (at most 100 reads) followed by a 20 µs settle. In OS builds
   (`SUNSTONE_A733_OS`), the wait blocks on compare-timer deadlines
   (`sunstone_deadline_wait_until`). Failure to lock
   retains resources with the output gate closed.
6. **Open.** Under the register lock, verify `PLL_NPU` locked and its gate
   controls set, open the PLL output gate, clear SYSCTRL `0x03000008` bit 1 to
   route shared SRAM to the NPU while resets remain asserted, and apply the
   local open table (release AHB, AXI, and core resets, select `PLL_NPU` at
   divider 1, open bus gate, open module gate) with readback. Then wait 2 ms
   for hardware settle using the OS deadline timer (or tick blocking plus raw
   counter spin in standalone models).
7. **Final check.** Under the register lock, verify domain 4 ON, shared SRAM
   routed to the NPU, NPU gates open, resets released, and `PLL_NPU` locked
   with output open. Publish the atomic `window_open` flag with release
   ordering and return `A733_NPU_PLATFORM_READY`.

Every register sequence is a `const` table applied by one read-modify-write
helper that preserves bits outside each entry's mask and verifies every write
by readback. Task ownership, EL1 privilege, and scheduler state are checked at
every entry point, and the counter deadline is checked between stages and after
every lock release.

**Operating points.** The default operating point is the highest rate the
vendor table lists at 800 mV for the chip's Security ID (SID) speed bin at
`0x0300624c`. For speed-bin codes `0x04`, `0x05`, and `0x12` (both current
boards read code 4, column `vf0400`), that point is 852 MHz (multiplier 71,
output divider 2, module divider 1, 1,704 MHz oscillator). Unlisted codes and
bins requiring higher voltages are refused before any write because DCDC2 also
supplies SoC logic, DRAM, and display blocks. Before task binding,
`a733_npu_startup_rate` can select the optional 492 MHz mode (multiplier 82,
output divider 4) or require 852 MHz explicitly.

**Local stop, restart, and retune.** `a733_npu_startup_stop` closes
`window_open`, closes the module and bus gates, asserts the AHB, AXI, and core
resets in one locked pass, and restores shared SRAM routing to the CPU. Power
domain 4 stays ON and `PLL_NPU` stays locked with its output gate open.
`a733_npu_startup_restart` verifies the retained tokens and stopped hardware
state and re-enters the adopted-PLL open path. `a733_npu_startup_retune` and
`a733_npu_startup_retune_until` move `PLL_NPU` between 492 MHz and 852 MHz
while stopped using the vendor sequence (output gate off, factor write, lock
enable clear and set, `LOCK` wait, output gate on). Physical domain-4 power-off
(`a733_npu_startup_power_off`) and power-restart are always refused because
shared SRAM and DCDC2 have other active users.

**Failure handling and containment.** An ordinary refusal before the domain-4
request releases the clock, rail, and PCK software tokens (already-enabled
shared master gates stay enabled). Any fault after the domain-4 request or
during a resource gate write closes `window_open`, records the first failure in
the board fault order and RTC breadcrumb log, runs one bounded containment pass
(`local_stop` plus SRAM restore to CPU if the NPU clock token is held), and
returns `A733_NPU_PLATFORM_RETAINED`.

## Interfaces and invariants

- `a733_npu_startup_register` claims the domain-4 row at OS boot before the
  power service starts and marks the DCDC2 supply settled.
- `a733_npu_startup_init` validates the fabric record and borrowed providers
  and binds the registered row. `a733_npu_startup_bind_task` binds the sole
  bootstrap task and attaches the power-domain wake notification.
- `a733_npu_startup_prepared` returns 1 once the sequencer reaches `READY` with
  healthy counter, clock-lease, and register-lock providers.
- `a733_npu_startup_window_open` is an atomic acquire check performed by
  [`a733_npu_runtime.c`](../../drivers/npu/a733_npu_runtime.c) before every NPU
  MMIO read or write. When 0, the runtime refuses the access without touching
  the bus and faults the controller.
- Controller, clock, and startup state reside in EL1 kernel memory (Normal
  Write-Back, Inner Shareable) inaccessible to EL0 and unmapped from the NPU
  Memory Management Unit (MMU).
- Power domain 4 stays ON throughout the OS lifetime because CPU addresses
  `0x00074000`–`0x000f3fff` alias the NPU's 512 KiB SRAM used by the boot ROM
  stack and FEL scratchpad.

## Qualified figures

| Figure | Value | Evidence |
| --- | --- | --- |
| Local stop (register model) | 1 call, 10 reads, 5 writes, 4 clock samples, 1 lock | `npu-platform-host-model-comparison` in [npu-platform.jsonl](../evidence/npu-platform.jsonl) |
| Startup and ShuffleNetV2 inference on board | 4.0 ms startup, 2.91 ms doorbell to IRQ 97 at 852 MHz and 800 mV | [status/npu.md](../status/npu.md) |
| Synchronous restart and clock switch on board (port 3-1) | 20 stop/restart cycles with 40 matching outputs across 852 MHz and 492 MHz | [status/npu.md](../status/npu.md), `1797969411794069859-7a1f7c57` |
| Resident queue idle internal clock gating on board | 34 gates and resumes at 10 ms threshold, longest resume 7 µs | [status/npu.md](../status/npu.md), `1796895505999593045-3607f364` |

## Implemented OS capabilities and remaining limits

The OS image now implements interrupt-driven completion on GIC IRQ 97
([npu-irq-completion.md](npu-irq-completion.md)), caller-bounded job deadlines
and hardware cancellation with MMU-fault reset recovery
([npu-lifecycle.md](npu-lifecycle.md)), notification-driven client and owner
waits ([npu-owner-events.md](npu-owner-events.md)), shared-buffer resident
queue submission without per-job tensor copies
([npu-resources.md](npu-resources.md)), and internal NPU clock gating after
10 ms of idle ([npu-idle-power-owner.md](npu-idle-power-owner.md)).

Several design boundaries remain excluded or unqualified.

- **Excluded by board policy.** Domain-4 power-off loses shared SRAM contents
  needed by the boot ROM, DCDC2 voltage changes above 800 mV affect shared SoC
  and display rails, disabling `PLL_NPU` at idle adds lock latency and
  cross-PLL disturbance risk, and resetting a non-idle engine without bus-drain
  proof retains resources.
- **Open physical qualification.** Cold master-gate acquisition from an OFF
  state, active-job timeout and missing-IRQ recovery under concurrent load,
  thermal STOP during active work, electrical current savings of idle gating,
  and card-booted NPU graph packs still need board evidence
  ([status/npu.md](../status/npu.md)).
- **Deferred optimizations.** `a733_npu_memory.c` maps 4 KiB pages even though
  `a733_npu_mmu_build` supports 64 KiB and 1 MiB pages. Local CCU clock gating
  during long resident-queue idle (separate from internal engine clock gating
  in [`npu_idle.c`](../../drivers/npu/npu_idle.c)) remains deferred until board
  current measurements justify the added wake latency.
