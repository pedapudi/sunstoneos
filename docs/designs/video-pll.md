# Design: the video decoder at the vendor's 624 MHz

This cold-start design is implemented, host-modeled and board-tested on port
3-1 for both Video Engine 0 (`VE0`, decoder) on `PLL_VE0` and Video Engine 1
(`VE1`, encoder) on `PLL_VE1` at 624 MHz. See [video status](../status/video.md)
for the board evidence records.

At boot ROM Fast Execution Loader (FEL) entry, both video-engine Phase-Locked
Loops (`PLL_VE0` and `PLL_VE1`) are disabled (record
`video-pll-fel-clock-dump` in [video-pll.jsonl](../evidence/video-pll.jsonl)).
Because the original inherited-clock bindings admitted only an already-running
PLL, the cold-start path programs `PLL_VE0` to the vendor's 624 MHz operating
point for the OS decoder service (JPEG, H.264 and HEVC). The OS encoder
service (JPEG and H.264) uses a matching cold start on `PLL_VE1` (see
[Encoder](#encoder)).

## Reference: the vendor runs both units at 624 MHz from their own PLL

- **Operating point.** The Video Engine (VE) voltage-frequency table in
  `sun60iw2p1-cpu-vf.dtsi` (lines 2142–2189) specifies 624 MHz at 800 mV for
  every speed bin, including `vf0400` (lines 2169–2172). `ve_plat_sun60iw2.c`
  uses the speed bin's rate and falls back to `VE_DVFS_MAX_FREQ`, 624 MHz
  (line 78).
- **Parents.** The SoC device tree (`sun60iw2p1.dtsi` lines 847–898) assigns
  `CLK_PLL_VE0` to decoder clock `CLK_VE_DEC` and `CLK_PLL_VE1` to encoder
  clock `CLK_VE_ENC0`. In `ccu-sun60iw2.c` (lines 965–981), each engine's own
  PLL sits at mux selector `1`, giving module control word `0x01000000` (mux
  1, divide by 1) before the clock gate bit is set.
- **Rate.** `setup_ve_freq` (`cedar_ve.c` lines 351–366) closes the module
  clock, sets 624 MHz on the parent PLL and reopens the gate. Walking
  multiplier `N` upward from 53 and output divider `P0` from 1,
  `ccu_nm_find_best` picks the first exact match, `N = 78` and `P0 = 3` (a
  1,872 MHz oscillator divided by 3, matching A733 User Manual §4.1.3.2). The
  encoded factor bits are `0x00204d00`.
- **Enable sequence.** The Linux Clock Control Unit (CCU) helper
  (`ccu_gate.c` lines 157–211) enables the Low-Dropout Regulator (LDO), PLL
  and lock detection, waits for three consecutive `LOCK` reads spaced 3 µs
  apart (up to 100 reads, `ccu_common.c` lines 47–64), waits 20 µs, and opens
  the output gate. SunstoneOS follows manual enable method 2 (§4.1.4.1),
  writing the factors before enabling the PLL so only one lock wait occurs,
  matching [NPU startup](../npu-pll.md).
- **Module clock order.** `enable_cedar_hw_clk_module` (`cedar_ve.c` lines
  450–472) opens the Advanced High-performance Bus (AHB), Memory Bus (MBUS)
  and bus gates before opening the module clock gate last.
- **Supply rail.** On Orange Pi Zero 3W schematic v1.2 (sheet 6, `06_POWER
  AXP318`, and sheet 2 power-sequence table), `DCDC2` at 0.8 V supplies
  `VDD-VE` alongside `VDD-SYS`, `VDD-DRAM`, `VDD-NPU`, `VDD-COMB0`,
  `VDD08-HDMI` and `VDD08-UFS`, while `DCDC5` feeds `VDD-CPUL`. Although
  vendor U-Boot's device tree lists `DCDC5` for `ve-supply`, the physical PMIC
  wiring on sheet 6 governs. Both OS video services (`apps/os/video_decode.c`
  and `apps/os/video_encode.c`) acquire a shared `DCDC2` rail lease verified
  at 800 mV through `apps/os/video-unit.c`. Performance scaling must keep
  `DCDC2` at or above 800 mV while either video engine runs.

## Decoder cold start

A decoder binding configured for cold start from FEL entry with module word
`0x81000000` and `module_hz = 624000000` programs `PLL_VE0`. Other decoder
configurations share an already-running PLL. The encoder uses a parallel cold
start on `PLL_VE1` ([encoder design](video-encode.md#the-cold-start-of-the-encoder)).

- **Clock ownership.** Programming a PLL requires exclusive ownership.
  `a733_video_platform_exclusive` returns `A733_CLOCK_VE_DEC |
  A733_CLOCK_PLL_VE0`, preventing any other consumer (such as the NPU) from
  sharing `PLL_VE0` while the decoder owns it.
- **Admitted entry states.** Before writing any register, the binding admits
  `PLL_VE0` in three states and refuses every other state.
  - Disabled, with enable, lock enable, `LOCK`, output gate and lock-level
    bits (7:5) all zero, and only LDO, factors and reserved bit 24 set.
  - Enabled at the vendor factors (`N = 78`, `P0 = 3`) with output gate
    closed, as left by an earlier interrupted start, in which case lock enable
    is cycled and `LOCK` re-qualified without needing a power cycle.
  - Already running at the vendor profile with `LOCK` and output gate open, as
    left by an earlier run in the same power cycle, which is adopted with no
    PLL write.

  In all three states, the gate control and pattern registers must match board
  defaults and the decoder module gate must be closed.
- **Order in startup.** PLL programming runs after the power-domain owner
  confirms PCK600 domain 2 ON, `0x5e4` bit 18 is open, decoder reset is
  released and the bus gate is open, and completes before opening the module
  gate ([video-platform.md](../video-platform.md)).
- **Start (end of hold A, register lock held).** Each read-modify-write reads
  back the register, skips fields already at their target value, writes `LOCK`
  as 0 and preserves bit 24. First it sets mux 1 and divider 1 (`0x01000000`)
  in CCU `+0xa88` with the gate closed. Next, for a disabled PLL it writes LDO
  (bit 30), factors (`0x00204d00`), enable (bit 31) and lock enable (bit 29).
  For a PLL left enabled with output closed, it clears (if set) and sets lock
  enable.
- **Lock wait (register lock released).** Because the exclusive `PLL_VE0`
  lease prevents concurrent writers, the binding releases the shared register
  lock and polls `LOCK` through [`include/a733_pll_lock.h`](../../include/a733_pll_lock.h).
  Reads are spaced by at least 3 µs (4 µs in whole microseconds), require
  three consecutive locked reads within 100 reads, verify every non-`LOCK`
  field on each read so unexpected mutation aborts immediately, and finish
  with a 20 µs settle wait.
- **Open (start of hold B, register lock held).** The binding verifies `PLL_VE0`
  is enabled and locked, opens the output gate, checks readback `0xf9204d00`
  (preserving board bit 24) and opens the decoder module gate (`0xa88` bit 31).
- **Faults.** Any mismatch, missing lock or deadline expiry faults the unit
  and retains tokens while leaving `PLL_VE0` output closed and the module gate
  closed, a state the next open can recover.
- **Quiesce (`a733_video_decoder_close`).** With the module gate already
  closed in the same register-lock hold, close clears output gate, lock
  enable, enable and LDO in the vendor's order (`ccu_pll_gate_helper_disable`,
  `ccu_gate.c` lines 40–69), leaving `0x01204d00` (with board bit 24), which
  is a valid disabled entry state for a subsequent reopen. Close stops only a
  PLL that this binding programmed or adopted.
- **Native write policy.** `a733_video_platform_write_policy` permits writing
  `PLL_VE0` bits `0xf870ff02` only when all three potential `PLL_VE0`
  consumers (encoder mux 0, decoder mux 1 and NPU mux 4) are either gated off
  or selecting another parent, and permits changing the decoder mux and
  divider only while the decoder module gate is closed. EL3 startup marks CCU
  PLL registers non-secure before EL1 runs (`include/a733_el3_security.h`).

### Cost of a cold start

Register-lock hold counts and measured board durations are detailed in
[video-platform.md](../video-platform.md#register-lock-holds-bound-band-2-waits).

### Shared lock wait

The CPU clock driver (`drivers/clock/a733_cpu_clock.c`), NPU startup
(`drivers/npu/a733_npu_startup.c`) and video unit core all share
`a733_pll_lock_count` in [`include/a733_pll_lock.h`](../../include/a733_pll_lock.h).
NPU startup and the video unit spin via `a733_pll_lock_wait`, while the CPU
clock driver polls non-blockingly under a 70 ms timer.

## Encoder

The encoder cold start programs `PLL_VE1` (`CCU+0x240`) to the same
`0xf9204d00` control word using the same sequence on encoder registers. See
[the video encoder design](video-encode.md#the-cold-start-of-the-encoder).

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| PLL word after open | `0xf9204d00` (N=78, P0=3, 624 MHz) | [video-pll.jsonl](../evidence/video-pll.jsonl) `video-pll-host` (host model), verified on port 3-1 in [video.jsonl](../evidence/video.jsonl) |
| Cold start accesses, once per power lifetime | 95 accesses, 11 of them writes, in three holds, from the FEL words (host model) | `checks/video-cold.py` |
| Lock wait without the register lock | at most about 420 µs | same |
| FEL entry words | `PLL_VE0` `0x41305a00`, `PLL_VE1` `0x41205600`, both disabled | `video-pll-fel-clock-dump` |

## Checks

The archived reference cross-check (`video-pll-host` and
`video-pll-fel-clock-dump` in [video-pll.jsonl](../evidence/video-pll.jsonl))
compared the profile against the A733 manual, Linux clock and VE drivers,
device trees, operating-point tables, schematic v1.2 and port 3-3 FEL clock
dumps, and is not re-executed by an in-tree script. Actively in tree,
[`checks/video-cold.py`](../../checks/video-cold.py) compiles and runs the
cold-start model (`checks/a733-video-cold.c`, composed with the power-domain
owner) under AddressSanitizer and UndefinedBehaviorSanitizer. It checks
the register lock holds and refusal paths, then compares the 661 decoder
writes against the reference digest.
`checks/a733-video-platform.c` covers the inherited-PLL path.

## Open work

Port 3-1 has verified `PLL_VE0` and `PLL_VE1` cold starts at 624 MHz, JPEG,
H.264 and HEVC decode, JPEG and H.264 encode, and clean close and reopen
within one power cycle ([video status](../status/video.md)). Remaining
qualification covers sustained multi-stream operation, fault recovery during
PLL or domain transitions, and independent hardware clock-rate measurement.
The original pre-run board plan is preserved as `video-pll-board-plan`.
