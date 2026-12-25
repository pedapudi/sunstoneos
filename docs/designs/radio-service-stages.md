# Radio service stages, result record, and recovery

**Status.** Implemented and board-demonstrated across stages 0–3 and 5–8 (enumeration, identity, firmware, scan, WPA2-PSK association, DHCP/DNS, HTTP/LAN data transfers, and SSH serve) on ports 3-1 and 3-3 ([status/radio.md](../status/radio.md), `tools/evidence.py table radio`). External access-point link loss and physical failure-injection return remain open board checks.

The OS radio owner (`apps/os/board-radio.c`) advances the AIC8800D80 through ordered stages selected by the submit-time `--radio-stage-limit N` option (`BOARD_RADIO_STAGE_*` in [apps/os/radio.h](../../apps/os/radio.h)) and publishes a binary diagnostic record decoded on the host by [tools/radio_result.py](../../tools/radio_result.py). Historical per-run measurements and experiments live in `docs/evidence/radio.jsonl`, viewed with `tools/evidence.py table radio`.

## Ordered stages and the binary result record

Each completed stage implies all earlier stages. A failure stops at the reached stage and names the failing stage.

| Stage | Reached when | Recorded facts |
| --- | --- | --- |
| `rails-observed` | DCDC1, BLDO5, CLDO1, and (under guard) DCDC8 are read via PMIC | Enable byte, selector, and decoded voltage of each |
| `guard-passed` | First-run guard conditions hold | `GPIO_POW_MOD_SEL`, `GPIO_POW_VAL`, `SGPIO_POW_MOD_SEL`, `SGPIO_POW_VAL` |
| `powered` | BLDO5 enabled at 1.8 V, read back, and PM1 10 ms/50 ms waits complete | Whether BLDO5 was already on or powered on by this run |
| `enumerated` | CMD5, CMD3, CMD7, CCCR/CIS reads, and speed selection complete | OCR, RCA, CCCR/SDIO/SD revisions, function IDs, bus width, card clock, tuning windows |
| `identified` | Fixed bootstrap write and chip-ID reads complete (precedes `firmware` in execution order) | Chip word (`0xfb078820`) and subrevision word (`0x821`) |
| `firmware` | Firmware verified, uploaded, and `START_CONFIRMED` | Engine state, error, phase, pairs written, confirmation timestamp |
| `scanned` | Passive or wildcard scan completes | Scan counts (`sightings`, `firmware_reported`, `merges`, `set_aside`, `skips`) and, on scan-only runs, BSSID/frequency/RSSI list |
| `associated` | Four-way handshake reaches `AUTHORIZED` and `SECURED` | Stage, link/supplicant/RSN states, EAPOL TX/RX counts, RSN summary, timing |

**Stage limits (`network_reserved[0]` in the profile).** Limit `0` stops after `scanned`, `1` after `enumerated`, `2` after `identified`, `3` after `firmware` (holding the module powered for Bluetooth UART), `5` after WPA2 `associated`, `6` after DHCP + one DNS lookup (`ADDRESS`), `7` after HTTP or local-peer TCP transfer (`DATA`), and `8` keeps IPv4 up for OS services such as SSH (`SERVE`). Stage `4` is unassigned.

**Result record layout (`include/a733_radio_result.h`).** The current record format is version `10` (`A733_RADIO_RESULT_VERSION`), exported as `os_radio_result_version` and checked against `tools/radio_result.py` at admission (`checks/radio-record-version.py`). A 232-byte fixed head (`magic = "733RADR1"`, total `bytes`, `flags`) is followed by optional sections gated by `flags` bits, including 44-byte AP entries (empty on stages 5–8 for privacy, always zero SSID), 16-byte scan counts (bit 10), 48-byte association tail (bit 9), 16-byte RSN summary (bit 11, checked by `checks/radio-rsn-summary.py`), 16-byte fault site (bit 12, `include/aic8800_fault_site.h`), 32-byte transport trace (bit 13, 28 bytes before version 10), 64-byte address trace (bit 14, `include/aic8800_address_trace.h`), 36-byte data summary (bit 15), 60-byte timing split (bit 16), 80-byte flow summary (bit 17), 128-byte station/rate stats (bit 18), 272-byte local-exchange phases (bit 19), variable-length event timeline (bit 23, `include/radio_timeline.h`), 24-byte scan skips (bit 20), and 80-byte host-timeout register snapshot (bit 21). No section carries an SSID, passphrase, PMK, IPv4 address, hostname, or DNS name. `tools/evidence.py` also enforces address-free committed evidence (`checks/evidence-addresses.py`).

## The first-run guard stops before any write unless the board matches

When enabled via `a733_radio_platform_first_run_guard()`, the platform checks four conditions after reading PMIC rails and pad-power registers and before issuing any PMIC write.

- BLDO5 is off, or already on at 1.8 V (selector code 13)
- Bank PG does not read 3.3 V (`GPIO_POW_VAL` bits 13:12 are not `10`, while `11`, `00`, and `01` pass because board reads return `11` regardless of BLDO5 state, [radio-vendor-power-sequence.md](radio-vendor-power-sequence.md))
- CLDO1 is on at 1.8 V
- DCDC1 is on at selector code 23 (3.3 V)

Any failure stops cleanly without writing hardware and records `0x400 | (pg_bits << 4) | unmet_mask` (bit 0 PG, bit 1 DCDC1, bit 2 BLDO5, bit 3 CLDO1) in `fail_site`. DCDC8 is observed and recorded without being required.

<a id="the-association-stage-joins-the-stored-network-and-stops-at-the-four-way-handshake"></a>

## Association stage (stage 5)

For bench runs at stages 5–8, create a profile with `python3 tools/wifi-credential.py add NAME` and pass `--wifi NAME` to `board.py submit`. Card boots use profiles on the card. Stages 0–3 need neither CE entropy nor credentials. After scanning, stage 5 runs four steps.

1. Match saved SSIDs offering WPA2-PSK with CCMP-128 and optional or disabled protected management frames (PMF). Choose by profile priority, then expected PHY rate (`aic8800_wifi_expected_kbit`), then signal strength.
2. Wait for [the CE entropy reservoir](../radio-entropy.md) (`>= 128` bytes, declared unqualified in profile byte `network_reserved[1] = 1`).
3. Copy the target and PMK from `ss_wifi_credential()`, connect, and zero the owner's temporary PMK copy immediately after supplicant init.
4. On `SECURITY_PENDING`, run the four-way handshake, install pairwise and group keys, open the controlled port (`SECURED`), capture the transport trace, and shut down in order.

**Timeouts and nesting.** Scan 10 s, authentication/association 8 s, security stage 14 s, and each management or supplicant command 6 s (`RWNX_80211_CMD_TIMEOUT_MS`), verified on prepared profiles by `checks/radio-stage-limit.py` and in `checks/aic8800-supplicant.py` (`key-bound`, `key-timeout`, `key-failure`, and `window:events` trace cases). Board run `1794751437798567373-be2dcf1b` secured the link 0.424 s after connect and returned cleanly with matched shutdown readbacks.

**Confirmation length rule.** Matching the vendor command manager (`rwnx_cmds.c:475-482`), SunstoneOS rejects a confirmation only when shorter than the fields it actually reads (capped at 1,024 bytes).

| Message | Fields read | Minimum accepted bytes |
| --- | --- | ---: |
| `MM_SET_RF_CALIB_CFM`, `DBG_BINDING_IND` | 4 gain addresses / 16-byte challenge | 16 |
| `MM_GET_MAC_ADDR_CFM` | `mac_addr` | 6 |
| `MM_VERSION_CFM` | Version words, features, `max_sta_nb`, `max_vif_nb` | 27 |
| `MM_ADD_IF_CFM`, `MM_KEY_ADD_CFM` | `status`, `inst_nbr` or `hw_key_idx` | 2 |
| `SCANU_START_CFM` | `vif_idx`, `status`, `result_cnt` | 3 |
| `SM_CONNECT_CFM`, `DBG_BINDING_CFM` | `status` | 1 |
| `SM_CONNECT_IND` | All fields through `ac_param` | 852 |
| `SM_DISCONNECT_IND` | `reason_code`, `vif_idx`, `ft_over_ds`, `reassoc` | 5 |
| `DBG_MEM_READ_CFM`, `DBG_MEM_WRITE_CFM` | `memaddr`, `memdata` | 8 |
| Other firmware loader confirmations | 32-bit status | 4 |
| Payload-ignored confirmations (`MM_RESET_CFM`, `MM_START_CFM`, `ME_CONFIG_CFM`, `ME_CHAN_CONFIG_CFM`, `SCANU_START_CFM_ADDTIONAL`, `SM_DISCONNECT_CFM`, `MM_KEY_DEL_CFM`, `ME_SET_CONTROL_PORT_CFM`) | None | 0 |

<a id="the-address-stage-leases-an-ipv4-address-and-resolves-one-name"></a>

<a id="the-data-stage-fetches-a-known-number-of-bytes-from-a-public-host-over-tcp"></a>

<a id="the-serve-stage-keeps-the-network-up-for-the-os-services-sockets"></a>

## Address, data, and serve stages (stages 6, 7, and 8)

- **Stage 6 (`BOARD_RADIO_STAGE_ADDRESS`).** After authorization, the owner ensures at least 4 words are pre-filled in its 16-word CE random ring, starts [the lwIP network task](../network-task.md) with DHCP enabled (no `DHCPRELEASE` on shutdown, no option 12 hostname), resolves `example.com` through the leased DNS server, zeroes the returned address, takes the network offline while polling the dispatcher until any in-flight SDIO request finishes, parks the network, and shuts down. Stage bounds are 17 s overall, 12 s DHCP acquisition, and 16 s resolve (`1796718877831321940-0dfae5ac`).
- **Stage 7 (`BOARD_RADIO_STAGE_DATA`).** The board must resolve `speed.cloudflare.com` even for a LAN test. For a queued run, use the ID from `board.py submit --no-wait` to start [the peer](../../tools/lan_peer.py) on the same LAN with `python3 tools/lan_peer.py --entry QUEUE_ID --out results.json`. The board sends up to four UDP probes on port 41730, waiting 500 ms each. With `SUNSTONE_LAN_PEER` set, probes alternate between broadcast and unicast. A matching boot epoch starts TCP tests on the same port (idle latency, two uploads, download and simulated camera stream). Without a match the board requests **90 MB** over plain HTTP (`GET /__down?bytes=90000000`). Building with `-DSUNSTONE_RADIO_TEST_REASSOCIATE=ON` triggers a deliberate disconnect after 64 KiB of the HTTP download.
- **Stage 8 (`BOARD_RADIO_STAGE_SERVE`).** Keeps the network online for OS services (SSH, SFTP, mDNS/DNS-SD) until stop or an explicit service deadline, withdrawing DNS-SD records before parking the network ([ssh.md](ssh.md#2-layers-and-placement)). With no saved Wi-Fi profile, the station waits for `wifi join`, `wifi scan` or USB setup.

<a id="retention-breadcrumbs-and-owner-wake-invariants"></a>

## Registered return, progress trail, and breadcrumbs

On OS stop (`apps/os/radio.c`, `checks/os-quiesce-radio.py`), the radio owner waits for Bluetooth to close UART1, drains the accepted SDIO operation under the shared 3 s deadline, runs checked shutdown readbacks, and releases credentials (`os_wifi_card_release()`). The Crypto Engine retires independently in `ce_close()` (`apps/os/ce.c`).

Because a watchdog reset loses DRAM (and with it the full result record), two compact mechanisms preserve post-mortem state in RTC breadcrumbs (`tools/a733-crumbs.py`).

- **Progress trail (`board_radio_trail`).** A 32-bit word updated on each client and owner pass (bit 15 clear, distinguishing it from the association tail) capturing exchange step, bytes transferred, station poll class, chip free buffers, receive status, controller `RINT`/`IMASK`/`sdio_pending`/`irq_wait` bits, TX/RX frame counts, queue depth, and stage deadline expiry. Recorded on failure or on radio quiesce timeout (`0x90b`).
- **Retention breadcrumb (`SUNSTONE_CRUMB_FAIL_RADIO`, `0xe`).** Written by `a733_radio_platform_retained_note()` in fault order before `a733_clock_retain()` so thermal liveness cannot mask the root radio fault.

## Link loss and reassociation

To check recovery with a controlled access point, run `wifi status` and `net` on the USB console during the outage and again after the access point returns. Run a fresh SSH command on the reacquired address. The SSH listener can stay bound while the board has no IPv4 lease.

**Detection.** The firmware signals deauthentication, disassociation, or beacon loss (`reason_code == 0`) via `SM_DISCONNECT_IND` (`0x1805`), LMAC loss via `MM_CONNECTION_LOSS_IND` (`0x0043`), and continuous TX loss via `MM_PKTLOSS_IND` (`0x0060`). SunstoneOS adds two safeguards beyond the vendor handler. First, on clean `AIC8800_WIFI_LINK_DOWN`, `aic8800_data_observe()` discards unsent or unconfirmed frames (including EAPOL) so recovery can run, while unsupported roaming (`LINK_UNRESOLVED`) still faults. Second, when a stalled TX frame expires after the 100 ms probe while firmware answered `MM_GET_STA_INFO_REQ`, the transport raises recoverable `data_link_lost` while keeping the transport alive.

**Teardown and recovery (`recover_poll` in `apps/os/board-radio.c`).**

1. **Network teardown (`aic8800_netdev_link_down`, `net_link_down`).** Clears per-TID reorder buffers, stops DHCP without `DHCPRELEASE`, clears IPv4/gateway/DNS/ARP/reassembly/control queues, wakes open TCP and UDP sockets with `SUNSTONE_NET_LINK_LOST`, keeps TCP listeners bound (closing unaccepted peers), and publishes state on `net/wifi0`.
2. **Disconnect and key retirement.** Parks the network to `MANAGEMENT`. If the firmware link is still up (such as a stall or `MM_PKTLOSS_IND`), sends `SM_DISCONNECT_REQ` (reason 3) and waits for `LINK_DOWN`. Retires security (`a733_radio_retire_security()`, deleting group keys via `MM_KEY_DEL_REQ`, wiping pairwise/PMK/supplicant memory) and calls `a733_radio_finish_security()`.
3. **Backoff and rejoin.** The owner first tries the previous BSSID and channel. A refusal or failed handshake triggers a full scan after backoff. An expired connect command or an unresolved roam stops recovery and preserves the fault. On a successful rejoin the owner calls `a733_radio_resume_network()` to obtain a fresh DHCP lease.

### Retries

Absence of a configured network is a normal operating state. One state machine (`recover_poll`) retries every recoverable acquisition or link failure indefinitely in serving mode while retaining the module only on SDIO, firmware, or internal driver faults. Wait schedules match `wpa_supplicant 2.12`.

| Condition | Retry wait | Reference |
| --- | --- | --- |
| Lost link or subsequent scan misses | `102.4` ms (100 TU beacon interval), doubling up to `2^6 × 102.4` ms, capped at connect timeout | IEEE 802.11 beacon interval |
| No saved network heard during initial acquisition | `5` s constant | `scan_interval` (`wpa_supplicant.c:6650`) |
| Refused connection | `100` ms, `500` ms, `1` s for first three attempts (fourth counts as auth failure) | `wpas_connection_failed` (`wpa_supplicant.c:9157-9175`) |
| Failed handshake or drop during handshake | `10`, `20`, `30`, `60`, `90`, `120`, `300` s as count passes `1, 2, 3, 5, 10, 50` | `wpas_auth_failed` (`wpa_supplicant.c:9599-9611`) |

A completed handshake resets both failure counters. With no saved network under `/sunstone/wifi/`, the station sleeps with no timer until `wifi join` or `wifi scan` wakes it. Every timed wait registers a supervision certificate (`board_service_blocked_wait`) extending to wait end plus the 1 s reporting window so the watchdog supervisor accepts idle waits cleanly.

[Stage-by-stage measurements and run IDs](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/designs/radio-service-stages.md#L506-L1346)
