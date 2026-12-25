# Bluetooth shutdown and return

Bluetooth shutdown runs as part of the OS quiesce sequence on the shared radio
owner task ([apps/os/bluetooth.c](../../apps/os/bluetooth.c),
[apps/os/bluetooth-classic.c](../../apps/os/bluetooth-classic.c), and
[apps/os/radio.c](../../apps/os/radio.c)). Before the radio owner powers down
the AIC8800D80 module, it disconnects active Bluetooth links, retires Classic
protocol workers, resets the Host Controller Interface (HCI), drains and resets
Universal Asynchronous Receiver-Transmitter 1 (UART1), drives the host wake pin
PM3 low, and releases its pin and clock leases.

## Retirement and ownership

The Bluetooth service registers one quiesce step (`OS_QUIESCE_BLUETOOTH`,
`OS_QUIESCE_DEVICES`) during `os_bluetooth_start`. When the OS stops or
returns to Allwinner boot ROM USB mode (FEL), `quiesce_step` sets
`bt.close_wanted` and wakes the radio owner task without performing any
hardware I/O in the supervisor callback. The radio
shutdown in [apps/os/radio.c](../../apps/os/radio.c) waits until
`os_bluetooth_closed()` reports `1` (closed) before removing module power. If
teardown cannot drain UART1 or release its leases, `os_bluetooth_closed()`
returns `-1` (`RETAINED`) and `quiesce_step` records a quiesce fault.

Shutdown follows a strict top-down order on the radio owner task.

1. **Bluetooth Low Energy (LE) links.** If any LE link, pending rejection, or
   advertising procedure is active, the owner disconnects every open LE link
   (`bt_le_disconnect`) and stops advertising, waiting up to `DISCONNECT_US`
   (2 s, matching Linux `HCI_DISCONN_TIMEOUT`) for links to close cleanly.
2. **Classic profiles and HCI stop.** Once LE is idle, `classic_close` invokes
   `os_classic_stop` with the OS stop deadline (`os_stop_deadline_us`). The
   Classic host closes active profiles (Human Interface Device, Serial Port
   Profile, Advanced Audio Distribution Profile, Audio/Video Remote Control
   Profile, or Hands-Free Profile Audio Gateway), synchronous audio links,
   Radio Frequency Communication (RFCOMM), Logical Link Control and Adaptation
   Protocol (L2CAP), and Asynchronous Connection-Less (ACL) links.
3. **ACL cancellation and disconnection.** An accepted outbound ACL connection
   attempt requires `Create Connection Cancel` (`0x0408`) and its correlated
   `Connection Complete` event. If a connection succeeds while cancellation is
   in flight, ACL sends `Disconnect` (`0x0406`) and waits for `Disconnection
   Complete` (`0x05`). Command Status alone never establishes disconnection.
   Synchronous audio setup follows the same rule, finishing an accepted setup
   before disconnecting its handle.
4. **Scan disable and HCI Reset.** In [drivers/bluetooth/bt_hci.c](../../drivers/bluetooth/bt_hci.c),
   `bt_hci_scan_disable` stops further bootstrap or configuration commands and
   sends `Write Scan Enable` (`0x0c1a`) with parameter `0`, waiting for its
   matching `Command Complete`. After every lower owner retires, `bt_hci_stop`
   permanently closes command admission and waits until no accepted command,
   security acknowledgement, borrowed transmit frame, or retained H4 receive
   record remains. It then sends one tagged `HCI Reset` (`0x0c03`) and requires
   its matching successful `Command Complete` with an empty transport to reach
   `BT_HCI_STOPPED`. Because Bluetooth Core 5.4 Vol 4 Part E §7.3.2 leaves the
   UART transport active after Reset, `BT_HCI_STOPPED` proves protocol
   retirement and precedes UART1 hardware shutdown.
5. **UART1 teardown and resource release.** `teardown` in
   [apps/os/bluetooth.c](../../apps/os/bluetooth.c) marks `bt.live` zero, masks
   Generic Interrupt Controller (GIC) `INTID 35`, and polls `gicv3_spi_masked`
   until distributor masking propagates. It de-asserts Request to Send (RTS)
   via `a733_uart_hold_rx` so a controller still streaming synchronous audio
   stops at a character boundary, waits until the receive first-in, first-out
   (FIFO) buffer stays empty for two character times, disables transmit
   interrupts, flushes the FIFOs, waits for transmitter empty (`LSR_TEMT`),
   drains the UART driver, asserts UART1 reset for 10 µs, clears the bus gate,
   drives PM3 low, releases PG6 through PG9 and PM3/PM4 pins, restores
   `APB_UART` when a rate above 1.5 Mbaud changed the parent mux, and releases
   the UART1 clock lease.

During partial startup (such as `WAKE_LOW`, `IDENTIFYING`, or `CONFIGURING`),
`os_bluetooth_poll` skips link teardown and enters `teardown` directly. Any
step in `teardown` that fails to mask GIC, stop RX, drain UART1, reset the
controller, or release pins or clocks transitions the service to `RETAINED`,
keeps every uncertain resource leased, and blocks normal return.

## Time bounds and validation

Every shutdown phase runs under the supervisor's absolute stop deadline
(`os_stop_deadline_us`), sharing that budget with earlier quiesce classes.
Command and partial-frame deadlines clip to `return_deadline` and never extend
past it. `teardown` bounds its GIC mask wait, UART line settle, drain, pin
release, and clock release to `SETTLE_US` (50 ms). A recoverable controller
failure during normal operation runs the same `teardown`, publishes terminal
link events to the application, waits `RESTART_US` (1 s), and reopens UART1
from `HCI Reset` once callers leave.

The host check [checks/bt-protocol-return.py](../../checks/bt-protocol-return.py)
verifies the lower HCI and ACL shutdown contract using `a733_uart.c`,
`bt_h4.c`, `bt_hci.c`, and `bt_acl.c` under AddressSanitizer and
UndefinedBehaviorSanitizer against wire structures extracted from the pinned
Linux `hci.h`. It checks four negative mutations covering bootstrap command
admission after stop, `Create Connection Cancel` terminal events, `HCI Reset`
refusal handling, and rejecting `HCI Reset` while owned receive records remain,
and compiles `bt_hci.c` and `bt_acl.c` as freestanding AArch64 objects.
Controller recovery and shutdown with a suspended scan caller are checked by
[checks/bt-restart.py](../../checks/bt-restart.py). The radio module power-off
sequence that runs after `os_bluetooth_closed()` returns `1` is documented in
[the radio power design](radio-vendor-power-sequence.md).

Host checks verify software state machines and teardown order. Physical board
runs in [docs/evidence/radio.jsonl](../evidence/radio.jsonl) verify normal
UART1 close and return for LE, Classic, and emulated HFP sessions, while
graceful disconnection and return with a physical Bluetooth headset remain
open.
