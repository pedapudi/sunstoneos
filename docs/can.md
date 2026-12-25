# CAN over USB or the 40-pin header

Choose the driver by the adapter's firmware and connection. All three use
[the same frame and bit-rate types](../include/sunstone_can.h). One task owns
each session. Rebuild USB clients with the channel argument on read, write,
write result and close.

`frame.ticks` uses the 24 MHz system counter. Check `source` to distinguish
USB enqueue or gap detection, SPI read and serial line decode. These times
can lag the bus. The per-open sequence counts records delivered to the
caller. USB queue losses since the previous record appear in `dropped`.
A controller overrun has a separate flag because its size is unknown.

| Connection | Application interface | Scope verified on the host |
| --- | --- | --- |
| candleLight or compatible USB firmware | [ss_usb_can](../include/sunstone_can.h) | Two simultaneous 64-byte CAN FD channels with bit rate switching and a classic CAN adapter on the same hub. Channel 2 continues after channel 1 closes and the classic adapter disconnects. |
| USB serial adapter with streaming SLCAN firmware | [ss_slcan](../include/sunstone_slcan.h) | Classic CAN. Four CDC ACM adapters across two hubs, including hub removal and return. |
| MCP2515 module on SPI3 with optional GPIO interrupt | [ss_mcp2515](../include/sunstone_mcp2515.h) | Classic CAN. The register model covers receive, transmit, errors, interrupts and shutdown. |

All three need a physical adapter and a second CAN node for qualification.
The [protocol checks](../checks/can.py) and [USB controller model](../checks/usb-host-classes.c)
cannot establish electrical timing, sustained bus load or firmware compatibility.

## Connect an MCP2515

The header exposes SPI3 and GPIO. Use an external CAN controller and
transceiver. Keep CANH and CANL on the transceiver side. The header uses
[3.3 V logic](board-wiring.md#the-40-pin-header-uses-33-v-logic).
Check the module's logic levels, including the interrupt pull-up.

| Module | Header position |
| --- | --- |
| SI, SO, SCK | 19, 21, 23 respectively |
| CS | 24 for CS0 or 26 for CS1 |
| INT, active low | 22 (PD0) in this example |
| GND | 6 |

Reserve [SPI3](status/buses-rtc.md#spi) and the interrupt pin for the
session. Match the oscillator frequency printed on the module. The driver
accepts exact bit rates up to 1 Mbit/s. For example, 800 kbit/s works with
a 16 MHz oscillator in the register model. A 20 MHz oscillator would
require a fractional divider at that rate.

For a 16 MHz module listening at 500 kbit/s, use the following settings.

```c
#include "sunstone_mcp2515.h"

const struct ss_can_config bus = {.bitrate = 500000, .listen_only = 1};
int opened = ss_mcp2515_open(&bus, 16000000, 0, 22);
```

After a successful open, drain reads and collect any pending write result
before calling `ss_mcp2515_wait`. Pass zero for the interrupt pin if
polling. A write makes one attempt. Inspect the result before sending again.
Listen-only mode can report invalid traffic. Check the return from close
before assuming the module has stopped transmitting.

## Use a USB adapter

For `gs_usb`, enumerate adapters with `ss_usb_can_next`. Pass zero first,
then the previous attachment. Set the attachment and zero-based channel in
`struct ss_usb_can_config`. One task can use several channels
on each adapter. Pass the attachment and channel to each stream operation.
After the first device configuration reply, `ss_usb_can_channels(attachment)`
reports the number of channels even if open rejected the requested index.

Each channel has its own bit rates, queues and write results. Channels
share one USB endpoint in each direction. The driver takes turns sending
from channels with pending writes. Closing a channel resets only that
controller. A failure of the shared receive endpoint affects all listeners.

Size each queue in frames, rounding up to a power of two. For example,
at 10,000 frames/s a 3 ms pause between reads needs 30 slots, so set
`rx_frames` to 32. Include bursts in the estimate. Set `tx_frames` to
cover writes from submission until the application collects their results.
The OS allocates both queues on open and releases them on close.

Set the nominal bit rate and, for CAN FD, a nonzero data bit rate.
Set `SS_CAN_FD` on each FD frame. Add `SS_CAN_BRS` to switch to
the data bit rate during its data phase.
The [driver](../drivers/usb/host/gs-usb.c) checks the USB IDs,
bulk endpoints and reported controller features. Firmware
that needs the LPC workaround or the old CANtact Pro command is unsupported.
Repeat open with the same settings until it completes. Save
`ss_usb_generation()` before checking for work and use `ss_usb_wait_since`
with a deadline when idle. Check `SS_CAN_ERROR` and `SS_CAN_OVERFLOW`
before interpreting payloads. If the receive queue fills and drops frames,
the next frame it accepts carries `SS_CAN_OVERFLOW`. If the reader drains
the queue first, it receives a zero-length frame with both flags set.

Pass an absolute deadline in microseconds to
`ss_usb_can_write(attachment, channel, &frame, deadline_us)`. Use
`ss_counter_ticks() / 24` as the clock or `UINT64_MAX` to disable expiry.
A write at or past its deadline returns `SS_CAN_EXPIRED` immediately.
Collect one result in order for each write that returned 1. The USB owner
checks again just before submission and discards stale frames, reporting
`SS_CAN_EXPIRED` as their result. This deadline cannot stop a transfer
after USB handoff or bound bus arbitration time.

Success requires both USB completion and a matching device echo.
If the echo times out, close the session. The frame may already have reached
the bus. A failed reset leaves controller state uncertain.

For SLCAN, [select each serial attachment](usb-serial.md#addressing-serial-functions)
and configure its line first. Give each attachment its own zeroed
`struct ss_slcan`. Use increasing write sequence numbers across all ports.
Drain each borrowed serial buffer through `ss_slcan_read` before releasing it.
Check adapter replies separately. A completed USB write only confirms
delivery to the serial interface. Adapters must support the requested
commands, including `L` for listen-only operation.

After unplug, discard the old session. For SLCAN collect outstanding write
results before clearing its slot. Open the replacement by its new attachment.

## Protocol sources

The following open-source drivers supplied protocol references only. No
code from these files is linked into the image.

| Linux source | License | SHA-256 |
| --- | --- | --- |
| [gs_usb, v6.12](https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/net/can/usb/gs_usb.c) | GPL-2.0-only | `9f533256512c342fa74dc0bd54b43de9bfc55049ba23c6b7cb79d518b6c74b55` |
| [slcan, v6.17](https://raw.githubusercontent.com/torvalds/linux/v6.17/drivers/net/can/slcan/slcan-core.c) | GPL-2.0-or-later | `c7922e1bd2952b4f8f1cac21355121ff5410701f04180302dd94518c17caf726` |
| [mcp251x, v6.17](https://raw.githubusercontent.com/torvalds/linux/v6.17/drivers/net/can/spi/mcp251x.c) | GPL-2.0-only | `6e66343f0e44cdfb9bf06b44611afdf1ced118f6e89381806d61802c39094567` |

The [MCP2515 data sheet](https://ww1.microchip.com/downloads/aemDocuments/documents/APID/ProductDocuments/DataSheets/MCP2515-Family-Data-Sheet-DS20001801K.pdf)
describes bit timing, interrupt flags and listen-only behavior. The
[CANUSB manual](https://www.canusb.com/files/canusb_manual_10c.pdf)
describes the serial commands and responses.
