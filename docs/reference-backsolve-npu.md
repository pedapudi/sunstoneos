# NPU hardware sequences derived from vendor references

**Status.** Reference derivation backed by board verification across startup, SRAM routing, GICv3 interrupt binding, idle clock gating, single-operation graphs, EL0 queue backpressure and MMU fault recovery ([status/npu.md](status/npu.md), [evidence/npu.jsonl](evidence/npu.jsonl)).

This document records the vendor NPU bring-up, register, interrupt, idle-gating and fault-recovery sequences on the Orange Pi Zero 3W (Allwinner A733) derived from pinned Linux kernel source, U-Boot, boot firmware and ARM GICv3 specifications, alongside how SunstoneOS implements and verifies each path.

## Sources and their gaps

Every source is pinned and hashed in `~/.cache/sunstoneos/evidence/reference-backsolve-20261025/npu/sources.json`.

| Reference | Repository and revision | Contents used |
| --- | --- | --- |
| Vendor NPU driver (Vivante VIPLite 2, `aw_nna_vip`) | `orangepi-xunlong/linux-orangepi` `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, `bsp/drivers/npu/aw_nna_vip/vip2/` | Platform clocks, resets, regulators, register sequences for reset, init, MMU, trigger, IRQ, cancel and idle clock suspend, feature database |
| Power-domain, clock and DTS | Same kernel (`pck600_domains.c`, `ccu-sun60iw2.c`, `ccu_gate.c`, `ccu_nm.c`, `sun60iw2p1.dtsi`, `sun60i-a733-orangepi-zero3w.dts`, `sun60iw2p1-cpu-vf.dtsi`, `drivers/base/platform.c`, `domain.c`) | PCK-600 domain 4 (`0x07064000`), PLL_NPU, NPU master/bus/module gates and resets, DCDC2 rail, operating points |
| Shipped kernel configs | `orangepi-xunlong/orangepi-build` `a95129bf30ea11886cc35f08ebb3e69695a26656` (`linux-sun60iw2-{current,legacy}-a733.config`) | Compiled driver branches (`CONFIG_AW_PCK600_DOMAINS`, `CONFIG_AW_PM_DOMAINS`) |
| Board U-Boot | `orangepi-xunlong/u-boot-orangepi` `b791be842935b27268ae3d00e943a9075495f30a` | Shared SRAM routing (`SYSCTRL 0x03000008` bit 1) |
| Boot ROM, boot0, TF-A, SCP | `smaeul/sunxi-blobs` `42aabf4f…` (`fixs-brom` `3a2a7d28…`) and `orangepi-build` (`boot0` `829ea8e3…`, `monitor.fex` `8af16b86…`, `scp.fex` `07e6b976…`) | ROM SRAM routing and stack, PLL bit 24 loop, SCP domain-ON loop, monitor literal audit |
| AI SDK user libraries | `ZIFENG278/ai-sdk` `fc90006d0f6569da2f6726c2d8395877686f5aca` (`libVIPhal.so` `3ed5357b…`, `libNBGlinker.so` `82f049b0…`) | Confirmed user space reaches hardware only through kernel ioctls |
| GICv3 and A733 manual | Mainline Linux `irq-gic-v3.c` (`e5f0a698`), TF-A 2.5 (`drivers/arm/gic/v3/`), ARM IHI0069D, A733 User Manual V1.00 (`a733-user-manual-1.00`) | Priority view shifting, register defaults, memory map |

Closed or unavailable details remain the Vivante register specification, the A733 NPU low-power drain/isolation handshake for PCK-600 domain 4 OFF, documentation of `SYSCTRL 0x03000008`, closed boot0/SCP/monitor sources and which early firmware stage initially powers domain 4 ON at cold boot.

## The vendor build compiles out NPU power management

Both shipped Orange Pi kernels set `CONFIG_AW_PCK600_DOMAINS=y` and leave `CONFIG_AW_PM_DOMAINS` unset (`linux-sun60iw2-*-a733.config:892-893`). Because the NPU driver reads `power-domains` only under `CONFIG_AW_PM_DOMAINS` (`vip_drv_device_platform.c:1212-1214`), `enable_pm` stays false.

- Driver probe calls `npu_clk_init()` directly (`:1332-1337`), and `set_vip_power_clk()` is a no-op (`:423-439`), leaving only a 2 ms delay in `vipdrv_drv_device_init()` (`:1386-1387`).
- The Linux platform bus attaches the NPU to PCK-600 domain 4 with power-on before probe runs (`platform.c:1399`, `domain.c:2774-2776`). The effective vendor order is therefore **domain power ON first, then clocks and resets**.
- Both configs leave `CONFIG_NPU_SET_CLK_VOL` and `CONFIG_NPU_USER_IOMMU` unset, so Linux never changes DCDC2 voltage and always uses the NPU's private MMU with interrupt completion (`vpmdENABLE_POLLING 0`).

## Vendor sequence from cold boot to job completion

<a id="boot-firmware"></a>
<a id="npu-driver-probe"></a>

### Boot firmware, clocks and power domain

1. **ROM routes shared SRAM to CPU.** `fixs-brom` sets bit 1 of `SYSCTRL 0x03000008` (`0x20c`–`0x220`) before using its stack (`0x000f3400`) and FEL scratchpad (`0x000ee800`) inside `0x74000`–`0xf3fff`.
2. **boot0 preserves PLL bit 24.** A boot0 loop (`0x21d4`–`0x2220`) sets bit 24 on ten CCU PLL control words including `PLL_NPU` (`0x020022a0`). SunstoneOS preserves this inherited bit ([npu-pll.md](npu-pll.md)).
3. **U-Boot routes shared SRAM to NPU.** On normal card boot, `board_sun60iw2.c:119-133` clears bit 1 of `0x03000008` with readback. USB boot skips this, so SunstoneOS clears bit 1 during startup (after PLL lock, while resets stay asserted) and sets it again at local stop ([npu-sram-route.md](designs/npu-sram-route.md)).
4. **Power domain and always-on supply.** DCDC2 (`regulator-always-on`, 800 mV on board) supplies NPU VDD and `vdd-edp`. `scp.fex` can request domains 0–10 ON, and `monitor.fex` makes no NPU register accesses. Linux registers PCK-600 domain 4 as already ON after writing its delay row (`+0x170`, `+0x174`, `+0xc00`, `+0xc04`, `+0xc10`) and enabling `R_CCU +0x1ac`.
5. **Master gates and local clocks.** Linux marks AHB master gate (`CCU +0x5c0` bit 6) and MBUS master gate (`CCU +0x5e0` bit 18) `CLK_IS_CRITICAL`. Probe releases AHB (`+0xb04` bit 18), AXI (bit 17) and core (bit 16) resets, sets `PLL_NPU` as parent, enables the bus gate (`+0xb04` bit 0) and module gate (`+0xb00` bit 31), and requests SPI 65 (GIC INTID 97, level high) on register window `0x03600000` (4 KiB).

<a id="job-completion-and-shutdown"></a>

### Controller initialization, submission and idle

1. **Identity and reset.** After a 2 ms settle, `do_init()` writes `+0x000 = 0x00070900` and reads `+0x020`–`+0x030` (product `0x1000003b`, revision `0x9202`, 512 KiB internal SRAM, zero AXI SRAM, 32-bit device VAs). `reset_vip()` runs two reset passes pulsing `+0x000` (`0x70b00`/`0x70900`/`0xf0900`), `+0x10c` (`0x015a0881`/`0x015a0880`) and `+0x3a8` (`1`/`0`), clears `+0x090` bit 6, writes `+0x55c = 0x00ffffff`, and verifies idle `+0x004 == 0x7fffffff`.
2. **MMU and register init.** `init_vip()` configures `+0x100 = 0x140021`, loads the page directory into `+0x3b4 = (pd >> 12 << 4) | 1`, enables page-descriptor MMU mode (`+0x388 = 0x21`), sets `+0x090` bit 6 (reorder bypass with no AXI SRAM), clears `+0x414` bit 0, enables events (`+0x014`), links MMU flush states ahead of the init stream (internal SRAM virtual base `0x400000`), and triggers the bootstrap command.
3. **Trigger, completion and cancel.** A trigger writes the 64-byte-aligned command device address to `+0x654`, issues a memory barrier, and writes `+0x3a4`. Completion reads `+0x010` (read-to-clear). Cancellation pulses `+0x3a8` bit 3 for 100 µs and polls bit 4 up to 200 times at 100 µs intervals.

### Summary of SunstoneOS alignment and remaining differences

Early bring-up divergences (missing SRAM routing, clock-before-power ordering, missing startup window interlock and Nonsecure GIC priority view) have been resolved in [a733_npu_startup.c](../drivers/npu/a733_npu_startup.c), [a733_npu_controller.c](../drivers/npu/a733_npu_controller.c) and [platform/a733/npu_irq.c](../platform/a733/npu_irq.c). Four intentional differences remain.

- **Explicit local stop.** SunstoneOS closes module and bus gates, asserts AHB/AXI/core resets and restores CPU SRAM routing at local stop (`npu_clk_uninit` order) while keeping PCK-600 domain 4 and DCDC2 ON so the boot ROM's shared SRAM remains intact.
- **Narrow event enable.** SunstoneOS enables `+0x014 = 0xc0000001` (AXI error, MMU fault, completion event 0) instead of `0xffffffff`.
- **Single-attempt reset and narrow master-gate writes.** SunstoneOS refuses on a failed reset pass without ten retries, and enables only the NPU master-gate bits instead of the Linux helper's multi-device key masks.
- **No domain-4 power-off, no DCDC2 write, no CCU `+0x1920` auto-gate clear.** Matches the shipped board kernel's effective behavior.

## Command allocation sized by the graph

The vendor `vipdrv_hw_trigger` (`vip_drv_hardware.c:886-890`) always writes `0x10000 | (vipdMAX_CMD_SIZE >> 3)` (`0x1ffff`, 65,535 eight-byte units = 524,280 bytes) to `+0x3a4`, and `cmd_link` uses the same 16-bit eight-byte-unit encoding in LINK commands. SunstoneOS instead sizes each resident slot's command allocation to its assembled stream plus `END` padding rounded to a 4 KiB page (minimum 4 KiB) with an unmapped guard page immediately following, and writes `a733_npu_fetch_word(readable_bytes) = 0x10000 | (min(readable, 524280) >> 3)`.

Board verification confirmed this smaller fetch count. On port 3-1 (`1793615676480712051-ab430778`), 31 resident slots with 4 KiB command allocations and doorbell word `0x10200` completed 7,000 jobs with zero MMU faults and byte-exact outputs.

## EL0 queue backpressure on the board

Resident queue backpressure tests (`apps/npu-graphs` with [queue-aliases.py](../apps/npu-graphs/queue-aliases.py)) place one reviewed graph across 31 resident slots at ring depth 64 and run 1,000 jobs at each in-flight limit $k \in \{1, 2, 4, \dots, 128\}$ on the routed Cortex-A55 core (1,794 MHz, NPU 852 MHz / 800 mV). Board runs `1793615676480712051-ab430778` (`graph-add`, 10.4 µs/job), `1793616163904565650-da3f264f` and `1793616938769293285-42647824` (`graph-relu`, 5.45 µs/job, 183,400 jobs/s) confirmed zero refusals for $k \le 64$, designed ring-full backpressure at $k = 128$, zero lost jobs and working runtime tensor links (`ss_npu_queue_open_linked`).

<a id="interrupt-idle-gating-and-combined-image-paths-re-derived-2026-11-01"></a>

## Interrupt, idle-gating and service paths

### GICv3 priority views and INTID 97

With `GICD_CTLR.DS = 0` and `SCR_EL3.FIQ = 1`, ARM GICv3 shifts Nonsecure Group 1 priorities (IHI0069D §4.8.1). A Nonsecure write of value $v$ stores $(v \gg 1) \mid \text{0x80}$, and a Nonsecure read returns $(\text{stored} \ll 1) \mathbin{\&} \text{0xff}$. Secure EL3 accesses read and write the stored byte directly.

- `apps/os/image-tables.c` and `irq_table.c` install INTID 97 at EL3 as Nonsecure Group 1, level-sensitive, Secure priority `0xd8`, routed to core 1.
- FreeRTOS configures `configMAX_API_CALL_INTERRUPT_PRIORITY = 11` (`portPRIORITY_SHIFT = 4`), writing Nonsecure `0xb0` to `ICC_PMR_EL1`, which stores as `0xd8`.
- Because INTID 97's stored priority (`0xd8`) and virtual timer PPI 27's stored priority (`0xd8` or `0xec`) are not numerically below stored PMR `0xd8`, both are masked inside FreeRTOS critical sections and may safely invoke `FromISR` APIs.
- Outside NPU paths, `A733_IRQ_TABLE_MIN_PRIORITY` in `irq_table.h` remained at `0xb0` (comparing a Secure-view entry against a Nonsecure-view mask, affecting USB2). Secure-view entries that call `FromISR` must be at least `0xd8`.

### Bind refusal of the combined image

Before the Nonsecure priority-view fix, `os_npu_irq_bind` (`platform/a733/npu_irq.c`) compared the Nonsecure readback of INTID 97's priority byte (`0xb0`) against Secure constant `0xd8`, failing bind clause 8 (`1793581334418340064-a4b4d83e`). Updating the EL1 expectation to `NPU_IRQ_NS_PRIORITY` (`0xb0`) resolved the refusal across all nine bind clauses (`1793592163786755757-7c8b2818`).

### OS NPU service start and stop

[`os_npu_start`](../apps/os/npu.c) creates the bootstrap and client tasks.
Opening the device binds interrupt 97 before the startup sequencer runs.
A failed bind can therefore point to interrupt routing even before the
first accelerator register access. On stop, [the interrupt adapter](../platform/a733/npu_irq.c)
masks the interrupt, clears pending state and verifies that it is disabled,
inactive and no longer pending. This check covers interrupt delivery.
The runtime must separately establish that the device has stopped using memory.

### Service reply protocol and the combined-image run

In runtime mode (`apps/os/npu.c`, `drivers/npu/a733_npu_runtime.c`), `OPEN` replies immediately with `BOOTING` (1) while controller bootstrap runs or `READY` (2) afterward (`WAIT` is unsupported in runtime mode). `LOAD` and `SUBMIT` hold their replies until `READY` and `DONE` respectively, and `CLOSE` replies `CLOSED`. After updating `apps/os/npu.c` to accept both `BOOTING` and `READY` from `OPEN`, the combined eight-core CPU + NPU image passed on port 3-3 (`1793592717914134756-b95efca0`, four matching NPU jobs overlapping eight CPU workers, trigger-to-IRQ median 2,904 µs).

### Idle clock gating

Vendor clock suspend (`vip_drv_pm.c`) writes `+0x000` with bits 0 and 9 set, clears bit 9 and waits 1 µs. Resume clears bit 0 with a bit-9 pulse, waits 1 µs and pulses `+0x10c` bit 0. SunstoneOS gates internal clocks after 10 ms of idle (`drivers/npu/npu_idle.c`), checks `+0x004` under mask `0x7fffffff`, restores read-modify-written register values on resume and refuses only if the gate bit fails to clear or settle exceeds 1 ms. Board runs on port 3-3 (`1793595292307271613-0417379e` and five benchmark rounds) completed 130 gate/resume cycles across 61,231 jobs with zero register deviations and resume latency under 8 µs.

### Test graphs through the OS NPU service

The 17 single-operation and chain fixtures (`add`, `sub`, `mul`, `relu`, `sig`, `tanh`, `swish`, `sm32`, `sm64`, `chainA`–`chainC`, `deep`, `mm`, `glu`, `ln176`, `ln64`) plus 6 shader fixtures (`sh-exp`, `sh-floor`, `sh-sin`, `sh-gather`, `sh-resize`, `sh-pad`) are defined in [tools/npu-fixtures.json](../tools/npu-fixtures.json), host-checked in [checks/os-npu-graphs.py](../checks/os-npu-graphs.py) and board-verified byte-for-byte against the SDK simulator on port 3-1 (`1793599785143842348-e58c3f38`, `1793599845892192862-30dc9323`, `1793602347321241109-498efad0`, `1793605718512399089-e43229a0`).

### Predictions

Historical pre-run predictions for the combined CPU+NPU run, idle gating, single-operation graph runs and MMU fault tests all completed on ports 3-1 and 3-3 and are archived alongside their measured results in [evidence/npu.jsonl](evidence/npu.jsonl).

### NPU MMU exceptions

When an NPU access misses or violates the page tables, event register `+0x010` latches bit 30 (`0x40000000`, enabled by `+0x014 = 0xc0000001`). `a733_npu_advance` (`drivers/npu/a733_npu_controller.c`) reads two diagnostic registers matching `vip_drv_debug.c:340-445`.

| Register | Meaning |
| --- | --- |
| `+0x384` | MMU status (4-bit code per unit, where 1 is slave not present, 2 page not present, 3 write violation, 4 out of bound, 5 read security, and 6 write security) |
| `+0x380` | Faulting 32-bit device virtual address (SunstoneOS maps below 4 GiB and ignores `+0x3b8`) |

Following `vipdrv_task_recover`, runtime-mode `SUBMIT` MMU exceptions do not wedge the session. The service releases the faulted slot, runs `a733_npu_recover` (the `+0x3a8` cancel pulse and 200 × 100 µs poll, followed by two reset passes, page-directory reload, event enable and bootstrap command), and returns `NPU_SERVICE_JOB_FAULT` (`ss_npu_run` returns `-3` and populates `ss_npu_last_fault`). On hardware, `+0x3a8` bit 4 never asserts within 200 polls after an MMU fault, so recovery logs the absence of cancel completion and proceeds cleanly to reset (about 32 ms per recovery). Progress bits `marks` (bits 0–11) trace capture, settle, finish, reply, cancel, reinit, ready and client wake.

Negative-test builds compiled with `SUNSTONE_NPU_FAULT_HOOK` in [nbg_assembly.c](../drivers/npu/nbg_assembly.c) redirect one descriptor pointer or shader address (`sunstone_npu_hook_slot`) into an unmapped 1 MiB DRAM canary (pattern `i * 0x9e3779b1 ^ 0xc0ffee11`, CRC-32 `0x4696ca8e`, offset `+64 KiB`) or page 0 (`0x180`). Both board containment suites passed on port 3-1 at 852 MHz and 800 mV (host plumbing modeled in [checks/os-npu-fault.py](../checks/os-npu-fault.py)).

- **Activation and stream-processor descriptors (`1793601982806302701-49b951b4`).** Five faulted jobs (`sig` input, `tanh` output, `add` first input, `sub` output at canary `+64 KiB`, `swish` input at `0x180`) each raised an MMU exception (`mmu_status = 1`, canary CRC unchanged) and recovered, followed by untouched `relu` matching the simulator.
- **Shader data descriptor and program fetch (`1793605718512399089-e43229a0`).** Faulted `floor` (first tensor descriptor, hook slot 100) and `sin` (program address `0x040a`, hook slot 101) each raised an MMU exception at the canary with unchanged CRC and clean recovery, followed by untouched `exp`, `gather`, `resize` and `pad` matching the simulator byte for byte.
