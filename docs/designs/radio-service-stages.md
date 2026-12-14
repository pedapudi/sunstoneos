# The radio service runs in stages and records the stage it reached

Status: **implemented**. The platform guard, power-on, enumeration, firmware
start, passive scan and normal shutdown have finite board qualification
([radio status](../status/radio.md), [records](../evidence/radio.jsonl)).
Association remains host-tested. Registered failure return covers partial
startup and scan-only shutdown; its physical qualification awaits reviewed USB
launch admission facts.

This document is for driver developers and the board coordinator. It states how
the shipped Wi-Fi service in the OS image behaves, from supply power-up to
association, an IPv4 lease and one name lookup, and what it reports to the host.

## The stages run in order and each one is reported

| Stage | Reached when | Facts recorded |
| --- | --- | --- |
| `rails-observed` | DCDC1, BLDO5, CLDO1 and, in the first-run guard, DCDC8 are read through the PMIC provider | Enable byte, selector and decoded voltage of each |
| `guard-passed` | The first-run guard (below) holds | `GPIO_POW_MOD_SEL`, `GPIO_POW_VAL`, `SGPIO_POW_MOD_SEL`, `SGPIO_POW_VAL` |
| `powered` | BLDO5 is on at 1.8 V, read back, and the 10 ms and PM1 steps of the [vendor sequence](radio-vendor-power-sequence.md) are done | Whether BLDO5 was powered on by this run |
| `enumerated` | CMD5, CMD3, CMD7 and the CCCR and tuple reads complete | OCR offered and selected, RCA, CCCR, SDIO and SD revisions, capabilities, function count, each function's manufacturer and device identity, bus width and card clock |
| `firmware` | The firmware is loaded and started | Firmware flags |
| `identified` | The chip and subrevision words are read | Both words |
| `scanned` | A scan completes | Every access point found: BSSID, channel, frequency and RSSI, one entry per BSSID (the latest sighting), the count dropped for lack of memory, and the scan counts below |
| `associated` | The four-way handshake reaches authorized and secured state | Stage, link status, supplicant and RSN states, EAPOL counts, selected frequency and timing; no credential bytes |

A failure keeps the stage reached and names the stage that did not complete. A
later stage implies every earlier one.

The firmware-only stage ends SDIO traffic when the module confirms startup. The
radio owner then holds the platform until the OS stops so the
Bluetooth UART client can continue. The finished SDIO upload contributes no
event deadline. The owner still proves the platform lease and waits for the
Bluetooth owner to close before shutting down the module.

The service keeps a report object (`include/a733_radio_result.h`). Its scan list
is allocated from memory, through an allocator the build supplies (the FreeRTOS
heap in the radio build), and grows with what the scan finds. The only counts
fixed in the record are protocol or topology counts: SDIO function numbers 0 to
7, and the four observed supplies. A report encodes to a variable-length record:
a 232-byte head that gives the total length and the access point count, then one
44-byte entry per access point, then the 16-byte scan counts when head flags
bit 10 is set, then the 48-byte association tail when bit 9 is set, then the
16-byte RSN summary when bit 11 is set, then the 16-byte fault site when bit 12
is set, then the transport trace when bit 13 is set (32 bytes from version 10, 28 before), then the 64-byte address section when bit 14 is set, then
the 36-byte data section when bit 15 is set. The head carries the record version (5 since the data section). The image exports the version it
writes as `os_radio_result_version`, and admission refuses an image whose
version the runner's `tools/radio_result.py` does not read, naming both
(`checks/radio-record-version.py`). The scan counts are:

- **Sightings:** scan results delivered to the owner as events.
- **Firmware count:** the count in the firmware's scan-end event
  (`result_cnt`, which the vendor header describes as the number of scan
  results available; the vendor driver does not read it).
- **Merges:** sightings of a BSSID already listed, which replace its entry.
- **Set aside:** scan result records that the dispatcher retired without an
  event, because they were for another interface, arrived after the scan-end
  event, or could not be used. A scan result is what a nearby station sent, so
  the Wi-Fi worker skips one it cannot use and counts it by reason: a message
  too short, a channel not configured, a malformed element, or another frame
  type (`enum aic8800_wifi_skip`). A skipped result never stops the worker.
  When the worker skipped any, head flags bit 20 (record version 8) adds its
  counts by reason and the last skipped result's reason, frequency, band and
  length, 24 bytes before the host timeout section; nothing identifying.

The listed count equals sightings minus merges minus dropped, and the decoder
refuses a record where it does not. The head's `aps_reported` is the larger of
the sightings and the firmware count; records from images before bit 10 carry
only that, which cannot separate repeated BSSIDs from results that never became
events. `tools/radio_result.py` reads the length from the
head (`record_length()` on the first 232 bytes tells a reader how much more to
fetch). `a733_radio_report_platform()` fills the platform's part from its own
state; the later stages add their facts through the setters in the same header.

## The first-run guard stops before any write unless the board matches

On a board whose supply route is unconfirmed, the platform is asked for the
guard (`a733_radio_platform_first_run_guard()`, before the first poll). After the
rails and pad power words are read, and before any PMIC write, it proceeds only
if all of these hold:

- BLDO5 is off, or on at 1.8 V (a reset left it on);
- PG does not read 3.3 V: `GPIO_POW_VAL` bits 13:12 are not `10`. A reading of `11` (1.8 V), `00` or `01` passes;
- CLDO1 is on at 1.8 V;
- DCDC1 is on at selector code 23.

The PG condition refuses 3.3 V because a different supply could conflict with
BLDO5 when it is enabled. The manual defines `00` and `01` as invalid; neither
proves that the pins are unpowered. Qualified observations report PG at 1.8 V
with BLDO5 both enabled and disabled, so this detector does not identify its
supply ([power design](radio-vendor-power-sequence.md)). The PG bits are recorded
either way.

Otherwise the platform keeps every observation, writes nothing and ends without
retaining anything; the code `0x400 | PG bits << 4 | unmet mask` (1 PG, 2 DCDC1,
4 BLDO5, 8 CLDO1) is the record's failure line. The record carries the observed values either way. DCDC8 is observed and recorded
but never required.

## The association stage joins the stored network and stops at the four-way handshake

`--radio-stage-limit 5` runs the full radio path through association (`BOARD_RADIO_STAGE_ASSOCIATE`). It needs
`--wifi NAME`; `board.py submit` refuses a run without a name, and refuses a name with no stored credential, before the
device is touched. The sequence after the passive 2.4 GHz scan is:

1. The owner picks the strongest scan result whose SSID equals the credential's and whose RSN element offers PSK and CCMP
   (and does not require protected management frames). None found ends the stage as a clean radio failure.
2. It waits for the CE reservoir (at least 128 bytes), which fills beside the radio from the first poll. The entropy is
   unqualified and bring-up only ([entropy](../entropy.md)); the profile declares this in `network_reserved[1]`.
3. It builds the target (BSSID, SSID, the scan channel's index) and the supplicant configuration (the PMK from
   `ss_wifi_credential()` at EL1, the AP's RSN element) and calls connect. The PMK copy in the board's configuration is
   zeroed once the supplicant has taken it; the supplicant struct is zeroed when the module is down.
4. Link `SECURITY_PENDING` starts the supplicant, which runs the four-way handshake. Supplicant `AUTHORIZED` with link
   `SECURED` ends the stage; the owner then shuts the module down as after a scan. No address is requested: DHCP is a later
   stage.

Time budget, against the 50 s startup deadline (firmware confirmed near 16.7 s of session time): scan 10 s, authentication
and association 8 s, the security stage 14 s, each supplicant command 6 s. A normal run should need about 3 s of scan, well
under 1 s to join, and tens of milliseconds per handshake message. Each bound also stops at the session deadline.

The command bound is the reference's: `RWNX_80211_CMD_TIMEOUT_MS` is 6000 ms for SDIO (`aic8800_fdrv/rwnx_cmds.h`),
multiplied by the command manager's queue size, which is 1 while one command is outstanding, as it always is here. The
bounds nest so that a full wait ends at the security worker's own deadline: the security stage holds a handshake of up to
8 s and then the pairwise key add's 6 s, and the runtime lease renews 7 s before its end, so no lease end falls inside a
command's wait. `checks/radio-stage-limit.py` checks these relations on the prepared profile, and the `key-bound` case of
`checks/aic8800-supplicant.py` accepts a confirmation 5.9 s after the write and stops at the deadline for one at 6.1 s.

Credential residue. The runner backs up image RAM before it delivers the credential, so the backups hold none. After the
return it reads only named blocks: the return report, the output record, the radio descriptor and the record it names, and
the device-range list; it then restores image RAM from the backup. Nothing the runner reads holds the SSID or key, and the
record carries neither. During the registered return, the owner erases its independent credential copies at EL1 on every
terminal path. Positive module shutdown also permits erasing the session's target, connect command, held records, queued
events, supplicant keys, key store and transport buffers. An uncertain stop retains those accepted-transfer and protocol
buffers unchanged; it cannot authorize their erasure. Each permitted erase uses stores the compiler cannot remove and
cleans the bytes to DRAM. `checks/board-radio.c` checks credential residue after completed cleanup and separately verifies
that a retained active transfer preserves its bytes and ownership while independent owner copies are erased.

The record carries a 48-byte association tail after the access point list (head
flags bit 9). It records the stage, link state, association status, supplicant
and RSN states, and counts of received and sent EAPOL frames. Messages 1 and 3
are received; messages 2 and 4 are sent. Flags identify unqualified entropy,
SSID match, PSK and CCMP support, target construction, entropy readiness,
credential presence and entropy failure. The tail also records the number of
matching scan results, selected frequency and RSSI, and connection and
authorization times. It holds no SSID, key or credential byte.

The survey records each access point's BSSID, frequency and RSSI. Association
and later network stages count each sighting in both `sightings` and
`aps_dropped` and publish an empty access point list. Candidate selection
uses the scan event directly. Neither type of record contains an SSID.
[Report writer](../../drivers/net/a733_radio_result.c),
[association check](../../checks/board-radio.c).

An association miss (a refused association, a timeout or a handshake that never
completes) retains the radio, which runs the failure shutdown in the vendor
order. When every step reads back, the platform is clean, and the radio quiesce
closes the station: it retires the association stage's CE, waits for the
credential wipe and completes the return, so the host reads the record with its
association tail. `checks/board-radio.c` checks that both timeouts end clean
with the tail written and no credential byte left, and
`checks/os-quiesce-radio.py` checks the close. When a step does not read back,
the fault stays and the return ends at the watchdog; the first failure record
then carries the tail's codes: bits 31:16 the association status code, bit 15
set, bits 14:12 the link, 11:8 the EAPOL frames sent and 7:4 those received
(each at most 15), and 3:0 the stage.

The RSN summary describes the RSN element of the scan result that the
association stage judged: the passing candidate, or while none passes, the
strongest result with the credential's SSID. It holds the group cipher, the
pairwise and key-management suites, the RSN capabilities (with the MFP capable
and required bits), the parser's result, and the first condition of the PSK
candidate test that failed: no element, an element longer than the
supplicant's copy, a malformed element, a group cipher other than CCMP, no CCMP
pairwise cipher, MFP required, no PSK key management, or a refusal with every
RSN condition met. It holds no address or SSID. `checks/board-radio.c` checks
each condition, and `checks/radio-rsn-summary.py` checks the classifier against
the pinned parser and the supplicant's cipher conditions
(`include/aic8800_supplicant_rsn.h`).

The fault site (`include/aic8800_fault_site.h`) is written when the radio
fails once the runtime runs, before the failure shutdown changes any state. Before
the security stage attaches, its confirmation field names the one the Wi-Fi
worker waits for, so a management command left unanswered is identified; the
transport trace after it names the last command written. It holds codes,
states and counts only:

- the source site (file code and line) and error of the transport's first
  fault, and the site of the supplicant's first stop;
- the data worker's state and error;
- the security worker's state when it first stopped, its operation, key slot
  and the confirmation it waited for, with the parameter length and status byte
  of the confirmation that matched before it was judged;
- the supplicant's state, queued actions, and whether the head action installs
  a key, is in flight, the port open is pending, the handshake completed or an
  EAPOL frame is deferred;
- the clock in milliseconds when the stage saw the failure.

A key add whose confirmation never came records the security worker stopped
while waiting, with no matched confirmation; a refused key add records the
confirmation's length and status. `checks/aic8800-supplicant.py` covers both
cases (`key-timeout` and `key-failure`), and `checks/radio-result-decode.py`
covers the decoding.

The transport trace (`struct aic8800_transport_trace`) records what the bus
did after the last command write, so an unanswered confirmation says whether
anything came back. The image writes it with the fault site, and also alone
when the security stage ends authorized, so a slow confirmation that still
arrived in time leaves its latency in the record. It holds:

- the command's message id, whether its CMD53 write was submitted and
  completed, and the flow-control value that admitted it;
- the time from that write to the transport's last clock read;
- since that write: receive records by transport type, receive reads,
  function 1 status reads, and the id of the last command response;
- whether the transport waits for the function interrupt, the last function 1
  status value and the transport's phase;
- the SD controller's SDIO interrupt latch and mask, read once at capture
  (`a733_radio_platform_sdio_irq_view`, a register read that changes nothing),
  whether the host saw the latch, and the radio's GIC interrupts and owner
  wakes since the write;
- the dispatcher's queued events and diagnostic records by kind, the held
  record's transport type, and the status of the last data confirmation;
- the request id of the slowest security command that was confirmed, and the
  time from its write to its confirmation in milliseconds;
- the `aic8800_dispatch.c` line of the dispatcher's first fault, and the Wi-Fi
  worker's state, phase and held station event as the last command response
  reached it, with whether it took that response (version 10).

The `window:events` variants of `checks/aic8800-supplicant.py` give three
distinct traces for a key add: `silent` (nothing came: no records, latch
clear), `unserviced` (the reply sits in the card behind a raised interrupt the
owner never serviced: no records, latch set) and `other` (another message came:
records counted, the last response id named). The `key-bound` case holds the
key add's confirmation for a given time: at 5900 ms it is accepted and the
authorized trace names it as the slowest, and at 6100 ms the stage stops with
reason deadline.

### Confirmations are read for the fields used

The reference's command manager (`rwnx_cmds.c`, lines 475 to 482, and
`aic_bsp_driver.c`, lines 161 to 168, for the firmware loader) copies a
confirmation's parameters for the length the firmware sends, up to 1024 bytes
(`IPC_E2A_MSG_SIZE_BASE` of 256 words, with `CONFIG_RWNX_TL4` off), and the
handlers read only their fields. The indication handlers in `rwnx_msg_rx.c`
read their fields the same way, with no length check. This driver does the
same: each message is refused only when it is shorter than the bytes read, and
a longer one is read for the same fields.

| Message | Reference struct | Fields read | Shortest accepted |
|---|---|---|---|
| MM_SET_RF_CALIB_CFM | 16 bytes | the four gain table addresses | 16 |
| MM_GET_MAC_ADDR_CFM | 6 bytes | `mac_addr` | 6 |
| MM_VERSION_CFM | 28 bytes, the last one padding | the version words, `features`, `max_sta_nb`, `max_vif_nb` | 27 |
| MM_ADD_IF_CFM | 2 bytes | `status`, `inst_nbr` | 2 |
| SCANU_START_CFM | 3 bytes | `vif_idx`, `status`, `result_cnt` | 3 |
| SM_CONNECT_CFM | 1 byte | `status` | 1 |
| SM_CONNECT_IND | 852 bytes | every field through `ac_param` | 852 |
| SM_DISCONNECT_IND | 6 bytes, the last one padding | `reason_code`, `vif_idx`, `ft_over_ds`, `reassoc` | 5 |
| MM_KEY_ADD_CFM | 4 bytes, the last two alignment | `status`, `hw_key_idx` | 2 |
| DBG_MEM_READ_CFM, DBG_MEM_WRITE_CFM | 8 bytes | `memaddr`, `memdata` | 8 |
| the firmware loader's other confirmations | 4 bytes | the 32-bit status | 4 |
| DBG_BINDING_CFM | 1 byte | the status | 1 |
| DBG_BINDING_IND | 16 bytes | `enc_data` | 16 |

Confirmations whose parameters are not read (MM_RESET_CFM, MM_START_CFM,
ME_CONFIG_CFM, ME_CHAN_CONFIG_CFM, SCANU_START_CFM_ADDTIONAL,
SM_DISCONNECT_CFM, MM_KEY_DEL_CFM and ME_SET_CONTROL_PORT_CFM) are accepted at
any length. The codec refuses a message longer than 1024 bytes, the reference's
bound. The security worker keeps the first 64 bytes of a confirmation for the
record, and the station event keeps the first 852 bytes of an indication. A
data confirmation (transport type 0x12, a 12-byte record) is not a message and
is not covered here.

`checks/aic8800-wifi.c` checks each management and key confirmation at its
shortest accepted length and one byte shorter, and two mutants that restore an
exact length (MM_KEY_ADD_CFM at 4 bytes, SM_CONNECT_IND at 852 bytes) must
fail it. `checks/aic8800-firmware.c` runs the firmware load with every
confirmation four bytes longer, and with the first one a byte short;
`checks/aic8800-runtime.c`, `checks/aic8800-sdio-codec.c` and
`checks/aic8800-dispatch.c` cover the binding messages, the memory
confirmations and the dispatcher's matching rules.

Three board runs reached the pairwise key add. In run 5 (entry
1794738427185556712-c450b701) no confirmation came within the 1 s bound the
image then had; that remains unexplained. In run 6 (entry
1794745255109339882-f869332f) the confirmation came at once as two bytes with
status 0, and the image refused it because it then required exactly 4 bytes.
In run 7 (entry 1794751437798567373-be2dcf1b), with the lengths above, the
stage ended authorized: connect 4.13 s after arming, both key adds and the port
open confirmed, the link secured 0.42 s after connect, the orderly shutdown
matched and the board returned 4.66 s after arming.

The trace counts milliseconds from the transport's clock read at the start of
each owner pass. A confirmation read in the same pass as its write completed
reads 0 ms, as every confirmation did in run 7, so the trace resolves no
latency below one pass and one millisecond. The 6000 ms command bound stays
until a run measures a latency it can be tightened against.

## The address stage leases an IPv4 address and resolves one name

Status: **board-tested**: the fourth run (entry 1796718877831321940-0dfae5ac) leased an address and resolved the name in one attempt.

`--radio-stage-limit 6` (`BOARD_RADIO_STAGE_ADDRESS`) runs the association stage and then this one. It needs `--wifi
NAME` as stage 5 does. The prepared profile sets the network's DHCP flag and the bounds below; the image refuses a stage-6
profile without them, and a profile that sets DHCP at any other stage. The sequence after authorization is:

1. Authorization ends association as in stage 5: the transport trace is captured and the PMK copy is erased. The address
   stage's bound starts.
2. The owner starts the station network over the AIC8800 data path. The current network task uses lwIP for DHCP,
   DNS and IP, and SunstoneOS TCP for connections. The FreeRTOS+TCP setup below describes the original address-stage
   implementation. [The network task](../network-task.md)
3. The owner's notification wakes the radio client task, which submits one `SUNSTONE_NET_RESOLVE` for `example.com`.
   The network service holds the request until a lease is published, then sends one A query to the first DNS server the
   lease names and waits for the response. The client zeroes any returned address before it stores the reply.
4. On the client's reply, if the lease is still held, the owner takes the network offline (`sunstone_net_offline`). The
   IP task runs the stack's network-down processing, which stops DHCP's timer and closes its socket, and then
   acknowledges. The owner returns the session from the network to the management layer
   (`a733_radio_session_park_network`), which discards any held data frames, and the stage ends at `scanned`. The module
   then shuts down as after association.

Every wait is a blocked task. The owner wakes on radio interrupts and on the client's notification. The IP task wakes on
its receive queue and the stack's timers. The client wakes on its reply notification.

The image sends no DHCPRELEASE. The pinned stack has no release message, and the image does not patch it. Stopping DHCP
and shutting down in order leaves the lease on the server until its lease time ends. No DHCP message carries a host
name: the stack's `ipconfigDHCP_REGISTER_HOSTNAME` stays disabled, and the record flags any sent message that holds
option 12.

The stage fails, and the failure shutdown runs, in three cases:

- **No lease:** the client's reply comes while no lease is held, as it does after no offer, or after a NAK with no
  later ACK.
- **Link lost:** the access point disconnects the station.
- **Bound passed:** the stage's bound ends first.

The network faults in each case, which also stops DHCP. Each path writes the address section.

The stack draws its DHCP transaction identifiers, its DNS query identifier and its socket port numbers on the IP task.
The CE entropy reader serves only the owner task, so the owner fills a 16-word single-producer ring from the CE
reservoir on every pass and the IP task takes words from it. The stack draws the first DHCP transaction identifier once
at its start, and DHCP never starts when that draw fails; the network therefore starts only with four words ready.
`checks/radio-network-dhcp-dns.py` measures four words drawn through a lease, its renewal, one socket and one lookup. A
draw that finds the ring empty sets the record's entropy-short flag. The ring is erased with the other secrets.

The IP task is an OS service created without an affinity, so it runs on the service core, CPU0, as the radio owner
does. The record's placement fields show the cores both ran on and how often the IP task woke.

### The address section holds counts, codes, flags and times only

Head flags bit 14 marks a 64-byte address section, the last section of the record (version 4). Its fields
(`include/aic8800_address_trace.h`) are:

- **Counts:** DHCP discovers, offers, requests, ACKs and NAKs, DNS queries and responses, and the frames ignored because
  their transaction identifier, query identifier or hardware address belongs to another station.
- **Times:** the first frame of each kind, in milliseconds since the network started.
- **Placement:** the IP task's wakes since the network started, and those that carried no event (the stack's timer
  waits ending, and the driver's two bare wake-ups at the stack's start and the offline marker); the cores the IP task
  woke on, and the cores the radio owner polled the network on, one bit per core.
- **Codes:** the lease time in seconds, the number of DNS servers the lease names, the DNS response code and answer
  count, and the resolve's reply code.
- **Flags:**
  - the lease was published;
  - the leased address is in an RFC 1918 private range;
  - the ACK named a router, and the first router is private-range;
  - the offer and the ACK name the same address, and the same server;
  - a sent DHCP message carried a host-name option;
  - the ACK carried a lease time;
  - a DNS response carried the query's identifier, and the resolve returned an address;
  - the IP task acknowledged the offline fence;
  - the stage's bound passed;
  - the ring was empty at a draw.

The section holds no address, MAC, host name or DNS name. The owner's frame observer keeps the transaction identifiers
and the offered address in memory to compare with later frames; they never reach the record. `tools/evidence.py`
refuses any record in `docs/evidence/radio.jsonl` that holds an IPv4 dotted quad or a 48-bit MAC in colon or hyphen form
(`checks/evidence-addresses.py`).

### The stage's bounds nest inside the startup deadline and the session

Ticks are milliseconds. The bounds start at three points:

- **Stage, 17 s from authorization.** It covers the wait for an idle transport and four ring words, the network's
  start, the resolve and the offline fence: the resolve's 16 s plus 1 s for the rest.
- **DHCP acquisition, 12 s from the network's start.** The stack sends its first discover at 250 ms
  (`dhcpINITIAL_TIMER_PERIOD`) and waits 5 s for an offer (`dhcpINITIAL_DHCP_TX_PERIOD`), then sends a second discover
  and waits 10 s; a request waits 5 s for its ACK. 12 s holds two discovers, or one discover and the request with its
  full wait.
- **Resolve, 16 s from the client's submit.** The resolve waits for the lease and then has at least 4 s for the query
  when the lease came within 12 s.

Each frame has 2 s to transmit and 3 s in the queue. The lease cap is 10 minutes, far beyond the stage. Every bound
also stops at the 50 s startup deadline (`bounded_deadline` in `apps/board/radio.c`).

The 50 s startup deadline and the 60 s session end below are the bounds of a board image's supervised session
(`apps/board/radio_profile.c`). In the OS image a session has no time bound: the firmware bootstrap keeps a 120 s bound
from the session start, and the startup, client and radio lifetime deadlines are the session's, which has none
(`apps/os/radio_profile.c`); the board runner's limit ends the run. Under the board image's bounds the radio client
application must finish by 55 s, the 60 s session end less a 5 s return reserve; the radio owner's deadline is 10 ms
before the session end.

- **Nominal.** On the board, firmware is confirmed about 2 s into the session and association authorizes about 4.5 s
  in. The lease should follow within 1 to 2 s and the DNS answer within tens of milliseconds; with the fence and the
  normal shutdown, the stage ends near 8 s.
- **Worst case.** With firmware confirmed at the 16.7 s the association budget allows, the association bounds (scan
  10 s, join 8 s, security 14 s) can carry authorization to 48.7 s, and
  the stage's 17 s then stops at the 50 s startup deadline. The failure shutdown starts there, the client must finish by
  55 s, and the return has the 5 s reserve before the 60 s session end.

`checks/radio-stage-limit.py` checks the relations between the acquisition, resolve, frame and lease bounds and the
association budget on the prepared profile. `checks/radio-network-dhcp-dns.py` runs the stack against a scripted
server for an offer and ACK, a NAK, and no reply, and `checks/board-radio.c` covers the fenced end, no lease and the
bound.

## The data stage fetches a known number of bytes from a public host over TCP

Status: **board-tested** once (entry 1796731300878617160-ef881447): connect 19 ms, first bytes 71 ms after the request,
the body in 8.32 s at 1.01 Mbit/s.

`--radio-stage-limit 7` (`BOARD_RADIO_STAGE_DATA`) runs the address stage with the same profile and bounds, but the
client resolves `speed.cloudflare.com` in place of `example.com`. When the resolve returns an address, the client runs
one HTTP exchange through the SDK socket API (`include/sunstone_net.h`):

1. `SUNSTONE_NET_OPEN_TCP`, then `SUNSTONE_NET_CONNECT` to the resolved address on port 80.
2. `SUNSTONE_NET_SEND` of `GET /__down?bytes=4194304 HTTP/1.1` with `Host: speed.cloudflare.com` and
   `Connection: close`, an 85-byte request. Cloudflare's speed-test endpoint returns exactly the requested number of
   bytes with a `Content-Length` header, over plain HTTP.
3. `SUNSTONE_NET_RECEIVE` of up to 1,472 bytes at a time until the header's blank line and then 4,194,304 body bytes
   have arrived. The first header line must be `HTTP/1.x 200`.
4. `SUNSTONE_NET_CLOSE`.

The client then erases the address and wakes the owner, which has waited for the exchange; the stage ends through the
offline fence as the address stage does. A refused status, a malformed first line, bytes beyond the body, a failed
reply or the client's bound closes the socket and ends the exchange; the stage still ends normally, with the failure in
the record. A resolve without an address skips the exchange.

The exchange measures what the stack and the radio deliver to an application. Each receive is one request and reply
through the network service.

The first board run had a four-segment receive window (5,840 bytes) and measured 1.01 Mbit/s. The window is now the
path's bandwidth-delay product, and the stack acknowledges every second segment ([radio-network.md](../history/radio-network-freertos-tcp.md)):

- **Link rate.** The radio claims the source's HT, VHT and HE capabilities ([radio-wifi.md](../radio-wifi.md)). On
  board 3-1 the access point sent HE MCS 11 at 20 MHz with a 0.8 µs guard interval, 143.4 Mbit/s. One 1,460-byte
  segment is a 1,554-byte MPDU with its LLC, QoS and CCMP headers; inside an A-MPDU, with its 4-byte delimiter and
  padding, it takes 87 µs at that rate. An A-MPDU also spends about 190 µs once: DIFS 28 µs, a mean backoff of 7.5
  slots (67.5 µs), the HE preamble, SIFS and the block acknowledgement. With 32 MPDUs an A-MPDU carries TCP payload
  at about 125 Mbit/s before the station's own ACKs. That exceeds the SD bus, 100 Mbit/s (four lines at 25 MHz),
  which therefore bounds the downlink. These overheads are estimates from the standard's timings; the A-MPDU length
  is the access point's choice and is not recorded.
- **Window.** The first window was 23.9 Mbit/s over the 19 ms round trip of the first run's connect, 40 segments. It is
  now sized for the 99th-percentile path rather than the one path measured: the slowest link's rate, the SD bus at
  100 Mbit/s (four lines at 25 MHz), times a 134 ms round trip, the 99th percentile of 9.03 billion RTTs measured from an
  ISP's core to the internet (Sundberg et al., ACM IMC 2024). That is 1,148 segments, 1,676,080 bytes, with window
  scaling ([radio-network.md](../history/radio-network-freertos-tcp.md)).
- **Body size.** 4 MiB takes about 1.4 s at 23.9 Mbit/s, so the sender's ramp to the full window, two or three round
  trips, is under 5% of the body time. At the first run's 1 Mbit/s it takes 34 s, inside the startup deadline.

Without HT, one segment per frame at 54 Mbit/s OFDM takes 488 µs with its ACK and the station's TCP ACK: 23.9 Mbit/s
of TCP payload, 22.5 at 48 Mbit/s, 19.2 at 36 and 14.9 at 24. The record holds the PHY rate of the last unicast data
frame, so a run's throughput can be compared with its own link.

### The data section holds counts, codes and times only

Head flags bit 15 marks a 36-byte data section after the address section (`struct a733_radio_data` in
`include/a733_radio_result.h`). It holds:

- **Step:** the last step begun (open, connect, send, receive, close, done).
- **Failure:** the first failing reply's result and its stack result.
- **Flags:** every body byte arrived and the socket closed; the first line was malformed; the status was not 200; more
  bytes came than the body's size; the client's bound passed; and, for the local peer (below), that the exchange ran
  with it, that the stack took an ask and that a datagram came back.
- **Counts:** the HTTP status, the header bytes through the blank line, the body bytes and the receives that carried
  bytes.
- **Times,** in microseconds on the client task: the connect from its submit to its reply (the TCP handshake, one round
  trip, the latency measure); the first response bytes after the request's send (one round trip and the server's
  time); and the body, from the first response bytes to the last body byte. The decoder reports the throughput as the
  body's bits over the body time.
- **Link:** the PHY rate of the last unicast data frame the radio received, in Mbit/s, from the receive vector in the
  record's header (flags bit 8; records without it hold a legacy rate in 0.5 Mbit/s units or a mark for an HT or
  later format), and the received frames the network adapter
  dropped because no network buffer or IP-task event was free. Both take the two bytes the first data section left as
  padding.

The section holds no address, port or name.

### The record splits the exchange's time on the radio owner

Record version 6 adds head flags bit 16: a 60-byte section after the data section (`struct a733_radio_timing`). It
splits the radio owner's time from the moment it sees the resolved address to the moment it sees the exchange end, so
that the throughput's limit can be named from the board rather than inferred. Times are in microseconds.

- **Copy:** the time inside the SD controller's FIFO loops, status samples included, and the words they moved. The
  decoder gives the cost per word in nanoseconds and in core 0 cycles at 1,794 MHz. The loop is timed once per poll,
  with one clock read at its start and one at its end. From the image's disassembly, those two reads cost about 500
  instructions a poll, about one word's cost. Each word costs about 460 instructions through the radio platform's
  register access, including five counter reads, each behind an ISB, and two DSB SY barriers. The timing therefore adds
  under 1% to a poll that moves a full FIFO, and the decoder's bytes per poll show the share for any run. With
  descriptor DMA ([SDIO](../sdio.md#cmd53-data-moves-by-descriptor-dma)) no word passes through the CPU: the part then
  times the cache clean before each transfer and the invalidate after each read, and the words are those the DMA moved.
- **Controller polls:** the polls that had data to move, and how each ended: at the per-poll word budget with data
  left, at an empty FIFO, or at the request's end. CMD53 reads and their blocks give the chip's aggregation.
- **Waits:** each time the owner blocks, the radio's interrupt handler stamps the first interrupt. The owner's wait
  splits at that stamp. The time before it counts as waiting on the card if an SD request was in flight, or on the chip
  (no frame and no credit yet) if none was. The time after it counts as waiting to be scheduled. A wait that another
  event ended (socket work from the client or the IP task, or a timer) counts whole as another wait.
- **Passes:** owner passes that stopped at the pass's time budget with work left.

The rest of the window is the owner running its other work, or preempted while runnable. Because these parts run in
series on one task, the decoder also reports, for each part, the throughput the body would reach if that part took no
time.

The first run with the split (entry 1796802360202934117-15d927b7, the 1,148-segment window, a full FIFO drain on
each poll) fetched the 4,194,304-byte body in 4,128 ms, 8.13 Mbit/s, at a recorded 54 Mbit/s legacy rate with no
dropped frames. Over the 4,237 ms window:

| Part | Time | Share | Body rate without it |
| --- | --- | --- | --- |
| FIFO copy | 1,659 ms | 39% | 13.4 Mbit/s |
| Idle, waiting for the radio | 1,209 ms | 29% | 11.4 Mbit/s |
| Owner's other work or preempted | 1,082 ms | 26% | 10.9 Mbit/s |
| Other waits | 281 ms | 7% | 8.7 Mbit/s |
| Card, waiting for the bus | 3 ms | 0.1% | 8.1 Mbit/s |
| Waiting to be scheduled after the interrupt | 2 ms | 0.1% | 8.1 Mbit/s |

The copy moved 1,585,792 words at 1,046 ns a word (1,876 cycles at 1,794 MHz), 3.8 MB/s, against the bus's 12.5 MB/s;
the bus itself is never waited on. The prediction of 0.3 to 0.6 us a word missed: the platform's per-word access path
costs about three times the instruction count it was predicted from. No part dominates; the copy is the largest.

The cost was the access path, not the FIFO: each word passed the platform's whole register admission, and the SD card
core, which admits once per burst, moves 21.9 MB/s through the same kind of FIFO. The board kernel moves all SMHC data
by descriptor DMA, and so does the radio now ([SDIO](../sdio.md#cmd53-data-moves-by-descriptor-dma)). With it (entry
1796805268294727684-663ac163) the same fetch took 3,952 ms, 8.49 Mbit/s, at the same 54 Mbit/s legacy rate with no
dropped frames. Over the 4,017 ms window:

| Part | Time | Share | Body rate without it |
| --- | --- | --- | --- |
| Idle, waiting for the radio | 2,105 ms | 52% | 17.8 Mbit/s |
| Owner's other work or preempted | 1,499 ms | 37% | 13.5 Mbit/s |
| Other waits | 213 ms | 5% | 9.0 Mbit/s |
| Card, waiting for the bus | 160 ms | 4% | 8.8 Mbit/s |
| Waiting to be scheduled after the interrupt | 32 ms | 0.8% | 8.6 Mbit/s |
| Cache maintenance (was the FIFO copy) | 8 ms | 0.2% | 8.5 Mbit/s |

The copy part fell from 1,659 ms to 8 ms (4.8 ns a word), inside the prediction of under 50 ms. The throughput
prediction of 11 to 24 Mbit/s missed. The time the copy freed went to waiting for the radio's next frame, up from
1,209 ms to 2,105 ms, and to the owner's other work, up from 1,082 ms to 1,499 ms over 14,929 wakes (4,693 of them on
the interrupt). The card part is now visible because the owner waits for the DMA instead of copying behind the bus. The
owner drains the chip sooner, so there are more reads (3,022 against 1,884) carrying fewer blocks (3.98 against 5.77).
The host path no longer bounds the body: the radio sits idle half of the window, so frames arrive no faster than
8.5 Mbit/s from the link or the internet path. A peer on the local network separates the two.

### A measurement peer on the local network separates the link from the internet path

A public host's path adds its own round trip and loss, so the data stage first asks the local network for a
measurement peer (`tools/lan_peer.py`, run on a host on the same network). The client opens a UDP socket and sends
`sunstone-lan-peer?` to port 41730 of the broadcast address, waiting 500 ms for the answer `sunstone-lan-peer!`, up to
four times. The ask and the answer each end with the run's session epoch (8 bytes, little-endian), which the runner
draws at launch and writes to the queue entry's `run/bundle/prepared.json` before the board starts. The peer is started
for one queue entry (`--entry`) and answers only an ask naming that entry's epoch, and the client takes only an answer
naming its own. Two boards run at once, and a peer waits through other workers' runs before its own: without the
epoch, two runs on port 3-1 (entries 20fd1a28 and 19a06a2d) found another worker's peer and stalled. Some access points do not pass broadcasts between stations, so a build may name the peer's address
(`SUNSTONE_LAN_PEER` in `cmake/sunstone-os-core.cmake`) and every second ask then goes to it. Such an image holds a
local address and is not kept. With no answer the HTTP exchange runs as before. With an answer the client connects to
the peer's port 41730 and runs four phases, which the peer times on its own clock:

1. **Idle.** The client waits for the peer's `G` while the peer measures the idle round trip for 3 s.
2. **Upload.** The client sends 4 MiB as fast as the stack takes it.
3. **Download.** The peer sends zero bytes for 6 s and then one nonzero byte; the client answers `D` after that byte.
   A fixed 4 MiB lasted 0.2 to 1.4 s, inside the peer's slow start, so its rate followed the first loss: 19.6 and
   154.6 Mbit/s with one transport (runs a3eb31cb and 57d2c5db). Six seconds leave at least 5 s of steady state after
   the first. The record's data section and time split cover this phase, so they compare with the HTTP exchange's.
4. **Frames.** The stream has 150 slots at 30 a second. Each frame is 100,000 bytes, which is 24 Mbit/s, a compressed
   camera stream. When the stack has taken the previous frame, the client sends the newest frame whose slot has come.
   A frame whose slot passed while another was sending is skipped, as a robot drops a stale image. Each frame begins
   with a 16-byte header: `SSFR`, its slot, the microseconds from the stream's origin to its first send, and the frames
   skipped so far.

The peer pings the board and its own default gateway every 10 ms throughout, so the board's round trip can be read
beside the host's own leg to the access point. A frame's latency runs from its slot to its last byte at the peer. The
peer relates the two clocks by the smallest difference between a frame's first bytes arriving and the board's first
send of it, so latencies read short by the network's shortest one-way delay. The data section's flags record that the
peer answered (bit 5), that the stack took an ask (bit 6) and that a datagram came back (bit 7). The peer's output holds
no address.

The first run with a peer (entry 1796809291228646088-d33c4df8, rx rate 54 Mbit/s legacy, no dropped frames) measured:

| Measure | Peer's clock | Bound and limit |
| --- | --- | --- |
| Upload | 1.65 Mbit/s | 2 segments per round trip: 2,920 B over the 13.5 ms p50 round trip is 1.73 Mbit/s |
| Download | 12.7 Mbit/s (board: 12.9) | 23.9 Mbit/s air; the owner's work binds (below) |
| Round trip, idle | p50 13.1 ms, p99 57 ms | The host's own leg to its gateway: p50 10.2 ms, p99 55 ms |
| Round trip, upload | p50 13.5 ms, p99 214 ms | Host leg p50 9.9 ms, p99 94 ms |
| Round trip, download | p50 107 ms, p99 191 ms | Host leg p50 11.3 ms: the queue is on the board's side |

The host is on Wi-Fi with power save, so most of the idle round trip is its own leg; the medians differ by
about 3 ms. The frame stream ran, but the peer then waited for a close that never came: closing a connected socket
discards it without a FIN, so the stream's end showed only as silence and the peer kept no frames. The peer now ends
the stream after 2 s of silence.

- **Upload.** The send stream is four segments and the stack's send window is half of it
  (`ipconfigTCP_TX_BUFFER_LENGTH`, `FreeRTOS_Sockets.c`), so the upload is two segments per round trip and falls as the
  round trip grows. The prediction of 2.5 to 7 Mbit/s assumed a round trip of 3.3 to 9 ms. The measured round trip was
  13.5 ms, and the two-segment rate over it matches within 5%. The earlier run of this image's predecessor (entry
  1796809103107680923-6537b8bb) failed its first upload send: the network service took the stack's `-ENOSPC` for a
  full send stream as a failure ([radio-network.md](../history/radio-network-freertos-tcp.md)).
- **Download.** Over a 2,621 ms window the owner's other work took 1,590 ms (61%), idle 632 ms (24%), other waits
  224 ms (9%), card 139 ms (5%), scheduling 28 ms and cache maintenance 9 ms. Without the owner's other work the body
  would take 1,031 ms, 32.5 Mbit/s, above the air's 23.9. Idle fell from 52% on the internet path (run 663ac163) to 24%.
  The owner's other work, about 1.5 s per 4 MiB in all three runs, is per frame: about 15,700 wakes, 4,236 of them on
  the interrupt, about 100 us each.
- **Round trip under download.** The 1.67 MB receive window lets the sender fill the access point's queue for the
  board; the round trip rises by about 95 ms while the host's own leg does not.

With the HT, VHT and HE capabilities (entry 1796810345882506817-37d58d46, strictly increasing CCMP replay check,
no dropped frames) the access point sent HE MCS 11 at 20 MHz, 143 Mbit/s:

| Measure | Peer's clock | Bound and limit |
| --- | --- | --- |
| Upload | 1.11 Mbit/s, 30.3 s | 2 segments per round trip: 2,920 B over the 21.3 ms p50 round trip is 1.10 Mbit/s |
| Download | 12.4 Mbit/s | The owner idle 55% of its 2,721 ms window |
| Round trip, idle | p50 11.5 ms, p99 65 ms | Host leg p50 8.7 ms, p99 66 ms |
| Round trip, upload | p50 21.3 ms, p99 153 ms | Host leg p50 11.9 ms, p99 137 ms |
| Round trip, download | p50 73 ms, p99 238 ms; 43 of 271 lost | Host leg p50 11.1 ms, none lost |
| Frames | 3 of 150, 1.3 s late | The upload used the stage's time |

- **Upload.** The two-segment send window still binds, at the longer round trip under upload. The upload took 30.3 s,
  so the client's bound passed during the frame stream and the data section reports a timeout. The connect took
  3.07 s: one SYN or its answer was lost and TCP's first retransmission timer is 3 s.
- **Download.** The owner was idle for most of the window and the peer lost 16% of its pings to the board while
  losing none to its gateway. Under block acknowledgement the access point retransmits a lost MPDU after later
  MPDUs of its TID, and this image's strictly increasing replay check discarded each retransmission
  ([radio-data.md](../radio-data.md) describes the window that accepts them).

### The exchange is bounded by the traffic's end

The data stage's bound is the traffic's end (`traffic_bound` in `apps/board/radio.c`) rather than the address
stage's 17 s. In the board application, which stops the module itself before its session ends, that is the 50 s
startup deadline. In the OS image the OS stops the radio when the session stops, so the traffic runs while the session
serves, up to the radio's lifetime bound, which follows the session's end; no OS session has one since 2026-12-13,
so the traffic runs until the host's `reboot usb` or another stop. The startup deadline bounds bring-up only; as the traffic bound it ended the exchange of station run
`1797209369332460136-9bd97cba` 48 s into a 600 s returning session. The runtime lease (20 s, renewed 7 s before its
end) renews inside the bound. The client gives every request the time left until 2 s before it, and the close 1 s.
The owner's offline fence then has the last 1 s. A request still waiting when its time ends returns a timeout and the
client closes the socket.

- **Nominal.** The address stage's answer comes 5 to 8.5 s after arming. A 40 ms round trip gives the handshake
  and the first bytes within 0.2 s, and the body in about 7 s, so the stage ends by about 16 s.
- **Worst case.** A slow path stops the exchange 2 s before the startup deadline; the record then has the bytes
  received and the time bound passed.

`checks/board-radio.c` covers a complete exchange, a refused status, excess bytes, a receive timeout, the client's
bound and a resolve without an address, and it checks that neither the record nor the board object keeps the
resolved address. A build in which the owner fences before the exchange ends, or one that accepts excess bytes, fails it.

### A bus read at the end of two runs timed out

Runs 1796836330763059058-d06ba8c5 and 1796841129007405709-4b3f1db3 completed every exchange phase and then failed
on the radio's SD controller: a 1,024-byte and a 512-byte read reached their deadline in the platform's clock check
(`host_time`). The last command was the control-port request and its confirmation had been read; the six runs
around them with the same last command returned normally. The return followed the failure by 89 ms, so the failure
started the return rather than the return causing it. The request deadline is the transport's 100 ms command timeout,
cut to the runtime lease; the return and lifetime bounds were more than 10 s away. The recorded RINT showed command
done and the receive request without data-over, but the record took it from the last poll, and the status and FIFO
level from before the command.

The clock check runs before the controller's registers are read, so a read that finished while the controller went
unpolled for longer than its timeout also reports a timeout. Head flags bit 21 now adds the first such request
(`struct a733_radio_host_timeout`, 80 bytes, the last section): when it was accepted, its deadline, when the check
found it passed, when the controller driver last polled before that, the stop state, the transport's lease, and RINT,
STATUS, IDST, the interrupt mask, both transferred byte counts and the IDMAC's current descriptor read at that
moment. Data-over in the live RINT with a long unpolled time means the read finished and the owner came late; no
data-over with bytes short of the request means the card or the IDMAC stopped.

Run 1796843029872964901-a983ea13 failed the same way with the section in place. The read was accepted 100 ms before
the check, its own timeout; the lease ended 13.4 s later and no stop had been requested. The controller had finished
it: the live RINT had data-over, IDST the IDMAC's receive interrupt, and both byte counts were 512. The controller
driver had last read the clock 15 us before, so the owner was running, but nothing polled the transport. The data
stage's end takes the network offline and waits for the IP task's fence, and the offline adapter polled nothing, so
a request in flight at that moment waited out its deadline whenever the fence took longer than 100 ms. The offline
adapter now polls the dispatcher until the transport's request and its own frame finish
([radio-network.md](../history/radio-network-freertos-tcp.md)). Neither deadline nesting nor the card was the cause.

## The serve stage keeps the network up for the OS services' sockets

The board has run the serve stage with the SSH shell and SFTP. [SSH evidence](../evidence/ssh.jsonl)

`--radio-stage-limit 8` (`BOARD_RADIO_STAGE_SERVE`) runs the address stage with the same profile and bounds. Once its
resolve has replied, the network stays up for the OS services until one
fence interval (1 second) before the startup deadline. A bench SSH run
extends only this serve interval using the application's finish deadline
and reserves three seconds for radio cleanup. The address stage keeps
its original bound if the resolve has yet to reply.

The radio owner handles the SSH listener, accepted sockets, entropy and
DNS-SD registration on its network task. After the serve interval or a stop
request, the owner withdraws the DNS-SD records and drains the control
frames before parking the network. The module then shuts down in order.
[SSH design](ssh.md#2-layers-and-placement)

## Entropy and credentials gate association only

Enumeration, firmware loading and the scan need neither entropy qualification
nor a WPA2 profile. Association needs keys, so entropy qualification and the
credential (`ss_wifi_credential()` in `include/sunstone_wifi_credential.h`)
gate that stage and the address stage after it. A measurement session with no credential stops after the scan and
returns normally; its result is the record up to `scanned`. A serving station (stage limit 8) with no credential and no
network file on the card idles without scanning until `wifi join` adds one ([Retries](#retries)).

## Registered return and admission limits

The returning supervisor requests the radio owner before thermal and PMIC stop.
The owner closes admission, drains the accepted SDIO transfer and advances
partial startup or scan shutdown through the native stop sequence. It uses the
same absolute deadline as every other owner; existing shorter operation bounds
still apply. Shared lock waiters and pin callbacks reject access after that
deadline. No further firmware or protocol setup begins during return.

When Bluetooth shares the module, its protocol owner retains access until it
publishes release. The module owner then asserts and verifies PM2 using explicit
version 4 authority and reports peer stop, after which Bluetooth closes UART.
Without that authority, Bluetooth retains FAULT. Returning headset admission
remains excluded pending physical reset-route and accessory qualification
([Bluetooth return](bluetooth-return.md)).

A scan-only or association return reports DONE after DOWN readbacks, transport
and PMIC retirement, and credential cleanup. The crypto engine is not the
radio's: its owner retires it in its own quiesce step (`os_ce_retire_step` in
`apps/os/ce.c`), after wiping the reservoir: a TRNG
task still in flight is polled to completion and its block zeroed, the
controller must be idle, and `a733_ce_clock_retire` takes the CE down by the
reverse of its bring-up (bus gate, MBUS gate, clock gate, module gate, both
resets, then the clock source, each read back under the register lock). The
clock token is then released, and the descriptor page is returned from the
device, zeroed, cleaned and freed to the ledger. A CE that cannot be proved down
keeps the CE's FAULT value `0x905` with the unmet step in bits 31:16 (1 clock, 2
deadline, 3 engine fault or failed task, 4 not idle, 5 clock refused after a
write, 6 token, 7 page, 8 INTID 200). Full-station and entropy-only sessions retain FAULT
value `0x905`: the full station's own entropy source and the entropy stage have
no retirement path.

A registered owner fault records its diagnostic and permits independent
cleanup to continue, but prevents per-core terminal release
([owner audit](failure-return-audit.md)).

The address and data stages keep a progress trail as they go
(`board_radio_trail` in `apps/board/radio.h`). The client writes the local
exchange's step and the bytes the stack has taken in that step's phase at the
end of each of its passes. At the end of each poll the owner writes the
adapter's transmit depth, the class of that poll's session result (BUSY when a
shared lock or clock is held elsewhere), the chip's free transmit buffers at
the last reading a data frame took, the data frames the poll put on the bus and
the received frames it handled, and whether the stage's bound had passed. If
the owner stops while transmitting, the last two counts and the reading say
whether it was waiting on zero credits and whether receiving had stopped. Since
run 3d0af815 the owner's part also carries the receive path's state: whether a
data frame is held for buffers, the chip's receive status at the transport's
last read of it, the controller's card-interrupt bit in its raw status and in
its mask, whether the host driver holds an unacknowledged card interrupt, and
whether the transport waits for one. A receive status above 0 with no card
interrupt latched, enabled or pending names a lost interrupt; the bit layout is
at `board_radio_trail`, and runs before it used the earlier layout. Two failure records carry the trail,
because a watchdog reset loses the DRAM record and only the first failure
words survive it:

- A stage that fails after the address stage started notes the trail as its
  failure value in place of the association tail. The trail keeps bit 15 clear;
  the tail sets it.
- An owner that no longer runs cannot report its own failure. When the
  return's 3 s bound passes with the radio's quiesce still pending, the
  supervisor's `os_quiesce_expire` records the trail as radio quiesce code
  `0x90b`. After an application failure this note takes the one replacement
  of the first failure words, before the return's own `0x742`.

The trail fits one word for the records a watchdog reset leaves. Every return
that reached the network, normal or not, also carries the owner's flow section
in the DRAM record (`struct a733_radio_flow`, record version 7, decoded as
`flow` by `tools/radio_result.py`). It holds the transport's flow-control
counts: readings taken for data frames, holds at the reserve and at the frame
cap, frames dropped late, and the last, lowest and largest readings. It holds
the chip's buffers in use at the last reading and the most, the cap and the
longest hold. Before the frame cap, the same bytes held an air-time estimate's
rate, held air and cap, but no board record decoded them. It holds the adapter's queue depth, refusals and room wakes. It holds
the owner's passes: those with frames sent or received, the last pass's and the
most per pass. Finally it holds the owner's longest wait and what that wait
held, the longest stall with frames queued and none sent (with the reading,
hold reason and depth then), and the longest gap between received frames. A
missed prediction needs these as much as a fault does.

The address stage's bound is checked before the session poll. A poll returns
BUSY while another owner holds a shared lock or clock; checked only after it,
a BUSY that lasted would hold the stage past its bound, the application past
its finish, and the return past its own bound. Run
1796811228629943034-327b74a0 ended that way: its upload stopped answering
pings about 20 s in, the application failed at its 55 s finish (`0x757`), and
the return failed at its bound (`0x742`) with no radio record. Whether BUSY or
a stopped owner caused that run's stall is not recorded.

Run 1796813834774569666-7b0c5d88 (send window, adapter backpressure and cached
credits, before the fix below) stalled the same way 1.2 s into its upload,
after the peer had 2,118,460 bytes at 14.7 Mbit/s; the board answered 74 of
6,138 pings in the upload. This time `0x90b` carried the trail `0x8fc97f23`:
step 8 (the upload), 252 units of 16 KiB taken from the client, adapter depth 9
(eight queued and one with the transport, so the queue was full), at least
16,256 bytes unacknowledged, last poll advanced or waited, and 35 s, then
counted to the startup bound rather than the stage's. That layout has since
changed (`apps/board/radio.h`). The owner had stopped
publishing in the data path. The record does not say what stopped it. One
defect is found by reading: the IP task can be waiting on the full queue when
the adapter fails, and the owner then sent nothing and dropped nothing, so the
IP task waited out the queue's 3 s bound, as long as the failure shutdown's
own bound. The owner now drops a failed or paused adapter's queued frames at
once. Whether that was this run's whole cause is not known; if the shutdown
now completes, the next such fault returns with the radio's own record.

Run 1796814819499218551-92c1c521 (with that fix and the per-poll trail)
finished the 4 MiB upload in 1.73 s, 19.4 Mbit/s, but the board's round trip
under it was p50 280 ms, p99 540 ms, against 11.8 ms idle: the IP task blocks
in output while received frames, pings among them, wait in its event queue
behind acknowledgements that each release up to eight more segments. The
owner then stopped at the start of the download (step 9), answering none of
6,006 pings, and the return again ended with `0x757` and `0x90b`. The trail
`0x90040400` shows the owner's last poll: the queue held only the frame with
the transport, the last credit reading was 2 (the reserve, so no data frame
could go), and the poll sent and received nothing. That pass was a normal one.
A poll that fails does not write the trail, so whether a fault followed is not
recorded. The failing poll now writes it once, with its session result's
class.

Run 1796817592998032460-2ce0ccea took the transmit path as the vendor driver
does: every data frame reads the free-buffer count immediately before its
transfer; a frame late for buffers is dropped alone; output never blocks and
TCP data waits in its stream; ARP, ICMP and bare acknowledgements go in a lane
ahead of data; and the chip holds at most 10 ms of air at the received rate.
The board returned normally with no fault and two frames dropped. The upload
took 1.45 s, 23.1 Mbit/s, and the pings answered during it had p50 6.6 ms.
But the board answered none of 300 pings while idle, the upload began about
30 s after the peer asked for it, and 69 % of pings in that phase and 95 %
during the download went unanswered. The download stopped at 4,023,760 of
4,194,304 bytes at the board's timeout. The network worked in bursts with long
silences in both directions. The record does not show which wait held the
owner; a normal return writes no trail.

Run 1796819223912111456-3d0af815 counted only the host's own frames as air held
in the chip. The board answered all 301 idle pings, p50 6.2 ms against the
gateway's 3.3 ms. The upload then reached the peer at 224,840 bytes in 2.36 s
and stopped; the board answered 126 of 6,258 pings after that. The return
ended as before with `0x757` and `0x90b`, and the watchdog reset lost the DRAM
record with its flow section. The trail `0x8d040400` shows the upload step
with 3.3 MiB taken by the stack, one frame queued, a last reading of 2 (the
reserve) and a pass that sent and received nothing, before the stage's bound.
Each data frame read the count immediately before its transfer, so a count
kept across transfers did not cause this stall: the chip held all but two of
its buffers while the host received nothing from it.

Run 1796820209985768390-779dabbd tested whether a lost SDIO card interrupt
left receive unserviced. The run before it, fbf945ea, failed at controller
preparation because the trail read controller registers outside a step; that
was fixed before this run. The upload reached the peer at 232,140 bytes in
2.38 s (0.78 Mbit/s) and stopped, and the board answered 123 of 6,262 pings
during it. The return again ended with `0x757` and `0x90b` at the watchdog.
The trail `0x8d024282` shows the upload step with 3.25 MiB taken by the stack,
one frame queued and held, and a last reading of 2. At the hold's last status
read the chip offered nothing to receive (status 0). No card interrupt was
latched or pending, the interrupt was enabled in the mask, and the transport
was waiting for it. The host was servicing receive, so a lost interrupt is
refuted. A frame dropped at its deadline did not fail the transport, which
suggests that some frame arrived during each hold; without the record this is
unconfirmed. Both of the last two uploads ran near the 1 Mbit/s floor of the
air estimate's rate, which suggests that the received rate stayed unknown.

Run 1796821371343677307-c0eb811d replaced the air cap with the frame cap of
16 buffers in use and added the stall probe, which then ran only for a frame
held at the reserve. The upload reached the peer at 26,280 bytes, 18 full
frames, in 0.24 s, and stopped; the board answered 2 of 6,047 pings during it.
The return again ended with `0x757` and `0x90b` at the watchdog. The trail
`0x8c9f4282` shows one frame held at the cap with 31 or more buffers free, so
the chip held at least 16 frames, plus a receive status of 0 and no card
interrupt latched or pending. Nothing was sent or received. The chip stopped
sending with frames in hand and buffers free, which rules out buffer
exhaustion. With frames sent back to back it stopped after 18 frames, where
one at a time it had lasted about 160. The probe never ran, because the frame
waited at the cap rather than at the reserve. The probe and the expiry failure
now apply to a frame held at either limit.

Run 1796822215115540056-be2bdf89 took the capacity from the chip's count at
runtime start, so the buffers in use could not come from a count kept on the
host. It stopped the same way: 27,740 bytes, 19 frames, in 0.24 s; 2 of 6,048
pings answered; the same trail `0x8c9f4282`, with the frame held at the cap and
31 or more buffers free; and the watchdog return. The chip's own count held 16
or more buffers in use while the peer received nothing more, so the chip kept
frames it did not send. Neither the probe nor the expiry failure ran in the
tens of seconds before the return. Both then required a hold with nothing
received, which suggests that frames still arrived while transmission had
stopped; the trail's last pass shows none, so this is unconfirmed. The probe
now runs after 100 ms of any hold.

Run 1796824527325119873-c9c1de17 adopted the vendor's power control and
management sequence (docs/radio-transport.md, docs/radio-wifi.md). It returned
normally with a clean failure before the scan. The session failed with the Wi-Fi
worker's time error: a management command went unconfirmed within its 500 ms
bound. The firmware had started; the record does not say which command
went unanswered. The candidates are the messages new to this image: stack
start, firmware version, channel access and coexistence. The power-control
writes are also suspect: 4 to register 2 before binding, where the vendor writes
it after, and the sleep after 30 ms idle.

Run 1796825284539023371-5a4fa768 moved the runtime's power sequence after
binding, as the vendor orders it, and recorded the fault site for management
failures. Stack start, the firmware version and the power table were confirmed;
calibration (`0x0069`) then went unanswered for 499 ms, with no receive record and
no interrupt, and the worker's 500 ms bound failed the session. Calibration had
answered within that bound when it came first. The vendor waits 6 s for every
confirmation (`RWNX_80211_CMD_TIMEOUT_MS`), so the Wi-Fi command bound is now
6 s.

Run 1796825581888299315-badaea9e was meant to test that bound, but it ran with
500 ms. The runner builds the radio profile with its own copy of
`tools/radio_scan_prepare.py`, not the session template's, so a bound set
there reaches the board only once the producer lands. Calibration again went
unanswered for 499 ms, the same as in 5a4fa768.

Run 1796825964185523485-a8ad3ec5 had the 6 s bound in the driver. Management
start-up completed, so calibration answered within 6 s. The station
associated, took an address and answered 301 idle pings with none lost (p50
6.1 ms, p99 17.0 ms). The upload then stopped exactly as in be2bdf89: 27,740
bytes in 0.23 s, and 2 of 6,048 pings answered under it. The board did not
return; the application failed at its deadline (`0x757`) and the watchdog reset
it, so no record holds calibration's reply time. The vendor's sequence and
configuration therefore do not explain the stall.

The uploads with HE association completed through run 2ce0ccea (37d58d46 at
1.11 Mbit/s, 92c1c521 at 19.4, 2ce0ccea at 23.1, link HE MCS 11) and have
stalled since 3d0af815, whose image changed only the data flow control. Run
1796826843744139435-b28da977 uploaded twice in one image, first with the flow
control as at 2ce0ccea (a frame goes while the chip's free count is above 2),
then with the current one, reading MM_GET_STA_INFO after each. The first
upload stalled: 223,380 bytes in 2.35 s (0.76 Mbit/s), with 123 of 6,256
pings answered, as in 3d0af815 (224,840 bytes, 0.76 Mbit/s). It never
finished, so no statistics were read, and the board did not return
(`0x757`, then the return's bound `0x736`). The flow control is therefore not
the separating parameter. Every stalled upload ran at 0.76 to 0.96 Mbit/s
before stopping, close to the 1 Mbit/s DSSS rate, and the completed ones ran at
19 to 23 Mbit/s. That points to the chip's own transmit rate, which no record
has yet shown.

Run 1796827326823268947-75451661 read MM_GET_STA_INFO every 250 ms from the
upload's start. It returned normally with its record, the first stalled run to
do so. The peer received no upload bytes, and the board answered none of
6,006 pings during the upload and received no frame for 39 s. All 158 answers,
the last ones well into the stall, gave the same transmit rate: HE SU MCS 11
at 20 MHz, with zero failed transmissions. The owner put 313 data frames on the
bus. Every flow-control reading was 127 free, so no frame was held. The rate did
not collapse: the firmware reports that it sends at its top rate without
failures, yet nothing arrives and nothing comes back. The stall check (no data
frame to the chip for 1.5 s with frames queued) did not fire, because TCP
queued nothing once its window was full. Unlike b28da977 (223,380 bytes), this
upload delivered nothing, so sampling from its first frame may itself have
contributed.

Run 1796827706692588533-22efd11d read the statistics once a second. It also
counted received records that the host refused, by the check that refused
them, and logged unclaimed indications. It returned with its record. The
upload again delivered nothing: the peer received no byte from the board and
its receive timed out after 63 s, with no reset. The firmware again reported
HE MCS 11 with no failed transmissions. The pairwise cipher is CCMP-128. The
firmware encrypts and numbers our frames, since the host sends Ethernet frames
with a descriptor, as the vendor's driver does after MM_KEY_ADD. Of 18
unclaimed records, none was a disconnection, MIC failure or port change. The
last were MM_CHANNEL_SURVEY_IND (`0x004f`), a scan result and
MM_CHANNEL_SWITCH_IND (`0x0044`), and the link stayed secured and
authorized. The chip did deliver frames during the silence, and the host
refused them: 3,368 at the port check and 100 at the receive descriptor. The
port check refuses a data frame when the port is closed, when the frame is
unencrypted on a secured link, or when its EtherType is below 1536. The board's
receive silence is therefore the host's own refusal, not the access point's.

The code shows which condition fired: the port was closed, and the
statistics request closed it. While MM_GET_STA_INFO_REQ was in flight the
Wi-Fi worker was not ready. The security worker took that for a lost link and
cleared its authorization, which only a port command sets again. Sampling began
with the upload, so the port closed for the rest of the association, and the
network adapter stopped sending too. That is why 75451661 and 22efd11d
delivered nothing. The vendor host (`rwnx_rx.c`) checks no packet number, port
or encryption, because the firmware enforces all three. The host now keeps
authorization through a liveness request and checks only what the vendor host
checks (docs/radio-data.md).

Run 1796828520397763460-f3522ea6 tested that. The upload stopped as in
3d0af815: 229,220 bytes in 2.40 s (0.76 Mbit/s), with 126 of 6,265 pings
answered. The application failed at its deadline (`0x757`), the return's bound
(`0x736`) followed, and the watchdog reset lost the record. The stall check
did not fire, so no frame waited 1.5 s in the queue. Our refusals were
therefore a second fault, caused by the diagnostic, and the earlier stall
remains: the upload stops at about 225 KB.

The stalled uploads stopped after 153 to 159 full segments, which suggested a
pool running out. The stack's pool holds 1,160 network buffers, and neither the
adapter's output nor its receive path keeps one: output copies the frame and
releases the buffer when the stack lets it go, and a received frame's buffer
goes to the IP task or is released. In the host model (radio-network, case
`upload-buffers`), an upload of 2,000 segments, each acknowledged, ended with
all 1,160 buffers free; the lowest count was 1,159.

Run 1796829724595025984-49022362 sampled the free buffers every 250 ms from
the first upload. It was meant to fail the board at site `0x90c` once no frame
had gone on the bus for 1.5 s, with the samples in the breadcrumbs. The upload
stopped at 223,380 bytes in 2.30 s, the same count as b28da977, and the board
answered 124 of 6,257 pings. The stall failure did not fire: the
application failed at its deadline (`0x757`), and the return's bound (`0x736`)
and the watchdog followed, so no sample survived. In 22efd11d, where the
port was closed, the owner sampled throughout the silence. Here either the
owner stopped running its periodic work, or frames kept reaching the bus at
intervals under 1.5 s.

The owner had stopped. A held frame re-reads the chip's buffer count one bus
frame time later, 123 us. That deadline could pass after the owner's event
check and before the OS supervision certificate, which refuses any deadline
that is no longer in the future. The owner's wait then failed, and the owner
task parked with no record, because a failed wait records nothing unless a
return is in progress. The owner now reads a refused certificate whose deadline
has passed as work that is ready, and a failed owner or client wait now fails
the board with the radio trail at site `0x909` or `0x90a`. The other OS
services certify their session bound rather than a short timer, so they are
not exposed to this race. The planner check reproduces the race and fails on
the old rule.

Run 1796830833871058519-c7f6c80d tested that change; the image was built from
the tree committed as b2ff6a171. The board ran every phase and returned
normally at 52 s with no failure breadcrumb. Both 4 MiB uploads completed: with
the reference flow control in 4.88 s (6.87 Mbit/s), with the current flow
control in 20.3 s (1.65 Mbit/s). The 4 MiB download took 2.20 s (15.2 Mbit/s).
During the uploads the firmware reported HE-SU MCS 11 at 20 MHz with no failed
transmissions, so the earlier drain near 1 Mbit/s was the stalled owner, not
the transmit rate. Board round trips had p50 6.5 ms idle, 584 ms during the
reference upload and 23.8 ms during the current one. This host's own round
trip to its gateway had p50 3.30 ms idle and 2.90 ms during the upload, so
the host's link was not the limit. The image-stream phase delivered 11 of 150
frames, with p50 latency 2.38 s and 1.76 Mbit/s delivered; that phase is the
next problem. The runner marked the run a failure only because its decoder
predates the 128-byte station section; this branch's decoder reads the record.

### The phase section splits each exchange phase on the radio owner

Record head flags bit 19 adds a 256-byte phase section (`struct a733_radio_phases`). For each of the four exchange
phases (reference upload, current upload, download, image stream) it holds the window, the owner's time split into
running, waiting with nothing queued, waiting with a frame held for the chip's buffers, and waiting on an SD request,
the frames sent and received, the flow-control holds, and the owner's passes, session polls and the time those polls
spent proving the platform live and serving the network.

Run 1796831613529111052-84898fc4 was the first with the section. The owner ran 70% of the reference upload
(7.13 Mbit/s) and 86% of the current upload (10.85 Mbit/s), and the SD bus took 3 to 4%. Run
1796831938405569233-68db7a18 counted session polls: 43 per frame sent in the current upload, 22.8 us each. Run
1796832119124360781-4ca6244c split each poll: 13.9 us proving the platform live (the clock, rail, PMIC, pin and lock
leases and two clock reads) and 9.0 us serving the network.

A lease ends only at the session's deadline, which renewal moves 5 to 7 s ahead and proves again, or by a provider
failure that its owner also reports. The session now lets a passing proof stand for the radio owner's 500 us pass
budget, and always proves a renewal the platform has not yet accepted. Run 1796832356920987675-5b2cac21 (commit
6c7055ab4) measured it:

| Phase | Rate | Session poll | Owner running | Held for buffers | Nothing queued |
| --- | --- | --- | --- | --- | --- |
| Reference upload | 6.86 Mbit/s | 10.7 us | 47% (was 70%) | 25% | 22% |
| Current upload | 10.91 Mbit/s | 10.9 us | 59% (was 86%) | 29% | 4% |
| Download | 16.4 Mbit/s | 11.9 us | 23% | 5% | 56% |
| Image stream | 10.56 Mbit/s delivered | 10.7 us | 61% | 30% | 1% |

The proof fell from 13.9 us to 0.6 us a poll, and the owner's running time with it, but neither upload got faster.
The owner's CPU time was not the uploads' limit. The chip's buffers were: in the current upload a frame was held at
the 16-frame cap 12,779 times for 3,343 frames sent, and in the reference upload, which has no cap, the chip's 127
buffers filled to 125 in use. The firmware reported HE-SU MCS 11 at 20 MHz with no failed transmissions, so the chip
frees about 1,000 buffers a second while transmitting at a rate that could carry several times that. The vendor driver
sends up to 64 frames in one CMD53 behind one buffer-count reading; this transport sends one frame per transfer, padded
to 2,048 bytes. The image stream delivered 66 of 150 frames with p50 latency 1.14 s, at the same rate as the current
upload, so it meets the same limit. This host's gateway round trip had p50 3.3 to 3.6 ms idle and 2.8 to 3.8 ms under
load in all four runs, so the host's link was not the limit.

The transport now packs the frames queued meanwhile into one CMD53, as the vendor does
([radio data](../radio-data.md)), and the phase section counts the transfers. Run
1796833567444044720-02de1723 (commit 33ad8acff) measured it:

| Phase | Rate | Was (5b2cac21) | Frames per transfer | Held for buffers |
| --- | --- | --- | --- | --- |
| Reference upload | 10.19 Mbit/s | 6.86 Mbit/s | 1.83 | 18% |
| Current upload | 12.98 Mbit/s | 10.91 Mbit/s | 6.02 | 29% |
| Download | 12.44 Mbit/s | 16.4 Mbit/s | 3.18 | 13% |
| Image stream | 16.48 Mbit/s delivered, 103 of 150 frames, p50 0.84 s | 10.56 Mbit/s, 66 frames, p50 1.14 s | 6.07 | 28% |

The prediction that both uploads would pass 20 Mbit/s missed. Transfers fell to a sixth, but the chip freed buffers at
1,220 frames a second in the current upload and 1,530 in the stream, against about 1,000 with one frame per transfer.
The per-transfer cost is a small part of the chip's release; most of it is per frame. The current upload still held at
the 16-frame cap 3.7 times per frame sent. The download held its acknowledgements at the cap 4,933 times: the cap
counts the chip's buffers in use, and received frames the host has not yet read take buffers too.

The board associated on 2.4 GHz, and the firmware reported HE-SU MCS 11 at 20 MHz throughout. The firmware's
stack-start confirmation offers 5 GHz, and the capabilities sent (ME_CONFIG) offer 40 MHz on 2.4 GHz and 80 MHz on
5 GHz. No scan result with the credential's SSID was on 5 GHz, and no 5 GHz access point at all appeared in the last
five runs' scans, against 8 to 20 on 2.4 GHz. The scan covers 5 GHz channels 36 to 48 only
(`tools/radio_scan_prepare.py`). This host's own link, on 6 GHz at 160 MHz, had gateway round trips with p50 3.9 ms
idle and 2.9 to 9.9 ms during the phases.

Frames packed ahead of the data (TCP acknowledgements, ping replies) now go whatever the cap's count, within the
reserve. Run 1796834026039407994-1d37bc76 (commit 8a10e9d52) measured it with the runner's channel plan, which still
scans 5 GHz channels 36 to 48 only: the full plan in this tree reaches the board once the runner's copy of
`tools/radio_scan_prepare.py` has it. The download's cap holds fell from 4,933 to none, but the download stayed at
12.13 Mbit/s, and the owner waited with nothing queued for 76% of it, so the cap was not its limit. What changed from
the earlier downloads at 15 to 18 Mbit/s is the acknowledgements sent: 1,631 against 839 and 896 in runs 4ca6244c and
5b2cac21, where the adapter's full queue refused 851 and 762 of them. Every frame the board sends costs the medium about
0.7 ms (the chip freed 1,220 to 1,530 frames a second in the uploads), so twice the acknowledgements take time from
the access point's frames. Uploads ran at 10.60 and 13.14 Mbit/s and the stream delivered 92 of 150 frames (p50
1.05 s). The board joined a 2.4 GHz access point; the choice by expected rate assumed 20 MHz, and the firmware reported
HE-SU MCS 11 at 20 MHz. No 5 GHz access point appeared in the scan.

The runs below used instrumentation that is not part of the shipped image: the rate control's A-MPDU counts after
each station probe, a trace of the chip's credit readings, a trace of every SD request, and per-stage counts of lost
received frames with the received TCP sequence's holes. It is kept on branch work/wifi-instrument-1209 (commit
3264388cd), whose tools/radio_result.py decodes these runs' records. The peer's TCP state sampling in
tools/lan_peer.py ships.

With the full 5 GHz plan, run 1796835195851471554-b6e488cf (commit 6776efea0) joined the network on 5 GHz at 80 MHz.
The firmware reported HE-SU MCS 10 and 11, about 540 to 600 Mbit/s on air, with no failed transmissions. The firmware
starts transmit block-ack sessions itself: the vendor's full-MAC driver sends no block-ack request, and the only host
inputs are ME_CONFIG's HT capabilities and a QoS TID, both as the vendor sends them. The rate control's statistics
(ME_RC_STATS_REQ, read after each station probe) show aggregation working. The upload with the current flow control
sent 10.3 MPDUs per A-MPDU and the stream 10.2. The reference upload, one frame per transfer, sent 1.1. So air time no
longer limits the board: ten 1,500-byte MPDUs at this rate take about 0.3 ms. The chip still freed about 1,400 frames a
second, about 11 ms for each 16 frames the cap allows. Uploads ran at 11.86 and 15.77 Mbit/s, the download at 10.11
Mbit/s with the owner idle 76% of it, and the stream delivered 92 of 150 frames (p50 1.08 s).

Run 1796835829254657653-fae6a0fc traced the chip's credit readings over the upload with the current flow control and
sampled the peer's TCP state. Over 2.95 s the board read the count 14,486 times, about every 200 us while a frame
waited. The count rose in 148 bursts. A burst freed a median of 15 frames, nearly all the frames the cap lets the chip
hold. Bursts came a median of 15.8 ms apart (10th percentile 5.9 ms, 90th 39.6 ms, longest 53 ms), with no
alignment to the 102.4 ms beacon interval. The board found 207 of the 253 rises by polling, with no record received
and no card interrupt since the reading before. So neither the read cadence nor a periodic timer sets the cycle: the
firmware frees a batch of frames at once, after a delay that varies. Power save plays no part either: ME_CONFIG sends
ps_on and dpsm 0 and the board sends no ME_SET_PS_MODE_REQ, so the station stays awake, where the vendor turns power
save on. The rate control counted 2.0 MPDUs per A-MPDU in this upload, against 10.3 in run b6e488cf.

In the download the peer was busy sending the whole time and never limited by the board's advertised window (1.68 MB)
or by its own send buffer. It retransmitted 130 of 2,957 segments. Its congestion window had a median of 40 segments
(15 to 96) and its round trip a median of 43 ms, against 7 ms idle. Forty segments per 43 ms is 10.8 Mbit/s, the
download's 10.97 Mbit/s. The board's radio path dropped no received frame; the adapter's queue refused 75 of the
board's frames, all acknowledgements. Uploads ran at 12.12 and 12.09 Mbit/s.

Across the completed runs, the frames crossing the bus in both directions stayed near 1,500 to 1,800 a second once
transfers carried several frames. That held on 2.4 GHz at 20 MHz and on 5 GHz at 80 MHz, at A-MPDU lengths of 1.1 and
10, with and without the frame cap, uploading and downloading. Run 1796836330763059058-d06ba8c5 traced every SD
request. In the first 1.68 s of the upload with the current flow control, the bus was busy 43% of the time. Data
writes took 14%: 249 writes carried 2.56 MB at about 10.9 MB/s, near the four-line bus's 12.5 MB/s at 25 MHz. Credit
and status reads (CMD52, about 29 us each) took 29%: 16,034 of them, 64 for each data write, because a held frame
re-reads the count until the chip frees buffers. The owner's own work between requests took most of the rest; waits
of 0.5 ms or more were 7%. In the download, the bus was busy 13% of 5.76 s, reads at the same 10.9 MB/s. The owner
waited 2.86 s for the card's interrupt with nothing to read, and the chip went 30 ms without traffic 42 times, so the
host let it sleep. The bus does not set the limit; the chip is slow to free transmit buffers and to deliver received
frames.

The same run counted received frames by stage: the data worker, the network buffers and the IP task's queue dropped
none in the download. Of 2,961 TCP data segments the adapter saw, 128 started below the highest sequence end already
received and 13 left a hole. So about 13 segments were lost before the board and the other retransmissions were
spurious: the peer resent data that had arrived, as its round trip rose with the board's late acknowledgements. This
run's download ran at 5.78 Mbit/s and its uploads at 10.60 and 12.80 Mbit/s.

The 42 sleeps in that download are the host's SDIO power control, which the vendor's driver runs the same way
(aicwf_sdio.c with CONFIG_SDIO_PWRCTRL, on by default): 30 ms after the last bus transfer with nothing queued
(SDIOWIFI_PWR_CTRL_INTERVAL), the host writes 0x02 to function 1 register 2 to let the chip's host interface sleep,
and before the next transfer it writes 0x11 and reads the register until bit 0 clears. The vendor restarts the timer
on every transfer, as this driver does, and its D80 patch table and system configuration set no low-power option over
SDIO (aic_bsp_8800d80.c; the clock-gating write is commented out, and ME_SET_LP_LEVEL_REQ is sent only with
CONFIG_AICWF_LATENCY_MODE, off by default). Station power save is off (ME_CONFIG ps_on 0, no ME_SET_PS_MODE_REQ). In
the trace, every sleep came exactly 30 ms after the board's last transfer, an acknowledgement, and the chip raised its
interrupt for the next received frames a median 10.3 ms later; the owner read them within about 30 us, before waking
the chip. So the sleeps follow gaps in the sender's data, 40 to 57 ms after the board's acknowledgement, rather than
cause them. The round trip under load matches a queue at the download's bottleneck: the peer's median window of 40
segments, about 58 KB, takes 43 ms at 10.8 Mbit/s.

After the exchange, while the security worker closed the port, a 1,024-byte CMD53 read made no progress and the
transport faulted with a host error at its deadline. The record's controller state for that read: the command's
response seen, 0 bytes transferred, the FIFO empty (level 0, not full), raw interrupt status 0x40000024 with no error
bit, controller status 0x0001a106. The controller itself reported no data timeout or CRC error. This is the first such
fault in these runs.

Run 1796837294894022464-c3e3f97a (commit a4d923efd, decoded by that commit's tools/radio_result.py) told the firmware that
Bluetooth was off: MM_SET_COEX_REQ with bt_on 0, where the vendor sends 1 and no Bluetooth host attaches. If the
firmware gave Wi-Fi only a time slot in each coexistence cycle, the chip's buffer releases would come 1 to 2 ms apart
and the uploads would rise several-fold. They did not. Grouping the credit count's rises that come within 1 ms of each
other, the first 1.65 s of the upload with the current flow control had 100 releases of a median 11 frames, a median
7.3 ms apart (10th percentile 1.2 ms, 90th 40.4 ms). The same grouping of run d06ba8c5's trace gives 114 releases of
11 frames, 9.3 ms apart (1.3 and 33.4 ms). Uploads ran at 12.27 and 9.15 Mbit/s, the download at 6.55 Mbit/s with 54
retransmissions, and the stream delivered 81 frames (p50 1.29 s), all within the spread of the earlier runs.

The same run recorded the rate control's per-rate attempts and successes (struct rc_rate_stats in
ME_RC_STATS_CFM) at each station probe. Attempts nearly equal successes: 152 and 152 in the upload with the current
flow control, 212 and 200 in the download, 204 and 195 in the stream. The answers' rates at HE-SU MCS 10 and 11, 80
MHz, show 35 of 35, 8 of 8, 38 of 38, 26 of 26 and 67 of 76. So transmissions are not retried out of sight either.
Neither coexistence time-slicing nor retries sets the chip's pace. The link ran at HE-SU MCS 9 to 11 at 80 MHz with no
failed transmission, and the SD read fault at close did not recur.

Run 1796837596694082664-8c8618f9 (commit 1c0fa4137 on work/wifi-instrument-1209) sent ME_CONFIG ps_on 1, as the vendor
does whenever the firmware offers power save (it did), with bt_on back at 1 and no ME_SET_PS_MODE_REQ, so the station
stayed awake. If ps_on let the firmware's power-save handling pace the chip, releases would come well under 7 ms apart
and the download's round trip would fall. Releases came a median 10.2 ms apart, of a median 11 frames (10th percentile
1.3 ms, 90th 34.2 ms). In the download the peer's round trip had a median of 38 ms and its window 35 segments; the
owner's waits of more than 1 ms that ended with the card's interrupt had a median of 8.0 ms, against 9.7 ms in run
c3e3f97a. Uploads ran at 10.49 and 9.78 Mbit/s, the download at 10.13 Mbit/s, and the stream delivered 81 frames. All
are within the earlier runs' spread, so ps_on does not set the pace either. Every host field and step now matches the
vendor's.

The releases are bimodal. Grouped as above, runs d06ba8c5 to 66daf614 show gaps of 1 to 12 ms (median 4 to 5 ms)
broken, after a median of one or two such gaps, by freezes of 12 to 59 ms (median 22 to 33 ms). The freezes hold 74
to 83% of the upload's traced time.

Run 1796840373795764359-925278d1 (commit 5323b62bd on work/wifi-instrument-1209) set MM_SET_STACK_START_REQ's
fwtrace_redir, so the firmware sends its trace text to the host as SDIO_TYPE_CFG_PRINT (0x13) records; type 0x12 is the
transmit confirmation. The bus trace kept each record at its arrival, on the credit readings' clock. The firmware
printed one line per phase, "set mu edca", and nothing at the freezes. Its HE TB rate statistics stayed empty, so the
station sent no trigger-based frames. DBG_GET_SYS_STAT_REQ, sent after each statistics probe, was answered with CPU
sleep, doze and total times all 0: this firmware keeps no system statistics. Uploads ran at 9.34 and 13.26 Mbit/s, the
download at 10.56 Mbit/s.

Run 1796840516938996712-66daf614 (commit 6497bd047) sent every channel's flags 0 in ME_CHAN_CONFIG and the
operating channel's flags 0 in SM_CONNECT, as the vendor does with CONFIG_RADAR_OR_IR_DETECT off, and kept NO_IR in the
scan request. Releases came a median 5.1 ms apart between freezes of a median 30.0 ms (longest 57.1 ms), which held 76%
of the time. Uploads ran at 10.06 and 12.58 Mbit/s, the download at 6.69 Mbit/s, all within the earlier spread. So the
NO_IR flag does not cause the freezes.

The firmware's one trace line names a mechanism. In 802.11ax, a station that has switched to the access point's MU
EDCA parameters uses them until its MU EDCA timer, counted in units of 8 TU (8.192 ms), runs out. The firmware image
names the steps (txl_he_mu_edca_start, txl_he_edca_queue_halted). The vendor's host driver sends no MU EDCA message
(MM_SET_MU_EDCA_REQ is defined in lmac_msg.h and never sent), so the firmware applies the access point's parameters
itself. The freezes of runs d06ba8c5 to 66daf614 (215 of 12 ms or longer) do not cluster at multiples of 8.192 ms. The
station sent no trigger-based frames, and no statistic counts received trigger frames.

Run 1796840730000803579-704352fb (commit 0489a9613 on work/wifi-instrument-1209) sent ME_CONFIG he_supp 0, so the
station joined with VHT at 80 MHz (VHT MCS 9, no failed transmissions). The record kept the access point's MU EDCA
Parameter Set element from its scan result: best effort AIFSN 3, ECWmin 4, ECWmax 10, timer 6 x 8 TU (49.2 ms);
background AIFSN 7, timer 8.2 ms; video AIFSN 2, timer 8.2 ms; voice AIFSN 2, timer 41.0 ms. The firmware printed nothing during the traced
upload and download, and one 32-byte line, not kept, in the reference upload. The upload with the current flow control ran at 59.15 Mbit/s, against 9.8 to 13.3
in the HE runs. The download ran at 40.17 Mbit/s, with the peer's round trip at a median of 17 ms and 3
retransmissions. The stream delivered all 150 frames, p50 20 ms. The reference upload, one frame per transfer, ran at
16.12 Mbit/s. So the HE association's MU EDCA handling causes the freezes. The vendor's HE capabilities are the ones
this driver sends: aic8800-wifi compares the ME_CONFIG bytes with the vendor's compiled structure. The vendor's driver
would therefore meet the same freezes with this access point.

Three runs then tested two fixes that keep HE, all from work/wifi-instrument-1209:

- Run 1796841129007405709-4b3f1db3 (commit add948588) sent MM_SET_MU_EDCA_REQ (0x6b) before the first upload. Its words
  came from SM_CONNECT_IND's ac_param, which this firmware reports as all zero, so it asked for AIFSN 0 on every AC. The
  freezes and throughput stayed as in the other HE runs (upload 12.68 Mbit/s). In this run the access point's MU EDCA
  timers had become 255 x 8 TU (2.09 s) on every AC, with its QoS Info count moved from 11 to 12. At close, the SD read
  fault of run d06ba8c5 recurred: the transport stopped with a host error and an SD timeout.
- Run 1796841368366079578-acc58508 (commit 159df3561) built the words from the access point's WMM Parameter element:
  AIFSN, ECWmin and ECWmax in MM_SET_EDCA_REQ's layout, with the MU EDCA timer in bits 19:12. The upload then sent
  nothing until the board's stall watch failed it (site 0x90c) and the watchdog reset the board. The firmware acts on
  the request, and the guessed layout of its word is wrong.
- Run 1796841482360939690-83e636e3 (commit 8829b607f) sent ME_CONFIG he_ul_on 1 and no MU EDCA request. The firmware
  accepted it, but the rate control counted no HE TB attempts, the firmware printed "set mu edca" 5 times, and the
  freezes stayed (median 29.1 ms, 76% of the traced upload). Uploads ran at 9.30 and 13.75 Mbit/s, the download at
  9.49 Mbit/s. The board's ping round trip during the upload with the current flow control was p50 51 ms, p99 137 ms,
  max 157 ms, against 26, 132 and 132 ms in the VHT run.

Run 1796841722083009554-71e861da (commit b92140f03 on work/wifi-throughput-1209, no instrumentation) ran the shipped
image, which associates with VHT by default (docs/radio-wifi.md). The station joined with VHT MCS 9 at 80 MHz with no
failed transmissions, and the run returned without a fault. The upload with the current flow control ran at 74.43
Mbit/s and the reference upload at 16.67 Mbit/s. The download ran at 56.18 Mbit/s. The stream delivered all 150 frames,
p50 14.6 ms, p99 28.7 ms, max 31.0 ms. The board's ping round trip had a median of 15.3 ms during the upload and 15.9 ms
during the download, with a p99 of 128.7 and 28.8 ms.

Two runs from work/wifi-vendor-bus-1209 then tested the vendor's flow control on a held frame: the vendor back-off
(200 us, 2 ms, then 10 ms between readings) and the receive status read only on the card's interrupt
([radio-data.md](../radio-data.md)). In run 1796843029872964901-a983ea13 a frame held right after a received record
waited for an interrupt the controller does not latch again, for up to 116 ms. The upload with the current flow
control ran at 26.37 Mbit/s and the download at 22.39 Mbit/s; 143 of 150 stream frames arrived, p99 575 ms. Run
1796844115141530184-d9d584c3 (commit cd02cce15) read the status after a record and returned without a fault. Its
longest hold was 18 ms, against 29 ms in run 71e861da. The upload with the current flow control ran at 46.45 Mbit/s and
the download at 33.09 Mbit/s, against 74.43 and 56.18. The stream delivered all 150 frames, p50 14.6 ms, p99 49.5 ms.
The board's ping round trip had a median of 27.3 ms during that upload and 21.6 ms during the download, with a p99 of
128.9 and 44.4 ms. That upload held frames at the frame cap 1,120 times for 168 ms of its 862 ms, where run 71e861da
held once. The vendor has no frame cap: its back-off waits for a chip out of buffers. A frame held at the cap waits for
the air to send a few frames, about 0.2 ms each at that rate, and the back-off's 2 ms and 10 ms steps outlast that.

Run 1796844354699636340-7df5e6bb (commit bf1b5c3e2) kept the back-off for the reserve and re-read a frame-cap hold one
bus frame time later. It returned without a fault. The upload with the current flow control ran at 73.06 Mbit/s with
the SD request share at 0.508, as in run 71e861da, and the download at 49.73 Mbit/s. The board's ping round trip had a
median of 13.0 ms during that upload and 13.0 ms during the download, with a p99 of 123.7 and 30.2 ms. The stream
delivered 120 of 150 frames, p99 1,812 ms: the chip sent and delivered nothing for about 1 s with 85 buffers in use.
The stall probe read an empty receive status and an unchanged count, so no received record waited for the host and the
frames waited in the chip.

The MU EDCA word's layout was then derived from the firmware's MM_SET_MU_EDCA_REQ handler and the code that applies the
access point's element; both treat it the same way. The word is an MU AC Parameter Record's three bytes, little-endian:
AIFSN in bits 3:0, ECWmin in 11:8, ECWmax in 15:12 and the timer in 23:16. Bits 7:4 and 31:24 are ignored. The handler
keeps the regular EDCA word's TXOP limit and prints "set mu edca". The firmware sends itself the same message, built
from the element, whenever the element's parameter-set count changes.

Run 1796841849435194884-2338a580 (commit 6cacddc12 on work/wifi-instrument-1209) associated with HE and sent the
request with each AC's regular WMM AIFSN and ECW and the access point's timer. It sent the request again after each
firmware reapplication: 4 requests, all confirmed, and 8 "set mu edca" lines. The access point's MU EDCA records
equalled its WMM ones (best effort AIFSN 3, ECWmin 4, ECWmax 10), with timers of 255 x 8 TU. The freezes stayed: a
median of 29.0 ms, 76% of the traced upload. Uploads ran at 11.35 and 13.39 Mbit/s, the download at 9.50 Mbit/s. So
the freezes do not come from the MU EDCA parameter values.

The firmware image was then read for what its MU EDCA code does (docs/radio-firmware.md). The handler that prints "set
mu edca" only stores the parameters. They reach the hardware when an access category's MU EDCA timer starts, and the
timer starts in two places, both at the end of a trigger-based frame that carried that category's data. The code that
answers a Basic Trigger frame takes that data from a queue without reading he_ul_on. That reading predicted that the
station was answering triggers with data. Two runs from work/wifi-fw-muedca-instr-1209, HE on and no MU EDCA request,
tested it by reading firmware memory with DBG_MEM_READ_REQ after each one-second statistics probe.

- Run 1796843365666464058-cb42422e (commit 0a9c85d50) read the last trigger frame's record, the trigger-based flags and
  the four MU EDCA timer callbacks. All were zero in all 18 probes, and the word at 0x0013badc read as the image's. The
  station answered no trigger with data and was never in MU EDCA mode. Freezes of 12 ms or more had a median of 28.0 ms
  and held 78% of the traced upload. Uploads ran at 8.99 and 10.63 Mbit/s, the download at 9.70 Mbit/s.
- Run 1796843576390470815-7346280a (commit b4d46b4d5) patched the firmware so that every Basic Trigger is answered with a
  QoS Null frame, and also read the word that the trigger handler fills from every trigger frame it is given. The site
  read as the patched word in all 17 probes, so the patch was in place. The handler's word and the other readings were
  zero: no trigger frame reached the handler. Freezes had a median of 25.6 ms and held 83% of the traced upload. Uploads
  ran at 11.01 and 11.82 Mbit/s, the download at 10.28 Mbit/s, the stream 82 of 150 frames.

So neither MU EDCA mode nor triggered uplink causes the freezes, and the patch is not applied. The cause is an effect of
the HE association that these runs do not identify. In both runs the firmware's rate control gave its HE rates at 80
MHz success probabilities from 57 to 100%, at a received signal of about -30 dBm.

The firmware in those runs was Orange Pi's, with a Wi-Fi image built on 2024-07-03. The loader then pinned
linux-firmware's AIC8800D80 files, with a Wi-Fi image built on 2025-12-12 (docs/radio-firmware.md), and two runs
repeated the exchange with them. In both, the loader verified and uploaded the files, the firmware started, and the
station associated and completed all four phases.

- Run 1796845627513486451-0aecdc88 (commit ef5914354 on work/wifi-fw-newer-1209, no instrumentation) associated with
  VHT MCS 9 at 80 MHz with no failed transmissions, and the run returned without a fault. The upload with the current
  flow control ran at 72.02 Mbit/s and the reference upload at 16.30 Mbit/s, against 74.43 and 16.67 Mbit/s in run
  71e861da. The download ran at 44.27 Mbit/s, against 56.18 Mbit/s in run 71e861da and 40.17 Mbit/s in run 704352fb.
  The board's ping round trip during the upload had a median of 20.5 ms and a p99 of 125.4 ms, against 15.3 and 128.7
  ms. The stream delivered all 150 frames, p50 18.9 ms and p99 350.8 ms, against 14.6 and 28.7 ms. During the stream
  this host's own round trip to the access point had a p99 of 141.5 ms, against 18.9 ms in run 71e861da, so the
  stream's p99 does not compare the two firmware builds.
- Run 1796845682147315169-fbb0a555 (commit 7f38aa0e3 on work/wifi-fw-newer-instr-1209: the instrumented HE image of
  commit 6497bd047 with the new loader) associated with HE-SU MCS 11 at 80 MHz. The upload with the current flow
  control ran at 61.85 Mbit/s and the reference upload at 16.04 Mbit/s; the download ran at 21.58 Mbit/s; the stream
  delivered all 150 frames, p50 32.7 ms and p99 675.5 ms, with this host's own round trip at a p99 of 209.8 ms. In the
  traced upload the chip freed buffers a median of 3.2 ms apart. Twelve gaps were 12 ms or longer, with a median of
  17.1 ms and a longest of 26.5 ms, and they held 40% of the trace. With the earlier firmware such gaps had medians of
  25.6 to 28.0 ms, ran up to 65 ms and held 78 to 83%.

So the newer firmware removes most of the HE stall: the HE upload rose from 9 to 12 Mbit/s to 62 Mbit/s and the
download from about 10 to 22 Mbit/s. HE still trails VHT on the same access point and channel (72 and 44 Mbit/s), and
gaps of 12 to 26 ms remain, so the station keeps associating with VHT by default.

The statements above that the station stayed awake with ps_on 1 are wrong. The firmware's ME_CONFIG handler sends
MM_SET_PS_MODE_REQ itself when ps_on is 1, and that request's confirmation sets the first byte of the firmware's
power-save state (0x0019127c in the image built 2025-12-12). The code that keeps the station awake for a time after
received traffic runs only while that byte is set, with timers of 20 ms in this image and 4 and 8 ms in the image
built 2024-07-03. Every run from 8c8618f9 on, with ps_on 1, was therefore in legacy power save. Two runs from
work/wifi-fw-newer-instr-1209 sent ps_on 0 and read that byte and the power-save timer's state after each one-second
statistics probe. The 11 and 12 readings of the two runs all found power save off and the timer idle.

- Run 1796848461634301903-736dd89c (commit b54e5cd31, VHT): uploads 15.79 and 72.17 Mbit/s, download 56.40 Mbit/s,
  stream 150 of 150 frames with p50 12.8 ms and p99 42.4 ms. The board's ping round trip during the upload had a median
  of 10.3 ms and a p99 of 125.1 ms. In the traced upload the chip freed buffers a median of 8.5 ms apart; 13 gaps of 12
  ms or more (median 20.7 ms, longest 48.9 ms) held 67% of the trace. The longest flow-control hold was 11.7 ms.
- Run 1796848509273663918-de556133 (commit 6918a1792, HE): uploads 15.43 and 52.74 Mbit/s, download 25.24 Mbit/s,
  stream 150 of 150 frames with p50 12.8 ms and p99 70.4 ms. The ping's p99 during the upload was 122.4 ms. In the
  traced upload the chip freed buffers a median of 3.3 ms apart; 3 gaps of 12 ms or more (median 47.3 ms, longest 56.1
  ms) held 21% of the trace. One flow-control hold lasted 186.9 ms and the stall probe ran and was answered.

So power save is not what holds HE below VHT, and it does not set the ping's p99 of about 125 ms under upload, which
all four runs with this firmware share. Gaps of 12 ms or more between buffer releases also occur under VHT at 72
Mbit/s, where they hold more of the trace than under HE, so that measure does not separate a stalled upload from a
fast one at these rates. The board's radio profile now selects power save off (docs/radio-wifi.md).

The service copies each scan result into its allocated report and publishes the
encoded record through a fixed descriptor containing its address and length.
The runner reads that descriptor and then the complete variable-length record.
The scan-only profile constructs the platform and session without CE entropy or
a stored network credential. The preparation and runner tools support the guard
and stage limit.

Physical failure injection through scan awaits reviewed USB launch admission
facts. Existing normal scan returns do not qualify this failure path. Association,
full-station CE retirement, the Bluetooth reset route and physical headset
closure remain separate qualification requirements.

## Link loss and reassociation

When an active station loses its wireless link, the radio owner tears down IPv4 and key state, fails open sockets immediately, and rejoins the stored network inside the session's deadlines.

### Detection and vendor reference diff

In the vendor FullMAC driver (`aic8800_fdrv/rwnx_msg_rx.c`), deauthentication, disassociation and firmware-detected beacon loss arrive as `SM_DISCONNECT_IND` (`0x1805`, with `reason_code == 0` for beacon loss); LMAC connection loss arrives as `MM_CONNECTION_LOSS_IND` (`0x0043`); continuous transmit packet loss arrives as `MM_PKTLOSS_IND` (`0x0060`). On disconnect, the firmware removes the station and its pairwise key while the host deletes interface group keys (`MM_KEY_DEL_REQ`, `0x0026`) and clears receive reorder buffers.

SunstoneOS adds two checks beyond the vendor handler:

1. **Frame discard vs. unresolved link:** When `SM_DISCONNECT_IND` or `MM_CONNECTION_LOSS_IND` drops the link cleanly (`AIC8800_WIFI_LINK_DOWN`), `aic8800_data_observe` discards unsent or unconfirmed frames, EAPOL frames included (their handshake has failed with the link), and returns the data worker to idle so recovery can run. A transmit interrupted by an unsupported roam (`AIC8800_WIFI_LINK_UNRESOLVED`) still faults and retains the session.
2. **Data-path stall classification:** When a held data frame expires after the stall probe (`AIC8800_PROBE_AFTER_MS`), if the firmware answered `MM_GET_STA_INFO_REQ` (`0x0075`) during that hold, the SDIO transport sets `data_link_lost` rather than faulting permanently. A chip that does not answer the probe still fails with `AIC8800_TRANSPORT_DATA_ERROR`.

### Teardown, application notification and recovery sequence

1. **Network teardown (`aic8800_netdev_link_down`, `net_link_down`):** Drops all receive-reordering windows (`reorder_reset`), stops DHCP without transmitting `DHCPRELEASE`, clears IPv4 address, netmask, gateway, DNS servers, pending DNS lookups, pending ICMP echoes, ARP entries (including queued packets), IPv4 reassembly buffers and control-ring frames. Open TCP and UDP sockets receive `SS_ST_ERROR` with `STCP_ERR_LINK_LOST` and wake their application tasks immediately; `task_receive` maps this code to `SUNSTONE_NET_LINK_LOST`. TCP listeners stay bound across recovery while unaccepted connections are closed. Socket close operations (`SUNSTONE_NET_CALL_CLOSE`, `NET_OP_CLOSE`) remain admitted while recovering; new socket or query operations fail fast with `SUNSTONE_NET_LINK_LOST`. `os_observe_wifi` publishes the `connecting`, `securing`, `online`, `link` and `addressed` state changes on `net/wifi0`.
2. **Disconnect and key retirement (`board_radio` `recover_poll`):** Parks the network back to `MANAGEMENT`. If the firmware link is still up (data-path stall, `MM_PKTLOSS_IND` or self-triggered test), the owner issues `SM_DISCONNECT_REQ` (`0x1803`, reason 3) and waits for `AIC8800_WIFI_LINK_DOWN`. It then calls `a733_radio_session_retire_security` (skipping port close and pairwise key delete because the firmware station is gone, deleting every valid group key with `MM_KEY_DEL_REQ`, running `wpa_sm_deinit`, and zeroing PMK and supplicant memory) followed by `a733_radio_session_finish_security`.
3. **Backoff and rejoin:** Backoff starts at one IEEE 802.11 beacon interval (`100 TU = 102.4 ms`) and doubles on each failed attempt (`102.4 ms`, `204.8 ms`, `409.6 ms`, ...), capped by the connect timeout and always bounded by the session and stage deadlines. The owner sleeps on `recover_backoff_until` in `event_work` with zero tick polling. The first attempt connects directly to the last BSSID and channel. If refused, timed out or interrupted mid-handshake, the next attempt runs a passive scan to rediscover the stored SSID and RSN element (handling channel changes or another AP in the ESS), rebuilds target and security parameters from `ss_wifi_credential()`, rearms the supplicant (`a733_radio_session_rearm_security`), immediately zeroes the owner PMK copy, completes the four-way handshake, and resumes the network (`a733_radio_session_resume_network`) to acquire a fresh DHCP lease or restore the static address.

### Retries

Network absence is a normal state, not a failure: the station retries every
failure that leaves the device working, for as long as it serves. One machine
(`recover_poll` in `apps/board/radio.c`) handles a lost link and every
acquisition that ended without one (no configured network in a scan, a refused
connection, a failed four-way handshake). It takes the module back to idle
(link down, supplicant retired, PMK wiped), waits, scans again and joins. Only
the loss of the device (an SDIO or firmware fault: a missing confirmation or
indication, a malformed message, a security or data-path fault) or the
station's end retains the module.

The wait depends on what failed. The values are wpa_supplicant 2.12's
(`~/.cache/sunstoneos/sources/radio/stacks/wpa_supplicant-2.12/wpa_supplicant/`):

| Failure | Wait | Source |
|---|---|---|
| Lost link | 102.4 ms (one beacon interval), doubling per attempt to a shift of 6, capped at the association timeout | 802.11 beacon interval, 100 TU |
| No configured network in the scan, never linked | 5 s, constant | `scan_interval`, `wpa_supplicant.c:6650` |
| Refused connection | 100 ms, 500 ms, 1 s for the first three; a fourth counts as an authentication failure | `wpas_connection_failed`, `wpa_supplicant.c:9157-9175` |
| Failed handshake, or link lost during it | 10, 20, 30, 60, 90, 120, 300 s as the count passes 1, 2, 3, 5, 10, 50 | `wpas_auth_failed`, `wpa_supplicant.c:9599-9611` |

A completed handshake clears both failure counts (`wpa_supplicant.c:1264-1265`).
A missing DHCP lease is not a failure: the address stage keeps asking, as
lwIP's DHCP client does, and only a measurement stage (no serve) gives up.
The supplicant's handshake bound or a disconnect during the handshake moves it
to `AIC8800_SUPPLICANT_FAILED` (`drivers/net/aic8800_supplicant.c`), which
drops further EAPOL frames and can be retired; `AIC8800_SUPPLICANT_FAULT`
stays for internal faults. A scan confirmation with a nonzero status ends the
scan with no results rather than faulting (`aic8800_wifi.c`, as
`rwnx_rx_scanu_start_cfm` does).

With no configured network (no credential in the radio asset and no network
file on the card) the station waits in the backoff step with no timer and
does not scan, as wpa_supplicant does not scan without an enabled network
(`scan.c:1101`). `wifi join` and `wifi scan` work there: a join clears the
wait and the failure counts and scans at once, and a scan runs while the
station is idle.

Every wait is the owner's timed block (`event_work`), so the owner keeps
reporting to the supervisor while it waits. Each block's supervision
certificate runs to the wait's end plus the service's 1 s reporting window
(`board_service_blocked_wait` in `apps/os/services.c`): the supervisor treats the
certificate as a cutoff, and a cutoff at the wait's own end made every
expiring wait stale until the owner's next report, which stopped resident
runs during the module's bring-up, on main as well. In a resident session the
station's end is the lifetime deadline, so it retries until power is removed.
In a returning or supervised session it is the startup deadline inside the
session, and the station stops there and returns within the session's bound.
`board_radio_state` carries the retry kind in bits 31:30 while recovering;
the supervisor's stop record carries that word when the radio or network
service stops reporting (`board_resident_stop_record` in `apps/os/services.c`).

### Self-caused disconnect test option

Building `sunstone-a733-os-radio-scan` with `-DSUNSTONE_RADIO_TEST_REASSOCIATE=ON` exercises the full recovery path on stage 7: after receiving 64 KiB of the first HTTP transfer, the client requests a self-caused disconnect, receives `SUNSTONE_NET_LINK_LOST`, closes the failed socket, waits for reassociation and a fresh DHCP lease, resolves the host again, and runs a second HTTP transfer while measuring elapsed time from disconnect to TCP connect (`us_connect`) and first recovered response byte (`us_first`). Normal builds leave this option off.

### Retention breadcrumbs and owner wake invariants

Before an unclean fault retains the shared clock registry, `a733_radio_platform_retained_note` records `SUNSTONE_CRUMB_FAIL_RADIO` (`0xe`, platform stage and line, board and recovery stage, session fail line/stage, transport/Wi-Fi error, link state, abort flags, and pre-retention `clocks.failed`), and `a733_ce_retained_note` records `SUNSTONE_CRUMB_FAIL_CE` (`0xd` with `SUNSTONE_CRUMB_CE_ENGINE`, CE line, stage, operation, reservoir state, and `status_ns`/`error_ns`). Both run before `a733_clock_retain()` so thermal liveness cannot mask the primary fault, and `tools/a733-crumbs.py` decodes both records. In-flight CE TRNG refills are driven by the non-secure CE completion interrupt (GIC INTID 200, SPI 168, active-high level-sensitive, routed to `A733_SMP_NETWORK_CORE` at priority `0xd8`; secure INTID 201 stays masked): `drivers/crypto/a733_ce_events.c` unmasks INTID 200 before `SUBMIT` writes `CE_TLR_NS`, the ISR (`os_ce_irq`) only masks INTID 200 and notifies the radio owner without touching CE MMIO, `os_ce_entropy_prepare(&until)` re-reads `CE_ISR_NS` in task context under `A733_PLATFORM_REGISTER_LOCK` whenever it unmasks in `WAIT` (covering both level and edge delivery), and `os_ce_retire_step()` masks, drains and clears INTID 200 before gating CE clocks; `a733_radio_platform_retain()` refreshes `last_now` before arming the 2 s failure-shutdown bound; and `net_lwip_dhcp()` aligns lwIP's fine and coarse DHCP timers to the start time so the first `DHCPDISCOVER` waits the full 2.0 s backoff.
