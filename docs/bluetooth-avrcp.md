# Bluetooth media controls over AVRCP

The Audio/Video Remote Control Profile (AVRCP) worker sends and receives
media button commands over an authenticated Classic Bluetooth connection.
Its controller sends one press or release and reports the peer's response.
Its target calls the application for play, pause, track navigation and
other media buttons. The application supplies the actions for those
buttons. [Interface](../include/bt_avrcp.h)

The worker uses the Audio/Video Control Transport Protocol (AVCTP) on
L2CAP PSM 0x17. Each worker holds one channel on the application-selected
ACL link. It binds the channel to the L2CAP generation and rechecks the
link's authorization before processing commands or completing requests.
The owner advances L2CAP and then calls the worker. The worker supplies
its next deadline so the owner can wait for an interrupt or a timer.
[Implementation](../drivers/bluetooth/bt_avrcp.c)

A controller request completes only when the transaction label, operation
and press or release bit match. A timeout closes the channel so a late
response cannot complete another request. The target also answers Unit
Info and Subunit Info. The worker supports single AVCTP packets and
operand-free media button operations. Browsing, metadata and absolute
volume remain unsupported.

The command codec adapts Zephyr v4.2.1 AVCTP and AVRCP under Apache-2.0.
The source files run in the SunstoneOS Bluetooth owner task.
[Source pins](../sources.lock.json)

The host check opens the channel in both directions over the native
UART, HCI, ACL and L2CAP workers. It checks press and release responses,
invalid profiles, transaction matching, timeout closure and revocation.
Physical peer interoperability remains unqualified.
[Check](../checks/bt-avdtp.py)
