# DCDC8 and DCDC9 high selectors remain undecoded until the fitted PMIC is identified

**Status.** Implemented and host-tested (`checks/pmic-supply-decode.py`). No board run has physically measured the output voltage of `DCDC8` or `DCDC9`.

A PMIC selector is the raw bitfield stored in a regulator register. Decoding it gives a programmed voltage target according to a specific chip's transfer table and never measures physical output voltage. View structured evidence with `tools/evidence.py table pmic-reference-reconciliation`.

## Transfer-table conflict on DCDC8 and DCDC9

The saved second-board `DCDC8` selector byte is `0xe4` (seven-bit code 100). Both pinned vendor sources agree on the register map (`DCDC8` enable `0x10` bit 7, selector `0x19` bits 6:0. `DCDC9` enable `0x11` bit 0, selector `0x1a` bits 6:0) and on codes 0 through 87, but disagree from code 88 upward. For code 100, U-Boot returns 1.8 V whereas Linux returns 3.1 V.

| 7-bit selector code | Pinned U-Boot getter (`b791be84`) | Pinned Linux table (`2ac08e8c`) | `a733_pmic_decode()` result |
| --- | --- | --- | --- |
| 0–70 | 500–1,200 mV (10 mV steps) | 500–1,200 mV (10 mV steps) | Decoded |
| 71–87 | 1,220–1,540 mV (20 mV steps) | 1,220–1,540 mV (20 mV steps) | Decoded |
| 88–101 | 1,560–1,820 mV (20 mV steps) | 1,900–3,200 mV (100 mV steps) | Raw bytes only (`decoded = 0`, `programmed_uv = 0`) |
| 102–103 | 1,936–2,036 mV (`ALIGN` bug) | 3,300–3,400 mV (100 mV steps) | Raw bytes only (`decoded = 0`, `programmed_uv = 0`) |
| 104–127 | Extrapolates beyond Linux range | No table entry | Raw bytes only (`decoded = 0`, `programmed_uv = 0`) |

In its upper branch, the U-Boot getter applies the bitmask `ALIGN` macro to a 100 mV step, which is invalid for a non-power-of-two alignment and produces 1,936 and 2,036 mV at codes 102 and 103. `a733_pmic_decode()` in `drivers/power/a733_pmic.c` preserves full raw enable and selector bytes and reports enable state independently, while setting `decoded = 0` and `programmed_uv = 0` for codes 88 through 127 on both `DCDC8` and `DCDC9`. Consumers requiring a decoded voltage above 1,540 mV must refuse admission until the fitted part's datasheet confirms the transfer function.

## Package labels do not identify the transfer table

The reference schematic labels the PMIC `AXP318`, while the cached board support package (BSP) identifies chip ID 3, revision 0 as `AXP8191` version A. The [Allwinner PMIC product selection table](https://www.allwinnertech.com/index.php?a=index&c=product&id=129) lists `AXP318W` (WBBGA 8 x 8 mm, 29 LDOs) and `AXP8191` (QFN 9 x 9 mm, 19 LDOs) as distinct chips, so an `AXP318W` table does not establish `AXP8191` behavior and neither software label identifies the physical package soldered on the board.

[drivers/power/pmic-supply-sources.json](../../drivers/power/pmic-supply-sources.json) records the exact URLs, revisions, sections, and SHA-256 digests of the two GPL-2.0-or-later vendor driver references. `checks/pmic-supply-decode.py` runs an extracted U-Boot getter outside tracked source with its license notices intact. No vendor code is linked into SunstoneOS.

## Host evidence and open work

- **Host evidence.** `checks/pmic-supply-decode.py` compares `a733_pmic_decode()` against both references. Archived host-model runs covering six-rail snapshots, address `NACK`, deadline faults, and clean reap are recorded in [pmic-reference-reconciliation.jsonl](../evidence/pmic-reference-reconciliation.jsonl) and [pmic-supply-observation.jsonl](../evidence/pmic-supply-observation.jsonl) (`tools/evidence.py table pmic-supply-observation`).
- **Observe `BLDO5` and board rails.** Capture `BLDO5` selector `0x2e` alongside `DCDC1`, `DCDC8`, `DCDC9`, `CLDO1`, and `CLDO3` per board through the shared PMIC provider without writing any selector ([pmic-supply-observation.md](pmic-supply-observation.md)). The former standalone image (`apps/power-supply-observe`) was removed on 2026-12-13 without a board run.
- **Identify the fitted PMIC.** Resolving codes 88 through 127 on `DCDC8`/`DCDC9` requires authoritative datasheet or physical voltage measurement for the fitted part. Radio bring-up is unblocked because the vendor radio path uses `BLDO5` and `CLDO1`, whose tables agree ([radio-vendor-power-sequence.md](radio-vendor-power-sequence.md)). Preserve `PM2` and the existing `DCDC8`/`DCDC9` settings.
