# Accelerator register completion audit

The [original audit](driver-completion-audit.md) covered GPU, NPU, DMA,
IOMMU and crypto registers. A doorbell starts work. Before the CPU reads
a result, the owner must verify completion and reclaim the buffer under
the [driver validation rules](driver-validation.md).

## Primary references

Paths beginning `sources/` are relative to `~/.cache/sunstoneos/`. All Linux
citations use the pinned Orange Pi revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`.

- **CCU.** `drivers/clk/sunxi-ng/ccu_common.c:47–64`, `ccu_gate.c:40–69,157–203`
  and `ccu_nm.c:250–345` (`sources/gpu-power/manifest.json`).
- **GPU.** `bsp/drivers/gpu/imagination/pvr_fw_startstop.c:105–191,205–320`,
  `pvr_ccb.c`, `pvr_fw_mips.c`, `pvr_power.c`, plus BXM DDK
  `services/server/devices/rogue/rgxstartstop.c:775–860,992–1241` and
  `rgxinit.c:420–462` ([start](designs/gpu-firmware-start.md),
  [stop](designs/gpu-firmware-stop.md), `sources/gpu-fw-start-ddk-2ac08e8c/manifest.json`).
- **NPU.** `bsp/drivers/npu/aw_nna_vip/vip2/vip_drv_hardware.c`
  (`reset_vip:104–233`, `vipdrv_hw_submit`, `vipdrv_hw_cancel:1119–1200`) and
  `vip2/os/linux/platform/allwinner/vip_drv_device_platform.c:265–359,1386–1387`
  (`sources/npu/board-vip2-2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/`,
  [reference audit](reference-backsolve-npu.md)).
- **DMA.** Source-lock `dma-platform-sunxi-dma-c`,
  `bsp/drivers/dma/sunxi-dma.c:652–653,1268–1300,2272–2282`.
- **IOMMU.** Source-lock `a733-iommu-v2-c` (SHA-256
  `2cfa66d29a1223d259486c29ef6722fc6eb3679990f39592c8c4d4b11442e31d`),
  `bsp/drivers/iommu/sunxi-iommu-v2.c:516–540` (`sunxi_tlb_flush`) and
  `sunxi_iommu_hw_init`.
- **CE.** [security-sources.json](../drivers/crypto/security-sources.json) and
  [clock-sources.json](../drivers/crypto/clock-sources.json),
  `bsp/drivers/ce/v5/sunxi_ce_reg.c:393–474` and `sunxi_ce_proc.c`.
- **GIC.** Arm IHI 0069G §12.9.1 (`GICD_CTLR.RWP`) and §12.9.7
  (`GICD_ICENABLER`), indexed in [reference-index.md](reference-index.md#cached-primary-sources).

## GPU completion-sensitive writes

Offsets are relative to the named register bank.

| File and function | Write and required observation | Reference and assessment |
| --- | --- | --- |
| `a733_gpu_power.c`, `on_steps`, `a733_gpu_power_poll` | PLL_GPU0, CCU `+0xe0`, output closed, LDO/PLL/lock enable, three LOCK samples spaced > 3 µs, > 20 µs before output opens (same after factor change). | Manual §4.1.4.1–2, §4.1.6.16 and CCU lock helper. Resets on lock loss with 100-read bound and deadline. LOCK checked separately from ordinary readback. |
| Same | GPU0_CLK, CCU `+0xb20`, bit 27 (`GPU0_UPD`) after core gate enable and update request. | Manual §4.1.6.121. Polls UPD clear within 100 reads and deadline. |
| Same, `off_steps` | GPU0_CLK gate disable writes bit 27, waits for UPD clear, checks bit 31, then disables PLL_GPU0. | Manual §4.1.6.121. Follows manual UPD-clear rule within 100 reads and deadline before PLL or reset shutdown. |
| Same | CORE6 `PWCR` `+0x20`, policy `+0`, status `+8` and TOP5 power row. | `sunxi_platform.c` and Arm DEN0051E §5.2.8 ([GPU power](gpu-power.md)). ON/OFF wait for CORE6 status, and TOP5 completion comes from the power owner. Timeouts retain resources. |
| Same | CCU `+0xb24` reset and bus gate, plus PLL disable fields. | Manual §4.1.6.16,122 and CCU disable source. Control readback only (no local reset-done bit). CORE/TOP retirement precedes clock removal. |
| `a733_gpu_performance.c`, `a733_gpu_platform_performance_poll`, `a733_gpu_platform_performance_off` | CCU `+0xb20` source/divider update. | Manual §4.1.6.121. Both paths poll UPD clear before verifying selector, divider and rate. |
| `a733_gpu_platform.c`, `supply_raise`, and `a733_gpu_performance.c` voltage stages | PMIC DCDC4 request, completed snapshot and supply settle. | [GPU performance](designs/gpu-performance.md), [GPU power](gpu-power.md). Both sample time after PMIC collection and reap, then wait strictly past `A733_GPU_SUPPLY_SETTLE_US`. |
| `a733_gpu_resources.c`, `gate`, and native adapter | Shared PCK/fabric gates at RCCU `+0x1ac`, CCU `+0x5c0/+0x5e0` and parent verification. | Manual §4.1.6.82–83. Control readbacks verify retained gate fields and PLL effective gate status. |
| `pvr_gpu_start.c`, `pvr_gpu_start_poll` | `SYS_BUS_SECURE` `+0xa100`, `SOFT_RESET` `+0x100` write-then-read fence. | GPU host start source. Read fences drain writes, followed by rounded-safe 3 µs holds and a fresh firmware-started word. |
| Same | `SLC_CTRL_MISC` `+0x3800`, MIPS remaps `+0x810…+0x8c8`, `SLC` coherency `+0x38c0` and GARTEN release. | GPU host start source and `pvr_mips.c`. No per-write busy bit. Publication precedes release and firmware readiness. |
| `pvr_gpu_stop.c`, `pvr_gpu_stop_poll` | IRQ clear `+0x8b0`, thread associations `+0xb40/+0xb30`, optional unacknowledged `SOFT_RESET` `+0x100`. | DDK `RGXStop:992–1241`, `RGXAckIrqMIPS:420–462`. Polls SIDEKICK `+0x3c8`, SLC idle `+0x3898` and MMU/read status (`+0x1358/+0x1350/+0x1320/+0x1338/+0x3870`) before platform isolation. |
| `pvr_gpu_control.c`, `pvr_gpu_control_poll` | MIPS IRQ clear `+0x8b0` and status `+0x8a8`. | GPU host MIPS interrupt source. Subsequent reads observe remaining work. |
| `pvr_ccb.c`, `pvr_ccb_submit` | `MTS_SCHEDULE` `+0xb00` kick after queue publication. | GPU host CCB source and DDK `__MTSScheduleWrite`. Uses `DSB SY` around the store and device-complete barrier under Device-nGnRnE. Completion still requires return slot or ack. |
| `pvr_gpu_flush.c`, `pvr_gpu_clock.c`, `pvr_gpu_stop.c` | Firmware MMU-cache, clock and idle/OFF commands over CCB. | GPU host CCB interfaces. MMU flush waits for command return. Clock and stop clear their sync word before send and wait for a fresh ack. |
| `gicv3_spi.c`, `gicv3_spi_mask` | `GICD_ICENABLER`, then `DSB SY`. | GIC §12.9.1. Asynchronous disable command. Callers retain a software mask and check `RWP` before rearming (NPU mask callback also checks `RWP`, enable and active state). |

## NPU completion-sensitive writes

| File and function | Write and required observation | Reference and assessment |
| --- | --- | --- |
| `a733_npu_startup.c`, `apply_factors`, `lock_wait`, retune | PLL_NPU CCU `+0x2a0` and gate config `+0x1920`. | Manual §4.1.4.1–2, §4.1.6.56,255. `a733_pll_lock.h` requires three spaced LOCK samples and > 20 µs settle while preserving the reserved bit. |
| Same, local open/stop tables | CCU `+0xb00/+0xb04` resets and gates, SYSCTRL `0x03000008` SRAM route. | Manual §4.1.6.119–120, `npu_clk_init/uninit`, U-Boot `board_sun60iw2.c:119–133`. Each write has readback. Domain ON precedes local open, and local stop keeps the domain and PLL on. |
| Same, `A733_NPU_STARTUP_SETTLE` | 2,000 µs hold after local clocks before controller access. | NPU platform source `:1386–1387`. Includes 1 µs rounding margin and returns PENDING after 1,024 unchanged counter samples under the absolute deadline. |
| `a733_npu_controller.c`, `reset` | NPU `+0` FSCALE pulse, isolation, `+0x3a8` reset assert/deassert with 5/20/20/40/50 µs holds. | `reset_vip:104–233`. Two passes require idle bit 0, control `0x30000`, disabled MMU and final full idle. `platform/a733/npu_native.c` enforces rounded-safe elapsed time with a 1,048,576-loop bound. |
| Same, `a733_npu_open`, `trigger` | MMU directory `+0x3b4`, MMU control `+0x388`, IRQ enable `+0x14`, command address `+0x654`, trigger `+0x3a4`. | NPU init/submit source. Readbacks, clear events and full idle precede bootstrap. Trigger orders address before fetch. Job completion requires event bit 0 and full idle before output acquire. |
| Same, `a733_npu_advance`, completed bootstrap | 10 µs post-bootstrap hold before READY. | VIPLite `vip_drv_hardware.c:848–850`. Separate from reset-event drain, with rounding margin and deadline recheck. |
| Same, `a733_npu_cancel`, `a733_npu_advance` | Cancel bit 3 at `+0x3a8`, > 100 µs rounded assert, release, completion bit 4 and full idle. | `vipdrv_hw_cancel:1119–1200`. Minimum pulse starts after the assert write while preserving the outer deadline. |
| Same, `a733_npu_close` | IRQ enable `+0x14 = 0`, MMU `+0x388 = 0`. | NPU hardware source. Readbacks, barrier and full idle precede CLOSED. |
| `a733_npu_runtime.c`, native adapter | Forwarded controller writes and delays. | Allowlists restrict startup fields and issue `DSB SY` after every write. |

## DMA, IOMMU and crypto completion-sensitive writes

| File and function | Write and required observation | Reference and assessment |
| --- | --- | --- |
| `apps/os/dma.c`, `verify_adopted` | CCU `+0x704` reset/gate, `+0x5e4` MBUS gate, fabric parents (EL3 opens DMA0 in `apps/os/dma-open.c`). | Manual §4.1.6.84–85, [DMA0 contract](dma.md). EL1 verifies gates, parents, routes (`CPU_ROUTE=0xffff`, `MCU_ROUTE=0`, `AUTO_GATE=4`) and quiet channels at adoption. |
| `apps/os/dma.c`, `os_dma0_ch_submit` | Channel descriptor `+8`, IRQ enable `+0x34`, `EN` `+0`. | Manual §13.1.7.6,8. Descriptor and IRQ readbacks precede `EN`. Completion requires chain or cyclic event then teardown. |
| `apps/os/dma.c`, `os_dma0_ch_stop` | IRQ disable, pause, `EN=0`, unpause, W1C pending `+0x38`, descriptor restore. | DMA terminate `:1268–1300`, manual §13.1.7.3,6,7. Polls both `EN=0` and `BUSY=0` before cache invalidation (stronger than reference). |
| `apps/os/audio.c`, `cyclic_rx_position` | Package count/cursor reads bracketing cyclic copy. | Manual package/count fields. One-period guard on `memcpy`. Physical data-versus-cursor arrival remains unqualified. |
| [IOMMU owner](../drivers/iommu/a733_iommu_owner.c), `flush` | Bank and micro TLB flush requests | Waits past 10 µs before clearing the bank request. A new master joining an active bank gets a separate micro flush. |
| [Crypto owner](../apps/os/ce.c) | Task address, interrupt enable, then task load | After wake, checks the selected task's success bits and rejects engine errors or unexpected status. |

## Native providers preserve write order and inter-write holds

All paths below follow [the barrier and nGnRE rules](driver-validation.md).
The NPU adapter admits both `Device-nGnRnE` and `Device-nGnRE`, so endpoint
pulse width remains subject to hardware qualification where `nGnRE` is used.

| Sequence or site | Native provider path | Completion barrier | Source order and required delay |
| --- | --- | --- | --- |
| GPU PLL_GPU0 factors, enables, output gate | `a733_gpu_power.c` → `a733_gpu_platform_native.c:update_reg/read_reg` | `DSB after` on stores, `DSB both` on reads. | Three LOCK samples > 3 µs apart, then > 20 µs settle. |
| GPU module gate/source and CORE6 policy | Power/performance sequencers → `update_reg` | `DSB after` before next write, poll or timestamp. | Manual §4.1.6.121 and BXM callbacks. UPD clear and CORE6 status separate. TOP5 via power owner. |
| Shared GPU/NPU PCK and fabric gates | `a733_gpu_resources.c:gate` → `a733_gpu_resources_native.c:native_update` | `DSB after`, then field readback. | CCU gate helpers. No extra inter-write hold. |
| GPU secure config, reset, MIPS remaps, stop | `pvr_gpu_start/stop/control.c` → `platform/a733/gpu_backend.c:raw_write` | `DSB both` on every 32-bit word. | DDK `DeassertMetaReset` 3 µs holds (rounded-safe) on each side of release. Stop polls idle/status. |
| GPU host CCB payload, cursor, kick | `pvr_ccb.c` → `gpu_backend.c` → `gpu_memory.c` | Fenced stores, `DSB SY` on release/complete, `raw_write` kick. | Payload → cursor → kick per DDK `__MTSScheduleWrite`. |
| Client compute ring, timeline, buffers | `pvr_compute_queue.c`, `pvr_cccb.c`, `platform/a733/gpu_queue.c` | `DSB SY` before KCCB publish, timeline init and around `aarch64_device_cache` DC ops. | Native CCCB ABI. KCCB, timeline and output acquire stay distinct. |
| GPU VM tables and firmware shared state | `gpu_vm_memory.c`, `gpu_memory.c` | `DSB after` publication and sequence stores. | Firmware-started, power-sync and command acks establish state. |
| GPU voltage settling | Platform/performance → PMIC provider | Timestamp after PMIC result and reap. | `sunxiSetVoltage` and `axp2101-regulator.c:383–408`, strict 1,200 µs hold. |
| NPU local CCU resets/gates, PLL_NPU, SRAM route | `a733_npu_startup.c` → `a733_npu_platform_native.c` | `DSB after` accepted stores, `DSB both` reads. | Manual §4.1.4.1–2, VIPLite clock order and 2 ms post-open hold. |
| NPU FSCALE, reset, isolation, cancel | Controller → `platform/a733/npu_native.c:write32` | Pre-store `DMB OSHST`, post-store `DSB SY` on accepted writes only. | `reset_vip` 5/20/20/40/50 µs holds, 10 µs post-reset drain, 100 µs cancel pulse. |
| NPU command address, trigger, output handoff | Controller `trigger/advance` → native adapter | Explicit barrier between address and fetch, full idle before output acquire. | Event + full idle (or cancel ack + full idle) mandatory. |
| DMA0 reset and gates | [EL3 startup](../apps/os/dma-open.c) | `DSB both` | Holds reset for at least 480 ticks of the 24 MHz counter (20 µs). |
| DMA descriptors, enable and stop | [DMA owner](../apps/os/dma.c) | `DSB both` | Address and IRQ setup precede enable. Wait for `EN=0` and `BUSY=0` before reclaiming output. |
| IOMMU install and flush | [OS adapter](../apps/os/iommu.c) | `DSB both` | The barrier orders the request. The flush hold is separate. |
| Accelerator GIC mask/rearm | `gicv3_spi.c` and native IRQ adapters | `DSB after` mask store. | GIC §12.9.1/7. RWP observed separately at rearm or mask callback. |

## What the host checks cover

- [NPU startup](../checks/npu-startup-host.c) (`--completion-only`) checks
  the settle interval from local enable, stopped clocks and ownership on timeout.
  The [native delay check](../checks/npu-native-delay.py) covers all 24 counter phases.
- [DMA startup](../checks/os-dma-open.c) models inherited and reset states.
  The [DMA and audio model](../checks/dma-audio-owner.c) exercises channel failures and
  [IOMMU checks](../checks/a733-iommu-owner.c) cover translation changes.

The old DMA platform reset test and the compiled NPU posted-write test
belong to the [original evidence](evidence/driver-completion-accelerators.jsonl).
The NPU test failed when the post-store `DSB SY` was removed. For board
results see [memory and DMA](status/memory-dma.md), [GPU](status/gpu.md),
[NPU](status/npu.md) and [crypto](status/security.md).
