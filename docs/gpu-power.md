# GPU power control runs in the vendor's clock, supply and secure state

The A733 GPU power controller powers the GPU top-level domain (Arm PCK-600 domain 5, `TOP5`) through a row of the [power-domain owner](power-domains.md) and controls the GPU core power policy unit (domain 6, `CORE6`) directly, with the GPU core clocked from `PLL_GPU0` at `1008 MHz` and `DCDC4` at `960 mV`. It follows the vendor sequence derived in [the default GPU power design](designs/gpu-vendor-default.md).

Physical power-on, identity read (`36.56.104.183`), power-off, and repeated power-on in one lifetime were first verified on port 3-1 (`gpu-power-vendor-state`, `gpu-power-first-off`, `gpu-power-second-run`, and `gpu-power-third-run` in [gpu-power.jsonl](evidence/gpu-power.jsonl)). Every earlier image that tried to read the GPU identity without the vendor Exception Level 3 (EL3) security writes, supply voltage, and `PLL_GPU0` clock stalled. The integrated OS now runs this controller for compute, off-screen Vulkan rendering, repeated open/close lifecycles, and live `1008 MHz` / `600 MHz` clock switching ([GPU status](status/gpu.md)). Clock switching while both accelerators are active, critical thermal shutdown, and fault recovery under active direct memory access (DMA) remain open.

The implementation lives in [a733_gpu_power.c](../drivers/gpu/a733_gpu_power.c) with its callback interface in [a733_gpu_power.h](../include/a733_gpu_power.h). One privileged EL1 owner serializes calls and polls the state machine against one absolute microsecond deadline.

In the integrated OS (`SUNSTONE_A733_OS`), the controller uses [nonspinning owner waits](designs/gpu-owner-events.md). Pending register polls, PLL lock samples, fixed delays, and `TOP5` domain requests return `A733_GPU_POWER_AGAIN` with a persisted wait descriptor (`struct a733_gpu_wait`) so the service worker releases its transport lock before sleeping. Final PLL lock samples enforce a `4 µs` minimum hold, the two `20 µs` post-lock waits enforce a `21 µs` hold to account for whole-microsecond rounding, and retry observations sleep for `50 µs` (`A733_GPU_OBSERVE_US`). In non-OS diagnostic profiles, the two `PLL_GPU0` lock waits (up to 100 reads spaced 3 µs apart, requiring three consecutive locked reads), the two GPU clock update-bit waits (up to 100 reads), and the `20 µs` holds spin inside `a733_gpu_power_poll` and yield early if the clock fails to advance for 1,024 consecutive samples (`A733_GPU_SPIN_STALLED_READS`).

Error codes identify the exact failure class. A refused domain row returns `A733_GPU_POWER_STATE`, a failed domain returns `A733_GPU_POWER_DOMAIN`, a `PLL_GPU0` write mismatch returns `A733_GPU_POWER_PLL`, an unlocked PLL wait returns `A733_GPU_POWER_LOCK`, and a stuck clock update bit returns `A733_GPU_POWER_UPDATE`. An expired deadline, backward clock sample, callback failure, or unexpected register value latches `A733_GPU_POWER_FAILED` and halts all further I/O without automatic rollback.

## Shared resources require an explicit owner

Before any register step runs, the resource manager must acquire three groups of leases.

- Exclusive GPU `LOCAL` authority covering the GPU-local clock (`0xb20`), external bus gate and reset (`0xb24`), `PLL_GPU0` (`0x0e0`, used by no other block), and `CORE6` policy and `PWCR`. `TOP5` is accessed exclusively through the shared power-domain owner's row.
- Shared `DCDC4` at `960 mV`. Because the GPU core runs from `PLL_GPU0`, it holds no `PERI0` parent clock lease.
- Shared leases for the `24 MHz` oscillator, the power-controller (PPU) bus clock, and the GPU Advanced High-performance Bus (AHB) and Memory Bus (MBUS) master gates.

The default operating point comes from the vendor device tree node `opp@1008000000` at its `opp-microvolt-vfdefault` voltage of `960 mV` ([a733_gpu_opp.h](../include/a733_gpu_opp.h), which also stores all 21 speed-bin voltages from `860 mV` to `960 mV`). Before the GPU's first ON, the [GPU platform](../drivers/gpu/a733_gpu_platform.c) takes an exclusive `DCDC4` lease, reads the PMIC selector, writes `960 mV` with readback if `DCDC4` sits at power-on `800 mV`, releases the exclusive lease, and waits `1.2 ms` (the regulator's `1 ms` ramp for `160 mV` at `250 µV/µs` plus the vendor's `200 µs` margin). The PMIC provider permits `DCDC4` writes only to voltages in the speed-bin table. The supply consumer then samples and holds `DCDC4` shared at `960 mV`, where it stays after GPU OFF because the board marks `DCDC4` always-on.

At entry, the controller checks that the PPU clock is open and refuses any inherited GPU whose core clock, bus gate, external reset release, or enabled `PLL_GPU0` suggests active execution. Resource acquisition can run before that refusal, and a failed controller preserves its diagnostics without releasing leases automatically.

Register operations touch four physical address banks.

| Register bank | Physical base | Fields used |
| --- | --- | --- |
| Main Clock Control Unit (`CCU`) | `0x02002000` | `PLL_GPU0` `0x0e0`, AHB gate `0x5c0[7]`, MBUS gate `0x5e0[16]`, `GPU_CLK` `0xb20`, bus gate and reset `0xb24[0,16]` |
| Always-on clock controller (`R_CCU`) | `0x07010000` | Power-controller gate `0x1ac[0]` |
| Shared `TOP` power controller | `0x07060000` | Domain 5 (`TOP5`) policy `0x5000`, status `0x5008`, and sequencing delays via its owner row |
| GPU-owned `CORE` power controller (`CORE6`) | `0x07066000` | Policy `0x0`, status `0x8`, `PWCR` `0x20`, plus read-only `MISR` `0x14` and `IDR0` `0xfb0` |

Shared gates are read-only in this controller. The platform's register-update callback preserves unrelated fields atomically under the shared register mutex. `GPU_CLK` writes set the update bit (bit 27), which clears in hardware once the new clock configuration takes effect, and both ON and OFF wait for bit 27 to clear.

Each PCK resource manager allocates one lease record per enabled client. The integrated OS binds clients from sealed board and application tables ([apps/os/image-tables.c](../apps/os/image-tables.c)), encoding both record index and generation into every token so stale tokens are rejected in constant time.

## Startup and shutdown follow the vendor order

Power-on (`on_steps` in `a733_gpu_power.c`) first records the AHB and MBUS master gate words (`CCU 0x5c0` and `0x5e0`) and verifies that `R_CCU 0x1ac[0]` is set, `GPU_CLK` is gated on source 0 (`PLL_GPU0`) with divider 1, bus gate and reset are cleared, and `PLL_GPU0` is disabled with input divider `M1 = 1`. It then captures `CORE6` policy, status, `IDR0`, `MISR`, and `PWCR`. Whole `CORE6` policy and status words must both be `0`, both be `8`, or match the power-up state (policy `8`, status `0`, `PWCR 0x101`). Because `CORE6` sits in the always-on PCK block, these reads succeed even when `TOP5` is OFF. The controller then executes seven ordered stages.

1. Writes `CORE6 PWCR` to `0`, verifies the write, and notes `CORE6` status.
2. Enables `PLL_GPU0` following `ccu_pll_gate_helper_enable` by clearing the output gate (bit 27), setting the low-dropout regulator (LDO, bit 30), enable (bit 31), and lock enable (bit 29) with readbacks, waiting for three consecutive lock reads (bit 28), holding `20 µs`, and opening the output gate.
3. Releases GPU bus reset (`0xb24[16]`), opens the bus gate (`0xb24[0]`), opens the core clock gate with update bit (`0xb20[31,27]`), waits for bit 27 to clear, writes bit 27 a second time, and waits for it to clear (`sunxi_enable_clks_wrap`).
4. Sets `PLL_GPU0` to `1008 MHz` (`N = 84`, `P0 = 2`) following `ccu_nm_set_rate` by clearing the output gate, writing factors, toggling lock enable, waiting for three consecutive lock reads, holding `20 µs`, and opening the output gate.
5. Requests the `TOP5` domain row ON while the GPU is clocked (`sunxiPrePowerState`).
6. Re-reads `CCU 0x5c0` and `0x5e0` and requires the AHB gate (bit 7) and MBUS gate (bit 16) to be open.
7. Writes `CORE6` policy `8`, records `MISR`, and polls `CORE6` status until it reads `8` before permitting GPU register access.

Master gates are checked only after `TOP5` ON because `TOP5` OFF closes them and prevents software writes while `TOP5` is OFF ([TOP5 OFF closes the GPU master gates](#top5-off-closes-the-gpu-master-gates)). The vendor marks both gates `CLK_IS_CRITICAL` (`ccu-sun60iw2.c:587–590, 658–661`) and never touches them after boot. Every write is read back, and although the vendor never polls `CORE6` status, this controller requires `status == 8` before leaving ON.

Power-off (`off_steps`) requires stopped firmware, closed job admission, and masked GPU interrupts. Following `sunxiPostPowerState`, it writes `CORE6` policy `0`, polls `CORE6` status to `0`, and requests the `TOP5` row OFF while the GPU is still clocked. It records both master gate words, then closes the bus gate, closes the core clock gate with bit 27 and waits for bit 27 to clear, disables `PLL_GPU0` (output gate, lock enable, enable, LDO, each read back), asserts external reset, and records the master gates again. Finally it releases its shared leases through the resource manager, which confirms `CORE6` policy and status `0` and `PLL_GPU0` disabled.

When a fault occurs, the controller stops at the failing step, retains all leases and the `TOP5` row, makes no further hardware access, and leaves deterministic state by phase.

- An ON failure before stage 2 leaves the GPU gated, in reset, and `PLL_GPU0` disabled, with at most `PWCR = 0` written.
- An ON failure in stages 2 through 4 leaves clocks and `PLL_GPU0` at the last completed step with `TOP5` untouched.
- An ON failure in stages 5 through 7 leaves the GPU clocked at `1008 MHz` with `TOP5` in whatever state the owner returned. A closed master gate fails at stage 6 with `A733_GPU_POWER_STATE`.
- An OFF failure at `CORE6` or `TOP5` leaves the GPU clocked so clock-dependent handshakes can still complete.
- An OFF failure during clock teardown leaves `CORE6` and `TOP5` OFF and the clocks at the failing step.

## TOP5 OFF closes the GPU master gates

Powering `TOP5` off closes the GPU AHB master gate (`CCU 0x5c0[7]`, reading `0x1101037f`) and MBUS master gate (`CCU 0x5e0[16]`, reading `0xf1045803`), and neither gate accepts writes while `TOP5` is OFF. Powering `TOP5` back ON reopens both gates (`0x110103ff` and `0xf1055803`). Because the vendor marks both `CLK_IS_CRITICAL` (`ccu-sun60iw2.c:587–590, 658–661`, skipped by `ccu_gate_init` at `ccu_gate.c:129`), SunstoneOS leaves both gates untouched while `TOP5` is OFF, permits `TOP5` ON from OFF with closed gates in the power-domain owner, checks both gates open immediately after `TOP5` ON, and records both words at ON entry, after `TOP5` ON, after `TOP5` OFF, and at OFF completion.

Before each `TOP5` ON from OFF, the power-domain owner rewrites the domain's five delay registers and reads them back. Because the `+0xc10` register reads `0x00ff0008` after OFF and preserves bits 23:16 when `8` is written, the owner compares only the low 16 bits. The vendor writes the delay row once at registration (`sunxi_pd_init`, `pck600_domains.c:126–142`) without readback. Because `TOP5` lacks `ppu-always-on` (`sun60iw2p1.dtsi:766–768`), `sunxiPostPowerState` (`sunxi_platform.c:361,379`) powers `TOP5` off once the shared NoC System Interconnect (NSI) GPU master autosuspends (`sunxi-nsi.c:1203–1215`).

The PMIC supply consumer holds its completed `DCDC4` sample in a provider slot so subsequent admissions verify the rail without new I²C traffic (`a733_pmic_consumer.h`). After OFF, `a733_gpu_platform_supply_end` releases that slot while keeping the shared `DCDC4` token so the PMIC provider can park, and a later ON re-samples. Three board runs (`gpu-power-first-off`, `gpu-power-second-run`, and `gpu-power-third-run`) established these behaviors.

Electrical power-off does not prove that outstanding GPU memory transactions have drained, so this controller must not implement `pvr_gpu_stop_ops.isolate` on its own without [GPU shutdown](gpu-stop.md). The `lease_attempted` and `lease_held` fields track callback progress so platform recovery can reconcile partial ownership (for example, a completed release followed by a deadline expiry clears `lease_held` while latching failure).

## Focused checks and source identities

`checks/event-gpu-nospin.py` tests the OS controller against a modeled `PLL_GPU0` and verifies ON/OFF order, minimum holds, read-count bounds, domain publication, and retained deadline faults. After ON, `PLL_GPU0` reads `0xf9105300` and after OFF it reads `0x01105300`, preserving unrelated fields and shared gates while obeying the vendor clock, reset, and `CORE6` ordering.

Two broader earlier host test suites (253 retained fault injections and all `CORE6` entry-state permutations) are no longer in the active suite and remain recorded under `~/.cache/sunstoneos/evidence/gpu-vendor-default-20261025/` and `docs/evidence/gpu-power.jsonl` (`gpu-power-core-host-checks`). The active [supply-raise check](../checks/a733-gpu-supply-raise.c) exercises `a733_gpu_platform` with the real PMIC provider, rail ledger, supply consumer, and power-domain owner, verifying `800 mV` to `960 mV` raise with bit 7 preserved and `1.2 ms` settle, no-op at `960 mV`, busy retries, refusal and cleanup at `860 mV`, and refusal after a failed boot check. A historical reference cross-check (`docs/evidence/power-domains.jsonl`, `power-domains-implementation-notes`) also compared the extracted Linux `pck600_domains.c` and CCU helpers against `checks/power-domains-pck.c` and verified the 22-entry `a733_gpu_opp.h` table against `opp@1008000000`.

Pinned vendor references come from the [board kernel](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f).

- `bsp/drivers/pm_domain/pck600_domains.c` and `bsp/include/dt-bindings/power/sun60iw2-power.h` define domain IDs, sequencing delays, policy requests, and acknowledgements.
- `bsp/drivers/clk/sunxi-ng/ccu-sun60iw2.c`, `ccu_gate.c`, `ccu_nm.c`, and `ccu_common.c` define clocks, gates, PLL helpers, resets, divisors, and the update key.
- `arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi` and `sun60i-a733-orangepi-zero3w.dts` define register bases, supply wiring, and operating points.
- BXM Driver Development Kit (DDK) `services/system/rogue/rgx_sunxi/sunxi_platform.c` defines `CORE6` writes and clock/domain order on initial power-on, later power-ons, and power-off.

Downloaded reference files retain their original license notices. The native controller requires `status == 0` on OFF, whereas the upstream helper accepts any status other than `8`.

## Audit of the nonreturning identity probe

Auditing the pinned kernel sources identified one shutdown prerequisite. `pck600_domains.c:126–142,269–283` initializes five delay registers at domain registration regardless of initial power state (`547–569`). When adoption skips ON on an inherited ON domain, the power-domain owner initializes those five words before the first OFF with readbacks and deadline checks. Offsets `0xc00`, `0xc04`, and `0xc10` are vendor-specific extensions absent from the Arm PCK-600 Technical Reference Manual (TRM), so the owner uses the pinned values verbatim. Earlier host results for the owner's two transition paths and 18 failure cases live in `~/.cache/sunstoneos/evidence/gpu-first-off-delays-20261024/snapshot/manifest.json`.

| Source and location at pinned kernel revision | Finding |
| --- | --- |
| A733 manual 4.1.6.121–122 and `ccu-sun60iw2.c:1021–1049` | Source 3 selects `PERI0` `400 MHz`, divisor 0 masks no cycles, bit 31 gates the core, and `0xb24[0,16]` control bus gate and reset. |
| `ccu_div.c:110–140`, `ccu_mux.c:182–208`, `ccu_gate.c:144–148,213–243` | Rate, parent, and gate writes include the update key. Only `CCU_FEATURE_CLEAR_MOD` selects a clear-bit wait, while GPU uses `KEY_FIELD_MOD` alone. |
| Open PVR `pvr_power.c:256–307` | Enables parent, core, and bus clocks, waits at least `1 µs`, and releases reset, reversing on shutdown. |
| BXM `sunxi_platform.c:167–275,911–922` | Initial probe requests runtime power before clocks, releases reset before bus/core enable, and writes bit 27, matching manual 4.1.4.4. |
| BXM `sunxi_platform.c:345–353,374–380` | Later runtime callbacks enable clocks before `TOP5`/`CORE6` ON and request OFF before disabling clocks. |
| Open PVR `pvr_device.c:511–541,595–603,680–739`, `pvr_power.c:353–376` | Runtime power precedes the 64-bit identity read and legacy 32-bit fallback, and identity precedes firmware load. |

The [pinned official build recipe](https://github.com/orangepi-xunlong/orangepi-build/tree/a95129bf30ea11886cc35f08ebb3e69695a26656) confirms that Zero 3W selects `linux-sun60iw2-current-a733.config`, which disables `CONFIG_AW_DRM_POWERVR` (line 450) and sets `CONFIG_AW_GPU_TYPE="bxm"` (line 1124). `scripts/compilation.sh:528–530` builds `bsp/modules/gpu` (`pvrsrvkm.ko` with `PVR_SYSTEM=rgx_sunxi` and `sunxi_platform.o`) and installs it for Bullseye, Resolute, and Trixie desktop profiles (`sun60iw2.conf:137,162–166`). BXM is therefore the default build reference, although a given released image can override configs (`~/.cache/sunstoneos/evidence/gpu-power-id-diagnosis-20261024/reference-audit/driver-selection.json`). Note also that `pck600_domains.c:186–213,282` attaches clocks without `GENPD_FLAG_PM_CLK`, so generic power-domain code does not toggle GPU clocks automatically (`drivers/base/power/domain.c:2084–2086`).

## CORE6 starts with an unfinished ON transition

After board reset, `CORE6` reads policy `8`, status `0`, and `PWCR 0x101`, and stays there until the GPU is clocked in the vendor state. Board records `gpu-power-core6-admission-refusal`, `gpu-power-core6-corrected-run`, `gpu-power-delay-row-probe`, and `gpu-power-wrapper-reads` establish this behavior.

### The entry words are the PPU's power-up values

- **`PWCR 0x101`.** Arm DEN0051E Table 5-10 specifies `0x101` as the reset value for a PPU with one device Q-Channel (`DEVQACTIVE 0` bit 8 and `DEVREQEN` bit 0 both enabled).
- **Policy `8` with status `0`.** A PPU whose default policy is ON starts transitioning to ON at reset and updates `PWR_STATUS` only when the transition finishes (DEN0051E section 4.2.1 and Table 5-4 note a).
- **Other domains complete.** A read-only bundle on port 3-3 with no GPU or NPU power request observed domains 1, 4, and 5 already at policy `8` and status `8`.
- **No prior software writer.** The preceding provider-readiness image makes no PCK writes, confirming these are hardware reset values.

During a Q-Channel OFF-to-ON transition, the PPU powers the domain, raises the Q-Channel request, releases domain reset, and waits for the device to accept (DEN0051E Figures 4-18 and 4-21). Because `GPU_CLK` is gated (`0xb20[31] == 0`) and bus reset is asserted (`0xb24[16] == 0`), the GPU's Q-Channel logic cannot clock or accept, and an upward Q-Channel transition cannot be denied (DEN0051E section 4.2.9), leaving `CORE6` waiting at status `0`.

The vendor BXM adapter encounters the same state in `sunxi_platform_init` (`sunxi_platform.c:912–920`), writing `CORE6 PWCR = 0` and policy `8` before enabling GPU clocks so transitions proceed without Q-Channel handshakes (DEN0051E section 4.1.3).

### Native admission accepts the power-up state

`a733_gpu_power.c` admits `CORE6` when policy and status are both `0`, both `8`, or in the exact power-up state `(policy == 8, status == 0, PWCR == 0x101)`. Any other `PWCR` with policy `8` and status `0` indicates another writer and is refused before any hardware write. Although DEN0051E section 5.2.8 marks writing `PWCR` during a pending transition as UNPREDICTABLE, the vendor adapter performs that exact write before clocking the GPU.

After admitting `CORE6`, the controller writes `PWCR = 0`, enables `PLL_GPU0`, releases GPU reset and opens bus and core clocks, programs `PLL_GPU0` to `1008 MHz`, requests `TOP5` ON, checks both master gates, writes `CORE6` policy `8`, and polls `CORE6` status until `8`. After the `PWCR` and policy writes, `SETTLE` steps record `CORE6` status (requiring `0` or `8`), and the final `POLL` step verifies `status == 8` before enabling GPU register access.

### What the vendor code does around the CORE6 write

- **BXM adapter (`sunxi_platform.c:863–945`).** Enables the GPU regulator and voltage, requests `TOP5`, writes `CORE6 PWCR = 0` and policy `8`, enables `PLL_GPU0` and `PERI0` outputs, releases reset, opens bus and core clocks with bit 27, and never reads `CORE6` status. Immediately before `RGXStart`, each power-on also runs `sunxi_secure_config` ([below](#the-vendor-writes-the-wrapper-only-through-the-secure-configuration)), while the first core identity read runs at probe before secure configuration.
- **Vendor domain table (`pck600_domains.c:554`).** Defines a `CORE6` delay row (`0x1f1f1f`, `0x1f1f`, `0x08080808`, `0x0808`, `8` at `0x170`, `0x174`, `0xc00`, `0xc04`, `0xc10`), matching `TOP5`, but because `sun60iw2p1.dtsi` comments out the `CORE6` node, `sunxi_pd_init` never writes `CORE6` delays.
- **System Control Processor (SCP) firmware (`0x5e7e–0x5f80`).** Its standby-resume routine clears `R_CCU 0x250` bits 3 and 8 (`vdd-sys2usb`, `vdd-usb2cpus`) while keeping bit 0 (`vdd-ddr`), ORs policy `8` into rows 0 through 10, polls every status except `CORE6`, and re-enables PLLs (`docs/reference-backsolve-gpu.md`).
- **Power, Reset, and Clock Management (PRCM) and interrupt masks.** Manual section 4.2.4 defines no separate GPU power switch, `R_CCU 0x1ac[0]` opens the PPU bus clock, and `PPU_IMR`/`PPU_AIMR` mask interrupts without gating transitions (DEN0051E section 5.2.12).

### The vendor writes the wrapper only through the secure configuration

The GPU wrapper at `0x01880000` (`sunxi_dvfs_ctrl.c:113–150`) defines `+0x100` (`pwr_cmp_dly`) and `+0x104` (`pwr_qchan_cfg`), neither of which active vendor builds write (`SUNXI_DVFS_CTRL_ENABLE` is undefined and `pwr_cmp_dly` is commented out). The only active wrapper write is `drm_ctrl = 0` at `0x01880014` in `sunxi_secure_config` (`sunxi_platform.c:964–979`), paired with writing `2` to `SMC0 0x0a0000b0` (`SMC_DRM_GPU_HW_RST`) just before `RGXStart`.

At probe, the vendor reads `RGX_CR_CORE_ID__PBVNC` (`0x01800020`, as two 32-bit loads `+0x24` then `+0x20`) after `sunxi_platform_init` sets power, voltage, and `1008 MHz` and before secure configuration. On later power-ons it reads `RGX_CR_TIMER` (`0x01800160`) before `RGXDoStart` (`gpu-power-vendor-identity-trace`, `~/.cache/sunstoneos/evidence/gpu-wrapper-reference-20261025/sources.json`).

### The probe-read probe makes the vendor's probe-time read, then the secure configuration

The historical probe-read diagnostic (`apps/gpu-power-id`, since retired after bring-up) ran the default power path, read the core identity, applied `SMC0 0x0a0000b0 = 2` and wrapper `drm_ctrl = 0` inside a D/A/I/F-masked EL1 window with exception-vector restoration, read the identity again, and restored both words. The coordinator approved those two writes on 2026-10-25 because the vendor performs them on every GPU power-on. Later default-path runs succeeded and read `36.56.104.183` (`gpu-power-probe-read`, and `gpu-firmware-start-probe-read` in [gpu-firmware-start.jsonl](evidence/gpu-firmware-start.jsonl)).

### The wrapper-write probe was refused

A proposed probe that wrote `pwr_cmp_dly` and `pwr_qchan_cfg` to force core 0 `q_accept` HIGH in software was refused before running on hardware because no vendor source drives `CORE6`'s Q-Channel from software.

### The vendor-state run reads the identity

Applying 28 of BL31's EL3 security writes, `DCDC4` at `960 mV` (`0xae` selector, `1.2 ms` settle), `CORE6 PWCR = 0` and policy `8`, `PLL_GPU0` enabled (both lock waits succeeded in four reads), GPU reset/bus/core clocks enabled on `PLL_GPU0`, and `PLL_GPU0` at `1008 MHz` read identity `36.56.104.183` (`0x00240038` and `0x006800b7`) on port 3-1, with `CORE6` status `8` and `MISR = 0x100` (`gpu-power-vendor-state`). Which subset of those three changes is strictly required was left unseparated, and all three form the default path ([default GPU power design](designs/gpu-vendor-default.md)).

<a id="an-unpowered-gpu-core-is-the-leading-hypothesis-for-both-failed-gpu-runs"></a>
Two earlier GPU runs on ports 3-1 and 3-3 stalled because they accessed GPU registers without writing `CORE6` policy `8` (`gpu-power-unpowered-core-hypothesis`, `gpu-power-identity-probe-no-return`).

### The CORE6 delay-row writes are removed

Because the vendor never writes `CORE6`'s delay row and the board already holds the vendor delay values at reset, `a733_gpu_power.c` and `a733_gpu_platform_native.c` neither read nor write `CORE6` delay registers. A failed power-only lifetime leaves `TOP5` ON and `CORE6` in its last state (`gpu-power-failed-lifetimes`), requiring power removal to reset PCK and CCU.

## CORE ownership follows the selected BXM adapter

The selected `rgx_sunxi` source defines `USE_FPGA` unconditionally (`sunxi_platform.c:70`), and `SysDevInit` (`sysconfig.c:281,337–338`) installs its Pre/Post callbacks. Because `sun60iw2p1.dtsi:766–774` comments out the `CORE6` device-tree node, the generic domain driver skips `CORE6` and the GPU power controller owns `CORE6` policy, status, and `PWCR` directly.

Arm [DEN0051E section 5.2.8](https://documentation-service.arm.com/static/5f873177f86e16515cdb6d99) requires a settled static policy before changing `PWCR`, so native admission compares complete policy and status words, rejecting dynamic, locked, operating-mode, or mismatched values except for the reset power-up state described above. Setting `PWCR = 0` disables device Q-Channel handshakes (DEN0051E section 4.1.3) and does not prove transaction drain, so firmware stop remains mandatory before OFF.

While the vendor helpers do not wait for `CORE6` status acknowledgement, the native controller requires `status == 8` on ON (after clocks run) and `status == 0` on OFF (before clock teardown). Diagnostic profiles spin up to `A733_GPU_SPIN_US` (`50 µs`) per poll, whereas `SUNSTONE_A733_OS` returns `A733_GPU_POWER_AGAIN` with a `50 µs` retry timer. Timeout, I/O error, or unexpected status retains the `TOP5` row, rail lease, and GPU leases without rollback.

Host inspection of the pinned [SCP firmware](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/scp.fex) (SHA-256 `07e6b97628101963e7944e012948c4bdf721f914bad347acd7dfbde89db42749`) shows offsets `0x5ec6–0x5ee8` writing `policy |= 8` to rows 0–10 while skipping only `CORE6`'s status poll (`~/.cache/sunstoneos/evidence/npu-low-power-source-20261024/source-search.json`). This firmware inspection provides reference context only, and SunstoneOS does not invoke it at run time.

With immediate acknowledgement, `CORE6` control performs two writes and eleven reads on ON (including five diagnostic reads of `PPU_IDR0`, `PPU_MISR`, and intermediate statuses), one write and two reads on OFF, and two release reads. The `a733_gpu_power` struct caches policy, status, `PWCR`, all 13 diagnostic notes (`enum a733_gpu_core_note`), PLL lock and clock update read counts, the last `PLL_GPU0` word, and a `core_seen` bitmask so failure reports can print diagnostics without touching hardware again. Focused software check results are recorded in `gpu-power-core-host-checks`.
