# Bluetooth media controls over AVRCP

The Audio/Video Remote Control Profile (AVRCP) worker in
[drivers/bluetooth/bt_avrcp.c](../drivers/bluetooth/bt_avrcp.c) (interface in
[include/bt_avrcp.h](../include/bt_avrcp.h)) sends and receives media panel
button commands over an authenticated Bluetooth Classic connection. As a
controller, `bt_avrcp_send` transmits one button press or release and reports
the peer's result (`BT_AVRCP_ACCEPTED`, `BT_AVRCP_REJECTED`,
`BT_AVRCP_NOT_IMPLEMENTED`, `BT_AVRCP_DISCONNECTED`, or `BT_AVRCP_TIMED_OUT`)
through its `completed` callback. As a target, it invokes the application's
`operate` callback for operand-free panel operations (`BT_AVRCP_VOLUME_UP`,
`BT_AVRCP_VOLUME_DOWN`, `BT_AVRCP_MUTE`, `BT_AVRCP_PLAY`, `BT_AVRCP_STOP`,
`BT_AVRCP_PAUSE`, `BT_AVRCP_REWIND`, `BT_AVRCP_FAST_FORWARD`, `BT_AVRCP_EJECT`,
`BT_AVRCP_NEXT`, and `BT_AVRCP_PREVIOUS`).

AVRCP runs over the Audio/Video Control Transport Protocol (AVCTP) on Logical
Link Control and Adaptation Protocol (L2CAP) Protocol/Service Multiplexer
(`BT_AVRCP_PSM = 0x17`). Each `struct bt_avrcp` instance owns one channel on
the selected Asynchronous Connection-Less (ACL) link, binds it by L2CAP channel
generation through `bt_avrcp_admit`, and rechecks link authorization before
handling commands or completing requests. In the integrated OS,
[apps/os/bluetooth-classic-audio.c](../apps/os/bluetooth-classic-audio.c)
configures the AVRCP 1.6.3 §6.2 `T_RCP(100)` response timeout (100 ms), steps
L2CAP first, calls `bt_avrcp_pump`, and feeds `bt_avrcp_deadline` into the
radio owner's event-driven sleep deadline.

A controller request completes only when the peer's reply matches the active
transaction label, panel operation, and press or release bit. On timeout, the
worker closes the L2CAP channel so a late reply cannot satisfy a subsequent
command. As a target, the worker also answers `Unit Info` and `Subunit Info`
commands and returns `NOT IMPLEMENTED` for unhandled command types. It supports
single-packet AVCTP frames and operand-free panel commands, leaving media
browsing, metadata transfer, and absolute volume unsupported.

The AVCTP and AVRCP command codec adapts Zephyr v4.2.1 under Apache-2.0
([source pins](../sources.lock.json)) and runs inside the SunstoneOS radio
owner task.

Host checks in [checks/bt-avdtp.py](../checks/bt-avdtp.py) and
`checks/bt-avrcp.c` exercise both channel directions over the real Universal
Asynchronous Receiver-Transmitter (UART), Host Controller Interface (HCI), ACL,
and L2CAP workers, covering press and release responses, invalid profiles,
transaction matching, timeout closure, 100 ms reply deadlines up to L2CAP
acceptance, and security revocation. On the board, case 5 of `bluetooth-check`
qualified the AVRCP controller against an emulated BlueZ player (two accepted
Play press and release responses producing one Play call on the peer in
[docs/evidence/radio.jsonl](evidence/radio.jsonl)), while physical AVRCP device
interoperability remains open.
