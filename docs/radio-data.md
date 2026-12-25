# Native Wi-Fi packet transport

The packet worker (`include/aic8800_data.h`, `drivers/net/aic8800_data.c`) packs Ethernet frames into AIC8800D80 SDIO transmit aggregates and converts incoming 802.11 data records in place into Ethernet II frames for [the network task](network-task.md) and [the RSN supplicant](radio-security.md).

Board runs at 200 MHz SDR104 have demonstrated driver-level UDP (up to 335 Mbit/s uncapped TX, 259 Mbit/s at the 64-frame cap, and 360 Mbit/s RX bursts), 218–243 Mbit/s LAN TCP uploads, and 253.2 Mbit/s public HTTP downloads with zero board receive drops ([status/radio.md](status/radio.md), `tools/evidence.py table radio`).

## Ownership, admission, and zero-copy interfaces

`aic8800_transport_start_data()` attaches a zeroed `struct aic8800_data` to the runtime transport. It performs no dynamic allocation and owns one 64-byte-aligned DMA request buffer (`AIC8800_DATA_REQUEST_BYTES = 64 × 1,536` bytes).

- **Port gating.** While a WPA2 association is in `SECURITY_PENDING`, only EAPOL frames (EtherType `0x888e`, valid 4-byte EAPOL header, destined to the AP BSSID or the PAE group address `01:80:c2:00:00:03`) are admitted. Ordinary Ethernet traffic (14–1,514 bytes, EtherType `>= 1536`, source MAC equal to the station MAC) requires either `aic8800_security_open()` (confirmed WPA2 controlled port) or `aic8800_transport_authorize_open_data()` (explicit nonzero authorization token for an open association). Every admission binds to the current `association_generation`.
- **Transmit APIs.** Control callers use `aic8800_transport_send_data()`, `send_data_ahead()`, or `send_data_class()` (mapping access categories `0` BK / TID 1, `1` BE / TID 0, `2` VI / TID 4, `3` VO / TID 6, or TID `0xff` for non-QoS peers). The network task avoids an extra copy using `aic8800_transport_data_room()`, `data_reserve()`, `data_commit()`, and `data_flush()`, building each Ethernet frame directly inside the DMA buffer with the payload 4-byte aligned. Frames with no payload after the 14-byte header are zero-padded to Ethernet's 46-byte minimum because zero-length descriptors stalled the firmware.
- **Direct receive callback.** Inside the transport's receive loop, `aic8800_data_rx()` rewrites the 12-byte Ethernet DA/SA directly ahead of the EtherType inside the mutable CMD53 receive buffer and invokes the callback installed by `aic8800_transport_set_rx()` (`aic8800_netdev.c` feeds frames into per-TID reordering in `network/reorder.c` before `net_rx`). Unsupported records increment `rx_drop[]` and retire through the dispatcher.
- **Clean link-loss discard.** On `AIC8800_WIFI_LINK_DOWN`, `aic8800_data_observe()` discards unsent or unconfirmed frames (including EAPOL) and returns to `IDLE` so link recovery can run. An unsupported roam (`LINK_UNRESOLVED`) still faults and retains state.

## Transmit aggregation, flow control, and confirmations

Each frame record consists of a 4-byte D80 SDIO header (descriptor + payload length, type `0x01`, CRC-8 polynomial `0x07`), a 28-byte FullMAC transmit descriptor (`ipc_shared.h`), and the Ethernet payload, padded to 4 bytes. Up to `AIC8800_DATA_AGGREGATE` (64) ordinary frames pack into one CMD53 transfer, terminated by a 4-byte zero header unless aligned to a 512-byte block boundary, and zero-padded to whole 512-byte blocks.

- **Buffer reserve and 64-frame cap.** Before each write, the transport reads chip free buffers from function-1 register 3, reserves 2 buffers for commands, and limits ordinary data to fewer than `AIC8800_FRAME_CAP` (64) chip buffers in use (one A-MPDU window). Urgent frames packed via `ahead` (ARP, ICMP, TCP ACKs) go to the front and bypass the 64-frame cap while still honoring the 2-buffer reserve. See [radio-transport.md](radio-transport.md#host-awake-power-control-and-data-flow-control) for backoff, sleep/wake, and the 100 ms stall probe.
- **Post-write status read.** Because the SDIO controller can miss a card interrupt raised while a CMD53 write holds the data lines, every data write is immediately followed by one function-1 register 4 status read (`rx_unlatched` tracks how many found waiting records), keeping peer TCP ACKs behind at most one write.
- **Ordinary data uses host ID 0.** Ordinary data frames request no firmware TX confirmation (`host_id = 0`), matching `rwnx_tx.c:665-667`. Requesting confirmations on every data transfer degraded AP downlink MCS from 9 to 4–8 with 10.4% AP resends (board run `ba412037`, 43–257 Mbit/s), compared with 0% resends at MCS 9 without confirmations (run `7b9c28ea`, 305–343 Mbit/s). Internet HTTP download likewise rose from 128 Mbit/s in `49c4b02a` to 250 Mbit/s in `9d44e1ac`.
- **EAPOL confirmations.** EAPOL frames go alone with host ID `0x80000000 | sequence` (31-bit non-reused sequence). `aic8800_data_tx_cfm()` handles type `0x12` confirmations, rejects status `0`, and reports `tx_done`, `retry_required`, `software_retry_required`, and `acknowledged` separately in `struct aic8800_data_result`.
- **Event timeline.** `include/radio_timeline.h` records 8-byte events in a 16,384-entry ring (about 450 ms of an upload) and preserves up to four `>= 100` ms receive/transmit silences plus core-0 load snapshots in the radio result record.

<a id="receive-rate-and-order"></a>

## Receive decoding, A-MSDU security, and reordering

Incoming data records carry a 60-byte hardware header (`rwnx_rx.h`) before the 802.11 frame. Because firmware already decrypts frames, checks packet numbers, filters addresses, and enforces `ME_SET_CONTROL_PORT_REQ`, `aic8800_data_rx()` matches `rwnx_rxdataind_aicwf` (`rwnx_rx.c`) by checking only upload flag, VIF, unfragmented FromDS data/QoS frame type, header length (24 + 2 QoS + 4 HT Order + security IV of 4 for WEP or 8 for TKIP/CCMP), and RFC 1042 LLC/SNAP prefix. Refused records are counted in `rx_drop[8]`, and historically interesting conditions are counted in `rx_seen[8]`. The last unicast frame's PHY rate is computed from its IEEE 802.11-2020 receive vector (`rx_rate`).

**A-MSDU handling and CVE-2020-24588 defense.** Aggregate MSDUs are identified strictly by the QoS Control A-MSDU bit (never the hardware flag). Every subframe is validated before the first is delivered for bounds, SNAP prefix, non-EAPOL EtherType (`>= 1536`), Ethernet size `<= 1,514`, and destination equal to the station MAC or a multicast/broadcast address. That destination check blocks forged A-MSDU attacks (CVE-2020-24588), where an attacker sets the A-MSDU bit on a plain MSDU so its SNAP header `aa:aa:03:00:00:00` is misread as a unicast destination. Any invalid subframe drops the entire record. Valid subframes are delivered sequentially to `rx_cb`.

**Per-TID host reordering.** When the firmware sets `flags_need_reord` (indicating a block-ack session), `drivers/net/aic8800_netdev.c` routes the frame through a per-TID reorder buffer (`network/reorder.c`) so retransmitted MPDUs fill sequence gaps before TCP sees them.

## Measured firmware ceiling and channel behavior

A measurement build with `SUNSTONE_RADIO_CEILING` (`include/aic8800_ceiling.h`) bypasses TCP/IP and drives prebuilt 1,500-byte UDP datagrams directly through `aic8800_data` at 200 MHz SDIO over VHT 80 MHz (1 stream, MCS 9) against `tools/lan_peer.py --ceiling`.

| Buffer cap (`AIC8800_FRAME_CAP`) | BE TX rate (fps / Mbit/s) | BE TX with 10 ms VO frames (fps) | BE latency p50 / p90 / p99 (ms) | VO latency p50 / p90 / p99 (ms) |
| --- | --- | ---: | --- | --- |
| None (reserve 2 only) | 27,900 / 335 | 25,300 | 6.4 / 16.2 / 29.1 | 8.9 / 15.7 / 41.8 |
| 64 (shipped default) | 21,900 / 259 | 18,850 | 3.7 / 6.9 / 22.1 | 4.6 / 7.8 / 15.2 |
| 16 | 16,900 / 203 | 14,500 | 3.4 / 14.7 / 32.1 | 3.1 / 7.9 / 10.0 |

Key board observations from those runs (`8f8cb0ea`, `0eb940be`, `88d20e13`, `215ec3fd`, `a3eb31cb` in `docs/evidence/radio.jsonl`).

- **Initial 5 s slow phase.** After each association, the firmware transmits single MPDUs at about 420 fps (5 Mbit/s) for 5.0–5.2 s regardless of cap or flow start time, then establishes its own TID 0 block-ack session and signals `ME_TX_CREDITS_UPDATE_IND` (`0x140b`, +60 credits), jumping straight to aggregated rates. TID 6 (VO) starts block-ack within 9–21 ms of the first VO frame. The host sends no `MM_BA_ADD_REQ` or rate-control overrides.
- **Receive burst and order.** Under a peer UDP flood, the board received about 30,000 fps (360 Mbit/s, median 8 frames/read, mostly 2-subframe A-MSDUs). Across 76,149 TID 0 MPDUs, only 2 arrived out of 802.11 sequence order (retransmissions arriving 0.15–0.19 ms later).
- **LAN download limit.** Steady-state LAN downloads from the Wi-Fi measurement host run at 31–39 Mbit/s because of ~0.19% upstream packet loss before the access point transmits to the board (verified by unbroken 802.11 sequence numbers in runs `8d7fa054` and `3325e541` and bypassed by the 253.2 Mbit/s public HTTP control in [status/radio.md](status/radio.md#the-local-download-measures-loss-on-the-hosts-uplink)).

## Host checks and pinned references

[checks/aic8800-data.py](../checks/aic8800-data.py) compiles unmodified pinned `aic8800_fdrv` descriptor headers (`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`) outside Git and verifies wire-byte parity, credit reserve, EAPOL confirmation status, open-port gating, receive conversion, A-MSDU validation and CVE-2020-24588 rejection, IEEE 802.11-2020 PHY rate decoding, generation revocation, and fault retention. An encrypted A-MSDU host case remains open.

```sh
python3 checks/aic8800-data.py \
  --reference-dir "$RADIO_REFERENCE_DIR" \
  --evidence "$RADIO_DATA_EVIDENCE_DIR"
```

| Vendor source (`aic8800_fdrv/`) | Protocol aspect |
| --- | --- |
| `ipc_shared.h`, `rwnx_tx.c`, `lmac_mac.h` | 28-byte TX descriptor, AC/TID mapping, EAPOL confirmation selection |
| `aicwf_sdio.c`, `sdio_host.c`, `hal_desc.h` | D80 header CRC, aggregation, padding, reserve, confirmation status bits |
| `aicwf_txrxif.c`, `rwnx_rx.h`, `rwnx_rx.c` | 60-byte RX header, 802.11 address mapping, QoS/CCMP/LLC stripping |

[Wi-Fi driver](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv) · [Traffic captures and run IDs](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/radio-data.md#L24-L115)
