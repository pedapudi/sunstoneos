# Native station association and disconnection control

Station association and disconnection run inside [the Wi-Fi management worker](radio-wifi.md) (`include/aic8800_wifi.h`, `drivers/net/aic8800_wifi.c`). Supported profiles are open association (`AIC8800_WIFI_OPEN`) and WPA2-PSK with CCMP-128 (`AIC8800_WIFI_WPA2_PSK_CCMP`). A WPA2 association ends in `AIC8800_WIFI_LINK_SECURITY_PENDING` until [the RSN supplicant](radio-security.md) completes the four-way handshake, installs pairwise and group keys, and opens the controlled port (`AIC8800_WIFI_SECURED`).

WPA2-PSK CCMP association, four-way handshake, key installation, IPv4 addressing, and deliberate-disconnect reassociation are board-demonstrated on ports 3-1 and 3-3 ([status/radio.md](status/radio.md), `tools/evidence.py table radio`). WPA3 SAE association, fast transition, and firmware-initiated roaming remain open.

## Target admission and channel constraints

`aic8800_transport_connect()` requires a drained management boundary in `AIC8800_WIFI_LINK_DOWN` and copies `struct aic8800_wifi_target` before encoding the request. The caller must supply a nonzero unicast BSSID (access point MAC address), a 1 to 32 byte SSID, a valid `channel_index` in the initialized catalogue, the security profile, and nonzero `connection_authority` and `beacon_evidence` tokens. Wildcard BSSIDs and automatic reconnects inside the low-level worker are refused. The connect request preserves the catalogue channel's frequency, band, maximum power, and `NO_IR`/radar flags.

Each admitted connection increments the monotonic 64-bit `association_generation`, which never wraps during the worker's lifetime. Data authorization, security keys, and station events all bind to this generation so stale state from an earlier link cannot leak into a new one.

## Connect and disconnect message protocol

The [vendor sender][tx] and [message header][abi] (`linux-orangepi` `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`) define six management messages.

| Message | ID | Native handling |
| --- | --- | --- |
| `SM_CONNECT_REQ` | `0x1800` | Encode 320-byte request into a 512-byte padded command packet |
| `SM_CONNECT_CFM` | `0x1801` | Require at least 1 byte. Status `0` admits the procedure, refusal emits a `CONNECTION_REFUSED` event, busy or unknown status leaves the link `UNRESOLVED` |
| `SM_CONNECT_IND` | `0x1802` | Require at least 852 bytes (fields through `ac_param`), validate BSSID, frequency, band, interface, station limit, and IE bounds, retain `ap_edca` and `ap_max_idle` |
| `SM_DISCONNECT_REQ` | `0x1803` | Encode 4-byte reason and interface structure |
| `SM_DISCONNECT_CFM` | `0x1804` | Accept any length (vendor ignores payload) |
| `SM_DISCONNECT_IND` | `0x1805` | Require at least 5 bytes (`reason_code`, `vif_idx`, `ft_over_ds`, `reassoc`) |

Connect requests select open-system 802.11 authentication, a host-controlled port, and EAPOL EtherType `0x888e` (network byte order). `DISABLE_HT` stays clear so HT, VHT, and optional HE capabilities from `ME_CONFIG` apply. Open profiles include no security IE. WPA2 profiles set the WPA/WPA2 flag and append the canonical 22-byte RSN IE (version 1, CCMP group and pairwise ciphers, PSK AKM, zero RSN capabilities).

Confirmation (`0x1801`) and indication (`0x1802`) are independent and may arrive in either order. Both must arrive before the operation completes. On a successful indication, any defined channel width (20, 40, 80, 160, or 80+80 MHz) is accepted and recorded. A nonzero association status returns the link to `DOWN` without automatic retry inside the worker (the OS board owner drives backoff and reassociation per [radio-service-stages.md](designs/radio-service-stages.md#link-loss-and-reassociation)).

## Comparison against the vendor driver

| Step | Vendor driver (`aic8800_fdrv`) and `wpa_supplicant 2.12` | SunstoneOS | Difference status |
| --- | --- | --- | --- |
| `SM_CONNECT_REQ` layout | 320 bytes (SSID 0, BSSID 34, channel 40, flags 48, EtherType 52, IE len 54, auth 56, VIF 61, IEs 64) | Identical offsets and zeroed unused fields | Matches |
| Connect flags | `CONTROL_PORT_HOST \| WPA_WPA2_IN_USE` (`9`). `CONTROL_PORT_NO_ENC` only for non-WPA 802.1X | `11` (adds `CONTROL_PORT_NO_ENC`) for WPA2, `3` for open | Open for group or pairwise rekeys (initial handshake works on board) |
| Channel flags and power | `get_chan_flags()` returns 0, connect TX power 0 | Preserves catalogue `NO_IR` and max power | Works on board, `NO_IR` lift handled by locale rules |
| U-APSD queues | Voice queue bit set by default | Voice queue bit set on connect (`rwnx_mod_params` default) | Matches |
| RSN IE | Supplicant IE copied into request | Canonical 22-byte WPA2-PSK CCMP IE (identical in M2) | Matches WPA2-PSK CCMP |
| Early EAPOL M1 | Delivered via kernel netdev queue | Buffered in `transport.early_eapol[]` between `SM_CONNECT_IND` and supplicant attach, replayed at attach | Matches without waiting for AP 1 s retransmit |
| Key install and port open | M4 confirmed, pairwise key (ID 0, AP `sta_idx`, CCMP 2), group key (ID 1–3, `0xff`), then `ME_SET_CONTROL_PORT_REQ` (`0x1404`) | Identical sequence | Matches |

## Disconnection, unresolved transitions, and event delivery

`aic8800_transport_disconnect()` requires an associated or security-pending link, a nonzero reason code, and an absolute deadline. Both `SM_DISCONNECT_CFM` and `SM_DISCONNECT_IND` must complete, in either order.

An unsolicited `SM_DISCONNECT_IND` or `MM_CONNECTION_LOSS_IND` (`0x0043`) immediately transitions the link to `DOWN`, records `disconnect_reason`, and pushes a copied `AIC8800_DISPATCH_STATION` event into [the passive dispatcher](radio-dispatch.md) (with `metadata.station.payload = NULL` and the complete indication bytes inside `event.payload`). Callers retrieve copied events with `a733_radio_take_event()` or `aic8800_dispatch_take_event()`.

Fast-transition disconnects (`ft_over_ds`), reassociation flags (`reassoc`), or roaming `SM_CONNECT_IND` events leave the link in `AIC8800_WIFI_LINK_UNRESOLVED` and retain the raw record because roaming and fast transition are unimplemented. No further scan, connect, or disconnect is admitted once unresolved.

## Deadlines, fault retention, and host checks

Every command uses the 6 s confirmation deadline clipped to the operation deadline, and completion checks preserve deadlines through the final clock observation. Malformed lengths, mismatched peer or channel metadata, partial transfers, or timeouts retain the first fault and stop backend access.

Confirmation length rules and state transitions are host-checked in `checks/aic8800-wifi.c` (via `checks/aic8800-wifi.py`), `checks/aic8800-supplicant.py`, and `checks/board-radio.py`.

[abi]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/lmac_msg.h
[tx]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/rwnx_msg_tx.c
