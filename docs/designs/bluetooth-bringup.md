# Bluetooth bring-up on the AIC8800D80

Stages 1 through 3 are board-qualified in
[docs/evidence/radio.jsonl](../evidence/radio.jsonl). They cover Reset and
identification (`1796889884602105660-0be27cca`), inquiry and passive Bluetooth
Low Energy (LE) scan (`1796890370817918806-f8e67c4c`), and an LE connection
with a Generic Attribute Profile (GATT) read (`1796904924722117037-595a496e`).

This document explains how the Orange Pi Zero 3W reaches the Bluetooth
controller inside its AIC8800D80 wireless module, how vendor firmware starts
it, how SunstoneOS opens and closes it on the shared radio owner task, and what
the board bring-up runs established. Vendor source citations use paths under
`~/.cache/sunstoneos/sources/`, where `aic8800/` abbreviates
`radio/kernel/drivers/net/wireless/aic8800/`.

## The controller speaks H4 over UART1 at 3,125,000 baud with RTS/CTS

The AIC8800D80 is a combined Wi-Fi and Bluetooth chip. Secure Digital Input
Output (SDIO) carries firmware upload and Wi-Fi traffic, while Universal
Asynchronous Receiver-Transmitter 1 (UART1) carries Bluetooth Host Controller
Interface (HCI) packets using H4 framing (one type byte prefixed to each HCI
packet).

| Fact | Value | Source |
| --- | --- | --- |
| Port | UART1, `0x02501000`, Generic Interrupt Controller (GIC) `INTID 35` | board device tree `board-kernel/sun60i-a733-orangepi-zero3w.dts:1343-1348`, `btlpm` node `uart_index = <0x1>` at 2976-2982 |
| Pins | PG6 TX, PG7 RX, PG8 RTS, PG9 CTS, function 2 | dts 549-553, `board-kernel/pinctrl-sun60iw2.c:1573-1604` |
| Port selection in firmware | `AICBT_BTPORT_UART` (2) | `aic8800/aic8800_bsp/aic_bsp_driver.h:355-359,413`, `aic_bsp_8800d80.c:326` |
| Baud | 3,125,000 default (vendor range 1,500,000 to 3,250,000) | `aic_bsp_driver.h:380-415`, `include/aic8800_firmware.h` |
| Flow control | Request to Send and Clear to Send (RTS/CTS) on | `aic_bsp_driver.h:387-390,416`, `aic_bsp_8800d80.c:328` |
| Framing | H4 | kernel configuration `board-kernel-config/linux-sun60iw2-current-a733.config.a95129bf:2638-2639` (`CONFIG_BT_HCIUART_H4=y`) |

UART baud and flow control are configured before the controller boots by
writing word 5 of the firmware's type-3 mode patch record over SDIO. SunstoneOS
defaults every OS image to 3,125,000 baud with RTS/CTS, leasing `APB_UART` from
`PERI0_600M_BUS` divided by 12 (50 MHz) and programming UART divisor `DLL = 1`
(50 MHz divided by 16 equals 3,125,000 baud with zero error). Measurement
builds can override `SUNSTONE_A733_BLUETOOTH_UART_BAUD` to another exact rate
such as 1,500,000 baud from the 24 MHz oscillator.

## The firmware load over SDIO starts Bluetooth; SunstoneOS already performs it

The vendor D80 bootstrap (`aic_bsp_8800d80.c:309-375`, `aicbt_init`) runs
before Wi-Fi starts. It uploads Bluetooth calibration data (ADID) and patch
code into module RAM, writes every address-value pair in the patch table
(`aic_bsp_driver.c:684-720`), and waits 500 µs after the power-on record
(`aic_bsp_driver.c:716-717`). The mode record receives nine host-supplied
values (`aic_bsp_driver.c:697-706`).

- **Hardware information pair (`1`, `0xffffffff`).** Matches the vendor's
  `hwinfo < 0` and `hwinfo` fields (`aic_bsp_driver.c:698-699`), instructing the
  firmware to read its own eFuse calibration data.
- **Bluetooth mode 5 (Wi-Fi and Bluetooth co-antenna).** Default for D80
  (`aic_bsp_driver.h:364-373`, `aic_bsp_8800d80.c:325`). The Orange Pi Zero 3W
  routes one antenna (`WL_BT_ANT`, schematic V1.2 sheet 14) to both radios, so
  firmware must arbitrate antenna time.
- **Port, baud, and flow control.** Select UART H4, the configured baud rate,
  and RTS/CTS flow control.
- **Low-power signalling enabled.** Permits controller sleep using the PM3 and
  PM4 wake lines while costing nothing when the host holds PM3 asserted.
- **Transmit power `0x6f2f`.** Sets the D80 minimum and maximum transmit power
  levels (`aic_bsp_driver.h:403`).

SunstoneOS performs this complete upload in
[drivers/net/aic8800_firmware.c](../../drivers/net/aic8800_firmware.c) during
every radio boot, populating word 5 from `AIC8800_BT_UART_DEFAULT_BAUD`
(3,125,000 baud by default). Board runs confirm all 2,880 patch-table pairs
written ([radio status](../status/radio.md)). Bluetooth therefore waits for the
radio session to reach firmware start confirmation with `bt_patch_applied` set.

No vendor-specific HCI command appears in the pinned sources. The board Linux
image attaches the controller with the generic H4 line discipline (`hciattach.c:1224-1280`),
which flushes the serial port and sends standard commands. SunstoneOS sends
only standard Bluetooth Core HCI commands.

## Power, reset and wake lines

- **Power (`PM1`, `WL_REG_ON`).** One enable line powers both Wi-Fi and
  Bluetooth. In Linux, the Bluetooth rfkill handler (`aic_bsp_main.c:288-296`)
  invokes the shared Wi-Fi power and firmware loader (`aicsdio.c:126-160,429`).
  Bluetooth stays powered for as long as the radio owner holds PM1 high, and
  the radio shutdown sequence (PM1 low, then `BLDO5` off) powers down both
  radios.
- **Reset (`PM2`, `bt_rst_n`, active low).** Named in the device tree
  (`dts:2965-2973`) and driven only by the generic Allwinner rfkill driver
  (`radio-platform/sunxi-bluetooth.c:101-107,310`), never by the AIC driver.
  Schematic V1.2 routes PM2 through 0 Ω resistors R61 (`BT_RST_N`) and R1130
  (`LPO`), so the fitted module's exact wiring of that net is unverified. Boot
  leaves PM2 disabled (function 15, no pull), and stage 1 proved the controller
  answers HCI Reset with PM2 untouched. SunstoneOS leaves PM2 unchanged and
  reports its observed function, pull, and level in `ss_bluetooth_status`.
- **Wake lines (`PM3` `BT_WAKE` and `PM4` `BT_HOST_WAKE`, active high).** Named
  `AP-WAKE-BT` and `BT-WAKE-AP` on schematic sheet 14 (`dts:2976-2982`). The
  vendor sleep driver (`aic8800_btlpm.c:600-606`) holds PM3 low for 20 ms and
  then drives it high when starting the host stack, asserts it before
  transmitting while sleeping, and treats PM4 edges as receive activity.
  SunstoneOS drives PM3 low for 20 ms, raises PM3 before sending HCI Reset,
  keeps PM3 high while UART1 is open, and leases PM4 as an input. Controller
  sleep during idle remains future power work.

## Coexistence with Wi-Fi is set in both firmwares

On the Bluetooth side, mode 5 in the SDIO mode record enables shared-antenna
arbitration. On the Wi-Fi side, `drivers/net/aic8800_wifi.c` sends
`MM_SET_COEX_REQ` when opening a station interface, matching Linux
(`aic8800_fdrv/rwnx_main.c:956-958`, `rwnx_msg_tx.c:894-921`). No HCI command
configures coexistence.

The 16-byte `MM_SET_COEX_REQ` payload (`aic8800_fdrv/lmac_msg.h:1403-1410`) has
six fields. Because the vendor driver leaves them undocumented, meanings beyond
the values sent by Linux are inferred from field names.

| Offset | Field | Vendor station value | Inferred role |
| --- | --- | --- | --- |
| 0 | `bt_on` | 1 (every call) | Bluetooth shares the antenna |
| 1 | `disable_coexnull` | 0 (1 for access point mode and before stop reset) | Controls null-data frames asking the access point to hold traffic while Bluetooth uses the antenna |
| 2 | `enable_nullcts` | 1 (0 for access point mode) | Enables Clear-to-Send-to-self protection reserving airtime for Bluetooth |
| 3 | `enable_periodic_timer` | 0 (every call) | Undocumented |
| 4 | `coex_timeslot_set` | 0 (every call) | Applies `coex_timeslot` when nonzero |
| 8, 12 | `coex_timeslot[2]` | never written | Undocumented units and direction |

No documented field exposes Synchronous Connection-Oriented (SCO or eSCO)
priority over Wi-Fi, so audio-versus-Wi-Fi slot arbitration stays inside the
two firmwares.

## The Bluetooth service is the module's second client on the radio owner

The radio owner task exclusively owns the AIC8800D80. Every default OS image
links the optional Bluetooth service ([apps/os/bluetooth.c](../../apps/os/bluetooth.c)),
which starts when an image links `ss_ble` or `ss_bluetooth_classic`, calls
`ss_bluetooth_declare`, or makes its first Bluetooth API call. Starting
Bluetooth opens the radio service to upload firmware. When USB Ethernet owns
the network, the [radio owner](../../apps/os/board-radio.c) keeps the module
powered after firmware startup without scanning for Wi-Fi networks. Otherwise
the owner runs the Wi-Fi stages selected by the radio profile.
Bluetooth is UART1's sole owner, and GIC `INTID 35` routes to the radio owner's
core ([apps/os/image-tables.c](../../apps/os/image-tables.c)). Bluetooth
headsets connect as Hands-Free peers of this service's HFP Audio Gateway
([include/sunstone_classic.h](../../include/sunstone_classic.h),
[bluetooth-hfp.md](../bluetooth-hfp.md)).

The Bluetooth service follows five steps on the radio owner task.

1. Wait until the radio session confirms firmware startup with the Bluetooth
   patch applied. Wi-Fi stages proceed independently when requested.
2. Lease the UART1 clock (plus shared `PLL_PERI0` and exclusive `APB_UART` when
   the configured baud exceeds 1,500,000, after verifying all seven main UARTs
   are gated and in reset), pins PG6 through PG9 (function 2, drive 0, no pull,
   matching `uart1_pins_active` in `dts:549-553`), PM3 (output low), and PM4
   (input). Release UART1 reset and configure 8N1 at the selected baud rate
   with automatic RTS/CTS through [drivers/uart/a733_uart.c](../../drivers/uart/a733_uart.c).
   If `APB_UART` cannot be leased or the controller fails to answer, startup
   fails without falling back to a lower baud rate and restores `APB_UART`.
3. Flush both UART1 FIFOs, hold PM3 low for 20 ms, and drive PM3 high.
4. Run `bt_h4` and `bt_hci` in deferred interrupt mode (`bt_h4_irq_enable`).
   `os_bluetooth_irq` masks `INTID 35` and wakes the radio owner, which runs
   bounded steps until idle and rearms `INTID 35`. The owner sleeps on active
   deadlines without polling.
5. On OS shutdown, disconnect open LE links, retire the Classic host, mask
   `INTID 35`, hold RTS to stop incoming audio, flush and drain UART1, assert
   reset, gate the clock, drive PM3 low, and release pins and clocks before the
   radio powers off the module.

After the six identification commands finish, the service sets the HCI event
mask, configures Classic or LE host tables as declared, installs its 22-slot
H4 receive pool, and publishes `SS_BLUETOOTH_READY` through
`ss_bluetooth_status`. The controller's own Bluetooth Device Address
(`BD_ADDR`) is reported only as `address_present` (0 or 1), and no peer address
is exported in status records. Applications use
[include/sunstone_ble.h](../../include/sunstone_ble.h)
([bluetooth-le-api.md](bluetooth-le-api.md)) for LE scanning, advertising,
connections, and GATT, and
[include/sunstone_classic.h](../../include/sunstone_classic.h)
([bluetooth-classic-api.md](bluetooth-classic-api.md)) for Classic inquiry and
profiles.

The core HCI commands used for identification, discovery, and LE link bring-up
follow Linux defaults (`net/bluetooth/hci_core.c:2480-2485`,
`hci_core.h:2484-2485`).

| Command | Parameters | Purpose |
| --- | --- | --- |
| Set Event Mask (`0x0c01`) | Default bits 0 through 44 plus LE Meta (bit 61), plus Classic or security bits as declared | Enables LE Meta events (advertising reports and LE connections), which the reset default leaves masked |
| Write Inquiry Mode (`0x0c45`) | Mode 1 (RSSI) or Mode 2 (Extended Inquiry Result) | Reports Received Signal Strength Indicator (RSSI) and Extended Inquiry Result (EIR) service universally unique identifiers (UUIDs) and names |
| Inquiry (`0x0401`) | General Inquiry Access Code `0x9e8b33`, duration in 1.28 s units, unlimited responses | Discovers nearby Classic BR/EDR devices |
| LE Set Scan Parameters (`0x200b`) | Passive or active, interval and window in 0.625 ms units (default `0x0012` = 11.25 ms), public own address | Continuous passive discovery when interval equals window |
| LE Set Scan Enable (`0x200c`) | Enable with controller duplicate filter, then disable at duration expiry | Starts and stops LE scanning |
| LE Read Buffer Size (`0x2002`) | None | Reports dedicated LE ACL packet length and credit count (zero would indicate shared BR/EDR buffers) |
| LE Create Connection (`0x200d`) | Scan interval and window `0x0060` (60 ms), peer address and type, default interval `0x0018` to `0x0028` (30 to 50 ms), latency 0, supervision timeout `0x002a` (420 ms) | Initiates an LE central connection |
| LE Create Connection Cancel (`0x200e`) | None | Cancels an open connection attempt at timeout |
| Disconnect (`0x0406`) | Reason `0x13` (remote user terminated connection) | Closes an active connection cleanly |

Host-to-controller LE frames use packet boundary `0b00` (LE-U start) and track
controller credits through `Number Of Completed Packets`. Shutdown waits up to
2 s (`HCI_DISCONN_TIMEOUT`) for link disconnection, and Attribute Protocol
(ATT) transactions enforce the 30 s timeout from Bluetooth Core 5.4 Vol 3 Part
F §3.3.3.

## Stages, each proven by one board run

Each bring-up run booted the returning radio image with `--radio-stage-limit 3`
(firmware upload and start confirmation without Wi-Fi association), approved
operating points, and zero storage writes. Firmware confirmation occurs about
16.7 s into a 60 s returning session ([radio status](../status/radio.md)).

**Stage 1, reset and identification (`1796889884602105660-0be27cca`, port
3-1).** The controller completed Reset, Read Local Version Information, Read
Local Supported Commands, Read Local Supported Features, Read Buffer Size, and
Read BD_ADDR within the 2 s per-command and 10 s total initialization bounds
(Linux `HCI_CMD_TIMEOUT` and `HCI_INIT_TIMEOUT`). It reported HCI and Link
Manager Protocol (LMP) version 13 (Bluetooth Core 5.4), `LE Supported
(Controller)` set, Classic ACL buffers of 1,021 bytes × 9, SCO buffers of 255
bytes × 4, a nonzero address, and zero unsolicited events. Identification
finished 38.3 ms after UART1 opened (20 ms of PM3 wake gap plus about 3 ms per
command). PM2 read function 15 (disabled), proving no PM2 drive is needed. The
board closed UART1 before module power-down and returned normally.

**Stage 2, scan (`1796890370817918806-f8e67c4c`, port 3-1).** A 10.24 s Classic
inquiry followed by a 10.24 s passive LE scan finished cleanly in 25.48 s of
launch time. Inquiry found zero discoverable BR/EDR peers, and the passive LE
scan received 61 reports from 16 distinct advertisers with peak RSSI from -90
to -31 dBm (nine between -80 and -71 dBm). No peer addresses or names left
board RAM. Because a passive scan sends no scan requests, the 45 repeated
reports from those 16 advertisers showed that the controller's internal
duplicate filter dropped older entries before 10.24 s elapsed.

**Stage 3, one LE connection (`1796904924722117037-595a496e`).** A host peer
driven through BlueZ D-Bus by `tools/bluetooth_peer.py` generated a random
128-bit service UUID, characteristic UUID, and 16-byte value, wrote them as a
48-byte board input, and advertised every 100 ms with no name. The board
located the peer by UUID across 10 reports, connected in 67 ms at a 50 ms
interval with zero latency, executed ATT Find By Type Value (120 ms) and Read
By Type (100 ms), matched all 16 bytes, and disconnected in 49 ms with reason
`0x16` (connection terminated by local host) and zero dropped frames.

Two hardware findings emerged from stage 3 and shaped the production LE host.

- **Supervision timeout override.** Although the host requested a 420 ms
  supervision timeout, the link settled at 3,000 ms with no Logical Link
  Control and Adaptation Protocol (L2CAP) signalling from the peer, showing the
  controller itself can override or update link parameters. The LE host now records both initial Connection Complete
  parameters and update counts.
- **Controller duplicate-filter capacity.** The scan saw 108 reports from 20
  advertisers (92 `ADV_IND` and 16 `ADV_NONCONN_IND`) with zero advertisers
  changing event type, confirming that the controller's duplicate filter holds
  fewer than 20 addresses. SunstoneOS therefore implements host-side duplicate
  filtering in `drivers/bluetooth/bt_unique.c` using the application's declared
  `scan_unique` table (`ss_ble_scan.unique`).
