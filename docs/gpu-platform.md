# GPU power binding and shared platform locks

The GPU platform layer (`drivers/gpu/a733_gpu_platform.c`, `include/a733_gpu_platform.h`) connects shared clock, power-domain, and Power Management Integrated Circuit (PMIC) resource admission to the bounded [GPU power controller](gpu-power.md). Its native backend (`drivers/gpu/a733_gpu_platform_native.c`) performs ordered Clock Control Unit (CCU), always-on clock controller (R_CCU), and GPU core power-controller (CORE6) accesses under shared FreeRTOS mutexes. Power-on, power-off, the startup DCDC4 supply raise from 800 mV to 960 mV, repeated open/job/close cycles, and live 1008 MHz / 600 MHz operating-point switches run on the board in the integrated OS ([GPU status](status/gpu.md)).

When bound to the shared PMIC provider (`a733_gpu_platform_bind_pmic`), the platform manages the GPU's vendor operating point (`1008 MHz` on phase-locked loop `PLL_GPU0` with `DCDC4` at `960 mV`, defined in `include/a733_gpu_opp.h`). Before the first power-on, it takes an exclusive `DCDC4` rail lease, raises `DCDC4` from the power-on `800 mV` to `960 mV` with a readback and 1.2 ms settle hold (`A733_GPU_SUPPLY_SETTLE_US`), and then keeps a verified shared `DCDC4` lease through the PMIC consumer. The legacy un-bound mode (without `a733_gpu_platform_bind_pmic`) checks the inherited baseline described in [GPU resource ownership](gpu-resources.md) with synchronous Inter-Integrated Circuit (I²C) reads.

## Admission precedes controller startup

One privileged EL1 task owns each `a733_gpu_platform` instance and registers one exclusive client ID with the global `a733_gpu_resource_manager`. `a733_gpu_platform_begin` records an absolute microsecond deadline and enters `A733_GPU_PLATFORM_ADMIT`. Each call to `a733_gpu_platform_poll` advances one step without spinning.

1. If performance mode is enabled (`a733_gpu_platform_performance_enable`), the platform acquires or validates the parent clock state (`a733_gpu_platform_performance_parent`).
2. If bound to the PMIC provider, the platform runs `supply_raise` before the first power-on to wait for the power-domain owner's boot supply verification, raise `DCDC4` from `800 mV` to `960 mV` if needed, wait `1200 µs` to settle, sample `DCDC4` through the consumer, and arm the consumer view.
3. The platform calls `a733_gpu_resources_acquire` for `A733_GPU_RESOURCE_GPU`. Contention from another resource user returns `A733_GPU_RESOURCE_BUSY`, leaving the platform pending without starting the power controller or holding a token.
4. Once admission returns a resource token, the platform enters `A733_GPU_PLATFORM_STARTING`, starts `a733_gpu_power_on`, and delegates that token to the power controller to run the clock, reset, `TOP5`, and `CORE6` sequence.

`a733_gpu_platform_begin` returns `1` on acceptance and `0` on refusal. `a733_gpu_platform_poll` returns `0` while pending, `1` when `A733_GPU_PLATFORM_ON` is reached, and `-1` on a fault. Those signatures match the GPU service's asynchronous enable callbacks. If the selected performance mode is `A733_GPU_LOW_HZ` (`600 MHz`), the platform transitions down to `600 MHz` at `800 mV` after reaching `ON` while firmware is still stopped.

Any fault during admission, supply raise, or controller startup latches `A733_GPU_PLATFORM_FAILED`, cancels an active power transition, and retains any acquired manager token or rail lease. A retained lease continues to block conflicting mutations even when its manager record remains `STABLE`. Resource-adapter faults mark the record `RETAINED` and halt manager I/O. No automatic release or retry runs after failure.

In the legacy synchronous PMIC mode, an I²C transaction can exceed the outer deadline by one in-progress transfer (10 ms transfer and STOP limits). In both modes, post-return clock checks reject late completion and latch failure. Schedule polls from the service worker and yield between pending results.

## Power off retains ownership through manager release

`a733_gpu_platform_off_begin` and `a733_gpu_platform_off_poll` accept a separate absolute deadline from `A733_GPU_PLATFORM_ON`. The caller must first close job admission, complete firmware shutdown, mask GPU interrupts, and keep every device-visible buffer reserved.

During `A733_GPU_PLATFORM_STOPPING`, the power controller powers down `CORE6` and `TOP5`, gates the bus and core clocks, disables `PLL_GPU0`, asserts external reset, and returns its delegated handle to the platform. In `A733_GPU_PLATFORM_RELEASE`, the platform normalizes performance state if enabled and polls `a733_gpu_resources_release` until the manager verifies electrical state and releases the authoritative token. Contention returns `0` (pending) while the platform continues to hold the token.

If `a733_gpu_resources_release` returns `A733_GPU_RESOURCE_OK` and a subsequent clock check fails, the platform clears `token` to `0` before latching `A733_GPU_PLATFORM_FAILED` so bookkeeping reflects the completed release. Shared gates and the always-on `DCDC4` rail remain enabled.

After reaching `A733_GPU_PLATFORM_OFF`, `a733_gpu_platform_supply_end` (and `a733_gpu_platform_park` for final shutdown) releases the PMIC consumer's active provider request slot while retaining its shared `DCDC4` lease so the PMIC provider can park cleanly.

Electrical power-off and resource release do not prove that GPU firmware or DMA transactions have drained. The native backend calls these functions only after the complete firmware, idle-check, and reset contract in [healthy GPU shutdown](gpu-isolation.md).

## Live performance transitions

When enabled before concurrency with `a733_gpu_platform_performance_enable`, the platform also supports live operating-point changes between `1008 MHz` at `960 mV` and `600 MHz` at `800 mV` through `a733_gpu_platform_performance_begin` and `a733_gpu_platform_performance_poll`. Rate and voltage changes require independently acknowledged firmware idle (or stopped firmware before first start), share the same monotonic deadline and PMIC owner, and return `1` when done, `0` while pending, and `-1` on fault.

## All platform participants share the same mutexes

Create one static `a733_platform_locks` object before any client task becomes runnable, and pass its register and I²C lock callbacks to every CCU, power-controller, and PMIC/I²C participant, including the resource adapter and native power adapter. A second lock instance or an unlocked register write bypasses arbitration.

The mutexes provide priority inheritance and scheduler waits on the AArch64 FreeRTOS port. Admission requires an EL1 task with the scheduler running, interrupts enabled, and no active critical section or interrupt handler. Recursive acquisition and nesting the register and I²C mutexes are refused, so every holder must release or retain its current mutex before acquiring another.

Lock waits advance in intervals of at most one scheduler tick, checking the absolute deadline between waits. A remaining interval shorter than one tick permits only immediate acquisition. If dispatch returns after expiry, a post-acquisition check releases the mutex and refuses device I/O.

On an uncertain transaction, the holder keeps its mutex. The native rail adapter omits release after transport or restoration failure, and other callers can invoke `a733_platform_lock_retain` while holding a mutex to block future acquisition permanently until an independent reset. Because the register and I²C mutexes are separate, healthy CCU register access can continue while the I²C mutex is retained.

## Native register operations have a restricted plan

`drivers/gpu/a733_gpu_platform_native.c` enforces a strict allowlist over memory-mapped I/O (MMIO) banks before locking or touching hardware.

- **Readable registers.** `PLL_GPU0` (`0x020020e0`), GPU Advanced High-performance Bus (AHB) and Memory Bus (MBUS) master gates (`0x020025c0`, `0x020025e0`), `GPU_CLK` (`0x02002b20`), `GPU_BGR` (`0x02002b24`), `R_CCU` power policy unit (PPU) clock gate (`0x070101ac`), and `CORE6` policy, status, `MISR`, `PWCR`, and `IDR0` (`0x07066000` offsets `0x0`, `0x8`, `0x14`, `0x20`, and `0xfb0`). `GPU_TOP` (Arm PCK-600 domain 5) belongs exclusively to the shared power-domain owner and is refused here.
- **Writable updates.** Only the exact `(bank, offset, clear, set)` tuples used by `a733_gpu_power.c` and GPU rate changes, namely single control bits or the `1008 MHz` (`N=84`, `P0=2`) factors in `PLL_GPU0`, clock gate/update/source fields in `GPU_CLK`, bus gate and reset bits in `GPU_BGR`, and full-word writes of `0` or `8` to `CORE6` policy (`0x0`) and `0` to `CORE6` `PWCR` (`0x20`). Any unknown bank, offset, mask, or value is refused before taking the mutex or issuing MMIO.

Every mutation acquires the shared register mutex, reads and modifies within that critical section when `clear != UINT32_MAX`, and completes with a `DSB SY` device barrier before unlocking. The register mutex serializes unrelated fields across drivers, while the resource lease owns GPU-local fields exclusively.

Both native adapters require EL1 execution and identity-mapped strictly ordered device memory (`Device-nGnRnE`). `a733_gpu_platform_native_init` verifies that `CNTFRQ_EL0` equals `24 MHz` (`COUNTER_HZ`), and leaves exception level, page attributes, and watchdog checks to the caller.

Construct the platform objects before the scheduler starts using zeroed static storage in this order.

1. Initialize shared platform locks with `a733_gpu_platform_native_now` and a null context.
2. Initialize the native resource adapter with those lock callbacks, then initialize the global `a733_gpu_resource_manager`.
3. Initialize `a733_gpu_platform_native` with the same lock callbacks.
4. Initialize `a733_gpu_platform` with the manager, its exclusive client ID, and the native power operations, then call `a733_gpu_platform_bind_pmic` when using the shared PMIC provider and connect `begin`/`poll` to the GPU backend.

None of these initializers accesses a hardware peripheral, and every initializer must succeed before tasks become runnable.

## Host checks and retained evidence

The standalone AArch64 platform-binding emulator suite that exercised modeled I²C transfers, contention, lock nesting, and backward clock rejection has been removed from the active tree, and its recorded results are preserved in [gpu-platform.jsonl](evidence/gpu-platform.jsonl). Active host checks still cover the supply-raise path (`checks/a733-gpu-supply-raise.c`), non-spinning power transitions (`checks/event-gpu-nospin.py`), and live operating-point changes ([GPU performance design](designs/gpu-performance.md)). On hardware, GPU power ON/OFF, DCDC4 raise, repeated open/close lifecycles, and live clock switching are demonstrated in [gpu-power.jsonl](evidence/gpu-power.jsonl), [gpu-vendor-default.jsonl](evidence/gpu-vendor-default.jsonl), [gpu-owner-events.jsonl](evidence/gpu-owner-events.jsonl), and [gpu.jsonl](evidence/gpu.jsonl).
