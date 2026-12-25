# Normalized 24 MHz clock admission

The Orange Pi Zero 3W board runs its crystal oscillator (DCXO, Digital
Controlled Crystal Oscillator) at 26 MHz while most A733 peripherals expect a
24 MHz reference clock. Hardware normalizes the crystal through `PLL_REF`, and
SunstoneOS validates that inherited configuration through the pure decoders in
[a733_clock_reference.h](../include/a733_clock_reference.h) without retuning
the oscillator, `PLL_REF`, or `PLL_PERI0`.

## Decoder rules

The header provides four read-only predicates.

- **`a733_clock_dcxo_hz(oscillator)`.** Decodes `XO_CTRL0` (`0x07090160`) bits
  15:14 as 24 MHz (0 or 3), 19.2 MHz (1), or 26 MHz (2).
- **`a733_clock_ref24_valid(oscillator, reference)`.** Requires `XO_CTRL0`
  enabled and stable (bits 28 and 1 set), `PLL_REF` (`0x02002000`) enabled,
  locked, and open (bits 31:27 set), multiplier `N = ((reference >> 8) & 255) + 1`
  in 80–116, divider `M = ((reference >> 16) & 127) + 1`, and the exact integer
  equation `DCXO_Hz × N = 24,000,000 × M`. On both boards `XO_CTRL0 = 0x983fb0f7`
  (26 MHz) and `PLL_REF = 0xf8675f00` (N = 96, M = 104) satisfy this equation.
- **`a733_clock_peri0_valid(pll)`.** Validates `PLL_PERI0_CTRL` (`CCU+0x0a0`)
  with `PLL_REF` as its fixed parent, requiring enable, LDO, lock, and all
  three output gates (bits 31:25) set, input divider `M1 = 1` (bit 1 clear),
  `N` in 53–105, and `24 × N = 1200 × P0` (`P0 = ((pll >> 20) & 7) + 1`).
  Reserved bits 24:23 are ignored.
- **`a733_clock_gpadc24m_valid(gpadc, oscillator)`.** Validates `GPADC0_24M`
  (`CCU+0xfc0`) with gate bit 31 set, divider 1 (bits 4:0 zero), and either
  normalized `SYS_CLK24M` (mux 0) or direct DCXO (mux 1) when the crystal is
  24 MHz.

A shared [clock lease](clock-leases.md) does not make raw DCXO equal to
`SYS_CLK24M`. `USB01_REF` (manual §4.1.6.198) selects `SYS_CLK24M` on mux 0 and
raw DCXO on mux 1. Always-on `APBS0` and `APBS1` select raw DCXO on mux 0 and
normalized `PLL_REF` on mux 4.

## Provider parent paths

Every provider below keeps its own clock leases, register lock, pin/rail
authority, and retained-fault rules.

| Provider | Selected clock path | Primary reference |
| --- | --- | --- |
| `drivers/i2c/a733_twi_native.c` | TWI11 uses APB1 source 0 (`SYS_CLK24M`) or source 3 (`PERI0_600M`) divided by the admitted APB1 divider | Manual §§4.1.6.68, 4.1.6.158, Linux APB1 parent table |
| `drivers/usb/a733_usb2_platform.c` | Reference and MF select `SYS_CLK24M` (source 0), suspend selects `SYS_CLK24M` (source 1), pipe uses `PERI0_480M / 4` | Manual §§4.1.6.199–201, 4.1.6.204, Linux USB2 parent tables |
| `drivers/net/a733_radio_platform.c` | Fabric uses `SYS_CLK24M` or `PERI0`. SMHC1 selects `SYS_CLK24M` with M=30, N=1 (800 kHz) during enumeration | Manual §§4.1.6.130, 11.3.3, Linux `smhc_parents` |
| `drivers/crypto/a733_ce.c` | Selects `PERI0_400M`. TRNG keeps its separate `RC16M` lease (`ce_clk2m_rc` is `RC16M / 8`) | Manual §§4.1.6.6, 4.1.6.117, 9.1.7.16, 19.1.3 |
| `drivers/dma/a733_dma.c` | AHB, NSI, and MBUS use `SYS_CLK24M` or admitted `PERI0` branches while retaining `REF` | Manual §§4.1.6.66, 4.1.6.74, 4.1.6.76, [DMA0 contract](dma.md) |
| I2S (`AUDIO1`) | `pll_audio1_clk` has a fixed `PLL_REF` parent and keeps 24 MHz integer arithmetic | Manual §4.1.6.51, table 4-3 |
| `drivers/video/a733_video_platform.c` and `a733_video_encode_platform.c` | Check `PLL_REF` with `a733_clock_ref24_valid()` and compute `24 MHz × N / M` for the selected VE PLL | [Video platform](video-platform.md) |
| `apps/os/pcie.c` | AUX, fabric, and AXI use `SYS_CLK24M` or `PERI0`. COMB1 PHY takes raw DCXO through `0x0709016c` bit 5 (`DCXO_SERDES1`), whose fixed table is verified only for 24 MHz | [PCIe status](status/pcie.md) |

TWI11 is separate from the always-on `S_TWI1` Type-C controller, whose `APBS1`
26 MHz timing is handled independently.

## Sources and evidence

The A733 User Manual V1.00 is pinned in `sources.lock.json` at revision
`d0dc4d615be00b76e3a0818d0818eff8f69ffa15` (PDF SHA-256
`cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`, cached text
SHA-256 `219d3c21e5377d18a096765f429555d0693f7fa9b2ae2eb5bb3f225d8b6a09c2`,
sections 4.1.4.1, 4.1.6.1, 9.1.7.16, and table 4-3). Pinned Linux
`ccu-sun60iw2.c` at revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`
(SHA-256 `1d32bb8555f8ff205d35210f638f9d42cc28aa9295c46963aa1c810d47b06d77`)
matches these fields.

Host sanitizer records for configured-rate admission live in
[docs/evidence/provider-clock-reference.jsonl](evidence/provider-clock-reference.jsonl)
(`tools/evidence.py table provider-clock-reference`). They establish
configured-rate admission alone. Physical operation is qualified per subsystem
in [USB2 host](usb2-host.md), [radio platform](radio-platform.md), and
[security engines](security-engines.md).
