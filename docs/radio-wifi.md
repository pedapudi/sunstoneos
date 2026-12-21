<a id="native-wi-fi-management-initialization-and-passive-scan"></a>

# Native Wi-Fi management initialization and scan

The radio owner runs AIC8800D80 management over the same SDC1 transport that
enumerates the module and uploads its firmware. Bootstrap uses four-bit
25 MHz SDIO. Sustained data traffic has run at 200 MHz SDR104 after CMD19
tuning. The firmware runs on the module and handles RF calibration, scan and
802.11 transmission. The A733 worker serializes management requests, validates
confirmations and publishes results to the station owner.
[Platform and tuning](radio-platform.md) · [Firmware artifacts](radio-firmware.md) ·
[Data transport](radio-data.md)

Management readiness requires the initialization confirmations and a station
interface index. The [station owner](board-radio.md) selects an access point
from the scan and waits for a successful association indication. On the OS
WPA2-PSK path it then completes the four-way handshake, installs the pairwise
and group keys and opens the controlled port before starting the IPv4 network
task. Socket and DNS calls reach that task through the application API.
[Association](radio-association.md) · [Security](radio-security.md) ·
[TCP API](../include/sunstone_tcp.h) · [UDP API](../include/sunstone_udp.h)

## RF profile and channel authority are explicit inputs

[include/aic8800_wifi.h](../include/aic8800_wifi.h) defines one admitted RF profile
and an owned channel catalogue. Initialization requires nonzero caller records
for both the module RF profile and channel policy. These records identify the
caller's authorization; their numeric values do not establish regulatory
permission or grant physical board access.

RF profile 1 uses the pinned D80 transmit-power table and firmware calibration
exchange, with the optional power-adjustment and crystal overrides disabled.
The table sets transmit levels requested by the driver. The installed module
and the country's transmit limits determine whether those levels are suitable.

The worker copies the caller's catalogue of frequencies, bands, maximum powers
and flags. It rejects duplicate frequencies, invalid band encodings and lists
longer than the firmware's limit of 14 channels at 2.4 GHz and 28 at 5 GHz. All
channels start with `NO_IR`, which instructs firmware to keep the scan
listen-only on that channel. Frequency, band and power stay fixed for the
worker's lifetime. A channel marked as requiring radar detection keeps
`NO_IR`. Chip identity and MAC address supply no locale.

The board loads `/sunstone/locale` from FAT32. Set it with `locale en_US` over SSH or `setup locale en_US` over USB
(`ll_CC`, or `ll` alone; `none` clears it). Restart after a change to apply the new rules to the entire station
lifetime. The owner applies the locale's territory once before an association scan. The worker can clear `NO_IR` on
individual channels at that point and has no live operation that restores it. The territory (`US` in `en_US`) names the
country whose rows of the table below apply. Without a locale, with one that has no territory (`en`), or with a territory
the table does not list, no channel is eligible and the station only listens. The territory selects the radio rules, so it
must be where the board is, not only a language preference: a wrong one makes the board send probe requests on channels
its real country does not allow a device to initiate on. The language is stored and shown, and nothing else reads it yet.

The [regulatory table](../apps/os/regdomain-table.h) comes from wireless-regdb.
A frequency qualifies for active scanning if its full 20 MHz channel fits an
applicable rule that permits at least 20 MHz and the catalogue's maximum
transmit power. The generator excludes rules that restrict initiation, require
radar detection, prohibit outdoor operation or prohibit OFDM. It compares the
catalogue's conducted power to the radiated limit assuming 0 dBi antenna gain.
The fitted antenna gain still needs verification.
[Generator](../tools/regdomain_table.py) · [Database provenance](regdomain-sources.json)

Without any eligible channel, the request has zero SSIDs and `NO_IR` on
every channel. Once a channel is eligible, the request has one wildcard SSID
and carries the updated per-channel flags. The probe leaves the SSID empty
to keep the configured network name private. The host checks cover the flags and
encoded request. An RF capture is still needed to confirm that firmware
honors the listen-only flags in a mixed scan.

## Initialization preserves calibration, identity, and version evidence

The [D80 RF entry point][rf], [normal initialization caller][main], and
[message sender][tx] establish this order:

| Step | Request / confirmation | Implemented behavior |
| --- | --- | --- |
| Stack start | `0x007b` / `0x007c` | Send `is_stack_start` 1 and `set_vendor_info` bit 5, as the D80 branch of `rwnx_cfg80211_init` does; keep `is_5g_support` from the confirmation in `band_5g` |
| Firmware version | `0x0080` / `0x0081` | Send the source's one zero byte; the version string is not used |
| Power table | `0x0077` / `0x0078` | Send the 69-byte version-3 table the source sends: its D80 user configuration over the built-in defaults, up to 18 dBm |
| Calibration | `0x0069` / `0x006a` | Send the source's 24-byte D80 calibration request and preserve four returned radio addresses |
| MAC read | `0x0073` / `0x0074` | Request the firmware MAC address; require six bytes and a nonzero unicast address |
| Management reset | `0x0000` / `0x0001` | Perform the required initial management reset once |
| Version | `0x0004` / `0x0005` | Preserve firmware, MAC/PHY versions, feature bits, station limit, and interface limit |
| Management configuration | `0x1400` / `0x1401` | Send HT and VHT capabilities, the selected HE flag and the admitted station power-save mode |
| Channels | `0x1402` / `0x1403` | Publish the admitted channel list with its power limits and `NO_IR` flags |
| Management start | `0x0002` / `0x0003` | Send source PHY/start parameters |
| Coexistence | `0x0065` / `0x0066` | Bluetooth on and null-CTS protection, as `ndo_open` sends for a station |
| Station interface | `0x0006` / `0x0007` | Use the read MAC, require success, and retain the returned interface index |

The order is the source's: `rwnx_cfg80211_init` sends stack start, the firmware
version, the RF setup, MAC, reset, version, management configuration and
channels; `ndo_open` then sends start, coexistence and the interface. Every
request waits for its confirmation.

The power levels come from `aic_userconfig_8800d80.txt`, which the source
requires to load. `rwnx_plat_userconfig_parsing` writes each line into the
first table entry whose key it starts with, so the 2.4 GHz levels land in the
version-2 table and the 5 GHz levels in the version-3 table, and then copies
the version-2 table over the start of the version-3 table that is sent. The
result is 18 dBm at the lowest rates, falling to 13 dBm at HE MCS 10 and 11 in
2.4 GHz and 12 dBm in 5 GHz; the built-in defaults reached 20 dBm.

### Settings taken from the vendor's build

The vendor's driver is built for products, and the Allwinner build enables
product options. SunstoneOS is a general-purpose system, so it keeps a vendor
setting only when the chip or its firmware needs it, a standard requires it, or
it describes the board's hardware. The table lists every setting the Wi-Fi
worker ([drivers/net/aic8800_wifi.c](../drivers/net/aic8800_wifi.c)) and the
firmware loader ([drivers/net/aic8800_firmware.c](../drivers/net/aic8800_firmware.c))
take from the vendor's source.

| Setting | What it does | Where it comes from | Reason it applies | Kept |
| --- | --- | --- | --- | --- |
| Stack start, `set_vendor_info` bit 5 | Starts the firmware's stack | `rwnx_cfg80211_init`, the D80 branch, in every build | The D80 firmware's start protocol | Yes |
| Power table, up to 18 dBm | Transmit power per rate and band | `aic_userconfig_8800d80.txt`, the vendor's file for the D80 module | The module's RF limits | Yes |
| Calibration words | RF calibration request | `rwnx_cfg80211_init` for the D80, in every build | The chip needs calibration before use | Yes |
| Management configuration capabilities | HT, VHT and HE capabilities the firmware advertises, beamforming aside (below) | `rwnx_mod_params.c` module parameter defaults | Describe what the chip supports | Yes |
| VHT SU beamformee, beamformee STS 4 | Lets the access point sound the station and beamform to it | `bfmee` module parameter default | The firmware offers beamformee (feature bit 10). Clearing it with MU beamformee did not change the download (runs 1796885808346140495-d3bb042f and 1796885898739039271-44d0a032 against 1796885765461273136-49c4b02a and 1796885853293735781-b9803ece) | Yes |
| VHT MU beamformee | Lets the access point include the station in MU-MIMO groups | `murx` module parameter default | The firmware offers MU-MIMO reception (feature bit 14) | Yes |
| VHT MU beamformer | Claims the station can send MU-MIMO | `mutx` module parameter default, left set because the firmware-feature check in `rwnx_handle_dynparams` is compiled out | None: a station is never an MU beamformer | No: removed |
| Frame lifetime 1,000 ms | Age at which the firmware drops an unsent frame | `RWNX_TX_LIFETIME_MS`, the driver's default | The firmware needs a lifetime | Yes |
| Antenna diversity when offered | Uses both antenna paths | `rwnx_handle_dynparams` default | Board hardware | Yes |
| Channel-access request | Best effort AIFSN 2, ECWmin 4, ECWmax 5 (a contention window of at most 31) and a 10 ms TXOP limit (EDCA word `0x138542`); 30 retries; rate-control retries 2, 2 and 7; 1 and 2 Mbit/s removed | `aic_ipc_setting`, `CONFIG_FOR_IPCAM`, the IP-camera option the Allwinner build enables | None: it favours a camera's uploads over the access point's transmissions, and IEEE 802.11 requires a station to use the EDCA parameters its access point advertises | No: removed |
| Start: U-APSD timeout 300 ms, sleep-clock accuracy 20 ppm | Power-save timing | `rwnx_mod_params.c` default; `rwnx_send_start` | Firmware needs both values; the clock accuracy is the board's | Yes |
| Coexistence: Bluetooth on, null-CTS protection | Shares the antenna with Bluetooth | `ndo_open` for a station | The module shares one antenna between Wi-Fi and Bluetooth | Yes |
| Connect: U-APSD on voice | WMM power save for the voice queue | `uapsd_queues` module parameter default | WMM power save, used only with power save on | Yes |
| Patch pair `0x00b4` = `0xf3010001` | A firmware configuration word | The SDIO table of release 2026_0123 with 5 GHz; the vendor's driver for the linux-firmware image writes it in every build | The firmware's own driver writes it; its fields are not documented | Yes |
| Patch pair `0x0170` = `0x0100000a` | A-MSDU receive, and the receive aggregation count | `CONFIG_AMSDU_RX` | IEEE 802.11 requires an HT station to receive A-MSDUs | Yes |
| Patch pair `0x0188` = `0x00000001` | User flags: power offsets cover calibration | The vendor's default | None needed: the image already holds this value | Yes, no effect |
| Bluetooth mode values: UART at 1,500,000 baud, flow control, low-power signalling, shared-antenna coexistence | Bluetooth's link to the host and its antenna use | `aicbsp` module defaults | The board's wiring | Yes |

The loader does not take the vendor's interrupt-polarity, out-of-band
interrupt, adaptivity-test, RF-test or USB-only settings, nor the driver's TCP
acknowledgement filter (`CONFIG_FILTER_TCP_ACK`). Runs 1796885265487204725-2934d931
(with the channel-access request) and 1796885308434234887-61b5c7c9 (without)
both associated and downloaded 90 MB over HTTP; the access point advertised AIFSN 3
and contention windows of 15 to 1,023 for best effort.

The calibration fields are `0x0f8f` for 2.4 GHz, `0x0f0f` for 5 GHz,
`0x0c34c008` for alpha, Bluetooth calibration disabled, Bluetooth parameter
`0x264203`, and zero crystal override bytes. These are the source request values.
The 16-byte confirmation supplies four radio addresses; the worker preserves
them without inventing a success flag, dereferencing them on the A733, or
substituting fabricated calibration results.

The source's PHY-configuration call is disabled in this branch, leaving its
64-byte configuration buffer zero. Management start therefore uses that zero
buffer, the source's U-APSD timeout of 300 ms, and its clock-accuracy value of
20 ppm. As in `rwnx_handle_dynparams`, the timeout is 0 when the version
confirmation lacks the U-APSD feature (`MM_FEAT_UAPSD_BIT`, bit 3).
The management configuration carries the capabilities the source sends for the
D80. The firmware builds the association request's HT, VHT and HE elements from
these fields; the host passes no capability element of its own. The source fills
them in `rwnx_send_me_config_req` from the band capabilities that
`rwnx_handle_dynparams` sets (`rwnx_mod_params.c`). With its default module
parameters and the D80's additions, that means:

- **Streams and coding:** one spatial stream, LDPC, receive STBC on one stream,
  short guard interval at 20, 40 and 80 MHz.
- **HT:** 20/40 MHz, MCS 0 to 7 and MCS 32, A-MPDU up to 64 KiB with 16 µs
  spacing, 7,935-byte A-MSDUs, highest rate 150 Mbit/s.
- **VHT:** MCS 0 to 9, 11,454-byte MPDUs, single- and multi-user beamformee,
  highest rate 390 Mbit/s.
- **HE:** MCS 0 to 11, 40 MHz in 2.4 GHz and 40/80 MHz in 5 GHz, beamformee,
  the source's PPE thresholds; no uplink OFDMA.
- **Maximum bandwidth:** 80 MHz.
- **Antenna diversity:** on when the version confirmation offers it
  (`MM_FEAT_ANT_DIV_BIT`, bit 18), the source's default.

The source's firmware-feature check that would narrow these is compiled out
(`#if 0` in `rwnx_handle_dynparams`), so they do not depend on the version
confirmation. The packet lifetime is the source's 1,000 ms
(`RWNX_TX_LIFETIME_MS`). The connect request asks for U-APSD on the voice queue
only, the source's `uapsd_queues` default.
[`checks/aic8800-wifi.py`](../checks/aic8800-wifi.py) writes the same fields
with their IEEE 802.11 names into a program compiled against the source
structure, and the worker's request must match it byte for byte. The same
program builds stack start, the firmware version, the power table (from the
pinned user configuration, parsed as the source parses it), start and
coexistence from the source structures, and checks the connect
request's U-APSD offset.

On board 3-1 (entry 1796810345882506817-37d58d46) the access point then sent
HE frames at MCS 11, 20 MHz, 0.8 µs guard interval: 143 Mbit/s, where the
legacy profile had received 54 Mbit/s OFDM.

Version admission requires the source-defined full-MAC feature and a nonzero
interface limit. Interface creation requires status zero and an index below
that limit. A bad MAC address is a terminal failure; there is no generated
address fallback. Confirmations whose source sender ignores the payload retain
their bounded bytes without an invented zero-status or empty-payload rule.

## Power save is the opener's choice, and off by default

Power save trades latency for power: the firmware lets the station doze
between beacons while the access point buffers its traffic. A mains-powered
real-time application wants the station awake; a battery device may accept
the latency. The `power_save` field of the Wi-Fi configuration, which the code
that opens the station fills in, selects one of three modes. A zeroed
configuration selects off.

| Mode | `ps_on` | `dpsm` | Meaning |
| --- | --- | --- | --- |
| `AIC8800_WIFI_POWER_OFF` (0) | 0 | 0 | The station stays awake. The default, and the board radio profile's choice |
| `AIC8800_WIFI_POWER_ON` (1) | 1 | 0 | Legacy power save; the vendor driver's default |
| `AIC8800_WIFI_POWER_DYNAMIC` (2) | 1 | 1 | Dynamic power save, which leaves doze while traffic is active |

The worker writes these two booleans into the management configuration
request, as `rwnx_send_me_config_req` does. The source clears `ps_on` when the
version confirmation lacks the power-save feature (`MM_FEAT_PS_BIT`, bit 2 of
the feature word). The worker does the same and records the applied mode in
`power_mode`, so a caller can see that the request had no effect. Values above
2 and nonzero reserved bytes refuse initialization.

With `ps_on` 1 the station is in power save without any further request. The
firmware's handler for the management configuration sends itself the
power-save mode request, and the confirmation of that request sets the
power-save module's state. Two board runs with `ps_on` 0 read that state from
firmware memory once a second and found power save off and its timer idle in
every reading ([radio service stages](designs/radio-service-stages.md)).

An application states the choice by defining `ss_wifi` in its image
([sunstone_wifi.h](../include/sunstone_wifi.h),
[application guide](application-guide.md#the-application-uses-a-service-by-calling-it)):
`SS_WIFI_LOW_LATENCY` selects off and `SS_WIFI_LOW_POWER` selects
`AIC8800_WIFI_POWER_ON`, the mode the board runs measured. The radio owner
reads the statement when it opens the station. An image without the statement
gets the mode in the board's radio profile (`tools/radio_scan_prepare.py`),
which is off. No board run has used the statement itself; the host check of
the radio owner covers the mapping.

Measured with the firmware whose Wi-Fi image was built on 2025-12-12, one run
for each row:

| Mode | Power save | Upload, Mbit/s | Download, Mbit/s | Stream latency p99, ms | Ping p99 during upload, ms |
| --- | --- | --- | --- | --- | --- |
| VHT | on | 72.0 | 44.3 | 351 (this host's own link was disturbed) | 125 |
| VHT | off | 72.2 | 56.4 | 42 | 125 |
| HE | on | 61.8 | 21.6 | 676 (this host's own link was disturbed) | 136 |
| HE | off | 52.7 | 25.2 | 70 | 122 |

Power save does not explain the ping's p99 under upload or HE's deficit against
VHT; both stay with power save off.

The pinned driver defines `ME_SET_PS_MODE_REQ` but never sends it, and its
`set_power_mgmt` callback is empty. The native worker likewise has no runtime
mode change; the mode stays fixed for the management lifetime. The firmware
handles doze and wake itself, so the host data path does not change.

[`checks/aic8800-wifi.py`](../checks/aic8800-wifi.py) compares the
management configuration request bytes with the source structure. A host run
that compiled the source `me_config_req` for each mode and drove the actual
worker through management startup matched the request bytes for every mode. Without the feature bit, both enabled modes sent the power-off bytes and
reported `power_mode` 0, and an out-of-range mode and a nonzero reserved byte
were refused. That run has no retained check of its own. Physical doze behavior
and its effect on latency remain unqualified.

## An idle station sends its access point a frame within the stated limit

An access point ends the association of a station it has heard nothing from for
its inactivity limit, with reason 4 of IEEE 802.11-2020 9.4.1.7. Its association
response may state that limit in the BSS Max Idle Period element (9.4.2.78), in
units of 1000 TU (1.024 s). The Wi-Fi worker reads it, and the network device
([drivers/net/aic8800_netdev.c](../drivers/net/aic8800_netdev.c)) sends an IPv4
data frame with nothing in it, which the data worker pads to 46 zero bytes, to
the access point when it has put out no frame for half that time, as
`wpa_supplicant` does near the end of it. Half leaves time for a second frame if
the first is lost. It is a data frame under the link's keys, so it also counts
where the element asks for protected frames. Without the element the station
sends nothing: the standard then gives no time to keep.

The firmware's own keepalive did not keep the link. The pinned image sends a null
data frame when 60 s have passed since the last one, by its code; on the bench an
idle station still lost its link with reason 4, 316 s and 311 s after each address
lease. That access point states 292 units, 299 s. Whether it did not receive the
null frames or did not count them is not known.

## The station associates with VHT, not HE, by default

The configuration's `he` byte chooses whether the management configuration
request offers HE (802.11ax). It is 0 by default, and the board's radio profile
leaves it 0. The station then associates with VHT at up to 80 MHz. The vendor
sends `he_supp` 1; this is a deliberate departure from the vendor.

With HE the station is slower than with VHT on the same access point and
channel. The board runs recorded in the
[radio service stages](designs/radio-service-stages.md) show it for both
firmware builds the loader has pinned ([radio firmware](radio-firmware.md)):

| Firmware (Wi-Fi image built) | Mode | Upload, Mbit/s | Download, Mbit/s | Stream frames delivered |
| --- | --- | --- | --- | --- |
| 2025-12-12, pinned now | VHT | 72.0 | 44.3 | 150 of 150 |
| 2025-12-12, pinned now | HE | 61.8 | 21.6 | 150 of 150 |
| 2024-07-03 | VHT | 59.2 to 74.4 | 40.2 to 56.2 | 150 of 150 |
| 2024-07-03 | HE | 9.0 to 13.8 | 5.8 to 10.6 | 76 to 82 of 150 |

- With the firmware of 2024-07-03, in nine HE runs at 80 MHz, the chip freed
  transmit buffers in short runs about 5 ms apart, broken by freezes of 12 to
  118 ms (median 22 to 33 ms). The freezes held 74 to 83% of the traced upload
  time. The VHT runs had no freezes.
- With the firmware of 2025-12-12, in one HE run, the chip freed buffers a
  median of 3.2 ms apart. Twelve gaps of 12 to 26 ms (median 17 ms) held 40% of
  the traced upload. Their cause is not known. No VHT run with this firmware
  has a trace.
- The MU EDCA parameters are not the cause of the freezes. In 802.11ax, a station that sends
  data in a trigger-based frame then contends with the access point's MU EDCA
  parameters until a timer runs out. The firmware stores those parameters when
  it prints "set mu edca", and applies them only when a trigger-based frame
  carrying data completes. In two runs that read the firmware's memory once a
  second through an HE exchange, no access category's MU EDCA timer was
  running in any of 35 readings. An `MM_SET_MU_EDCA_REQ` that set the
  parameters to the regular EDCA ones also left the freezes.
- Triggered uplink is not the cause. In the same two runs the firmware's
  record of the last trigger frame stayed empty, and in the second run its
  trigger handler had been given no trigger frame at all. A firmware patch
  that answers every trigger with an empty frame changed nothing
  ([radio firmware](radio-firmware.md#a-studied-patch-of-the-he-trigger-responder-is-not-applied)).
  `he_ul_on` 1 changed nothing either; the firmware image stores that setting
  and no code in it reads it.
- The firmware reads each `MM_SET_MU_EDCA_REQ` word as an MU AC Parameter
  Record's three bytes, little-endian. AIFSN is in bits 3:0, ECWmin in 11:8,
  ECWmax in 15:12 and the MU EDCA timer in 23:16.

The findings about MU EDCA and triggered uplink above were made with the
firmware of 2024-07-03, and the memory addresses they used belong to that
image.

HE stays available through `he`. Keep it off until an HE run is at least as
fast as VHT with the same access point and channel. Work on HE stopped on
2026-12-09 in this state, with the firmware of 2025-12-12 and power save off:
uploads of 52.7 Mbit/s and downloads of 25.2 Mbit/s against VHT's 72.2 and
56.4, three gaps of 12 ms or more holding 21% of the traced upload, and one
flow-control hold of 187 ms.

The next step, if HE is taken up again, is to record which firmware code holds
a queue during each long gap. The firmware's patch structure can redirect the
entries of the functions that stop an access category's queue
(`txl_cntrl_halt_ac`, the HE EDCA halt in `txl_he_mu_edca_start`, and any
other caller that defers a transmission) to short stubs in unused firmware
RAM. Each stub stores a timestamp, the access category, its caller's return
address and a reason in a small ring, and the host reads the ring with
`DBG_MEM_READ_REQ` after each phase and aligns it with its own trace of buffer
releases. The stubs' RAM and the entry addresses in the pinned image have not
been worked out.

## Binding and Wi-Fi share one outstanding command

The transport admits management work only between complete receive aggregates,
with no pending controller request or held record. It retains the Wi-Fi worker,
runtime, firmware artifacts, card, controller, and their buffers as one device
lifetime. Initialization needs fresh zero storage and refuses reuse.

Binding is conditional in the source. Runtime silence is not recorded as binding
success. A binding challenge received while a Wi-Fi command awaits confirmation
is retained; that confirmation completes first. Binding then runs before the
next Wi-Fi command. Both deadlines continue during the pause, and the transport
never submits two outstanding control commands.

The implementation uses fixed command encoders and exposes no arbitrary radio
write interface. It performs the initial management reset required by the source;
errors do not trigger reset, rollback, command retry, or firmware substitution.
The [firmware uploader](radio-firmware.md) and bootstrap evidence remain separate
from this management implementation.

## Scan acceptance, results, and completion remain distinct

`aic8800_transport_scan` admits one scan after management readiness. The request
uses the initialized station index and the admitted frequencies with their current
scan flags.
It has a command deadline and a separate overall scan deadline.

| Event | ID | Meaning |
| --- | --- | --- |
| Scan request | `0x1000` | Submit the 376-byte source request structure |
| Immediate confirmation | `0x1009` | Record command acceptance; the source defines no status layout for its ignored payload |
| Scan result | `0x1004` | Validate and retain one result while its consumer owns it |
| Final confirmation | `0x1001` | Record interface, status and reported result count. A nonzero status is retained in the summary. |

The OS can scan the full catalogue or a subset selected by a channel mask. At boot
it uses the frequencies from the last full scan if the remembered network is
still configured, no configured network outranks it, and all the frequencies
remain in the catalogue. If it finds the network on only some remembered
channels, it scans the missing channels once more. A remaining miss or a
scan that never finds the network triggers a full scan. A full scan refreshes
the saved channel set after a successful join. The saved IPv4 address can seed
a DHCP request for the same network. The station queues the file update without
waiting for the card. [Last-join file](wifi-credentials.md)

The worker records immediate acceptance and final completion separately and
requires both before reporting a completed scan. Results can arrive between
those messages. A final confirmation for another interface, a duplicate,
or an unrelated command remains an ordinary retained record.

The [result handler][rx] and [message ABI][messages] supply a frame length, frame-control metadata,
frequency, band, station/interface indices, RSSI, and frame bytes. The native
worker accepts beacon and probe-response layouts with at least the 36-byte
management header/fixed fields. It checks the declared frame length, channel
membership, interface identity, and every information-element boundary before
publishing BSSID, SSID, and RSSI. Results for a different interface remain raw
records for their consumer.

One result of at most 1,012 frame bytes fits owned worker storage: the
firmware's message parameters are 1,024 bytes (`IPC_E2A_MSG_SIZE_BASE`, 256
words, in the source's `ipc_shared.h`), and the result's header takes 12. The complete
frame remains available alongside parsed metadata. A held result blocks aggregate
reuse and new transfers; neither another result nor completion can overwrite it.
`aic8800_transport_peek_scan` returns a borrowed view valid until generic
`aic8800_transport_consume`. Consumers must copy asynchronous work before
consuming it. Output views cannot overlap any retained radio object or artifact.
The frame is whatever a nearby station transmitted. A result too short for its
header, on a channel outside the configured list, with a frame shorter than a
beacon's fixed fields, longer than the storage or than its message, of a type
other than beacon or probe response, or with an element that overruns the frame
or a second SSID is skipped: the summary counts it in `skipped` and by reason
in `skips`, and the worker consumes its record. The source passes such frames to
cfg80211, which drops them. Another interface's result is not the worker's and
stays raw for the generic consumer.

`aic8800_wifi_takes` is the worker's one rule for which messages it takes in its
current state. `aic8800_wifi_response` returns a message unrelated only when that
rule declines it; a message it takes is consumed, held as an event or stops the
worker. The dispatcher's claim asks the same function (`docs/radio-dispatch.md`),
and `checks/aic8800-wifi.py` feeds every message type in every worker state to
both and requires them to agree.

A scan on an associated station leaves the association as it was. The data
worker and the security worker judge the link by `aic8800_wifi_associated`,
which a busy Wi-Fi worker does not change, so the open port, its keys and the
packed frames stay through the scan. The vendor's scan on a connected interface
sends `SCANU_START_REQ` and changes nothing else (`rwnx_main.c`
`rwnx_cfg80211_scan`). `checks/aic8800-supplicant.py --case scan` runs a scan
on a secured link with the real supplicant, and `checks/aic8800-data.py` runs
one on an open link with frames in both directions.

An associated scan uses the channel context from `SM_CONNECT_IND`.
`MM_CHANNEL_PRE_SWITCH_IND` pauses station TX when firmware leaves that
context. A normal `MM_CHANNEL_SWITCH_IND` back to the context resumes TX.
This queue gating applies to associated surveys. RX continues to drain management and data records. After the immediate
scan confirmation, the transport can send data whenever the station is
on its home channel. Scan completion acknowledges the survey summary
independently of channel changes. The associated scan counts packet-loss
indications without dropping the link. Connection-loss and disconnect
indications still reach recovery.

The vendor FullMAC driver stops and starts the station queues in
`rwnx_msg_rx.c` at lines 59–111. It completes the scan separately at
lines 585–625. Its packet-loss handler at lines 363–381 reports the
loss to cfg80211. SunstoneOS follows those channel and notification rules
in `drivers/net/aic8800_wifi.c` and `drivers/net/aic8800_sdio_transport.c`.

After completion, `aic8800_transport_take_scan` copies the summary and
acknowledges it even if unrelated data I/O is in progress. This permits another scan. The summary distinguishes
the firmware's reported count from the count of accepted native results; the
worker does not assume that an eight-bit firmware count cannot wrap.

## Deadlines include completion and retained consumer work

Each command waits up to 6 s for its confirmation, the vendor's bound for SDIO
(`RWNX_80211_CMD_TIMEOUT_MS` in `rwnx_cmds.h`), and never past the admitted
overall deadline. The bound belongs to the chip and its firmware, so it is fixed
in the driver (`AIC8800_WIFI_CONFIRM_MS`) rather than taken from the run's
profile; the profile field that once held it is unused. A scan's immediate confirmation ends its command timeout while
the overall timeout continues through results and final completion. All work
must fit within the runtime receive lease.

A confirmation retains its active deadline through the transport's subsequent
clock observation. Changing to readiness/completion or clearing a command timer
cannot hide late completion. Monotonic-clock checks also apply during binding,
controller progress, and consumer backpressure.

Failures preserve the first error, calibration/MAC/version evidence, outgoing
request, partial transfer, received bytes, and held result. Terminal polling
performs no further backend access. There is no disposal API; external recovery
must quiesce the device before releasing its resources.

## Focused source and host evidence

[checks/aic8800-wifi.py](../checks/aic8800-wifi.py) verifies the pinned sources,
compiles their unmodified full-MAC headers with fixed-width host type shims,
and builds expected command structures outside Git. It extracts the power-table
initializer from the published platform source. Independent framing then produces
complete 512-byte expected packets, including CRC and zero padding.

The native packets match nine initialization commands, a binding request inserted
after version confirmation, and one passive scan. The integrated model uses the
real controller, card, codec, runtime, transport, and management worker under
address/undefined-behavior sanitizers. Its completed-firmware boundary is an
explicit model assumption; it does not execute firmware or replay its upload.

The lifecycle passed calibration/MAC/version retention, late-binding serialization,
foreign-interface result preservation, BSSID/SSID/RSSI decoding, backpressure,
summary acknowledgment, skipped malformed and oversized frames, nonzero final status,
missing confirmation, and partial transmission. A focused follow-up passes final
and intermediate confirmation deadlines that expire across a state transition.
The already-passing lifecycle and source transcript were reused.

Evidence is under `~/.cache/sunstoneos/evidence/radio-wifi-20261016/`:
`model/` holds the source structures/transcript; `model-corrected/` holds the
passing lifecycle; `completion-deadline/` holds the focused deadline check.
`aarch64/` records successful freestanding compilation of the changed Wi-Fi and
transport sources, with compiler commands and object hashes. `final-inputs.json`
records final file identities and which evidence applies. The earlier binding
vectors and unchanged SDIO/bootstrap/firmware evidence were reused.

```sh
python3 checks/aic8800-wifi.py \
  --reference-dir /path/to/pinned/aic8800_fdrv \
  --binding-vectors /path/to/verified/host/binding-vectors.bin \
  --evidence /path/outside/repository/radio-wifi-evidence
```

All source references use kernel revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`. The runner records complete source,
header, helper, transcript, and executable hashes. The source files and reference
helper remain outside Git, preserving the downloaded license/copyright notices.

The host cases in [the Wi-Fi model](../checks/aic8800-wifi.c) and
[the card settings check](../checks/card-wifi.c) cover masked request encoding,
wildcard probe flags and remembered-channel fallback. [The locale check](../checks/os-locale.c)
covers locale syntax, territory lookup and settings persistence.

## Board results cover passive scan, WPA2 and IPv4

Returning runs on port 3-1 demonstrated firmware start and binding, passive
scan, a protected WPA2-PSK CCMP link, DHCP, the first lwIP DNS query, and
TCP traffic. One deliberate-disconnect fixture reopened TCP after 2.506 s,
received 90 MB with no board receive drops, and returned after a clean shutdown.
These runs used the bring-up CE entropy source. Production entropy
qualification remains open. [Board records](evidence/radio.jsonl)

The owner responds to a lost link by withdrawing the IPv4 configuration and
failing open sockets with a link-loss result. TCP listeners remain bound. An
application must reopen a failed connection after the network has an address.
Recovery retires security state, backs off and first attempts the last BSSID
and channel. If the direct join fails, it scans for the configured network,
then repeats authentication and acquires a fresh DHCP lease or restores the
static address. External link-loss and scan fallback still need board trials.
[Recovery design](designs/radio-service-stages.md#link-loss-and-reassociation)

The OS stop closes admission and waits for the Bluetooth service to close
before requesting station shutdown. The station drains the accepted SDIO
transfer under an absolute deadline. The platform lowers PM1, stops the controller, masks
its interrupt and gates its clocks. If the radio enabled BLDO5, the platform
disables it and reads back the resulting state. CLDO1 and DCDC1 are shared and
remain under their existing owners. Wi-Fi shutdown readbacks do not establish
the state of the Bluetooth peer reset. [Power and stop sequence](radio-platform.md#shutdown-reads-back-every-step)

The timed card boot on port 3-3 demonstrated a 115 ms remembered-channel scan
and a reachable network 2.97 s after reset. It used a single remembered
channel without territory-enabled probing. Qualify the present multi-channel
shortcut with access points sharing an SSID and one moving channels. Capture
probe traffic both on channels enabled by the locale's territory and channels flagged
listen-only. [Boot records](evidence/radio.jsonl)

[rf]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/aicwf_8800d80.c
[main]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/rwnx_main.c
[tx]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/rwnx_msg_tx.c
[rx]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/rwnx_msg_rx.c
[messages]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/lmac_msg.h
