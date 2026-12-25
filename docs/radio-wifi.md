<a id="native-wi-fi-management-initialization-and-passive-scan"></a>

# Native Wi-Fi management initialization and scan

The Wi-Fi management worker (`include/aic8800_wifi.h`, `drivers/net/aic8800_wifi.c`) runs over [the SDIO transport](radio-transport.md) once the AIC8800D80 firmware and runtime have started. The module firmware handles RF calibration, scanning, and 802.11 transmission on the chip. The A733 worker serializes management requests, validates confirmations, tracks channel and link state, and emits scan and station events into [the passive dispatcher](radio-dispatch.md).

Board runs on ports 3-1 and 3-3 have demonstrated management startup, passive scanning, WPA2-PSK CCMP association, DHCP, DNS, TCP transfers, and SSH ([status/radio.md](status/radio.md), `tools/evidence.py table radio`). [Association](radio-association.md) · [Security](radio-security.md) · [Data transport](radio-data.md) · [TCP API](../include/sunstone_tcp.h) · [UDP API](../include/sunstone_udp.h)

## RF profile, channel catalogue, and regulatory domains

`aic8800_wifi_init()` requires nonzero caller authorization records for RF profile 1 and the channel policy. Profile 1 selects the pinned D80 transmit-power table and RF calibration exchange with crystal and power-adjustment overrides disabled.

The worker copies up to 42 caller-supplied channels (`AIC8800_WIFI_CHANNELS`, at most 14 at 2.4 GHz and 28 at 5 GHz), rejecting duplicates and out-of-band frequencies. Every channel starts with `NO_IR` (bit 0, listen-only) and optionally `RADAR` (bit 2, DFS channel).

- **Locale and active probing.** The OS loads `/sunstone/locale` from FAT32 (`locale en_US` over SSH or `setup locale en_US` over USB, `none` clears it). Before its first association scan, the owner looks up the two-letter territory (such as `US`) in [apps/os/regdomain-table.h](../apps/os/regdomain-table.h) and calls `aic8800_wifi_permit_initiation()` to clear `NO_IR` on eligible channels. Radar channels always keep `NO_IR`, and no live call restores `NO_IR` (reboot after changing locale). The territory selects radio transmit rules, so it must match the board's physical country.
- **Regulatory database derivation.** [tools/regdomain_table.py](../tools/regdomain_table.py) generates the table from `wireless-regdb` ([regdomain-sources.json](regdomain-sources.json)). A 20 MHz channel qualifies only when rules permit at least 20 MHz and the catalogue's conducted power without `NO_IR`, `DFS`, `NO_OUTDOOR`, or `NO_OFDM`, assuming 0 dBi antenna gain (the fitted antenna gain remains unmeasured).
- **Wildcard probes.** With no eligible channel (or no territory), scans carry zero SSIDs and listen passively. With at least one eligible channel, scans carry one zero-length wildcard SSID so configured network names stay off the air. Confirming with an RF capture that firmware keeps listen-only channels passive in a mixed scan remains open ([status/radio.md](status/radio.md#open-work)).

## Management initialization sequence

The worker sends twelve confirmed commands in the vendor order (`rwnx_cfg80211_init` then `ndo_open` in [rwnx_main.c][main], [aicwf_8800d80.c][rf], and [rwnx_msg_tx.c][tx]). Each command waits up to `AIC8800_WIFI_CONFIRM_MS` (`6,000` ms, matching `RWNX_80211_CMD_TIMEOUT_MS`), clipped to the operation deadline.

| Step | Request / confirmation | Behavior |
| --- | --- | --- |
| Stack start | `0x007b` / `0x007c` | Send `is_stack_start = 1` and `set_vendor_info` bit 5, store `is_5g_support` in `band_5g` |
| Firmware version | `0x0080` / `0x0081` | Send one zero byte |
| Power table | `0x0077` / `0x0078` | Send the 69-byte version-3 table from `aic_userconfig_8800d80.txt` (18 dBm at lowest rates down to 13 dBm in 2.4 GHz and 12 dBm in 5 GHz at HE MCS 10–11) |
| Calibration | `0x0069` / `0x006a` | Send the 24-byte D80 calibration request (`0x0f8f` 2.4 GHz, `0x0f0f` 5 GHz, alpha `0x0c34c008`, BT calib off, BT param `0x264203`) and retain four returned radio addresses |
| MAC read | `0x0073` / `0x0074` | Require 6 bytes and a nonzero unicast MAC address (no synthetic fallback) |
| Management reset | `0x0000` / `0x0001` | Perform the required initial management reset |
| Version | `0x0004` / `0x0005` | Require full-MAC feature and nonzero interface limit, retain versions, features, and station/interface limits |
| Management config | `0x1400` / `0x1401` | Send HT, VHT, optional HE capabilities, 1,000 ms frame lifetime, antenna diversity when offered, and power-save flags |
| Channels | `0x1402` / `0x1403` | Publish the admitted channel list with power limits and `NO_IR`/`RADAR` flags |
| Management start | `0x0002` / `0x0003` | Send zeroed 64-byte PHY buffer, 300 ms U-APSD timeout (0 without `MM_FEAT_UAPSD_BIT`), and 20 ppm sleep-clock accuracy |
| Coexistence | `0x0065` / `0x0066` | Enable Bluetooth coexistence with null-CTS protection |
| Station interface | `0x0006` / `0x0007` | Add station VIF using the read MAC, require status 0 and valid `inst_nbr` |

**Capabilities and vendor settings audit.** Management configuration advertises one spatial stream, LDPC, 1-stream RX STBC, short guard intervals, HT 20/40 MHz (MCS 0–7 and 32, 64 KiB A-MPDU, 7,935-byte A-MSDU), VHT up to 80 MHz (MCS 0–9, 11,454-byte MPDU, SU and MU beamformee), and optional HE (MCS 0–11, 40 MHz on 2.4 GHz, 80 MHz on 5 GHz, no uplink OFDMA). SunstoneOS deliberately omits two vendor Allwinner defaults that violate standard station behavior, namely the VHT MU beamformer flag (`mutx`) and the IP-camera EDCA override (`CONFIG_FOR_IPCAM` `aic_ipc_setting`, which broke standard AP-advertised EDCA contention). It also omits `CONFIG_FILTER_TCP_ACK`, OOB-interrupt, RF-test, and USB-only settings.

<a id="power-save-is-the-openers-choice-and-off-by-default"></a>

## Power save is off by default and selectable per image

Power save lets the module doze between beacons while the access point buffers frames, saving power at the cost of latency. The station's `config.power_save` field selects one of three modes (applied only when firmware reports `MM_FEAT_PS_BIT`, otherwise `power_mode` stays `0`).

| Mode | `ps_on` | `dpsm` | Effect |
| --- | --- | --- | --- |
| `AIC8800_WIFI_POWER_OFF` (0) | 0 | 0 | Station stays awake (default and board radio profile choice) |
| `AIC8800_WIFI_POWER_ON` (1) | 1 | 0 | Legacy power save (firmware activates `MM_SET_PS_MODE_REQ` automatically) |
| `AIC8800_WIFI_POWER_DYNAMIC` (2) | 1 | 1 | Dynamic power save (leaves doze during active traffic) |

An application selects its policy by defining `const struct ss_wifi ss_wifi` ([include/sunstone_wifi.h](../include/sunstone_wifi.h)) with `SS_WIFI_LOW_LATENCY` (off, default) or `SS_WIFI_LOW_POWER` (`AIC8800_WIFI_POWER_ON`). The mode stays fixed for the management lifetime.

Measured on the 2025-12-12 firmware (one board run per row, [evidence/radio.jsonl](evidence/radio.jsonl)).

| PHY mode | Power save | Upload (Mbit/s) | Download (Mbit/s) | Stream latency p99 (ms) | Ping p99 during upload (ms) |
| --- | --- | ---: | ---: | ---: | ---: |
| VHT | on | 72.0 | 44.3 | 351 (host link disturbed) | 125 |
| VHT | off | 72.2 | 56.4 | 42 | 125 |
| HE | on | 61.8 | 21.6 | 676 (host link disturbed) | 136 |
| HE | off | 52.7 | 25.2 | 70 | 122 |

## Idle keepalive honors BSS Max Idle Period

When an access point includes a BSS Max Idle Period element (IEEE 802.11-2020 section 9.4.2.78, in units of 1,000 TU or 1.024 s) in its association response, `aic8800_wifi` records `ap_max_idle`. [drivers/net/aic8800_netdev.c](../drivers/net/aic8800_netdev.c) sends an empty IPv4 data frame (padded to 46 zero bytes) whenever no frame has been transmitted for half that limit. On the bench, the firmware's own 60 s null data frames failed to prevent reason-4 inactivity disconnects after 311–316 s against an access point advertising 299 s. Sending an encrypted data frame at half the limit satisfies protected-keepalive rules and leaves margin for one lost frame. Without the element, no keepalive is sent.

<a id="the-station-associates-with-vht-not-he-by-default"></a>

## VHT is the default PHY mode

`config.he` defaults to `0`, selecting VHT (802.11ac) up to 80 MHz. Setting `config.he = 1` enables HE (802.11ax) for measurements. This departs from the vendor driver (`he_supp = 1`) because HE currently trails VHT in throughput and exhibits multi-millisecond transmit buffer-release stalls on the same access point and channel.

| Firmware Wi-Fi build | PHY mode | Upload (Mbit/s) | Download (Mbit/s) | Stream frames delivered |
| --- | --- | --- | --- | --- |
| 2025-12-12 (current) | VHT | 72.0–72.2 | 44.3–56.4 | 150 of 150 |
| 2025-12-12 (current) | HE | 52.7–61.8 | 21.6–25.2 | 150 of 150 |
| 2024-07-03 (retired) | VHT | 59.2–74.4 | 40.2–56.2 | 150 of 150 |
| 2024-07-03 (retired) | HE | 9.0–13.8 | 5.8–10.6 | 76–82 of 150 |

Diagnostic memory reads on the 2024 firmware ruled out both MU EDCA parameter timers and triggered uplink frames as the cause ([radio-firmware.md](radio-firmware.md#a-studied-patch-of-the-he-trigger-responder-is-not-applied)), and board runs with `ps_on = 0` ruled out legacy power save. The 2025-12-12 firmware reduced HE gaps substantially (upload rose from ~12 to 53–62 Mbit/s), while 12–56 ms gaps and lower downloads remain.

**Future HE diagnostic proposal.** If HE tuning resumes, instrument firmware queue-halt entry points (such as `txl_cntrl_halt_ac`) with small ring-logging stubs in unused firmware RAM and read the ring via `DBG_MEM_READ_REQ` to identify which firmware path halts transmission during long gaps.

## Scanning, channel masks, and associated surveys

`aic8800_transport_scan()` scans all configured channels, and `aic8800_transport_scan_channels()` scans a bitmask subset (`mask` bit `i` selects `channels[i]`, used for [the remembered-channel boot shortcut](wifi-credentials.md#what-the-board-remembers-of-its-last-join)). Both enforce a command deadline and an overall scan deadline.

| Message | ID | Behavior |
| --- | --- | --- |
| `SCANU_START_REQ` | `0x1000` | Send 376-byte request with channel list and optional wildcard SSID |
| `SCANU_START_CFM_ADDTIONAL` | `0x1009` | Record immediate command acceptance (releases command lane for key work) |
| `SCANU_RESULT_IND` | `0x1004` | Validate beacon or probe response (at most `1,012` frame bytes, `AIC8800_WIFI_FRAME_BYTES`) and push into the dispatcher event FIFO |
| `SCANU_START_CFM` | `0x1001` | Record interface, status, and firmware `result_cnt`. Nonzero status ends the scan cleanly with no fault |

Malformed or out-of-catalogue scan results from nearby stations never fault the worker. They are counted by reason in `struct aic8800_wifi_scan_skips` (`SHORT`, `CHANNEL`, `ELEMENTS`, `OTHER`) and consumed. Results for another interface remain unclaimed records.

**Associated scans and channel switching.** Running a scan or a liveness probe (`aic8800_wifi_probe()`, `MM_GET_STA_INFO_REQ` `0x0075`) on an associated station leaves `aic8800_wifi_associated()` true so keys and the controlled port stay open. During an associated scan, `MM_CHANNEL_PRE_SWITCH_IND` pauses TX when leaving the home channel, `MM_CHANNEL_SWITCH_IND` resumes TX on return, `MM_PKTLOSS_IND` is counted without dropping the link, and `aic8800_transport_take_scan()` collects the summary once complete. `aic8800_wifi_takes()` defines the single shared message-claim rule used by both the worker and the dispatcher.

## Host checks and board results

- [checks/aic8800-wifi.py](../checks/aic8800-wifi.py) compiles unmodified pinned `aic8800_fdrv` headers (`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`), verifies expected packet bytes across initialization, power save, late binding, and scanning, and checks `aic8800_wifi_takes` agreement across every message and state.
- [checks/aic8800-wifi.c](../checks/aic8800-wifi.c), [checks/card-wifi.c](../checks/card-wifi.c), and [checks/os-locale.c](../checks/os-locale.c) test masked scans, wildcard probe flags, remembered-channel fallback, and locale rules.

```sh
python3 checks/aic8800-runtime.py \
  --reference-dir /path/to/pinned \
  --evidence /path/outside/repository/radio-runtime-evidence
python3 checks/aic8800-wifi.py \
  --reference-dir /path/to/pinned/aic8800_fdrv \
  --userconfig /path/to/aic_userconfig_8800d80.txt \
  --binding-vectors /path/outside/repository/radio-runtime-evidence/binding-vectors.bin \
  --evidence /path/outside/repository/radio-wifi-evidence
```

On port 3-3, a timed card boot completed a 115 ms single-channel remembered scan and reached an IPv4 network 2.97 s after reset (`docs/evidence/radio.jsonl`, `tools/evidence.py table radio`). Multi-channel shortcut fallback, territory-enabled RF probe verification, and external access-point link loss remain open board tests.

[Scan and association trials](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/radio-wifi.md#L115-L185)

[rf]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/aicwf_8800d80.c
[main]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/rwnx_main.c
[tx]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/rwnx_msg_tx.c
