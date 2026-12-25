# Native radio firmware verification, upload, and start

The firmware engine (`include/aic8800_firmware.h`, `drivers/net/aic8800_firmware.c`) authenticates the four AIC8800D80 firmware blobs by size and SHA-256, uploads the Bluetooth configuration and patches, uploads and configures the Wi-Fi FullMAC image, and starts the module application over [the SDIO transport](radio-transport.md). Board runs on ports 3-1 and 3-3 have loaded and started the pinned non-H linux-firmware set for Wi-Fi, SSH, and Bluetooth ([status/radio.md](status/radio.md), `tools/evidence.py table radio`).

`AIC8800_FW_START_CONFIRMED` means only that the module confirmed the start command. Subsequent binding and continuous receive belong to [the runtime worker](radio-runtime.md), and Bluetooth HCI traffic runs separately over UART1.

## Silicon identity selection and admitted profile

The transport hands off to the firmware engine only after `AIC8800_TRANSPORT_COMPLETE`, under uninterrupted ownership with no pending commands. `aic8800_firmware_init()` decodes the raw identity words again and checks them against the [vendor normal-mode selection][bootstrap].

| Verified identity | Bluetooth ADID, patch, and table | Wi-Fi image | Native status |
| --- | --- | --- | --- |
| Non-H revision 3 or 7 (U02/U03) | linux-firmware U02 set | linux-firmware `fmacfw_8800d80_u02.bin` | Accepted, board-tested |
| H flag with revision 1, 3, 7, or 15 | linux-firmware U02 set | Orange Pi `fmacfw_8800d80_h_u02.bin` | Accepted, host-tested only |
| Non-H revision 1 (U01) or 15 (U04) | U01 or U04 sets | U01 or U02 Wi-Fi image | Refused (artifacts absent from pinned sets) |
| Any other revision | Unspecified | Unspecified | Refused |

Only profile 1 is accepted. It configures normal SDIO mode, shared-antenna coexistence, Bluetooth UART (`AICBT_BTPORT_UART = 2`) with RTS/CTS flow control and low-power signaling, A-MSDU receive enabled, hardware info `-1`, and transmit-power word `0x6f2f`. When `config.bluetooth_baud` is zero, the loader selects `AIC8800_BT_UART_DEFAULT_BAUD` (`3,125,000` baud). Callers may select any rate from `1,500,000` (`AIC8800_BT_UART_VENDOR_BAUD`) through `3,250,000` (`AIC8800_BT_UART_MAX_VENDOR_BAUD`), written into word 5 of the patch table's mode record.

## Blob ownership and pre-upload verification

`struct aic8800_firmware_config` takes four disjoint, caller-pinned memory spans (`AIC8800_BT_ADID`, `AIC8800_BT_PATCH`, `AIC8800_BT_TABLE`, `AIC8800_WIFI_IMAGE`). The OS image loads these files from `/sunstone/firmware/` on the storage volume ([board-radio.md](board-radio.md)). Blobs must stay immutable through upload, completion, fault, and external disposal.

Before issuing any SDIO command, `aic8800_firmware_step()` hashes each blob in 4 KiB chunks (`AIC8800_FIRMWARE_HASH_STEP_BYTES`) using [storage_digest.c](../drivers/storage/storage_digest.c) ([FIPS 180-4][sha256]) and compares each digest against the built-in catalogue. It then validates the Bluetooth patch table's record headers, types (0–6), 9-word mode record capacity, and first info record (`0x00201940` for ADID, `0x001e0000` for patch) without mutating the blob.

## Upload sequence and table bursts

Image uploads use confirmed block-write commands (`0x040b`, fixed 1,032-byte parameter structure padded to 1,536 bus bytes, carrying up to 1,024 payload bytes per chunk) per [aic_bsp_driver.c][sender]. All target addresses lie in the radio processor's address space.

| Phase | Target radio address | Operation |
| --- | --- | --- |
| `LOAD_ADID` | `0x00201940` | Upload 1,708 bytes of Bluetooth ADID data |
| `LOAD_BT_PATCH` | `0x001e0000` | Upload 28,468 bytes of Bluetooth patch code |
| `APPLY_BT_TABLE` | Per record | Write all executable pairs in record order, substituting the 9 mode words on type-3 records and waiting at least 500 µs after type-4 power-on records |
| `LOAD_WIFI` | `0x00120000` | Upload the selected Wi-Fi image |
| `READ_POINTERS` | `0x00120000 + {0x198, 0x1a0, 0x1c, 0x1a4}` | Read configuration base, patch-structure base, version (`0x06090101`), and pair-buffer base and verify each word against the uploaded image |
| `APPLY_WIFI_PATCH` | Patch structure (`0x00174000`) | Write both magic words (`0x48435450`, `0x50544348`), pair pointer, pair count (3), three configuration pairs, and four zero block sizes |
| `START_WIFI` | `0x00120000` | Send `HOST_START_APP_AUTO` (`0x040d`, boot mode `1`) and retain confirmation `0x040e` |

The three published Wi-Fi configuration pairs match the vendor SDIO 2026_0123 table (`patch_tbl_8800d80` in `aic8800d80_compat.c`) for 5 GHz and A-MSDU receive.

| Config offset | Value | Role |
| --- | --- | --- |
| `0x00b4` | `0xf3010001` | 5 GHz SDIO configuration word written by the vendor linux-firmware driver |
| `0x0170` | `0x0100000a` | A-MSDU receive and aggregation count |
| `0x0188` | `0x00000001` | Default user flags |

**Block writes for long table runs.** Setting `config.table_bursts = 1` packs runs of 16 to 256 consecutive word addresses below `0x40000000` (within one non-mode record) into 1,024-byte `0x040b` block writes, replacing individual 512-byte word writes. Register writes at `0x40000000` and above, mode records, and short runs keep single-word writes. On the pinned U02 table, bursts cut table commands from 2,878 to 126 (total upload commands from 3,261 to 509). A board qualification build with `SUNSTONE_RADIO_TEST_TABLE_BURSTS` (`table_verify = 1`) read back all 2,763 burst-written words and matched the artifact, reducing table upload time from 507 ms to 23.6 ms excluding diagnostic reads ([evidence/radio.jsonl](evidence/radio.jsonl)).

<a id="a-studied-patch-of-the-he-trigger-responder-is-not-applied"></a>

**Unapplied HE trigger-responder study.** During HE (802.11ax) stall debugging on the retired 2024-07-03 firmware image, a temporary pair patched the trigger responder at `0x0013badc` to answer Basic Trigger frames with QoS Null frames. Board runs confirmed the patch applied via `DBG_MEM_READ_REQ` and showed zero trigger frames arrived from the access point, ruling out triggered uplink and MU EDCA as the stall cause. That patch was reverted and is absent from current builds.

## Confirmations, binding handoff, and fault retention

Only one firmware command is in flight at a time.

| Command and confirmation IDs | Minimum payload | Interpretation |
| --- | --- | --- |
| Memory write `0x0402` / `0x0403` | 8 bytes | Retain fields without enforcing echo semantics |
| Block write `0x040b` / `0x040c` | 4 bytes | Retain `wstatus` (and first nonzero status for diagnostics). Table bursts require zero `wstatus` |
| Memory read `0x0400` / `0x0401` | 8 bytes | Correlate requested address and verify returned metadata word against the verified image |
| Start application `0x040d` / `0x040e` | 4 bytes | Retain `bootstatus` (low byte is vendor hardware info) |

If binding indication `0x0417` (at least 16 challenge bytes) arrives during startup, the loader copies the first challenge and sets `binding_required` for [the runtime worker](radio-runtime.md). Any hash mismatch, format error, readback mismatch, deadline expiry, or transport fault enters `AIC8800_FW_FAULT` permanently with no retry or fallback.

## Artifact provenance, licensing, and host checks

The non-H firmware set comes from [linux-firmware][artifacts] revision `8d279b943f1f55a9be0dfbe8df7329e4a233791f` (`aic/aic8800d80`, Wi-Fi image built 2025-12-12, version `v6.9.1.1`). `LICENSES/LICENSE.aic` permits copying and redistributing unmodified files for their intended hardware. Because `linux-firmware` has no H-variant Wi-Fi image, the H entry remains pinned to the [Orange Pi firmware repository][artifacts-h] at `dc163b0ed2e0272d9ee31977a0e0a04884f0ae61`, which carries no explicit redistribution license. No firmware binaries are committed to Git.

| Artifact | Source | Bytes | SHA-256 |
| --- | --- | ---: | --- |
| `fw_adid_8800d80_u02.bin` | linux-firmware | 1,708 | `a526cbd02fcdc495f049f3ad6b5933cb08cd984b16790c716a060d582fee1a56` |
| `fw_patch_8800d80_u02.bin` | linux-firmware | 28,468 | `be3d13e5cf1adb18a57dc829da34f6bf9450ace5c92b8d9baa39f55ba310318f` |
| `fw_patch_table_8800d80_u02.bin` | linux-firmware | 23,272 | `6fb9284b3d1d6ba88e1495adce7c2da02c0cc8cd0df83a6ca23c2f8a5f0d8a45` |
| `fmacfw_8800d80_u02.bin` | linux-firmware | 332,536 | `ea91583a4b0004d8e8e7fb304b49a85df9468ddca42fb52841e37c7bb825de42` |
| `fmacfw_8800d80_h_u02.bin` | Orange Pi | 341,260 | `ae8d548df96c132c445f888b91eab5ef03c19991b8bdef4fc12ebfcbf9f953e7` |

`tools/radio_scan_prepare.py` automatically serves whichever pinned set matches the Wi-Fi image hash embedded in a given OS ELF binary. Comparing the 2024 BSP driver against the 2026_0123 and `wireless-next` v5 drivers confirmed identical command IDs, descriptors, and upload framing, adding only the `0x00b4` patch word adopted above.

[checks/aic8800-firmware.py](../checks/aic8800-firmware.py) verifies all artifact and BSP source hashes, generates an independent expected command transcript, and runs sanitizer checks covering full upload, `--case mode-alias` (UART mode enum and alias refusal), `--case table-bursts` (proving identical radio RAM `0x00100000`–`0x00300000` and ordered register writes), bad-hash refusal, and fault retention.

```sh
python3 checks/aic8800-firmware.py \
  --artifacts /path/to/radio/source/cache \
  --reference-dir /path/to/pinned/aic8800_bsp \
  --evidence /path/outside/repository/radio-firmware-evidence
```

Pinned BSP sources (`linux-orangepi` `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`) are listed in [radio.md](radio.md#pinned-board-and-linux-protocol-references).

[bootstrap]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_8800d80.c
[sender]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.c
[artifacts]: https://gitlab.com/kernel-firmware/linux-firmware/-/tree/8d279b943f1f55a9be0dfbe8df7329e4a233791f/aic/aic8800d80
[artifacts-h]: https://github.com/orangepi-xunlong/firmware/tree/dc163b0ed2e0272d9ee31977a0e0a04884f0ae61/aic8800d80
[sha256]: https://nvlpubs.nist.gov/nistpubs/FIPS/NIST.FIPS.180-4.pdf
