# Accelerator supplies use the shared PMIC task

GPU startup binds the [runtime PMIC provider](pmic-runtime.md) through `drivers/power/a733_pmic_consumer.c` (`include/a733_pmic_consumer.h`) so every `DCDC4` observation goes through the single `S_TWI0` owner task. NPU startup submits no PMIC request of its own and reads the power-domain owner's boot `DCDC2` verification from the [power-authority](power.md) state word ([npu-startup.md](npu-startup.md)).

**Status.** Implemented, host-tested, and used in OS images that run the GPU. A snapshot proves programmed PMIC enable and selector bytes and does not prove board wiring, measured electrical voltage, or regulator settling.

Consumers never poll the `S_TWI0` bus state machine. A separate provider worker task must keep polling while GPU startup waits for a snapshot result.

## Binding disables competing inherited-bus readers

Before scheduling or acquiring GPU resources, startup constructs one counter, shared platform locks, clock registry, GPU resource manager, rail ledger, and PMIC provider, obtains a copy of the provider's lifetime identity with `a733_pmic_identity()`, and calls `a733_gpu_platform_bind_pmic()`.

- Calling `a733_gpu_platform_bind_pmic()` immediately disables the legacy native GPU inherited-bus reader. Until binding completes, the GPU resource manager's rail callback refuses acquisition, and a binding error leaves that refusal state installed.
- All consumer, provider, manager, and adapter backing structures must remain private, immutable, and disjoint in memory (`a733_pmic_consumer_storage()`).
- Isolated legacy I2C APIs remain compilable for standalone diagnostics but cannot coexist with an active shared provider. Privileged boot admission must exclude any separate legacy reader.

## GPU supply lifecycle and manager-lock handoff

`drivers/power/a733_pmic_consumer.c` manages a rail lease and live PMIC snapshot request for `DCDC4` (or `DCDC2` in standalone tests) across five stages (`NEW`, `RESERVED`, `STABLE`, `REQUESTED`, `SAMPLED`).

1. **Lease acquisition (`a733_pmic_consumer_reserve`).** Acquires a `DCDC4` lease in the rail ledger. By default it takes a shared lease. When GPU performance mode switching is enabled before first reserve (`a733_pmic_consumer_gpu_performance`), it takes an exclusive `DCDC4` lease so the GPU platform can adjust `DCDC4` between high (`A733_GPU_SUPPLY_UV`, 960 mV) and low (`A733_GPU_LOW_UV`, 800 mV) operating points ([performance-modes.md](performance-modes.md)).
2. **Live PMIC snapshot (`a733_pmic_consumer_sample`).** Waits for `a733_pmic_live()` to report `READY`, submits an asynchronous `DCDC4` snapshot (`a733_pmic_submit`), and verifies page 0, chip ID 3, revision 0, enabled bit set, decoded voltage equal to the expected voltage (`A733_GPU_SUPPLY_UV` 960 mV by default, `expected_uv` 960 or 800 mV in GPU performance mode, or 800 mV for `DCDC2`), and matching selector code.
3. **Health and arming outside the GPU lock (`a733_pmic_consumer_health`, `a733_pmic_consumer_arm`).** Before entering the GPU resource manager, the platform re-checks rail lease status, provider liveness, and unchanged snapshot bytes, then arms a single-use handoff bound to the manager recipient, destination struct, and deadline.
4. **Lock-safe copy inside the GPU callback (`a733_pmic_consumer_take`).** While the GPU resource manager holds its own metadata lock, its synchronous rail callback calls `a733_pmic_consumer_take()`. That call performs no provider or rail-ledger lookup (avoiding lock reentry), verifies the armed authorization and snapshot fields, clears `armed`, and copies the six raw bytes into `struct a733_gpu_resource_rail`. If acquisition returns `BUSY`, any unused authorization is cleared immediately.
5. **Refresh, mode change, and shutdown.** The consumer exposes `a733_pmic_consumer_refresh()` to reap and resample under the same deadline, `a733_pmic_consumer_gpu_begin()` to reap and update `expected_uv` (960 or 800 mV) during GPU performance-mode transitions, and `a733_pmic_consumer_gpu_end()` to reap a completed sample during final GPU shutdown while keeping the rail lease intact.

The parent rail lease survives GPU OFF and subsequent starts and cannot be released through the consumer API. An expired deadline, unexpected byte, or provider fault permanently sets `failed = 1`, clears `armed`, retains the consumer's rail lease and any outstanding request, and never retries or falls back to the legacy reader.

## Validation scope

Initial native instruction execution passed all six composition cases (two-consumer admission, minimum NPU observation interval, shared-unbound refusal, exact snapshot destinations, unused GPU authorization, retained ownership, post-startup health, late provider faults, and deadline enforcement under metadata contention), archived in `~/.cache/sunstoneos/evidence/pmic-consumers-20261016/batch-5/` (`inputs.json`, `build.json`, `results.json`). Subsequent GPU OPP (960 mV) and GPU performance-mode extensions are exercised by the GPU platform and performance-mode host checks (`checks/perf-mode-check.py`, `checks/a733-pmic.c`). None of these host checks qualifies physical supply wiring or electrical settling.
