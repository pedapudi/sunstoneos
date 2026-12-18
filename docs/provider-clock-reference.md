# Normalized clock admission

The generic TWI11 adapter, USB2 host platform, radio platform and crypto engine
validate a 24 MHz **reference output**, rather than requiring a 24 MHz raw board
oscillator. On the 26 MHz board, PLL_REF can supply that output with N=96 and
M=104. The providers use the `a733_clock_ref24_valid()` decoder; they do not
retune the oscillator, PLL_REF or PERI0.

The guard requires the actual oscillator's enabled/stable bits, enabled
and locked PLL_REF, supported N range, and exact integer equation
`DCXO_Hz × N = 24,000,000 × M`. Rate arithmetic downstream of PLL_REF remains
based on 24 MHz. Shared clock leases, register locks, pin/rail authority, expiry
and retained-failure behavior remain required.

## Sources and selected parents

The A733 User Manual V1.00 is pinned in `sources.lock.json` at revision
`d0dc4d615be00b76e3a0818d0818eff8f69ffa15`, PDF SHA-256
`cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`.
The cached text has SHA-256
`219d3c21e5377d18a096765f429555d0693f7fa9b2ae2eb5bb3f225d8b6a09c2`.
Section 9.1.7.16 defines DCXO detection and enable/stability bits; sections 4.1.4.1,
4.1.6.1 and table 4-3 describe the normalized reference and its factors. The pinned
Linux `ccu-sun60iw2.c` at revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` has SHA-256
`1d32bb8555f8ff205d35210f638f9d42cc28aa9295c46963aa1c810d47b06d77`.
Its `pll_ref_clk` factors and fixed `pll_peri0_clk` parent agree with this path.

| Provider | Selected path and retained arithmetic | Authority |
| --- | --- | --- |
| `drivers/i2c/a733_twi_native.c` | Fixed TWI11 uses APB1 source 0 SYS_CLK24M or source 3 PERI0_600M, divided by its admitted APB1 divider. Existing standard-mode TWI timing uses the admitted APB1 rate. | Manual §§4.1.6.68, 4.1.6.158; Linux APB1 parent table |
| `drivers/usb/a733_usb2_platform.c` | USB2 reference and MF select source 0 SYS_CLK24M; suspend selects source 1 SYS_CLK24M. The enabled pipe path uses PERI0_480M divided by four. Existing DWC clock constants therefore remain based on 24 MHz. | Manual §§4.1.6.199–201, 4.1.6.204; Linux `usb_ref_parents`, `usb2_suspend_parents`, `usb2_mf_parents`, `usb2_u2_pipe_parents` |
| `drivers/net/a733_radio_platform.c` | Fabric sources use SYS_CLK24M or admitted PERI0 branches. SMHC1 explicitly selects source 0 SYS_CLK24M with M=30/N=1, retaining its 800 kHz input. The module's independent RF clock is not reconfigured. | Manual §4.1.6.130 and §11.3.3; Linux `smhc_parents` |
| `drivers/crypto/a733_ce.c` | CE selects PERI0_400M. PERI0 retains its fixed PLL_REF parent and existing divider/gate checks. TRNG separately retains its RC16M lease and enable-bit requirement; `ce_clk2m_rc` is RC16M/8, not raw DCXO/8. | Manual §§4.1.6.6, 4.1.6.117, 9.1.7.16 and 19.1.3; Linux `ce_parents` |
| `drivers/dma/a733_dma_platform.c` | AHB, NSI and MBUS use SYS_CLK24M or admitted PERI0 branches. Every profile retains REF; all-source-zero profiles avoid unrelated PERI0 reads. Existing divisors and gate checks remain. | Manual §§4.1.6.66, 4.1.6.74, 4.1.6.76; Linux `apb0_parents`, `nsi_parents`, `mbus_parents`; [focused DMA evidence](dma-platform.md#admission-verifies-the-selected-parent-and-programmed-rate) |

TWI11 is not the always-on S_TWI1 controller used by Type-C. APBS1 source 0 is
raw DCXO; source 4 is normalized PLL_REF. The S_TWI1 adapter and its 26 MHz timing are separate, and the USB selectors
do not widen to accept raw DCXO with unchanged 24 MHz constants.

## Validation

Configured-rate admission of the TWI, USB2, radio and CE parent checks, and of
the I2S guard, passed on the host under address and
undefined-behavior sanitizers; the cases are recorded in
[the evidence file](evidence/provider-clock-reference.jsonl). No retained check
repeats them. They establish configured-rate admission, not measured board
frequencies, electrical readiness, radio operation, USB transfers, camera
operation or CE execution. Component and physical-admission requirements still
apply; see [USB2 host](usb2-host.md),
[radio platform](radio-platform.md) and [security engines](security-engines.md).

## I2S follow-up

The I2S AUDIO1 reference guard uses the same decoder. AUDIO1
has a fixed PLL_REF parent in the pinned Linux `pll_audio1_clk` definition;
manual §4.1.6.51 and table 4-3 define the existing integer plan. Its 24 MHz
reference arithmetic is unchanged. No audio sample format, divider, DMA or
buffer-lifetime behavior changes.

## Video engine and PCIe

The VE decoder binding (`drivers/video/a733_video_platform.c`) and the VE
encoder binding (`drivers/video/a733_video_encode_platform.c`) check the
reference with `a733_clock_ref24_valid()`. Both therefore admit the 26 MHz
board's oscillator word `0x983fb0f7` with reference word `0xf8675f00`
(N=96, M=104). Each computes the selected VE PLL rate as 24 MHz × N / M and
requires it to equal the private module rate. The encoder also limits the
reference multiplier to 80–116. Neither binding retunes PLL_REF or a VE PLL.
See [video platform](video-platform.md) for the focused decoder cases.

PCIe (`apps/os/pcie.c`) has two clock inputs with different
requirements:

- **Controller parents.** The local AUX clock selects SYS24M, and the fabric
  and AXI parents use SYS24M or admitted PERI0 branches. Admission checks
  SYS24M with `a733_clock_ref24_valid()`.
- **COMB1 PHY.** The PHY takes the raw DCXO through the DCXO_SERDES1 gate
  (bit 5 of `0x0709016c`). Its fixed register table is verified only for a
  24 MHz oscillator.
