# Bluetooth bring-up on the AIC8800D80

Status: **stages 1 to 3 board-qualified** (reset and identification, run
`1796889884602105660-0be27cca`; inquiry and passive LE scan, run
`1796890370817918806-f8e67c4c`; one LE connection to this host's adapter and
one GATT read, run `1796904924722117037-595a496e`).

This document is for driver developers and the board coordinator. It states how
the Orange Pi Zero 3W reaches the Bluetooth controller of its AIC8800D80 module,
what the vendor software does to start it, how SunstoneOS starts it on the
module that the Wi-Fi radio owner already powers, and the board run that proves
each stage. Vendor sources are cited by path under
`~/.cache/sunstoneos/sources/`; `aic8800/` stands for
`radio/kernel/drivers/net/wireless/aic8800/`.

## The controller speaks H4 over UART1 at 3,125,000 baud with RTS/CTS

The host stack reaches the controller through the HCI UART transport (H4): each
HCI packet is sent with a one-byte type indicator over a plain UART. SDIO
carries only the firmware load.

| Fact | Value | Source |
| --- | --- | --- |
| Port | UART1, `0x02501000`, GIC INTID 35 | board device tree `board-kernel/sun60i-a733-orangepi-zero3w.dts:1343-1348`; `btlpm` node `uart_index = <0x1>` at 2976-2982 |
| Pins | PG6 TX, PG7 RX, PG8 RTS, PG9 CTS, function 2 | dts 549-553; `board-kernel/pinctrl-sun60iw2.c:1573-1604` |
| Port selection in firmware | `AICBT_BTPORT_UART` (2) | `aic8800/aic8800_bsp/aic_bsp_driver.h:355-359,413`; `aic_bsp_8800d80.c:326` |
| Baud | 3,125,000 default (vendor range 1,500,000 to 3,250,000) | `aic_bsp_driver.h:380-415`; `include/aic8800_firmware.h` |
| Flow control | RTS/CTS on | `aic_bsp_driver.h:387-390,416`; `aic_bsp_8800d80.c:328` |
| Framing | H4 | kernel configuration `board-kernel-config/linux-sun60iw2-current-a733.config.a95129bf:2638-2639` (`CONFIG_BT_HCIUART_H4=y`) |

The UART settings are not negotiated over HCI. The host writes them into word 5
of the firmware's type-3 mode patch record before the controller starts (next
section). SunstoneOS defaults every OS image to 3,125,000 baud with flow
control, leasing `APB_UART` from `PERI0_600M_BUS` divided by 12 (50 MHz) and
dividing by 16 (DLL = 1) for zero baud error. `SUNSTONE_A733_BLUETOOTH_UART_BAUD`
overrides the rate for measurement (such as 1,500,000 baud from a 24 MHz clock).

## The firmware load over SDIO starts Bluetooth; SunstoneOS already performs it

The vendor's D80 bootstrap (`aic_bsp_8800d80.c:309-375`, `aicbt_init`) runs
before the Wi-Fi firmware starts. It uploads the Bluetooth ADID data and patch
code to the controller's RAM, then writes every address/value pair of the patch
table (`aic_bsp_driver.c:684-720`). One table record, the mode record, receives
nine values from the host (`aic_bsp_driver.c:697-706`): a hardware-information
pair, the coprocessor mode, the Bluetooth mode, the port, the baud, flow
control, low-power signalling and the transmit power. After the power-on record
the vendor waits 500 µs (`aic_bsp_driver.c:716-717`).

SunstoneOS performs the same load in every radio run that reaches the firmware
stage (`drivers/net/aic8800_firmware.c`), with word 5 set from the configured
Bluetooth baud (`AIC8800_BT_UART_DEFAULT_BAUD`, 3,125,000 baud by default).
Board runs already confirm it: every firmware-stage record reports all 2,880
table pairs written ([radio status](../status/radio.md)). Bluetooth therefore
needs no firmware step of its own; it needs the radio session to have passed
firmware start confirmation with the Bluetooth patch applied.

Each mode value has a purpose:

- **Bluetooth mode 5, Wi-Fi/Bluetooth co-antenna** (`aic_bsp_driver.h:364-373`,
  default for D80 at `aic_bsp_8800d80.c:325`). The board has one antenna for
  both radios (schematic V1.2 sheet 14, module pin `WL_BT_ANT`), so the
  firmware must share it.
- **Port, baud and flow control**: they select the transport above.
- **Low-power signalling on**: the controller may sleep and use the wake lines
  below. It saves power and costs nothing while the host holds the controller
  awake.
- **Transmit power `0x6f2f`** (`aic_bsp_driver.h:403`): the D80's minimum and
  maximum power levels.
- **Hardware information pair (1, `0xffffffff`)**: the vendor writes
  `hwinfo < 0` and `hwinfo` (`aic_bsp_driver.c:698-699`), which tells the
  firmware to use its own efuse data.

No vendor-specific HCI command appears in the pinned sources. The board's
Linux image attaches the controller with the generic H4 line discipline; the
cached `hciattach.c` has no AIC entry, and its generic path flushes the tty
and sends standard commands (`radio/build/external/cache/sources/hcitools/hciattach.c:1224-1280`).
SunstoneOS uses only standard HCI commands.

## Power, reset and wake lines

**Power.** The module has one power-on line for both radios: WL_REG_ON on PM1.
The vendor's Bluetooth rfkill handler (`aic_bsp_main.c:288-296`) calls
`aicbsp_set_subsys`, which powers the module through the Wi-Fi power call and
runs the shared firmware load (`aicsdio.c:126-160,429`). Bluetooth therefore
lives exactly as long as the radio owner keeps PM1 high. SunstoneOS adds no
supply, rail or PM1 write for Bluetooth, and the radio's vendor-order shutdown
(PM1 low, then BLDO5 off) also stops Bluetooth.

**Reset (PM2).** The device tree names PM2 `bt_rst_n`, active low
(dts 2965-2973). Only the generic Allwinner Bluetooth rfkill driver drives it:
low at probe, high 10 ms after its power-on (`radio-platform/sunxi-bluetooth.c:101-107,310`).
The AIC driver never touches it. The schematic routes the same net to the
module's `BT_RST_N` through R61 and to `LPO` through R1130, both 0 Ω, and the
installed module's use of that pin is unknown. Boot leaves PM2 disabled
(function 15, no pull), and the controller answers HCI Reset with PM2 in that
state (stage 1 result below), so SunstoneOS leaves PM2 alone and records its
configuration in the stage 1 result.

**Host wakes Bluetooth (PM3, BT_WAKE, active high)** and **Bluetooth wakes host
(PM4, BT_HOST_WAKE, active high)** (dts 2976-2982; schematic sheet 14 nets
`AP-WAKE-BT` and `BT-WAKE-AP`). With low-power signalling on, the vendor's
sleep driver deasserts PM3 at probe (`aic8800/aic8800_btlpm/aic8800_btlpm.c:968`),
deasserts then asserts it with a 20 ms gap when the host stack starts
(`aic8800_btlpm.c:600-606`), asserts it before any transmit while the
controller sleeps (`aic8800_btlpm.c:327-337`), and treats a PM4 edge as receive
activity (`aic8800_btlpm.c:301-310,607-609`). SunstoneOS drives PM3 low, waits
20 ms, then drives it high before the first command, and holds it high while
the UART is open; PM4 is an input. Letting the controller sleep (PM3 low when
idle, PM4 edge interrupt to wake the owner) is later power work.

## Coexistence with Wi-Fi is set in both firmwares

The Bluetooth side is the co-antenna mode in the mode record. The Wi-Fi side is
`MM_SET_COEX_REQ` with Bluetooth on and null-CTS protection on, which the vendor
sends when a station interface opens (`aic8800/aic8800_fdrv/rwnx_main.c:956-958`,
`rwnx_msg_tx.c:894-921`). SunstoneOS's Wi-Fi start already sends that message
with the same values (`drivers/net/aic8800_wifi.c`, case `COEX`). No HCI command
configures coexistence.

The message (`aic8800_fdrv/lmac_msg.h:1403-1410`, 16 bytes with the padding
before the two words) has six fields. The vendor driver gives none of them a
comment, so each meaning below past "what the vendor sends" is read from the
field's name and is not confirmed:

| Offset | Field | Vendor station value | Meaning |
|---|---|---|---|
| 0 | `bt_on` | 1 (every call) | Bluetooth shares the antenna |
| 1 | `disable_coexnull` | 0 (1 for an access point, and before the reset at stop) | By name, turns off the null-data frames with which a station asks its access point to hold traffic while Bluetooth has the antenna |
| 2 | `enable_nullcts` | 1 (0 for an access point) | By name, CTS-to-self that reserves the medium for Bluetooth |
| 3 | `enable_periodic_timer` | 0 (every call) | Not described |
| 4 | `coex_timeslot_set` | 0 (every call) | By name, applies `coex_timeslot` |
| 8, 12 | `coex_timeslot[2]` | never written | Not described: no unit, and no side named |

No field names SCO or eSCO, and no vendor call sets the time-slot fields, so
this message gives no documented way to raise eSCO's priority over Wi-Fi. The
controller's own arbitration of SCO slots against Wi-Fi is inside the two
firmwares.

## The Bluetooth service is the module's second client on the radio owner

The AIC8800 module has one owner, the radio owner task. Every OS image links
the Bluetooth service, and a session
starts it when the application declares the bluetooth device
(`SS_DEVICE_BLUETOOTH`, bit 13, `--device bluetooth`). Either the bluetooth
device or the radio device grants the radio owner (the radio workload in the
board prefix). Without the radio device the Wi-Fi station stays off: the
session's radio profile stops at the firmware stage (stage limit 3), which
`apps/os/radio.c` requires then, and `tools/session.py` and
`tools/board_images.py` write. The Bluetooth service is UART1's only owner in
the OS image, and the UART1 interrupt goes to it on the radio owner's core
(`apps/os/image-tables.c`). The headset library that also drove UART1 was
retired on 2026-12-13: a Bluetooth headset is a Hands-Free peer of this
service's HFP gateway (`include/sunstone_classic.h`, [HFP](../bluetooth-hfp.md)),
and the session decode refuses the old headset device in every session. The
Bluetooth service (`apps/os/bluetooth.c`) runs on the radio owner task as the
module's second client:

1. It waits until the radio session reports firmware start confirmation with
   the Bluetooth patch applied. The Wi-Fi stages continue independently.
2. It takes the UART1 clock lease (and for rates above 1,500,000 baud, a shared
   `PLL_PERI0` lease and an exclusive `APB_UART` lease after verifying all
   main UARTs are gated and in reset) and the pins PG6 to PG9 (function 2,
   drive level 0 and no pull, as the board's `uart1_pins_active` sets them, dts
   549-553) and PM3 (output) and PM4 (input) from the board pin manager. It
   brings UART1 out of reset and configures the selected rate (3,125,000 baud
   by default), eight data bits, no parity, one stop bit and automatic RTS/CTS
   through the UART driver (`drivers/uart/a733_uart.c`). If `APB_UART` cannot
   be leased or the controller does not answer, startup fails without a silent
   fallback and restores `APB_UART` on teardown.
3. It flushes both FIFOs, as `hciattach` does before its first command, then
   drives the PM3 sequence above.
4. The existing H4 transport and HCI worker (`drivers/bluetooth/bt_h4.c`,
   `bt_hci.c`) run in their interrupt mode: the UART1 interrupt masks its line
   and notifies the radio owner, the owner runs HCI steps until no progress
   remains, then rearms the line. Nothing polls; the owner's wait includes the
   HCI command deadline.
5. On return, the service closes before the radio shuts the module down: the
   radio's shutdown waits until UART1 is masked, drained, in reset and gated,
   its pins and clock are returned, and PM3 is low again.

After identification the service sets the event mask and reads the LE buffers
(LE Read Buffer Size), then reports ready. Applications read the controller's
state with `ss_bluetooth_status()`. The controller's own BD_ADDR is reported
only as present or absent, and no peer address is reported.

The application calls named in this section and the next are the bring-up's;
[bluetooth-le-api.md](bluetooth-le-api.md) replaces them.

Discovery runs on the same owner. `ss_bluetooth_scan()` starts either a BR/EDR
inquiry or a passive LE scan, and the application takes each response with
`ss_bluetooth_report()`: kind, address type, LE event type, RSSI, address and,
for LE, the advertising data (at most 31 bytes, the legacy limit). The HCI
commands and their values, each with its purpose:

| Command | Value | Purpose |
| --- | --- | --- |
| Set Event Mask (0x0c01), once per controller, before ready | default bits 0 to 44 plus LE Meta (bit 61) | LE advertising reports and LE connection events arrive inside LE Meta events, which the default mask leaves off |
| Write Inquiry Mode (0x0c45) | 1, results with RSSI | the RSSI of each responder without the names that extended results carry |
| Inquiry (0x0401) | General Inquiry Access Code 0x9e8b33, length from the request in 1.28 s units, unlimited responses | general discovery of BR/EDR devices |
| LE Set Scan Parameters (0x200b) | passive, interval and window 0x0012 (11.25 ms), public own address, no filter | Linux's values for the LE General Discovery Procedure (`hci_core.h:2484-2485`); equal interval and window scan continuously |
| LE Set Scan Enable (0x200c) | enable with the controller's duplicate filter, then disable at the requested end | one report per advertiser, as Linux's discovery does |

Inquiry results with RSSI are 14-byte entries, or 15 where a controller adds the
page scan mode, as Linux accepts both. The owner hands reports to the
application through a ring of 64 entries. A full ring leaves the next event in
the H4 record pool; when the pool is full the UART stops reading and automatic
RTS holds the controller, so a slow application delays reports without losing
any. An application that stops taking reports fails the scan's next command at
its 2 s bound.

One LE link in the central role runs on the same owner
(`drivers/bluetooth/bt_le.c`, the HCI worker's ACL owner). The application
connects with `ss_bluetooth_connect()` to an address from an LE report and is
the ATT client through `ss_bluetooth_att_request()` and
`ss_bluetooth_att_response()`, one request at a time. The service keeps the
ATT_MTU at 23, the LE default, so every L2CAP frame fits one 27-byte ACL packet
in each direction. It answers what the peer sends on its own: the peer's ATT
requests (Exchange MTU with 23; Attribute Not Found for discovery, since this
host has no attributes; Invalid Handle for reads and writes; Request Not
Supported otherwise), a Connection Parameter Update Request (rejected: the
central keeps its parameters), a Pairing or Security Request (Pairing Failed,
Pairing Not Supported: this host does no pairing yet) and indications
(confirmed). The commands, each with its purpose:

| Command | Value | Purpose |
| --- | --- | --- |
| LE Read Buffer Size (0x2002), once, before ready | none | the LE ACL packet length and count; a count of 0 means LE shares the BR/EDR buffers |
| LE Create Connection (0x200d) | scan interval and window 0x0060 (60 ms), the advertiser's address and type, public own address, connection interval 0x0018 to 0x0028 (30 to 50 ms), latency 0, supervision timeout 0x002a (420 ms) | Linux's defaults (`hci_alloc_dev`, `net/bluetooth/hci_core.c:2480-2485`); the timeout exceeds the 100 ms that the interval requires |
| LE Create Connection Cancel (0x200e) | none | ends an attempt at the application's bound |
| Disconnect (0x0406) | reason 0x13, remote user terminated connection | the application's disconnect and the service's close |

The host sends each frame as an LE-U start packet (packet boundary 0b00, the
only start a host may send on LE-U) and counts the controller's buffers with
Number Of Completed Packets. A close disconnects the link first, for at most
Linux's `HCI_DISCONN_TIMEOUT` of 2 s, and an ATT request without its response
within the 30 s transaction timeout disconnects the link.

## Stages, each proven by one board run

Each run uses the radio station's returning image with radio stage limit 3
(firmware upload and start confirmation), the approved voltage and clock
points, and no storage write. The firmware is confirmed about 16.7 s into the
session ([radio status](../status/radio.md)); a returning session lasts 60 s.

**Stage 1: reset and identification.** The service sends HCI Reset, Read Local
Version Information, Read Local Supported Commands, Read Local Supported
Features, Read Buffer Size and Read BD_ADDR, each matched to its Command
Complete. The application `apps/bluetooth-check` waits for the radio status and
the Bluetooth status and returns both (`apps/bluetooth-check/host.py` decodes
them). The result records the HCI and LMP versions and revisions, the
manufacturer, the feature and supported-command bits, the buffer sizes, whether
a nonzero address was read, and the PM2 configuration. Prediction: each command
completes within 10 ms of the previous one; the HCI version is 5.0 or later; the
LE Supported (Controller) feature bit is set. Bounds: each command and each
partial frame has Linux's command timeout of 2 s, and the whole identification
Linux's initialization timeout of 10 s (`include/net/bluetooth/hci.h:442-443`).
A controller that answers returns the run by about 25 s; one that never answers
fails the first command 2 s after the PM3 sequence, about 19 s into the
session.

Result (run `1796889884602105660-0be27cca`, port 3-1): ready with no fault.
HCI and LMP version 13 (Core 5.4), LE Supported (Controller) set, ACL buffers
1,021 bytes × 9, SCO 255 bytes × 4, a nonzero address, no unsolicited event.
Identification ended 38.3 ms after UART1 opened; 20 ms of that is the BT_WAKE
gap, so the six commands took about 3 ms each. PM2 read function 15 (I/O
disabled), so the controller runs without any drive on PM2. The return was
normal, with UART1 closed before the module powered down.

**Stage 2: scan.** `apps/bluetooth-check` runs an inquiry and then a passive
LE scan, each for 10.24 s (Linux's `DISCOV_BREDR_INQUIRY_LEN` and
`DISCOV_LE_TIMEOUT`). Its result counts the reports and the distinct responders
of each kind and keeps a histogram of each responder's strongest RSSI in 10 dB
bins. The application compares addresses only in its own memory and clears
them before it finishes; the result and the evidence carry no address or name.

Result (run `1796890370817918806-f8e67c4c`, port 3-1): both scans done with no
fault. The inquiry completed with status 0 and found no discoverable BR/EDR
device. The LE scan delivered 61 reports from 16 distinct advertisers, none
without RSSI; their strongest RSSI ranged from -90 to -31 dBm, nine of them
between -80 and -71 dBm. The image's launch phase took 25.48 s against
stage 1's 5.00 s: the two 10.24 s scans. The return was normal.

The 61 reports from 16 advertisers are 45 more than one per advertiser. The
scan was passive (LE Set Scan Parameters type 0), so the controller sent no scan
requests and no scan response reached the host: every report is an advertising
PDU. Advertisers are told apart by address and address type, so an advertiser
that rotated its resolvable private address during the scan counts as a second
advertiser, not as a repeat; rotation raises the advertiser count and cannot
explain the 45. Each of them repeats an address already reported. The
specification calls a report for an address already reported while scanning
stays enabled a duplicate, whatever its PDU type or data (Core 5.4 Vol 6 Part B
4.4.3.5), so the controller's duplicate filter did not hold all 16 advertisers
for 10.24 s. Two causes fit the counts: a filter table smaller than 16 that
forgets addresses and reports them again, or a filter keyed on the event type as
well as the address. Stage 2 kept neither the event type nor the reports per
advertiser, so its data cannot separate the two. Stage 3's scan keeps reports by
event type and address type, advertisers by their number of reports, and the
advertisers reported with more than one event type.

**Stage 3: one connection.** The peer is this host's own adapter, driven
through BlueZ's D-Bus API by `tools/bluetooth_peer.py` without root. For each
run the tool draws a random 128-bit service UUID, a characteristic UUID and a
16-byte value, writes them as the run's 48-byte input, registers a GATT
service with one readable characteristic holding the value, and advertises
connectable and undirected every 100 ms with the service UUID and no name. The
board finds the advertiser by the UUID, so the run's configuration, result and
evidence hold no address or name.

`apps/bluetooth-check` scans passively for 10.24 s, connects to the first
connectable advertiser that lists the service, finds the service's handle range
with ATT Find By Type Value, reads the characteristic by its UUID with ATT Read
By Type (GATT's Read Using Characteristic UUID), compares the value with the
input, disconnects and waits for Disconnection Complete. Prediction: the link
connects within 1 s of the request; both ATT transactions succeed within a few
connection intervals (30 to 50 ms each); the value matches; Disconnection
Complete reports reason 0x16 (connection terminated by local host); the peer
records one read, one connection and one disconnection. Bounds: the attempt has
Linux's `HCI_LE_CONN_TIMEOUT` of 20 s and each ATT transaction 30 s, both inside
the application's grant, so a stall fails the run cleanly at the grant's end.
Budget: ready about 16.8 s into the session, the scan to about 27.1 s, the link
done by about 29 s, a launch phase of about 16 s against stage 2's 25.48 s.

Result (run `1796904924722117037-595a496e`): the launch phase took 15.77 s. The
scan heard the peer 10 times. The link connected 67 ms after the request, at a
50 ms interval with latency 0. Find By Type Value took 120 ms and Read By Type
100 ms, about two intervals each, and the value matched. Disconnection Complete
came 49 ms after the request with reason 0x16, and no frame was dropped. Two
predictions missed. The link ended with a 3000 ms supervision timeout instead
of the 420 ms requested, and the run's records cannot say which side set it:
the status kept only the link's last parameters, with no count of LE Connection
Update Complete events. The records do narrow it. No L2CAP signalling arrived,
so the peer's host did not ask. A peer's link-layer request (Core 5.4 Vol 6
Part B 5.1.7.2) for a timeout other than the 420 ms this host gave must reach
the host, and with the LE Remote Connection Parameter Request event masked, as
it is by default, the central's link layer must reject it. A conforming
controller therefore either set 3000 ms in Connection Complete itself or
started an update of its own. The status now also keeps the parameters that
LE Connection Complete reported and the number of successful updates, which
the next run decodes as `at_connection` and `updates`. The peer
tool's count record is missing: its process ended before writing it, and both
of its exit paths wrote the record when tested afterwards.

The scan also settles the repeated reports of stage 2. It heard 108 reports
from 20 advertisers (92 ADV_IND and 16 ADV_NONCONN_IND), and no advertiser was
reported under two event types. A filter keyed on the event type would not
repeat an advertiser that keeps one type, so the controller's duplicate filter
forgets addresses: its table holds fewer than the 20 advertisers heard.
The host therefore filters duplicates itself for a scan that asks for it
(`ss_bluetooth_scan_unique`, `drivers/bluetooth/bt_unique.c`): a table that the
application supplies holds each delivered advertiser's address and address
type, and a report whose pair is already in it is dropped and counted.
bluetooth-check scans that way, so its next run reports each advertiser once
and counts the controller's repeats as `repeats_dropped`.
