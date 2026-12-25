# The GPU powers on in the vendor's clock, supply and secure state

This power sequence is implemented and board-demonstrated on both port 3-1 and
port 3-3 across single and repeated open/close cycles, compute queues, Vulkan
rendering, and live operating-point changes. Host models cover the failure
states. [Vendor point evidence](../evidence/gpu-vendor-default.jsonl),
[GPU status](../status/gpu.md)

Three steps performed by the vendor software stack make the GPU core identity
register (`36.56.104.183`) readable on the A733: Arm Trusted Firmware (BL31)
cold-boot security writes at Exception Level 3 (EL3), raising the DCDC4 power
rail to 960 mV, and clocking the GPU core from its dedicated Phase-Locked Loop
(`PLL_GPU0`) at 1008 MHz. Earlier images that omitted these steps stalled when
reading the GPU identity register. They are now the default GPU power path.
Because the A733 manual states that the PLL and Power/Reset/Clock Management
(PRCM) security switches have no effect in non-security mode (section 4.2.5.26)
and `PLL_NPU` locked from Non-Secure EL1 without them, the DCDC4 supply rail
and `PLL_GPU0` are the primary candidates, although the three steps have not
been tested individually in isolation.

Hardware citations come from [reference-backsolve-gpu.md](../reference-backsolve-gpu.md)
and pinned board kernel `2ac08e8c7` (`sunxi_platform.c`, `ccu_gate.c`,
`ccu_nm.c`, `ccu_common.c`, `ccu-sun60iw2.c`, `pck600_domains.c`, and
`sun60iw2p1.dtsi`). References to BL31 cite `monitor.fex` (SHA-256
`8af16b86...5b2632`) by file offset.

## EL3 security setup runs in every image

Every SunstoneOS EL3 boot entry runs BL31's `sunxi_security_setup` cold-boot
writes (writes 9 through 17 of [tf-a-monitor.md](../vendor-firmware/tf-a-monitor.md))
in BL31's exact order via `include/a733_el3_security.h` before any core enters
Non-Secure EL1. The shared entry points are `platform/a733/monitor.c` (returning
images), `apps/storage-read-single-core/monitor.c` (single-core images), and
`apps/os/boot.c` (`a733_smp_boot` for integrated OS images, after starting
secondary cores and before EL1 continuation). QEMU models (`MONITOR_QEMU`) skip
these writes because the emulated machine lacks those A733 blocks.

Running these writes on every physical boot keeps hardware state uniform across
warm resets. The Secure Peripheral Controller (SPC), TrustZone Memory Adapter
(TZMA), PRCM, Clock Control Unit (CCU), and Direct Memory Access (DMA)
controllers retain their security bits across `RMR_EL3` warm resets until full
power removal, so executing the setup in every image ensures one predictable
state regardless of boot order.

Each write grants Non-Secure EL1 access.

| BL31 write | Address and value | `monitor.fex` offset | Non-Secure access granted | SunstoneOS conflict check |
| --- | --- | --- | --- | --- |
| 9, 10 | SPC ports 0–13 and 16–23 set registers (`0x02054004 + 0x10*n = 0xffffffff`) | `0xc3cc`, `0xc3e0` | Peripherals behind those SPC ports (port map undocumented) | Write-only set registers (read 0 on board). All EL1 drivers retain access |
| 11 | `S_TZMA` (`0x07003000`, `+0x4`, `+0x8 = 0`) | `0xc408` | On-chip SRAM regions | Monitors store state in DRAM (`0x41000000`, `0x42005000`), and NPU SRAM routing uses `SYSCTRL 0x03000008` |
| 12 | `S_SPC` (`0x07002004`, `+0x14`, `+0x24 = 0xffffffff`) | `0xc41c` | Always-on peripherals (PMIC `S_TWI0`, `R_CCU`, RTC) | Write-only set registers (read 0 on board). Always-on EL1 drivers retain access |
| 13 | `PRCM_SEC_SWITCH_REG` (`0x07010290 |= 7`) | `0xc438` | CPUS bus clock, PRCM PLL, and power registers | Board readback changes from `0` to `7` |
| 14 | `CCMU_SEC_SWITCH_REG` (`0x02003f00 = 7`) | `0xc448` | PLL, bus, and MBUS clock registers including `PLL_GPU0_CTRL_REG` and `NSI_CLK_REG` | Board readback changes from `0` to `7` |
| 15 | `DMAC0` `DMA_SEC_REG` (`0x04601020 = 0xffff`) | `0xc458` | All 16 DMA0 channels | Matches hardware reset value `0xffff` (manual 13.1.7.1) |
| 16 | `DMAC1` `DMA_SEC_REG` (`0x04024020 = 0xffff`) | `0xc460` | All 16 DMA1 channels | SunstoneOS does not use DMA1 (`docs/dma.md`) |
| 17 | SPC port 14 status word (`0x020540e0 = 0xfffffbff`) | `0xc470` | Port 14 except bit 10 (port 15 untouched) | Board readback changes from `0x1060` to `0xfffffbff` |

The two DMA security writes execute only when the corresponding DMA controller's
bus gate and reset (CCU `0x704` for DMA0, `0x70c` for DMA1, bits 0 and 16) are
both open. On a fresh USB FEL boot both controllers start gated and in reset
with their channels already at reset value `0xffff`, avoiding accesses to gated
registers. BL31's `TIMER0` writes (18–20) set no security bits and are omitted.

None of the 21 NPU state words is affected, and SPC port 14 bit 10 and port 15
remain untouched. Because a previous GPU image leaves DCDC4 at 960 mV, board
supply snapshots accept either 800 mV (`0xff9e`) or 960 mV (`0xffae`).

## DCDC4 960 mV is a GPU operating point of the shared PMIC path

- `include/a733_gpu_opp.h` encodes the vendor device tree's 1008 MHz operating
  point (`sun60iw2p1.dtsi:4736–4760`, `opp@1008000000`) and its 22 speed-bin
  voltages (`860–960 mV`). SunstoneOS selects `opp-microvolt-vfdefault`
  (`960 mV`, selector `0x2e`), matching the vendor kernel (which lacks a
  `vf_mapping_table`) and U-Boot speed-bin codes 0, 1, and 2.
- The Power Management Integrated Circuit (PMIC) provider
  (`drivers/power/a733_pmic.c`) admits DCDC4 writes under an exclusive DCDC4
  lease for any voltage in that operating-point table plus the 800 mV low
  operating point. CPU rails retain their separate 800–1050 mV bounds.
- Before its first power-on, the GPU platform takes an exclusive DCDC4 lease,
  reads the current selector, writes 960 mV with readback if DCDC4 is at 800 mV,
  and waits 1.2 ms to settle (1 ms for a 160 mV ramp at 250 µV/µs from
  `axp2101-regulator.c:383–410`, plus 200 µs from `sunxiSetVoltage`). If DCDC4
  is already at 960 mV, no write occurs.
- Both the power-domain owner's boot check and subsequent supply checks accept
  DCDC4 at 800 mV on cold boot or 960 mV after a prior GPU boot, while the GPU
  resource manager requires 960 mV before GPU power-on.
- Runtime GPU power-off leaves DCDC4 at 960 mV (matching `sunxiPostPowerState`,
  as the board marks DCDC4 always-on). Live operating-point switching
  ([gpu-performance.md](gpu-performance.md)) can separately lower DCDC4 to
  800 mV at 600 MHz under firmware idle.

## The GPU controller follows the vendor order

`drivers/gpu/a733_gpu_power.c` implements one uniform power-on sequence and one
power-off sequence matching the vendor `sunxiPrePowerState` and
`sunxiPostPowerState` paths, plus extra status checks.

### Power-on sequence

1. **Admission.** Record GPU AHB and MBUS master gates and confirm PPU clock
   on, GPU core clock gated on source 0 (`PLL_GPU0`) with divider 1, GPU bus
   gate and reset closed, and `PLL_GPU0` disabled with input divider `M1 = 1`.
2. **`CORE6` entry.** Read and admit `CORE6` Power Policy Unit (PPU) registers
   and write `PWCR = 0` (`TOP5` starts `ON` from reset, so `CORE6` responds
   before any domain request).
3. **Enable `PLL_GPU0`.** Following `ccu_pll_gate_helper_enable`
   (`ccu_gate.c:157–203`), clear output gate, set LDO, enable, and lock enable,
   poll lock for three consecutive high reads (at most 100 reads at 3 µs
   spacing, `ccu_common.c:47–61`), hold 20 µs, and set output gate.
4. **Open clocks and reset.** Deassert GPU bus reset, open GPU bus gate, open
   core clock gate with the update bit, and re-trigger the update bit
   (`sunxi_enable_clks_wrap`).
5. **Set 1008 MHz.** Following `ccu_nm_set_rate` (`ccu_nm.c:250–345`), clear
   output gate, program `N = 84` and `P0 = 2`, toggle lock enable, wait for
   three consecutive lock reads, hold 20 µs, and set output gate.
6. **`TOP5` ON.** Request `TOP5` ON through the shared power-domain owner while
   the GPU is clocked (adopting `TOP5` on first boot since it starts ON).
7. **Verify master gates.** Re-read the GPU AHB and MBUS master gates and
   require both open (turning `TOP5` off closes them,
   [gpu-power.md](../gpu-power.md)).
8. **`CORE6` ON.** Write `CORE6` policy `8` and poll status until it reads `8`.

Every `PLL_GPU0` register write is read back, faulting with `PLL`, `LOCK`, or
`UPDATE` if a write fails to latch, lock times out, or an update bit stays set.

### Power-off sequence

1. Write `CORE6` policy `0` and poll status until `0`.
2. Request `TOP5` OFF through the power-domain owner and wait for status `0`.
3. Close the GPU bus gate.
4. Close the GPU core clock gate with the update bit (`ccu_gate_helper_disable`).
5. Disable `PLL_GPU0` (`ccu_pll_gate_helper_disable`, `ccu_gate.c:40–69`) by
   clearing output gate, lock enable, enable, and LDO in order with readbacks.
6. Assert GPU bus reset and release the GPU resource lease.

Both `TOP5` and `CORE6` transitions execute while the GPU core clock is running
because the PPU Q-Channel handshakes depend on the GPU clock. Because the GPU
core runs from `PLL_GPU0`, the GPU acquires `A733_GPU_RESOURCE_GPU` (all GPU
resources except the `PERI0` parent lease, which stays available for the NPU
and other `PERI0` users).

### Failure states

Any step failure stops the controller immediately, retains all leases and the
`TOP5` row, prevents further hardware accesses, and records the error and step
index.

| Failed step | GPU clocks and `PLL_GPU0` | `TOP5` | `CORE6` |
| --- | --- | --- | --- |
| ON 1–2 (admission, `PWCR`) | Gated, reset asserted, PLL disabled | ON from reset, untouched | Entry state (`PWCR 0` if written) |
| ON 3–5 (PLL, clocks, rate) | Partial state as last written | ON from reset, untouched | `PWCR 0`, policy unchanged |
| ON 6 (`TOP5` refused or failed) | Clocked at 1008 MHz | Refused writes nothing, failed keeps rail pin | `PWCR 0`, policy unchanged |
| ON 7 (master gates closed) | Clocked at 1008 MHz | ON | `PWCR 0`, policy unchanged |
| ON 8 (`CORE6` policy or status) | Clocked at 1008 MHz | ON | Policy 8, status as last read |
| OFF 1 (`CORE6` policy or status) | Clocked at 1008 MHz | ON | Policy 0, status as last read |
| OFF 2 (`TOP5` OFF) | Clocked at 1008 MHz | Row retained | OFF |
| OFF 3–6 (clocks, PLL, reset) | Partial state as last written | OFF | OFF |

No failure state turns off the GPU clock while a power-domain handshake is
still pending. A failed DCDC4 write retains the exclusive lease and PMIC
request, while an unexpected snapshot voltage (neither 800 mV nor 960 mV) fails
without writing and releases its lease cleanly.

## Cost

Power transitions occur only on GPU open and close rather than per job. Model
counts come from `gpu-vendor-default-host`.

| Cost | Value |
| --- | --- |
| Controller register writes per ON / OFF | 16 / 8 |
| Controller callbacks per ON in the model (one clock sample per µs) | 182 |
| PMIC transactions before first ON of a platform | 3 (DCDC4 snapshot, write with readback, consumer sample) |
| PMIC transactions before later ONs | 0 |
| Fixed waits per ON | Two 20 µs PLL waits plus one-time 1.2 ms DCDC4 settle |
| EL3 accesses per image start | 31 writes and 3 reads (33 writes if an earlier image left DMA open) |

## Verification status

Both port 3-1 and port 3-3 now run this EL3 setup and vendor power sequence on
every OS GPU boot, including ten consecutive open/job/close cycles on port 3-3
([GPU status](../status/gpu.md)). Determining which individual subset of the
three steps (EL3 security writes, DCDC4 960 mV, and `PLL_GPU0` 1008 MHz) is
strictly required to unblock the GPU identity read remains an optional
diagnostic question.
