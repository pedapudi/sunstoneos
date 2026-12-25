# DSI low-power command transport

Before a MIPI Display Serial Interface (DSI) panel can accept high-speed video
frames, the host sends configuration commands in low-power (`LP`) mode to wake
the panel, set its pixel format and turn on its display. SunstoneOS implements
a bounded low-power command transmitter for both A733 DSI controllers
([`include/a733_dsi.h`](../include/a733_dsi.h)). It encodes generic and
Display Command Set (DCS) write packets, copies them into the controller's
256-byte command static RAM (SRAM), triggers the built-in instruction engine
and polls for local engine completion. AArch64 compilation passes, no in-tree
host check remains, no panel is selected, and physical signaling and panel
operation remain unqualified.

This controller requires an already prepared host and physical layer (PHY),
described in [DSI PHY preparation](dsi-phy.md). The earlier standalone scanout
application (`apps/dsi-scanout`) was deleted, and OS-level DSI scanout awaits
a selected panel, an OS display owner and independently qualified electrical
and clock authority.

## Register ownership follows the shared host and PHY reset

The pinned A733 device tree and vendor display driver map the two DSI
controllers to these hardware resources.

| Resource | DSI0 | DSI1 |
| --- | --- | --- |
| Host base | `0x05506000` | `0x05508000` |
| Display combo PHY base | `0x05507000` | `0x05509000` |
| Generic Interrupt Controller (GIC) interrupt ID | 91, from Shared Peripheral Interrupt (SPI) 59 | 92, from SPI 60 |
| Clock Control Unit (CCU) module clock offset | `0x1580` | `0x1588` |
| Shared host/PHY bus gate and reset offset | `0x1584` | `0x158c` |
| Four-lane pin group | PD0–PD9 | PD10–PD19 |
| Pixel timing controller route | TCON0 | TCON0 or TCON1 |

The CCU starts at `0x02002000`. In each shared gate/reset word, bit 0 gates
the bus clock and bit 16 releases reset. Because the host and combo PHY share
that single register word, both must remain under one combined owner so
stopping one block cannot reset the other. Each module clock register holds a
5-bit divider, a source selector at bits 26:24 and a gate at bit 31, choosing
among the 24 MHz oscillator and 200 MHz or 150 MHz peripheral Phase-Locked
Loop (PLL) outputs. The device tree selects 150 MHz.

The [hardware inventory](hardware.md) records four `DSI1` lanes routed to the
Orange Pi Zero 3W LCD connector. The vendor board device tree also enables
`DSI1` with a disabled example panel whose power, reset, commands and timing
are not an adopted SunstoneOS panel configuration.

During scanout, the Display Engine (DE) at `0x05000000` supplies pixels to a
Timing Controller (TCON), which feeds the serial transmitter. Both DE channels
can route to `TCON0` (`0x05501000`) or `TCON1` (`0x05502000`). Their shared
top-level control block at `0x05500000` sits in the Video Output (`VO`) power
domain, whereas DE uses its own power domain, clocks, resets, memory bus and
Input-Output Memory Management Unit (IOMMU) master. Sending low-power packets
from command SRAM exercises none of those pixel-fetch blocks.

Mini-HDMI uses a separate path from DE through `TCON3` (`0x05730000`) to the
HDMI controller (`0x05520000`) in the `VO1` power domain. `TCON4`
(`0x05731000`) feeds Embedded DisplayPort (eDP). The SoC also defines parallel
RGB, Low-Voltage Differential Signaling (LVDS), dual-link DSI and Display
Stream Compression (DSC), which share combo PHYs or pins and require explicit
exclusion when added.

## Packet bytes include the complete protocol overhead

Command SRAM spans 256 bytes at host offsets `0x300` through `0x3ff`. A short
packet takes 4 bytes total. A long packet consists of a 4-byte header, a
variable payload and a 2-byte Cyclic Redundancy Check (CRC), capping the long
payload at 250 bytes (`A733_DSI_LONG_PAYLOAD_MAX`).

| Packet | Data type | Admitted payload bytes |
| --- | --- | --- |
| Generic short write | `0x03`, `0x13`, `0x23` | 0, 1, 2 respectively |
| DCS short write | `0x05`, `0x15` | 1, 2 respectively, including command byte |
| Generic or DCS long write | `0x29`, `0x39` | 1–250 |

Calling `a733_dsi_encode` builds a packet in caller storage without touching
hardware, supporting virtual channels 0 through 3. It computes the 6-bit
header Error-Correcting Code (ECC) parity and sets the two reserved top ECC
bits to zero. For long packets it computes CRC-16 with reflected polynomial
`0x8408` and initial seed `0xffff` over the payload bytes only (excluding
header and CRC). Unused bytes in the 256-byte buffer, including padding for
the final 32-bit SRAM write, are zeroed.

This encoder avoids two bugs found in the vendor board wrapper. The vendor
long-write wrapper passes `payload_length + 1` to its CRC routine (reading one
byte past the payload), and its ECC helper leaves the two reserved bits
uninitialized. Both fixes align with the common Linux DSI packet constructor
and upstream `sun6i` DSI driver.

## A failed transfer retains ownership without resetting hardware

One privileged owner initializes a zeroed `struct a733_dsi` once via
`a733_dsi_init` and submits one packet at a time via `a733_dsi_submit` with an
absolute monotonic microsecond deadline. Submission copies and encodes the
payload before returning. Any rejected submission leaves driver state
untouched and invokes no callbacks.

Before writing registers, `a733_dsi_poll` calls the `admit` callback to
authenticate the combined host and PHY lease and verifies that the host is
enabled and idle, interrupts are disabled, the `LP11` (low-power idle) and
`LPDT` (low-power data transmission) instructions and loop counts are loaded,
and conditional branches are disabled or point only to the vendor's safe
NOP-to-clock-exit branch. Ensuring valid clocks, power rails, pins, PHY setup
and exclusion of remote firmware belongs to the platform provider.

Each poll runs at most one admission, register access or barrier, checking the
deadline before and after. The sequence writes packet words into SRAM, sets
and verifies the byte count, installs and verifies the `LP11 -> LPDT -> END`
instruction link at offset `0x48`, issues a write barrier, rechecks the saved
control word, clears and sets the start bit at offset `0x10`, runs a barrier,
and polls until the start bit clears.

Reaching `A733_DSI_ENGINE_DONE` proves only that the local instruction engine
stopped. Confirming that the panel received or applied the command requires
separate evidence, because the vendor driver notes that hardware transmit
status flags are unreliable and this transport omits panel acknowledgments
(ACK), bus turnaround (BTA) and readback transactions. High-speed video
scanout uses the separate [DSI video host](dsi-video.md).

Completion keeps the combined lease held. Call `a733_dsi_reap` to acknowledge
`A733_DSI_ENGINE_DONE` and return to `A733_DSI_IDLE` before submitting another
packet. Any failed or overdue callback, backward clock, readback mismatch or
reentrant poll enters `A733_DSI_RETAINED`. Because partial writes may already
have reached hardware, a retained fault locks the driver quietly with no
further I/O, reset, rollback, cancellation or automatic retry.

## PHY setup verifies inherited clocks and prepares command transmission

The [native PHY controller](dsi-phy.md) initializes analog PHY controls and
low-power host instructions on top of an already-running display PLL. It
computes exact high-speed and low-speed dividers from the 24 MHz reference,
confirms inherited factors and filtered lock samples, rejects inherited manual
transmit overrides and then composes with this command driver via
`a733_dsi_phy_ready`.

The A733 manual specifies a display-PLL oscillator range of 1.26–2.4 GHz, a
high-speed output cap of 1 GHz and a low-speed output cap of 1.2 GHz. Those
silicon limits do not qualify a specific board or panel lane rate. Native
compilation passes, while physical signaling remains unqualified.

## No host check compares packets and register images

The former host test harness for this component was removed, leaving no active
in-tree check that compares packet headers, ECC, CRC, 256-byte SRAM buffers,
1 KiB register images or fault-injection paths against the vendor driver.
Physical PHY signaling, panel behavior and hardware register access remain
unverified.

The freestanding AArch64 object occupies 2,678 bytes of code and read-only
data, with a maximum direct stack frame of 96 bytes (excluding nested callback
frames), and depends on `memcpy` and `memset`. No physical board run or
performance measurement has been performed.

Reference sources are pinned to Orange Pi Linux revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, with URLs and hashes recorded in
the cache's `display/manifest.json`. Archived results from the removed host
checks are preserved in [the DSI evidence record](evidence/dsi.jsonl).
