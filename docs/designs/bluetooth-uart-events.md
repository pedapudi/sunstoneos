# Bluetooth H4 and its native owner use deferred UART interrupts

The OS headset library (`apps/os/headset.c`) that parts of this describe was retired on 2026-12-13. A Bluetooth headset is now a Hands-Free peer of the Bluetooth controller service's HFP gateway on the radio owner (`apps/os/bluetooth.c`, `apps/os/bluetooth-classic-hfp.c`, [HFP](../bluetooth-hfp.md)), whose stop is the radio quiesce (`apps/os/radio.c`), and the application frames its own segments. The standalone Bluetooth image keeps `apps/bluetooth`.

The shared radio owner runs UART1 H4 at 3.125 Mbaud by default on the board
(overridable via `SUNSTONE_A733_BLUETOOTH_UART_BAUD` for exact rates from 1.5 to
3.25 Mbaud). Bluetooth fixture runs measure the path from H4 framing through
application delivery. The standalone owner's headset path is host-tested at its
1.5 Mbaud profile. Its SDIO bootstrap uses precise observation deadlines while
it has no SDIO event provider.

The transport opts in once with `bt_h4_irq_enable` immediately after HCI
initialization and before any command or interrupt unmask. The Bluetooth
application selects this path when its authenticated UART configuration has
`deferred_irq=1`. The native OS binding additionally requires
`SUNSTONE_A733_OS_HEADSET_IRQ=1`. Polling configurations retain their existing
behavior. The [UART platform](../uart-platform.md) supplies ownership, mask
propagation and handler synchronization.

## The native owner masks and synchronizes before UART service

UART1 uses GIC interrupt 35 and the PG6–PG9 Bluetooth route. Boot code installs
the source's group, level, priority and route before provider startup. The
platform starts with that source masked. The OS exception dispatcher calls
`os_headset_uart_irq` and owns acknowledgment and deactivation.

The handler masks interrupt 35, preserves the earliest pending timestamp and
notifies the actual owner task. It performs no UART access. Without a separate
radio grant, the Bluetooth task owns UART1 and the module. With a shared radio
grant, interrupt 35 notifies the existing radio owner that calls
`os_module_poll`; it does not create another owner task.

The task masks the source for software requests too. Before device service it
calls `a733_uart_platform_irq_sync` to prove disable propagation and handler
completion. Pending synchronization and rearm use precise retry deadlines
spaced by one eighth of the admitted post-interrupt receive budget. Their fixed
operation deadline cannot move later on successive attempts. A successful
rearm must also finish before that bound.

A bounded H4 pass classifies one IIR cause through
`a733_uart_interrupt_rx_first`. Receive data, line status and receive-timeout
causes preserve existing byte budgets and per-byte error flags. The owner
rearms under the same critical section as interrupt publication, only with no
pending publication and `bt_h4_irq_ready` true. A full record pool keeps the
source masked until actual software progress or consumer release.

`bt_h4_irq_ready` describes receive capacity and staging only. Received bytes
below the FIFO trigger do not prohibit rearm: the receive timeout must remain
able to notify the owner. The predicate does not establish GIC synchronization,
a stopped peer, completed transmit data or retirement.

## The LE service sizes H4 storage after controller identification

HCI identification uses two 257-byte event records. One holds the reply to the
outstanding command and the other can hold an unsolicited event. The LE service
allocates its run-time records from the unified allocator before reporting
ready. It installs them at an idle H4 boundary and preserves UART ownership and
record sequence numbers.

Record capacity covers the largest event, the controller's reported Classic,
LE and synchronous packet lengths with their HCI headers, and the largest
incoming L2CAP PDU the application admits. The controller's reports describe
host-to-controller traffic, so the admitted incoming PDU is included
independently. A 1,021-byte Classic ACL payload requires 1,025 bytes with its
four-byte HCI header. The H4 type byte is parsed separately.
[Bluetooth Core 5.4, Vol 4 Part E §§5.4, 7.4.5 and 7.8.2](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/host-controller-interface-functional-specification.html)

A 64-byte receive batch takes about 205 µs on UART1 at the 3.125 Mbaud default
(427 µs at 1.5 Mbaud) with ten wire bits per byte. Its first byte can complete
a record carried over from the preceding batch. Each further record takes at
least three wire bytes, so one batch can complete at most 22 records. The owner
releases records as it classifies the batch. Automatic RTS bounds the hardware
FIFO during a receive pause. The host-to-controller HCI credits do not limit
incoming traffic.

## Short receive bursts precede command transmission

UART1 has a 256-byte receive FIFO with a half-full interrupt trigger. An IIR
value of no interrupt or transmitter empty therefore does not prove that RX
is empty. The controller classifies IIR before observing USR.RFNE, bit 3.
The USR observation preserves RBR bytes and LSR error indications, but also
acknowledges BUSY. Reading it before IIR could hide the existing BUSY fault.

The owner's separate FIFO-empty query reads the receive level register,
UART_RFL at offset `0x84`, bits 8:0. It requires an enabled FIFO and preserves
IIR, BUSY, LSR and received bytes. An upper configuration or deferred provider
step can return without an H4 IIR pass, so this query must preserve BUSY until
the actual interrupt classifier observes it. Both native address filters
permit reads of RFL and refuse writes.

On transmitter-empty service for an HCI command, pending RX withholds TX and
disables its interrupt. A receive-timeout interrupt ends a short burst. After
the owner drains RX, completes framing and releases records, the transport
rearms command TX when its eligibility predicates permit it.

ACL and SCO data packets use UART1's independent 256-byte transmit FIFO
without waiting for an idle RX line. After each step drains and parses ready RX bytes, so any already-arrived
frame keeps its earlier record serial, deferred service writes up to 256
bytes of a new ACL or SCO frame into the TX FIFO on the first pass even
while an incoming packet is mid-assembly or bytes wait in the RX FIFO. It
keeps THRE armed until the packet finishes entering the FIFO, and once bytes
from that frame have entered the FIFO with THRE armed, subsequent passes wait
for a THRE interrupt (IIR cause 2) before refilling the next 256-byte chunk
instead of polling a few drained bytes per owner loop. A 251-byte LE ACL packet or a 14-byte RFCOMM credit grant therefore
enters the TX FIFO in one wake without stalling on concurrent receive traffic,
and a 1,026-byte Classic ACL packet fills the FIFO in full-FIFO THRE bursts.
Counts advance only the accepted suffix; uncertain writes retain the frame
and prohibit retransmission.

UART1's single register page (`0x02501000`) is mapped `Device-nGnRnE`, so
register accesses to UART1 stay in program order without per-byte barriers.
The shared radio owner uses plain `a733_mmio_read32` and `a733_mmio_write32`
inside its UART1 register callbacks and issues `a733_mmio_dsb_sy()` at setup,
teardown, and `serve()` / GIC boundaries.

### UART1 FIFO CPU floor under polled MMIO

The `a733_uart.c` FIFO loop checks line status before every received byte
(`LSR` at `0x02501014`, then `RBR` at `0x02501000`) and FIFO space before
every transmitted byte (`USR` at `0x0250107c`, then `THR` at `0x02501000`),
matching the Linux `sunxi-uart-ng` receive sequence. Each byte therefore
executes two synchronous `Device-nGnRnE` APB accesses across the A733
interconnect to `APB_UART` (50 MHz, 20 ns bus cycle at 3.125 Mbaud). Each
synchronous APB round trip takes about 165–170 ns (8 to 8.5 APB cycles),
setting a hardware MMIO floor of about 330–340 ns/byte for two accesses per
byte.

The inner loop caches callback pointers, register addresses, mode flags and
running counts in registers across calls, leaving roughly 15–25 ns/byte of
indirect-call and loop instructions plus 5–7 ns/byte of amortized per-burst
setup (`IIR` read, deadline checks and the trailing empty `LSR` read). Total
FIFO CPU time therefore sits near 345–370 ns/byte (about 9% of Core 0 at
252 kB/s Classic SPP and about 5% at 135 kB/s LE). Going below the
330–340 ns/byte synchronous APB floor requires UART1 DMA (DMA request 15)
rather than CPU loop tuning.

Command, ACL and SCO publication arms transmitter-empty interrupts directly.
A command created after the transport pass can therefore produce its next
owner event. No scheduler tick is needed to discover it.

## Protocol metadata determines additional software work

The native owner compares exact metadata before and after one bounded pass
using `bluetooth_application_work_state`. The snapshot contains protocol
phases, queue ownership and publication serials, cursors and credits.
It excludes payloads, keys, historical replay tables, statistics,
clock observations and the owner heartbeat.

The owner ledger holds two snapshots. Their sizes follow the UART batch record
count and the declared Classic link and channel tables. The native binding’s
largest individual compiled stack frame is 256 bytes, excluding callees. The
owner retains its 32 KiB stack.

Changed metadata gives the owner a software notification for another bounded
pass. Unchanged blocked metadata causes no repeated notification. Pending TX
suppresses that software notification only when THRE is enabled and the GIC
source is actually unmasked. Receive capacity alone cannot establish that TX
has an interrupt: unclassified RX records can still keep THRE disabled.

Accepted segment requests, consumer acknowledgments and the first stop request
notify the deferred owner after publication. Repeated or refused requests do
not. This permits an idle owner to block while a consumer holds a record.

## Active protocol timers supply absolute wake deadlines

`bluetooth_application_next_deadline` reads owner-private state and returns the
minimum of the caller's fixed bound and active timers. It performs no device
or time-source access. Identification and headset modes 1–3 are supported;
playback and A2DP require separate producer cadences and are refused.

The query covers application and HCI startup/stop, HCI commands, H4 partial
frames and TX, security lifetime and commands, ACL attempts and packets,
L2CAP channel/RTX/ERTX/reassembly/packet bounds, SDP query/response/close,
RFCOMM setup/control/data/close, HFP setup/line/codec/response, SCO setup/data/
refusal/stop, capture windows and silence cadence. Terminal states exclude
retained stale deadlines. A full SCO transmit pool resumes on credit events;
a past silence slot alone cannot make it runnable repeatedly.

The standalone owner waits on the minimum protocol, receive, control and
session deadline through `sunstone_deadline_wait_until`. A due result requires
the ordinary protocol pass to classify expiry. In shared mode the pure
`os_module_next_deadline(caller_limit)` supplies the same minimum to
`board_radio_owner_wait(r, caller_limit)`. The radio owner supplies its own SDIO
and network event sources. The deadline query cannot publish a service-health
certificate or prove that hardware drained.

Before H4 is active, the standalone module bootstrap observes its existing
bounded SDIO interface at exact 1,000 µs deadlines. That intermediate path is
not covered by UART interrupts. The steady UART path has no periodic fallback.

## The receive guard preserves the authenticated total bound

The HCI scheduling contract starts at controller event emission and ends at
actual ACL request classification. Its authenticated scheduling authority
covers pre-wire queuing, wire time, receive triggering, interrupt dispatch,
framing and COMPLETE/OWNED backlog. The profile scalar alone is not physical
evidence of this bound.

The local guard reserves a source-derived interval before the first interrupt.
UART1 is 8N1 with a 128-byte trigger. If successive characters arrive just
under the four-character timeout, the trigger can be delayed by nearly four
character times per byte. The guard therefore reserves
`ceil(4 × 128 × 10 × 1,000,000 / actual_baud)` microseconds. At 1,500,000 baud
that reserve is 3,414 µs. A 132-character, 880 µs allowance covers continuous
bursts and short-burst timeout, but does not cover that arrival spacing.

Admission refuses a receive-latency bound less than or equal to the reserve.
The remaining positive interval bounds the earliest pending interrupt through
classification. Repeated interrupts and software wakes cannot refresh its
start. The owner clears that timestamp only when the UART FIFO is empty and
`bluetooth_application_rx_unclassified` reports no staged, partial, complete or
unclassified owned record. Remaining wire bytes, framing passes and backlog
remain within the measured post-interrupt age.

The local guard supplements the existing authenticated total-budget authority.
It does not independently establish the controller's pre-wire queue delay or
physical scheduling behavior. The legacy elapsed-owner check applies to
polling mode. Deferred mode permits idle time without traffic and uses this
interrupt-to-classification guard. Backward time remains a fault in both modes.

## Stop preserves the existing retirement proof

The registered quiesce callback closes upper admission and notifies the
original owner. The owner masks and synchronizes the source, completes the
accepted protocol shutdown and supplies the existing authenticated peer-stop
proof before UART close. The platform drains both FIFOs, the shift register
and controller activity before reset, gate removal, pin restoration and clock
release.

UART TEMT observations and local reset holds lack completion interrupts. Their
existing bounded close operation advances through precise deadlines under the
fixed return deadline. A timeout or empty software queue cannot replace its
retirement proof. Faults mask the source and retain every unreleased resource;
subsequent owner wakes perform no further device service.

The generated image table allocates one Secure Device return snapshot for each
selected interrupt route. The snapshot array and its capacity derive from the
route array itself, including UART1 and optional GPU or USB routes. Save refusal
invalidates the saved count before any later restore can use it. This preserves
the final return barrier's prohibition on writes to Normal memory.

## A measurement build times the Bluetooth owner on core 0

`SUNSTONE_A733_BLUETOOTH_MEASURE` routes the radio owner, UART1 and SDIO
interrupts to core 0. The measurement snapshot records UART interrupts, bytes
moved through the FIFO, and received HCI events and ACL packets. It times the
FIFO calls, HCI dispatch, and the radio owner's handling of each retained
record. All timings use the 24 MHz system counter. The system CPU accounting generation detects interrupts and scheduler
updates during a sample. Interrupted
samples contribute to the counts, while only uninterrupted samples contribute
to the CPU time totals. For a Classic session the owner timings cover ACL
record dispatch. The LE fixture also measures application delivery.

In the measurement build the central Bluetooth fixture requests a 7.5 ms
connection interval (or an explicit minimum/maximum interval override) and
reads notifications as they arrive. The scan and
notification latency starts when H4 finishes framing the last packet that
caused the application event. The application samples the counter when it
takes that event. This measures timestamped events from framing through
application receipt. Radio airtime and waiting for the UART to deliver the
packet occur before the timestamp. The ATT receive store appends a timestamp
to the completed PDU and reserves timestamp memory beside its ordinary
payload budget.

In stream-exact mode (`SS_BLE_MEASURE_STREAM_EXACT`), the central fixture also
records LE pacing telemetry: receive connection-event count (splitting
consecutive packets separated by at least 2.5 ms), maximum packets per event,
mean and maximum inter-packet spacing within and across events, and transmit
pacing from `ss_ble_tx_pacing` (`Number Of Completed Packets` event count,
completed packet count, zero-credit stalls in `bt_le`, and busy client-slot
stalls in the Bluetooth owner).

The linker maps quantify the native Bluetooth code and static writable
memory. Instruction bytes sum the Bluetooth owner, its protocol objects
and TinyCrypt. Writable bytes sum their `.data` and `.bss` sections.
Applications declare separate storage for links, events, payloads and bonds.

| Image | Bluetooth instructions | Static writable bytes | Application Bluetooth declarations | Shared UART instructions |
| --- | ---: | ---: | ---: | ---: |
| LE HID and SD storage, ELF `8b3dede6c5e1a6ed` | 85,700 B | 4,248 B | 19,545 B | 8,196 B |
| Classic HID and serial measurement, ELF `bc7cbd1672c81e1c` | 230,788 B | 38,048 B | 1,444 B | 8,212 B |

These sums exclude alignment, shared runtime code, task stacks and owner
allocations. On the tested module, the 22-record H4 receive store for LE
descriptors holds 22 × (1,025 payload bytes + 64 metadata bytes). The
allocator reserves 24,576 bytes after rounding the 23,958-byte request.
The Classic measurement fixture reserves 65,536 bytes for its one ACL,
one L2CAP link, three dynamic channels, one RFCOMM registry entry, one
security connection and one link key. This includes the allocator's
4 KiB rounding of each request. The L2CAP link state accounts for 42,896
bytes before rounding. The Classic measurement image also reserves 24,576
bytes for the H4 receive store, whose records include timestamps. [H4 allocation](#the-le-service-sizes-h4-storage-after-controller-identification)
[Classic declaration](bluetooth-classic-api.md#connecting-and-reading-input)

The vendor Bluetooth driver lists 115,200, 921,600, 1,500,000 and 3,250,000
baud. The fastest listed rate is 3,250,000 baud. The D80 loader defaults
to 1,500,000 baud and writes the configured value into the Bluetooth mode
patch before starting the controller. [Vendor rate enumeration and default][aic-uart-rates]
[Vendor D80 configuration][aic-d80-config] [Vendor mode patch][aic-mode-patch]

### APB_UART selects the wire rate from its existing parents

UART1 takes APB_UART. A733 User Manual v1.00 §4.1.6.69 gives five mux
selections: SYS_CLK24M, RTC_32K, RC16M, PERI0_600M_BUS and PERI0_480M_BUS.
A five-bit field divides the selected input by 1 through 32. Section
4.1.6.6 derives 600 MHz from the 1.2 GHz PLL_PERI0 2X output and the 480
MHz branch from its own integer output divider. Sections 18.10.6.2 and
18.10.9.3–4 give the UART rate as APB_UART divided by 16 times the
16-bit integer in DLL and DLH. The register list in §18.10.8 assigns
offset `0xc0` to RS-485 control. The list supplies no fractional baud
divider. The BSP's UART driver also programs DLL and DLH.
[Pinned CCU driver](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/clk/sunxi-ng/ccu-sun60iw2.c#L95-L122)
[APB_UART mux](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/clk/sunxi-ng/ccu-sun60iw2.c#L465-L468)
[UART divisor](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/uart/sunxi-uart-ng-core.c#L1077-L1087)

| Requested Mbaud | Parent MHz | APB divider | UART divisor | Generated Mbaud | Signed error |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1.500 | 24 | 1 | 1 | 1.500 | 0 ppm |
| 2.000 | 480 | 15 | 1 | 2.000 | 0 ppm |
| 2.500 | 480 | 12 | 1 | 2.500 | 0 ppm |
| 3.000 | 480 | 10 | 1 | 3.000 | 0 ppm |
| 3.125 | 600 | 12 | 1 | 3.125 | 0 ppm |
| 3.250 | 480 | 9 | 1 | 3.333333 | +25,641 ppm |
| 4.000 | 600 | 9 | 1 | 4.166667 | +41,667 ppm |

The last two rows are the nearest settings from the installed PLL leaves.
Both exceed the UART driver's 5,000 ppm allowance. For each leaf, the
baud target determines the product of the APB and UART divisors. The
smallest products at or below the vendor's 3.25 Mbaud maximum are 10
for 480 MHz and 12 for 600 MHz. That makes 3.125 Mbaud the highest exact
host setting within that maximum. This calculation holds the PLL and
its output dividers at their admitted settings. [Board clock audit](../clock-audit.md#memory-and-buses)

Every OS image defaults `SUNSTONE_A733_BLUETOOTH_UART_BAUD` and
`AIC8800_BT_UART_DEFAULT_BAUD` to 3,125,000 baud; an image can override
`SUNSTONE_A733_BLUETOOTH_UART_BAUD` to any exact rate from 1,500,000 to
3,250,000 baud for measurement. The standalone and attached headset profiles
keep their authenticated 1,500,000 baud setting explicitly. For any rate above
1,500,000 baud, the radio owner takes a shared PLL_PERI0 lease and exclusive
APB_UART and UART1 leases. It proves the selected leaf is active in integer
mode. It changes the mux only after checking that the seven main UARTs are
gated and in reset and UART1's interrupt is masked. After draining, resetting
and gating UART1, it restores the inherited mux and releases the leases. The
image passes the same rate to word 5 of the D80 startup mode patch record. If
the controller does not answer at the configured rate or APB_UART cannot be
leased, startup fails without a silent fallback, restores APB_UART, and records
the H4 fault reason and HCI state in `fault_detail`. The AIC8800D80 completed
HCI identification, a GATT exchange and 100 ordered notifications at
3.125 Mbaud in board entry `1796981362451654746-ee590f71`, then returned
normally after restoring APB_UART. [Vendor configuration parser][aic-baud-override]
[Radio evidence](../evidence/radio.jsonl)

A continuous 8N1 stream carries up to 312,500 wire bytes per second at the
3.125 Mbaud default and 150,000 at the 1.5 Mbaud vendor rate. The 128-byte
FIFO trigger corresponds to about 2,441 and 1,172 threshold-sized bursts per
second, respectively. A shorter burst can interrupt when the
FIFO's character timeout expires. The owner drains up to one 256-byte FIFO
on that wake and preserves each byte's line status. It parses staged data
in 64-byte slices, with the interrupt masked until staging drains. Keeping
the interrupt masked allows the owner to consume bytes already below the
trigger without waiting for a second interrupt. The measurement build
records the interrupt count and FIFO processing time.

## Throughput ceilings and binding limits

Each Bluetooth direction passes through two serial bottlenecks: the UART1 H4
link between the A733 and the AIC8800D80, and the radio air interface between
the AIC8800D80 and its peer. At 3.125 Mbaud the air interface binds every
streaming direction in both Classic BR/EDR and Bluetooth LE. At the vendor
1.5 Mbaud rate, UART1 binds both.

### Controller parameters reported on the board

The board evidence in [docs/evidence/radio.jsonl](../evidence/radio.jsonl)
establishes the controller limits that enter the ceiling arithmetic:

- **Controller identity and Classic buffers** (`1796889884602105660-0be27cca`):
  HCI and LMP version 13 (Bluetooth Core 5.4), manufacturer ID 2875, Classic
  ACL buffer size 1,021 bytes with 9 controller buffers, and SCO buffer size
  255 bytes with 4 controller buffers.
- **LE buffers** (`1796968521972344817-dd7470ae`): LE ACL buffer size 251
  bytes with 14 controller buffers.
- **LE transport** (`1796970287571737987-c8282741`,
  `1796982443528697982-34595b42`, `1796982983692025351-2701c6f9`): LE 2M PHY
  and 251-octet, 2,120 µs Data Length Extension in both directions.
- **LE minimum connection interval** (`1796982037729993630-85ac353a`,
  `1796982443528697982-34595b42`, `1796982983692025351-2701c6f9`): when the
  host requests 7.5 ms in either the central or peripheral role, the
  AIC8800D80 firmware reports success and applies 13.75 ms (11 units of
  1.25 ms).
- **Controller-to-host flow control** (`1796918557860911347-7d253014`): the
  controller refuses `HCI Host Buffer Size` with status `0x11`. Receive flow
  control is hardware RTS/CTS on UART1 alone.

### UART1 H4 wire ceiling

UART1 runs full duplex at 3,125,000 baud in 8N1 framing (10 wire bits per
byte) with independent 256-byte transmit and receive FIFOs and hardware
RTS/CTS. Each direction carries at most `3,125,000 / 10 = 312,500` wire bytes
per second (`150,000` wire bytes per second at 1.5 Mbaud). Hardware RTS/CTS
adds no in-band bytes when the host keeps pace with the link.

- **Classic SPP (`N1 = 1,012` bytes):** each RFCOMM UIH data frame without a
  credit byte carries 5 bytes of RFCOMM header and FCS (address, control,
  2-byte length for `N1 >= 128`, and FCS; RFCOMM 1.2 §5.4), 4 bytes of L2CAP
  Basic header (Core 5.4, Vol 3 Part A §3.1), and 5 bytes of H4/HCI ACL header
  (1-byte H4 type `0x02` plus 4-byte ACL header; Vol 4 Part A §2, Vol 4
  Part E §5.4.2). That totals `1,012 + 5 + 4 + 5 = 1,026` wire bytes per frame
  and `1,021` ACL payload bytes, matching the controller's exact ACL buffer
  size.
  - Transmit wire ceiling: `312,500 × 1,012 / 1,026 = 308,236 B/s` (at
    1.5 Mbaud: `147,953 B/s`).
  - Receive wire ceiling: each coalesced RFCOMM credit grant is a zero-length
    UIH frame with a 1-byte length field and 1-byte credit field, totaling 5
    RFCOMM bytes, 4 L2CAP bytes and 5 H4/HCI bytes (`14` wire bytes on UART
    TX). The controller returns one 8-byte HCI `Number Of Completed Packets`
    event (Vol 4 Part E §7.7.19) on UART RX for each grant. With a 32-slot
    window coalescing 8 credits per grant, reverse completion traffic adds
    `8 / 8 = 1` wire byte per received data frame (`1,027` wire bytes per
    frame), giving `312,500 × 1,012 / 1,027 = 307,936 B/s`.
  - At `N1 = 667` bytes (`681` wire bytes per frame), the UART TX ceiling is
    `312,500 × 667 / 681 = 306,076 B/s`.
- **Bluetooth LE (244-byte ATT payload, `ATT_MTU = 247`):** each ATT Write
  Command or Notification carries 3 ATT header bytes (1-byte opcode plus
  2-byte handle; Vol 3 Part F §§3.4.5.3 and 3.4.7.1), 4 L2CAP bytes and 5
  H4/HCI bytes, totaling `244 + 3 + 4 + 5 = 256` wire bytes, which equals
  one UART1 FIFO.
  - Receive and transmit wire ceiling: `312,500 × 244 / 256 = 297,852 B/s`
    (at 1.5 Mbaud: `142,969 B/s`). On TX, HCI `Number Of Completed Packets`
    events travel in the opposite (RX) direction and do not consume TX wire
    time.
  - For 200-byte ATT notifications (`212` wire bytes per packet), the wire
    ceiling is `312,500 × 200 / 212 = 294,811 B/s`.

### Classic BR/EDR air-interface ceiling

BR/EDR uses `625 µs` time-division duplex slots (Core 5.4, Vol 2 Part B
§2.2.1). A maximum-length 5-slot ACL packet followed by the mandatory 1-slot
reverse reply occupies 6 slots, or `3,750 µs` (`266.67` cycles per second).
Packet payload limits follow Core 5.4, Vol 2 Part B §6.5, Table 6.8;
`bt_acl.c` enables every 3-slot and 5-slot 2M/3M EDR packet type reported by
`Read Local Supported Features` (Vol 4 Part E §7.1.5):

- **3-DH5 (1,021-byte max ACL payload):** raw ACL ceiling is
  `1,021 / 0.00375 = 272,267 B/s` (`2,178.1 kbit/s`). One 1,012-byte RFCOMM
  UIH frame uses `1,012 + 5 + 4 = 1,021` ACL payload bytes and fits in one
  3-DH5 packet with zero fragmentation. Reverse 9-byte ACL credit grants fit
  inside the mandatory 1-slot reverse reply (DH1 carries up to 27 bytes,
  2-DH1 up to 54 bytes, 3-DH1 up to 83 bytes) and consume no extra slots. The
  unidirectional 3-DH5 SPP payload ceiling is therefore
  `1,012 / 0.00375 = 269,867 B/s` in each direction.
- **2-DH5 (679-byte max ACL payload):** raw ACL ceiling is
  `679 / 0.00375 = 181,067 B/s`. A 667-byte RFCOMM frame (`676` ACL bytes)
  fits in one 2-DH5 packet, giving a 2-DH5 SPP ceiling of
  `667 / 0.00375 = 177,867 B/s`. If a link drops to 2-DH5 while carrying
  1,012-byte RFCOMM frames, each 1,021-byte ACL packet fragments into one
  2-DH5 (679 bytes, 6 slots) and one 2-DH3 (342 bytes, 4 slots), taking 10
  slots (`6,250 µs`) and capping throughput at `1,012 / 0.00625 = 161,920 B/s`.

Board run `1796983320498800501-e7b44724` sustained `201,021 B/s` over 524 KiB,
which exceeds the 181,067 B/s raw 2-DH5 ceiling and proves the link negotiates
3-DH5. At 3.125 Mbaud, **3-DH5 air time (`269,867 B/s`) binds Classic SPP in
both directions**, well below the 307.9–308.2 kB/s UART1 ceiling.

### Bluetooth LE air-interface ceiling

On the LE 2M PHY (`2 Msym/s`, `4 µs` per octet), every Data Channel PDU adds
2 preamble octets, 4 access-address octets, 2 header octets and 3 CRC octets
to its payload (Core 5.4, Vol 6 Part B §§2.1 and 2.4.1), separated by
`T_IFS = 150 µs` (§4.1.1):

- A full 251-octet unencrypted LL Data PDU is `262` octets on air (`1,048 µs`;
  with a 4-octet encryption MIC, `266` octets or `1,064 µs`).
- A reverse empty ACK PDU (0-octet payload) is `11` octets (`44 µs`).
- One unidirectional data-plus-ACK cycle takes
  `1,048 + 150 + 44 + 150 = 1,392 µs` unencrypted (`1,408 µs` encrypted) and
  delivers `244` ATT payload bytes (`251 - 4` L2CAP `- 3` ATT).
- The continuous 2M PHY ATT payload ceiling (zero inter-event guard) is
  `244 / 0.001392 = 175,288 B/s` unencrypted (`173,295 B/s` encrypted). For
  200-byte ATT notifications (`207` LL octets = `872 µs`; `1,216 µs` per
  cycle), the continuous ceiling is `200 / 0.001216 = 164,474 B/s`.

Inside a connection interval `T_CI` (Core 5.4, Vol 6 Part B §§4.5.1 and
4.5.10), `N` unidirectional packets occupy `N × 1,392 - 150 µs` on air, leaving
`T_CI - (N × 1,392 - 150) µs` for the controller's event-closing and radio
scheduling guard. Shorter intervals lose a larger fraction of airtime to both
that fixed per-event guard (about 2–3 ms on single-antenna combo controllers)
and integer-packet truncation:

| Connection interval | Theoretical max `N` (`guard`) | Theoretical max rate | Rate with ≥2 ms guard (`N`, `guard`) |
| --- | --- | ---: | --- |
| 7.50 ms (`7,500 µs`) | 5 (`690 µs`) | 162,667 B/s | 130,133 B/s (4 pkts, `2,082 µs`) |
| 13.75 ms (`13,750 µs`, AIC floor) | 9 (`1,372 µs`) | 159,709 B/s | 141,964 B/s (8 pkts, `2,764 µs`) |
| 30.00 ms (`30,000 µs`) | 21 (`918 µs`) | 170,800 B/s | 162,667 B/s (20 pkts, `2,310 µs`) |
| 50.00 ms (`50,000 µs`) | 36 (`38 µs`) | 175,680 B/s | 165,920 B/s (34 pkts, `2,822 µs`) |

At the AIC8800D80's enforced 13.75 ms interval, 10 packets require `13,770 µs`
and cannot fit; 9 packets (`159,709 B/s`) is the hard physical limit and 8
packets (`141,964 B/s`) is the ceiling with a 2.76 ms fixed guard.
Board run `1796982443528697982-34595b42` at 13.75 ms delivered `135,213 B/s`
RX (7.62 packets/event) and `131,877 B/s` TX (7.43 packets/event).

The fixed-guard column in the table above assumes the controller and peer fill
each connection event up to a constant 2–3 ms guard independent of `T_CI`.
When a controller enforces a proportional air-time duty cycle or per-packet
scheduling overhead, or when the peer paces writes/notifications through a
high-level host stack (such as BlueZ D-Bus per-packet signals and method
calls), sustained throughput stays near 74–80% of the continuous 2M ceiling
(about 130–140 kB/s, or 1.75–1.88 ms/packet) even at 50 ms instead of climbing
to 165 kB/s. Entry `1796981362451654746-ee590f71` (`157,222 B/s` for 100
200-byte notifications) predates `interval_summary` recording, so its active
connection interval is unknown, and its short 100-packet first-to-last window
omits the trailing inter-event idle gap while dividing all 100 packets by 99
inter-packet intervals. The `pacing` telemetry in `apps/bluetooth-check`
distinguishes these mechanisms on the board by reporting within-event packet
spacing, inter-event idle gaps, packets per event, and TX controller credit
stalls directly.

At 3.125 Mbaud, **the LE 2M air interface and link-layer/peer pacing bind both
directions** (below the `159,709 B/s` 13.75 ms physical limit and `175,288 B/s`
continuous 2M limit, versus `297,852 B/s` on UART1). The controller's 14 LE
ACL buffers hold 19.5 ms of 2M air time (`14 × 1,392 µs`), while UART1 refills
each 256-byte packet in `819 µs`, so TX buffers do not starve when the host
feeds UART1 without half-duplex RX stalls.

### Summary of binding limits at 3.125 Mbaud

| Path | UART1 H4 ceiling | Air-interface ceiling | Binding limit |
| --- | ---: | ---: | --- |
| Classic SPP RX (`N1 = 1,012`, 3-DH5) | 307,936 B/s | 269,867 B/s | BR/EDR 3-DH5 air |
| Classic SPP TX (`N1 = 1,012`, 3-DH5) | 308,236 B/s | 269,867 B/s | BR/EDR 3-DH5 air |
| Classic SPP RX (`N1 = 667`, 2-DH5) | 302,522 B/s | 177,867 B/s | BR/EDR 2-DH5 air |
| LE 2M RX / TX, 244 B ATT, 13.75 ms | 297,852 B/s | 159,709 B/s (9 pkts) / 141,964 B/s (8 pkts) | LE 2M air / controller & peer pacing |
| LE 2M RX / TX, 244 B ATT, 50.00 ms | 297,852 B/s | 175,288 B/s (continuous) / 165,920 B/s (fixed 2 ms guard) | LE 2M controller / peer pacing (~130–140 kB/s observed) |
| LE 2M RX, 200 B ATT, continuous | 294,811 B/s | 164,474 B/s | LE 2M air |

## Host checks cover idle waits and retained failure

The [transport check](../../checks/event-uart-h4.py) executes the actual
UART/H4, FreeRTOS kernel and precise timer with modeled UART and interrupt
effects. It records zero wakes during one idle second and services both a
short burst and a half-full FIFO in one wake each. The checks cover burst
ordering, suffixes, full-duplex ACL TX during active RX, backpressure,
deadlines, faults and a FIFO query with pending BUSY. Forty-one active/retired
timer pairs exercise the application query. Six negative controls include the
shorter FIFO read that leaves the half-full burst incomplete after one wake.

The native binding check (`checks/os-headset-uart-events.py`, retired with the headset library) executed the
actual OS owner, FreeRTOS kernel, deadline backend and quiesce registry. Its
UART/GIC and application boundaries are modeled. It covers idle, short receive
timeout, copied upper work, software RX backlog before TX, blocked credit,
synchronization/rearm delay and failure, arm races, earliest timestamp,
classification expiry, upper deadlines, stop and the shared radio owner.
Its software-only upper-pass case executes the actual FIFO query and UART
interrupt classifier, preserving BUSY until the following interrupt faults.
Targeted negative controls restore the corresponding defects. Its admitted
5,000 µs test profile leaves 1,586 µs after the receive-trigger reserve.
The standalone active-H4 owner records zero idle wakes per second; the precise
polling profile wakes 1,000 times per second. These host figures do not measure
physical WFI residency or receive latency.

The wire admission check (`checks/os-headset-uart-profile.py`, retired with the headset library) started with
a modeled immutable external profile. It validates the frozen bytes through
the Bluetooth preparation checks and the OS asset adapter, then loads the
adapter's exact upload plan into the native image emulator. The actual native
identity copy, profile validators, SHA-256 implementation and UART plan execute;
only coherence publication is modeled inside that entry. Board EL3 startup and
whole-session admission do not execute. Native `offsetof` and `sizeof` supply
the input layout, including the deferred-mode field.

The wire cases cover deferred mode one, a valid field change with stale and
updated identities, deferred mode zero with a new identity, and the 3,414 µs
budget boundary. Deferred mode one reaches publication with either matching
identity; each invalid input leaves the native copy unavailable.
The host's typed session producer cannot yet grant a headset
session; this external-input check does not implement that producer or supply
physical scheduling authority.

The [UART reference](../uart.md) pins A733 manual V1.00, section 18.10, and
Linux BSP revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`.
`sunxi-uart-ng.h` has SHA-256
`20d584972c8d32a2f48f19af15a182f371571be16dc497cbd6a12cd88747c84a`.
The manual's IIR table defines receive timeout after four character times
without received data or an RBR read, with data still in the FIFO; sections
18.10.9.13 and 18.10.9.15 define USR and the read-only receive FIFO level.
These cached references establish modeled register
effects. Board timing, physical interrupt routing, headset interoperability
and fault recovery remain unqualified.

[aic-uart-rates]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.h#L380-L415
[aic-d80-config]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_8800d80.c#L324-L339
[aic-mode-patch]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.c#L690-L719
[aic-baud-override]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.c#L947-L1012
