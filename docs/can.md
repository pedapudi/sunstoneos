# CAN over USB or the 40-pin header

SunstoneOS supports Controller Area Network (CAN) buses through three external adapter paths that share common frame and bit-rate types ([`include/sunstone_can.h`](../include/sunstone_can.h)). Select the interface matching your adapter's connection and firmware. One task owns each open session. USB `gs_usb` callers pass the attachment and channel index to read, write, write-result, and close calls.

Received frames carry `frame.ticks` sampled from the 24 MHz system counter. Inspect `frame.source` to see whether the timestamp was taken at USB enqueue or gap detection (`SS_CAN_USB_RX`, `SS_CAN_USB_GAP`), SPI read (`SS_CAN_SPI_RX`), or serial line decode (`SS_CAN_SLCAN_RX`). Transport and queue delays separate these timestamps from wire arrival. `frame.sequence` counts delivered records per open modulo $2^{32}$, `frame.dropped` counts USB receive-queue drops since the preceding record, and `frame.controller_overflow` flags controller-side overruns whose exact loss count is unknown.

| Connection | Application interface | Host-verified scope |
| --- | --- | --- |
| candleLight or compatible USB firmware (`gs_usb`) | [`ss_usb_can`](../include/sunstone_can.h) | Two simultaneous 64-byte CAN FD (Flexible Data-Rate) channels with Bit Rate Switching (BRS) plus a classic CAN adapter on the same hub, with channel 2 surviving channel 1 close and classic-adapter unplug. |
| USB serial adapter running streaming SLCAN | [`ss_slcan`](../include/sunstone_slcan.h) | Classic CAN across four CDC ACM (Communications Device Class Abstract Control Model) adapters over two hubs, including hub removal and return. |
| MCP2515 module on SPI3 with optional GPIO interrupt | [`ss_mcp2515`](../include/sunstone_mcp2515.h) | Classic CAN register model covering receive, transmit, error flags, interrupts, and shutdown. |

Physical qualification remains open for all three paths and requires a real adapter plus a second CAN node. The [protocol checks](../checks/can.py) and [USB controller model](../checks/usb-host-classes.c) verify software behavior only and cannot establish electrical timing, sustained bus load, or adapter firmware compatibility.

## Connect an MCP2515

The 40-pin header exposes SPI3 and [3.3 V GPIO logic](board-wiring.md#the-40-pin-header-uses-33-v-logic). Connect an external MCP2515 controller and CAN transceiver, keeping `CANH` and `CANL` on the transceiver side, and verify that the module's logic levels and interrupt pull-up match 3.3 V.

| MCP2515 signal | Header pin |
| --- | --- |
| SI, SO, SCK | 19, 21, 23 |
| CS | 24 (CS0) or 26 (CS1) |
| INT (active low) | 22 (PD0) in the example below |
| GND | 6 |

Keep [SPI3](status/buses-rtc.md#spi) and the interrupt pin exclusive to the session. Pass the module's exact crystal frequency to `ss_mcp2515_open`. The bit-timing planner accepts exact bit rates up to 1 Mbit/s. For example, 800 kbit/s succeeds with a 16 MHz crystal in the model, whereas a 20 MHz crystal fails because it would require a fractional divider.

```c
#include "sunstone_mcp2515.h"

const struct ss_can_config bus = {.bitrate = 500000, .listen_only = 1};
int opened = ss_mcp2515_open(&bus, 16000000, 0, 22);
```

Pass `0` for the interrupt pin to poll instead of waiting on an interrupt. After opening, drain reads and collect any pending write result before calling `ss_mcp2515_wait`. Each write attempts one transmission, and the caller must inspect its result before submitting again. Listen-only mode can still report malformed traffic. Verify the return value of close before assuming transmission has stopped.

For time-sensitive commands, `ss_mcp2515_write_until` gives the SPI owner
an absolute deadline in monotonic microseconds. The owner checks it after
chip-select setup for both the frame load and the transmit request.
On `SS_CAN_EXPIRED` the controller received no transmit request for that frame.
There is no result to collect. SPI completion and CAN arbitration can still
delay an accepted transmission.

## Use a USB adapter

### gs_usb (candleLight)

Enumerate adapters with `ss_usb_can_next(after, &adapter)`, starting with `after = 0` and passing the previous `attachment` on each subsequent call. Fill `struct ss_usb_can_config` with the `attachment`, zero-based `channel`, bit rates, and power-of-two queue sizes (`rx_frames`, `tx_frames`). Repeat `ss_usb_can_open` with identical settings until it returns 1, using `ss_usb_generation()` and `ss_usb_wait_since()` with an application deadline between polls. Once the device answers configuration, `ss_usb_can_channels(attachment)` reports its channel count even if the requested index was out of range.

Each channel maintains independent bit rates, queues, and write results while sharing one USB bulk IN and one bulk OUT endpoint across the adapter. The driver serves pending writes round-robin across channels. Closing one channel resets only that channel, whereas a shared receive-endpoint failure affects every channel on the adapter.

Size `rx_frames` and `tx_frames` as powers of two covering burst traffic and pending echo results. For example, at 10,000 frames/s a 3 ms gap between reads needs 30 slots, so choose 32. The OS allocates both rings on open and frees them on close. Set `data_bitrate` nonzero for CAN FD, mark FD frames with `SS_CAN_FD`, and add `SS_CAN_BRS` for data-phase bit-rate switching. The [driver](../drivers/usb/host/gs-usb.c) validates USB IDs, bulk endpoints, and reported features, rejecting adapters requiring the legacy LPC workaround or old CANtact Pro command.

Inspect `SS_CAN_ERROR` and `SS_CAN_OVERFLOW` before reading frame payloads. If the receive queue drops frames, the next accepted frame carries `SS_CAN_OVERFLOW`. If the reader drains the queue before another frame arrives, it receives a zero-length frame with both flags set.

Pass an absolute microsecond deadline (`ss_counter_ticks() / 24`, or `UINT64_MAX` for no expiry) to `ss_usb_can_write`. An already-expired write returns `SS_CAN_EXPIRED` immediately without queueing a result. For every write that returns 1, collect one result in order with `ss_usb_can_write_result`. The USB owner rechecks the deadline immediately before submission and discards overdue frames as `SS_CAN_EXPIRED`. Once handed to USB hardware, transfers cannot be bounded against USB or CAN arbitration delays. A result of 1 confirms both USB completion and a matching device echo. If an echo times out, close the session and treat controller state as uncertain because the frame may already have reached the bus.

### SLCAN

[Select each serial attachment](usb-serial.md#addressing-serial-functions), configure its line parameters, and dedicate a zero-initialized `struct ss_slcan` per attachment. Use strictly increasing write sequence numbers across all ports, drain each borrowed serial buffer via `ss_slcan_read` before releasing it, and parse adapter replies separately because USB write completion confirms delivery only to the serial link. Adapters must support requested commands such as `L` for listen-only mode.

Collect every outstanding write result, even after unplug. A short, failed
or cancelled write blocks further commands on that slot. The adapter may
still hold a partial frame that even a carriage return could transmit.
Reset its command parser before clearing the slot or using another slot
for the same adapter. A new USB attachment number alone cannot confirm
that reset. Open a replacement adapter with its own attachment number.

## Protocol sources

These upstream sources served as protocol references only. No code from them is linked into SunstoneOS.

| Reference | License | SHA-256 |
| --- | --- | --- |
| [Linux `gs_usb.c`, v6.12](https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/net/can/usb/gs_usb.c) | GPL-2.0-only | `9f533256512c342fa74dc0bd54b43de9bfc55049ba23c6b7cb79d518b6c74b55` |
| [Linux `slcan-core.c`, v6.17](https://raw.githubusercontent.com/torvalds/linux/v6.17/drivers/net/can/slcan/slcan-core.c) | GPL-2.0-or-later | `c7922e1bd2952b4f8f1cac21355121ff5410701f04180302dd94518c17caf726` |
| [Linux `mcp251x.c`, v6.17](https://raw.githubusercontent.com/torvalds/linux/v6.17/drivers/net/can/spi/mcp251x.c) | GPL-2.0-only | `6e66343f0e44cdfb9bf06b44611afdf1ced118f6e89381806d61802c39094567` |

Bit timing, interrupt flags, and listen-only behavior follow the [MCP2515 data sheet](https://ww1.microchip.com/downloads/aemDocuments/documents/APID/ProductDocuments/DataSheets/MCP2515-Family-Data-Sheet-DS20001801K.pdf). Serial command framing follows the [CANUSB manual](https://www.canusb.com/files/canusb_manual_10c.pdf).
