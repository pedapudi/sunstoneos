# Run the NPU at 852 MHz at the inherited 800 mV

**Status.** Implemented as the default `PLL_NPU` operating point for admitted
chip speed bins, host-tested for retuning in both directions, and demonstrated
on both boards. Port 3-3 ran default 852 MHz startup and inference, and port
3-1 ran live stopped-PLL switching from 852 MHz to 492 MHz and back to 852 MHz
under eight-core CPU load
([clock comparison](npu-lifecycle.md#compare-npu-clocks-between-local-stops),
[NPU status](../status/npu.md)). Nothing writes the AXP8191 DCDC2 regulator, so
the Neural Processing Unit (NPU) supply stays at the 800 mV left by boot
firmware and verified by the power-domain owner. This profile corresponds to
rank 6 of the [vendor action plan](../vendor-firmware/action-plan.md).

## What the vendor table allows

The board kernel's NPU operating-point table (`sun60iw2p1-cpu-vf.dtsi`
lines 2069–2091, `linux-orangepi` commit `2ac08e8c`, SHA-256 `d5535630…`) lists
the required voltage for 852 MHz by speed-bin column.

| Speed-bin columns | 852 MHz voltage |
| --- | --- |
| `vf0000`, `vf0200`, `vf0201`, `vf0400`, `vf0500`, `vf0501` in both 24 MHz and 26 MHz columns, plus 26 MHz `vf0204` | 800 mV |
| `vf0401` | 820 mV |
| `vf0202`, `vf0203`, and 24 MHz `vf0204` | 880 mV |

The vendor Linux driver selects 1,008 MHz without changing DCDC2
([NPU backsolve](../reference-backsolve-npu.md#npu-driver-probe), step 11).
Because the vendor's own voltage table requires 900 mV or more for 1,008 MHz,
that setting runs outside the documented operating envelope and SunstoneOS does
not use it.

## Implementation

- **Profile.** The 852 MHz setting computes `24 MHz × 71 / 2` using multiplier
  `N = 71`, output divider `P0 = 2`, input divider `M1 = 1`, and factor field
  `0x00104600`. Its 1,704 MHz oscillator lies inside the board kernel's `N`
  range of 53–105. The optional lower profile is 492 MHz (`N = 82`, `P0 = 4`,
  factor field `0x00305100`).
- **Default selection.** Without an explicit rate request, the register pass in
  [`drivers/npu/a733_npu_startup.c`](../../drivers/npu/a733_npu_startup.c)
  reads the Security ID (SID) speed-bin word (`0x0300624c`) and selects 852 MHz
  for codes `0x12` (`vf0201`), `0x04` (`vf0400`), and `0x05` (`vf0500`). Every
  other code refuses before any local write because its top vendor point needs
  a voltage change that startup does not perform. Both boards on ports 3-1 and
  3-3 read code 4 (`vf0400`).
- **Explicit request and runtime switching.** Before task binding,
  `a733_npu_startup_rate(s, 852)` or `a733_npu_startup_rate(s, 492)` selects a
  profile explicitly. An explicit 852 MHz request is admitted for codes whose
  columns list 800 mV in both oscillator tables (`0x02`, `0x12`, `0x04`, `0x05`,
  and `0x15`, detailed in the [PLL table](../npu-pll.md#two-profiles-and-the-rate-change)).
  After local stop, the OS performance service switches between 852 MHz and
  492 MHz using `a733_npu_startup_retune_until`.
- **Rate-change sequence.** A running Phase-Locked Loop (PLL) at the other
  profile is retuned in the vendor order while the NPU is stopped. The
  sequencer closes the output gate, writes the new factors, clears and sets
  lock enable, waits for three consecutive `LOCK` samples and the 20 µs settle,
  and reopens the output gate. Every write is read back.
- **Native allowlist.** [`a733_npu_platform_native.c`](../../drivers/npu/a733_npu_platform_native.c)
  permits writing either `0x00104600` (852 MHz) or `0x00305100` (492 MHz) while
  the output gate is closed.

## Figures

| Quantity | 492 MHz | 852 MHz | Evidence |
| --- | --- | --- | --- |
| Modeled boot to READY, cold enable, domain 4 OFF | 4,628 µs | 4,628 µs | `npu-852mhz-plan.jsonl`, `npu-852mhz-startup-model` |
| Modeled boot to READY, rate change from the other profile | 4,615 µs (from 852) | 4,615 µs (from 492) | same |
| PLL writes in a rate change | 5 | 5 | same |
| Board ShuffleNetV2 load and run median (port 3-1) | 5,286.85 µs | 4,505.12 µs | `status/npu.md`, `1797969411794069859-7a1f7c57` |

Host models execute no NPU arithmetic and measure startup register flow only.
On port 3-1, switching between 852 MHz and 492 MHz across local stops matched
all 40 ShuffleNetV2 and `conv8` outputs under eight-core CPU load and confirmed
both frequencies by live clock readback.

## Open work

- Repeat stopped-PLL clock switching across thermal interruptions and longer
  mixed workloads, and qualify clock switching on port 3-3 alongside port 3-1.
- Keep the resident queue at its supported operating point until reopening the
  resident queue across local stops is designed and qualified
  ([NPU status](../status/npu.md)).
