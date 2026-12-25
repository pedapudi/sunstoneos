# Radio subsystem architecture and dependencies

The Orange Pi Zero 3W combines Wi-Fi and Bluetooth in one AIC8800D80 module (`U5`, labeled `CDW-20800D8-00` on schematic V1.2 sheet 14). SunstoneOS runs one shared radio owner task that brings up the module over SDIO (Secure Digital Input/Output), uploads its firmware, drives the Wi-Fi station and IPv4 network task, and keeps the module powered for the Bluetooth controller on UART1.

Tests across ports 3-1 and 3-3 have demonstrated power-on, SDIO enumeration, 200 MHz SDR104 transfers, firmware upload, runtime binding, passive Wi-Fi scanning, WPA2-PSK association with CCMP encryption, DHCP, DNS, TCP transfers, SSH, and Bluetooth over UART1. Check the profile-specific results before relying on headset audio. Current qualification status, measurements, and open work live in [the radio status page](status/radio.md) and `docs/evidence/radio.jsonl` (view with `tools/evidence.py table radio`).

## How the radio layers fit together

The radio owner in [board-radio.c](../apps/os/board-radio.c) serializes SDIO transfers. The network task handles IPv4. Bluetooth shares power and firmware setup with Wi-Fi, then uses a separate UART for commands, events and audio.

| Layer | Responsibility | Specification |
| --- | --- | --- |
| Platform | Clocks, pins, AXP8191 rails, SDC1 controller, bus speed up to 200 MHz SDR104, and shutdown readbacks | [radio-platform.md](radio-platform.md), [radio-vendor-power-sequence.md](designs/radio-vendor-power-sequence.md) |
| SDIO codec and transport | Wire framing, CRC-8 headers, CMD52/CMD53 transfers, buffer credits, and host-awake power control | [radio-codec.md](radio-codec.md), [radio-transport.md](radio-transport.md) |
| Firmware loader | SHA-256 verification and upload of Bluetooth patches and the Wi-Fi image | [radio-firmware.md](radio-firmware.md) |
| Runtime and dispatcher | Firmware binding challenge-response, continuous receive, and passive event/diagnostic FIFOs | [radio-runtime.md](radio-runtime.md), [radio-dispatch.md](radio-dispatch.md) |
| Wi-Fi management and association | RF calibration, regulatory channel rules, passive or active scanning, association, and link loss | [radio-wifi.md](radio-wifi.md), [radio-association.md](radio-association.md) |
| Packet data and security | 802.11-to-Ethernet conversion, TX aggregation, WPA2 four-way handshake, and WPA3 SAE | [radio-data.md](radio-data.md), [radio-security.md](radio-security.md) |
| Station, stages, and OS integration | Single-owner graph, staged bring-up, link recovery, CE entropy, and Wi-Fi credentials | [radio-station.md](radio-station.md), [board-radio.md](board-radio.md), [radio-service-stages.md](designs/radio-service-stages.md), [radio-entropy.md](radio-entropy.md), [wifi-credentials.md](wifi-credentials.md) |

## Chip identity and board wiring

Board enumeration confirms SDIO manufacturer `0xc8a1` with device `0x0082` on function 1 and `0x0182` on function 2, matching the vendor driver's AIC8800D80 table (`c8a1:0182` on function 2, all SDIO I/O on function 1). The attached boards report chip word `0xfb078820` (non-H revision 7, vendor U03, which uses the U02 firmware set) and subrevision word `0x821`. Other entries in the vendor match table (`544a:0146` for AIC8800D and `c8a1:c18d` for AIC8800DC) identify different chips and are refused by the D80 loader.

The [schematic][schematic] (sheets 9 and 14) and [board device tree][dts] define these routes from the A733 SoC to module U5. The [SoC device tree][soc-dts] places SDC1 at `0x04021000` (GIC INTID 194) and UART1 at `0x02501000`.

| Function | A733 route | Module pin or net |
| --- | --- | --- |
| SDIO clock and command | PG0, PG1 on SDC1 | `WL-SDIO-CLK`, `WL-SDIO-CMD` |
| SDIO data lines 0 to 3 | PG2 to PG5 on SDC1 | `WL-SDIO-D0` through `WL-SDIO-D3` |
| UART transmit and receive | PG6, PG7 on UART1 | Module RX and TX |
| UART hardware flow control | PG8 RTS, PG9 CTS | Module CTS and RTS |
| Wi-Fi enable | PM1, active high | `WL-REG-ON` (`WL_REG_ON`) |
| Wi-Fi host wake interrupt | PM0, active high | `WL-WAKE-AP` (`WL_HOST_WAKE`) |
| Bluetooth reset and LPO net | PM2, active low in device tree | `AP_WAKE_WL`, routed to `BT_RST_N` via R61 and `LPO` via R1130 |
| Host wakes Bluetooth | PM3, active high | `AP-WAKE-BT` (`BT_WAKE`) |
| Bluetooth wakes host | PM4, active high | `BT-WAKE-AP` (`BT_HOST_WAKE`) |
| PCM bit and frame clocks | PG11, PG12 on I2S1 | `PCM_CLK`, `PCM_SYNC` |
| PCM transmit and receive | PG13 output, PG14 input | Module `PCM_IN`, `PCM_OUT` |

Module VBAT connects to `VCC-3V3-WIFI` (DCDC1 at 3.3 V), and module VDDIO connects to `VCCIO_1V8_WIFI` at 1.8 V. The vendor device tree enables `axp8191-bldo5` and `axp8191-cldo1` at 1.8 V before raising PM1. See [the power sequence design](designs/radio-vendor-power-sequence.md) for rail sharing, PM2 ambiguity (R61 and R1130 fitted population remains unverified), and the shutdown readback sequence.

I2S1 pins are wired to the module PCM signals, while the vendor sound-card node is disabled and its slot/pin mapping requires physical reconciliation before PCM voice routing can be qualified. Current Bluetooth HFP voice runs over UART1 HCI (Host Controller Interface) H4 packets at 3.125 Mbaud by default.

## Why Bluetooth depends on SDIO bootstrap

The AIC8800D80 loads Bluetooth ADID (configuration data), Bluetooth patch code, and the Bluetooth patch table over SDIO function 1 before starting Wi-Fi firmware. A Bluetooth-only workload therefore still opens the shared radio owner, enumerates SDC1, uploads the firmware set, and holds the module powered until Bluetooth closes UART1. The firmware loader writes the Bluetooth UART baud rate (3,125,000 baud by default, overriding the vendor 1,500,000 baud default), hardware flow control, low-power signaling, and shared-antenna coexistence into the patch table's mode record during upload. See [radio-firmware.md](radio-firmware.md) for the exact firmware catalogue, SHA-256 hashes, and `LICENSE.aic` redistribution terms.

For the linux-firmware table pinned by the driver, `tools/inspect-radio-patch.py` validates a Bluetooth patch table's record bounds, mode capacity, and info-record destinations without issuing hardware writes.

```sh
python3 tools/inspect-radio-patch.py /path/to/fw_patch_table_8800d80_u02.bin \
  --sha256 6fb9284b3d1d6ba88e1495adce7c2da02c0cc8cd0df83a6ca23c2f8a5f0d8a45
```

## Third-party software and licensing

Downloaded third-party sources and firmware blobs stay outside Git in `~/.cache/sunstoneos/sources/`. SunstoneOS links only the components marked adopted below. All Linux driver files are host-side protocol references only.

| Component | Role in SunstoneOS | Revision | License and hash |
| --- | --- | --- | --- |
| [lwIP][lwip] | Adopted for IPv4, ARP, ICMP, DHCP, DNS, and mDNS inside [the network task](network-task.md) (TCP is SunstoneOS-native) | `af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75` | BSD-3-Clause (`ef4aac92e05e87cd1cdc140870ed52206ba03d4a7fe46c1e11d7ffa6c87d252b`) |
| [wpa_supplicant 2.12][wpa] | Adopted for WPA2 RSN state machine, PBKDF2-HMAC-SHA1, and optional SAE arithmetic ([radio-security.md](radio-security.md)) | Release 2.12 ([archive][wpa-archive], SHA-256 `08e23937e16d0155e55cab2b51f51fbe10d80a1aa91c4e15442645059b737ef6`) | BSD (`COPYING` `a87ac4e333d0f120408a9d814e40c3672cd27f365af89b4f2f6631f7a9338953`, `README` `29631e03453491eeefe2ae894b8af47d7e38e64ef3495837e7b8529c6bbf2e2f`) |
| OpenSSL 3.5.9 | Optional minimal static `libcrypto` for SAE elliptic-curve builds ([radio-security.md](radio-security.md#openssl-supplies-the-elliptic-curve-arithmetic)) | Release 3.5.9 (`603f5602e2eef00d77fbd429d34dcd5822bb301757a1bc9cdb24c670f1eb859a`) | Apache-2.0 |
| wireless-regdb | Host-generated per-country active-scan table (`apps/os/regdomain-table.h`, [regdomain-sources.json](regdomain-sources.json)) | Pinned in `sources.lock.json` | ISC |
| [Apache NimBLE][nimble] | Evaluated reference only (not adopted, SunstoneOS uses native Bluetooth code) | `5d1d5bcbc0d7f67b8a46c20512d5cb6db51a3d04` | Apache-2.0 (`4398a18aeb845a13a0aec2ad41695a21e45ac4e3ae02d732d1c29338258cc500`) |
| [BlueKitchen BTstack][btstack] | Evaluated reference only (not adopted, noncommercial default [license][btstack-license]) | `e38553977a25fb0b55b383c72c289be0975f422c` | Custom noncommercial (`10aa5f952979a9fa2f58bf63c1390c9795b41f8eca405ab975ab926e4d14fc5a`) |

## Pinned board and Linux protocol references

The vendor Linux kernel reference is revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` (driver paths below are under `bsp/drivers/net/wireless/aic8800/`). The board build reference is revision `a95129bf30ea11886cc35f08ebb3e69695a26656`. Firmware artifact hashes live in [radio-firmware.md](radio-firmware.md).

| Source | SHA-256 |
| --- | --- |
| Schematic V1.2 PDF | `4e0e92afbb1cca97a9c8593b8f2679178d9738f242ea431ed3650e893fe28ed0` |
| `sun60i-a733-orangepi-zero3w.dts` | `31145367f604fd756f2c6a67447e5134e4be0ad5fae87672cfaa9b7c6d055a39` |
| `sun60iw2p1.dtsi` | `1c7313f655bdc4d018201664adcb1fa1d100280388b8975e193ebbfc6ad4ddfa` |
| `external/config/boards/orangepizero3w.conf` | `fe2083e66ee1d852b1c201a8f6d3c0987c1ccada865104aa1c95bb538641b13c` |
| `external/config/kernel/linux-sun60iw2-current-a733.config` | `ae50f80a9f46cf06adfd79aa5c754809fc9c5f59d3ded9863ebe0dc783b1e3dc` |
| `scripts/compilation.sh` | `580bd859798b57e59c5a17c989577828ed3bd3cb7d8d64e31720d4ed6b084dcb` |
| `aic8800_bsp/aicsdio.c` | `f08bcfa63f9b7226f4b26832ee9b6088c057fd5ee06389f3ad872f13f9246f0c` |
| `aic8800_bsp/aicsdio.h` | `af520385376df1843a6e24c01cc7128a151b148fea18d73c0d20f1a345bc6571` |
| `aic8800_bsp/aic_bsp_8800d80.c` | `fcf647395a7f007f22cd19f4e15dcc821e924da55b72528395a9972e5c6290e8` |
| `aic8800_bsp/aic_bsp_driver.c` | `43439d69cd1c3f537ee90f50d4bc52d2a54379f41092f625ded080daacf7de6e` |
| `aic8800_bsp/aic_bsp_driver.h` | `9f72ebdd743ac0af134df50ebc36ea25876b9a361a89b82e17a4a8c2e4d918b3` |
| `aic8800_bsp/aic_bsp_verify.c` | `76ccd57c0ddb2f2c5b074575f709d4816a0dd7a0fbb3ba9cfa763d69d1b76ed1` |
| `aic8800_btlpm/aic8800_btlpm.c` | `f802d8e4004c216478b4fa54519bab9c600ed32e12889e8ba6dd3a06ce26b1a6` |
| `aic8800_fdrv/lmac_msg.h` | `916df5d5a2346a6504b35bad2fc221233e959a4a68de3d1bd61b1df6dfaf12d3` |
| `aic8800_fdrv/rwnx_msg_tx.c` | `755c5c635cbf157f0f5363550ca1023c7f05eeca1b0cb2e0db53dcf9d38dbd91` |

[orangepizero3w.conf](https://github.com/orangepi-xunlong/orangepi-build/blob/a95129bf30ea11886cc35f08ebb3e69695a26656/external/config/boards/orangepizero3w.conf) · [linux-sun60iw2-current-a733.config](https://github.com/orangepi-xunlong/orangepi-build/blob/a95129bf30ea11886cc35f08ebb3e69695a26656/external/config/kernel/linux-sun60iw2-current-a733.config) · [compilation.sh](https://github.com/orangepi-xunlong/orangepi-build/blob/a95129bf30ea11886cc35f08ebb3e69695a26656/scripts/compilation.sh) · [Earlier firmware identities](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/radio.md#L185-L279)

[schematic]: https://drive.google.com/file/d/1layhtSvMpQo-z_iMJjNfNVvhPhObpsvW/view
[dts]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60i-a733-orangepi-zero3w.dts
[soc-dts]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi
[lwip]: https://github.com/lwip-tcpip/lwip/tree/af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75
[nimble]: https://github.com/apache/mynewt-nimble/tree/5d1d5bcbc0d7f67b8a46c20512d5cb6db51a3d04
[btstack]: https://github.com/bluekitchen/btstack/tree/e38553977a25fb0b55b383c72c289be0975f422c
[btstack-license]: https://github.com/bluekitchen/btstack/blob/e38553977a25fb0b55b383c72c289be0975f422c/LICENSE
[wpa]: https://w1.fi/wpa_supplicant/
[wpa-archive]: https://w1.fi/releases/wpa_supplicant-2.12.tar.gz
