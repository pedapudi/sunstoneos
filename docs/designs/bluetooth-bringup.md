# Bluetooth bring-up on the AIC8800D80

Status: **stages 1 and 2 board-qualified** (reset and identification, run
`1796889884602105660-0be27cca`; inquiry and passive LE scan, run
`1796890370817918806-f8e67c4c`). Stage 3 (one connection) waits for a peer
device that the owner chooses.

This document is for driver developers and the board coordinator. It states how
the Orange Pi Zero 3W reaches the Bluetooth controller of its AIC8800D80 module,
what the vendor software does to start it, how SunstoneOS starts it on the
module that the Wi-Fi radio owner already powers, and the board run that proves
each stage. Vendor sources are cited by path under
`~/.cache/sunstoneos/sources/`; `aic8800/` stands for
`radio/kernel/drivers/net/wireless/aic8800/`.

## The controller speaks H4 over UART1 at 1,500,000 baud with RTS/CTS

The host stack reaches the controller through the HCI UART transport (H4): each
HCI packet is sent with a one-byte type indicator over a plain UART. SDIO
carries only the firmware load.

| Fact | Value | Source |
| --- | --- | --- |
| Port | UART1, `0x02501000`, GIC INTID 35 | board device tree `board-kernel/sun60i-a733-orangepi-zero3w.dts:1343-1348`; `btlpm` node `uart_index = <0x1>` at 2976-2982 |
| Pins | PG6 TX, PG7 RX, PG8 RTS, PG9 CTS, function 2 | dts 549-553; `board-kernel/pinctrl-sun60iw2.c:1573-1604` |
| Port selection in firmware | `AICBT_BTPORT_UART` (2) | `aic8800/aic8800_bsp/aic_bsp_driver.h:355-359,413`; `aic_bsp_8800d80.c:326` |
| Baud | 1,500,000 | `aic_bsp_driver.h:415`; `aic_bsp_8800d80.c:327` |
| Flow control | RTS/CTS on | `aic_bsp_driver.h:387-390,416`; `aic_bsp_8800d80.c:328` |
| Framing | H4 | kernel configuration `board-kernel-config/linux-sun60iw2-current-a733.config.a95129bf:2638-2639` (`CONFIG_BT_HCIUART_H4=y`) |

The UART settings are not negotiated over HCI. The host writes them into the
firmware's mode record before the controller starts (next section), so the
controller comes up at 1,500,000 baud with flow control. A 24 MHz UART clock
divided by 16 gives exactly 1,500,000 baud with a divisor of 1.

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
stage (`drivers/net/aic8800_firmware.c:135-170`), with the same mode values
(`aic8800_firmware.c:138`: `{1, 0xffffffff, 0, 5, 2, 1500000, 1, 1, 0x6f2f}`).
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
with the same values (`drivers/net/aic8800_wifi.c:192-193`). No HCI command
configures coexistence.

## The Bluetooth service is the module's second client on the radio owner

The AIC8800 module has one owner, the radio owner task. Every radio station
image (`SUNSTONE_A733_OS_RADIO_SCAN`) links the Bluetooth service, and a session
starts it when the application declares the bluetooth device
(`SS_DEVICE_BLUETOOTH`, bit 13, `--device bluetooth`), which needs the radio
device. The headset service also drives UART1, so the session admission grants
the bluetooth device or the headset, never both (`apps/os/session.c`), and the
UART1 interrupt goes to whichever the session granted
(`apps/os/image-tables.c`). The Bluetooth service (`apps/os/bluetooth.c`) runs
on the radio owner task as the module's second client:

1. It waits until the radio session reports firmware start confirmation with
   the Bluetooth patch applied. The Wi-Fi stages continue independently.
2. It takes the UART1 clock lease and the pins PG6 to PG9 (function 2, drive
   level 0 and no pull, as the board's `uart1_pins_active` sets them, dts
   549-553) and PM3 (output) and PM4 (input) from the board pin manager, brings UART1 out of
   reset and configures 1,500,000 baud, eight data bits, no parity, one stop
   bit and automatic RTS/CTS through the UART driver (`drivers/uart/a733_uart.c`).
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

Applications read the controller's state with `ss_bluetooth_status()`. The
controller's own BD_ADDR is reported only as present or absent.

Discovery runs on the same owner. `ss_bluetooth_scan()` starts either a BR/EDR
inquiry or a passive LE scan, and the application takes each response with
`ss_bluetooth_report()`: kind, address type, LE event type, RSSI and address.
The HCI commands and their values, each with its purpose:

| Command | Value | Purpose |
| --- | --- | --- |
| Set Event Mask (0x0c01), once per controller | default bits 0 to 44 plus LE Meta (bit 61) | LE advertising reports arrive inside LE Meta events, which the default mask leaves off |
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

**Stage 3: one connection.** This stage needs a peer device that the owner
chooses and controls. Connecting to a device found in the scan would touch
equipment that belongs to someone else, so the stage waits for that choice.
