# Bluetooth H4 and its native owner use deferred UART interrupts

The shared radio owner task drives the AIC8800D80 Bluetooth controller over
Universal Asynchronous Receiver-Transmitter 1 (UART1) using H4 packet framing
at 3.125 Mbaud by default (overridable via `SUNSTONE_A733_BLUETOOTH_UART_BAUD`
to any exact rate from 1.5 to 3.25 Mbaud). Bluetooth headsets connect as
Hands-Free Profile (HFP) peers on the same radio owner
([apps/os/bluetooth.c](../../apps/os/bluetooth.c),
[apps/os/bluetooth-classic-hfp.c](../../apps/os/bluetooth-classic-hfp.c),
[bluetooth-hfp.md](../bluetooth-hfp.md)).

Immediately after Host Controller Interface (HCI) initialization and before
sending the first command or unmasking Generic Interrupt Controller (GIC)
interrupt 35, the [Bluetooth service](../../apps/os/bluetooth.c) switches H4
into deferred interrupt mode by calling `bt_h4_irq_enable`.

## The radio owner rearms UART1 after taking its interrupt

UART1 uses GIC `INTID 35` and pins PG6 through PG9. The
[OS interrupt table](../../apps/os/image-tables.c) routes `INTID 35` to core 0
in the default build. The interrupt service routine `os_bluetooth_irq` touches
no UART registers. Inside a critical section, it masks `INTID 35` at the GIC
distributor, records the timestamp, sets `IRQ_PENDING` in `bt.pending`, and
notifies the radio owner task.

Application posts and UART1 interrupts set separate bits (`TASK_PENDING` and
`IRQ_PENDING`) in `bt.pending`. `serve()` consumes both at the start of a pass
and records a wait-histogram sample only when `IRQ_PENDING` was set. If a new
interrupt arrives while the owner is servicing a software request, the line
stays masked until the next pass consumes that interrupt. On controller
restart, `forget_controller` clears `IRQ_PENDING` from the closed port while
preserving pending software work. `ss_bluetooth_irq_wait` samples each
histogram bin and maximum independently with relaxed atomic loads, so an
interrupt serviced concurrently with the read can appear in part of the
snapshot.

The owner synchronizes with `os_bluetooth_irq` at open and close. During
normal service, it serializes GIC rearm against the interrupt handler inside a
short critical section and waits outside the critical section for distributor
register writes to propagate (up to 100 attempts with 10 µs sleeps). When HFP
synchronous audio is configured, the owner enforces the radio service window
bound from interrupt arrival through GIC rearm.

Each H4 step in deferred mode calls `a733_uart_interrupt_rx_first` to classify
one Interrupt Identification Register (IIR) cause. Receive data, line status,
and receive-timeout causes keep existing byte budgets and per-byte error flags.
The owner rearms `INTID 35` only when `bt_h4_irq_ready` returns `1`. If every
receive record slot is occupied, the line stays masked until upper consumers
release a slot.

`bt_h4_irq_ready` checks receive staging and free record slots only. Bytes
sitting in the hardware first-in, first-out (FIFO) buffer below its 128-byte
trigger do not block rearm because the four-character receive-timeout interrupt
must remain able to wake the owner. `bt_h4_irq_ready` does not establish GIC
synchronization, a stopped peer, completed transmit data, or port retirement.

## The LE service sizes H4 storage after controller identification

During HCI identification, `bt_hci_init` uses two 257-byte event records
(`BT_HCI_BOOT_RX_RECORDS = 2`) so one holds the reply to the active command
while the second can hold an unsolicited event. After identification finishes,
the Bluetooth service allocates 22 run-time receive records from the unified
memory ledger (`RECEIVE_RECORDS = 1 + (BT_H4_BUDGET - 1) / 3`) and installs
them at an idle H4 boundary with `bt_hci_use_receive`, keeping UART ownership
and record serial numbers intact.

Each record's capacity comes from `bt_hci_receive_capacity`, which covers the
largest HCI event (257 bytes), the controller's reported Classic Asynchronous
Connection-Less (ACL), Low Energy (LE) ACL, and Synchronous Connection-Oriented
(SCO) buffer sizes plus their HCI headers, and the largest incoming Logical
Link Control and Adaptation Protocol (L2CAP) Protocol Data Unit (PDU) admitted
by the declared application. Because controller buffer reports describe
host-to-controller traffic, the admitted incoming PDU size is evaluated
separately. A 1,021-byte Classic ACL payload requires 1,025 bytes with its
four-byte HCI header, while the one-byte H4 type prefix is parsed separately
([Bluetooth Core 5.4, Vol 4 Part E §§5.4, 7.4.5, and 7.8.2](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/host-controller-interface-functional-specification.html)).

A 64-byte receive batch takes about 205 µs on UART1 at 3.125 Mbaud (427 µs at
1.5 Mbaud) with ten wire bits per byte. Its first byte can finish a partial
record from the previous batch, and each subsequent record needs at least three
wire bytes, so one 64-byte batch can complete at most 22 records. The owner
processes and releases completed records during the pass. Automatic Request to
Send and Clear to Send (RTS/CTS) flow control prevents hardware FIFO overflow
during service pauses because host-to-controller HCI credits do not throttle
incoming packets.

## Short receive bursts precede command transmission

UART1 has a 256-byte receive FIFO configured with a half-full (128-byte)
interrupt trigger. Seeing no interrupt or Transmitter Holding Register Empty
(THRE) in IIR therefore does not guarantee an empty receive FIFO. The UART
driver classifies IIR before inspecting the UART Status Register Receive FIFO
Not Empty bit (`USR.RFNE`, bit 3). Reading `USR` leaves received bytes and Line
Status Register (`LSR`) error bits intact, while acknowledging `USR.BUSY`, so
reading `USR` before `IIR` could hide a pending `BUSY` fault.

To test for an empty receive FIFO without touching `USR`, `a733_uart_rx_empty`
reads the Receive FIFO Level register (`UART_RFL` at offset `0x84`, bits 8
through 0). That query requires an enabled FIFO and leaves `IIR`, `BUSY`,
`LSR`, and queued bytes untouched so a later interrupt classifier still
observes any `BUSY` condition.

When a THRE interrupt fires for a pending HCI command, any unread RX byte
withholds command transmission and disables the TX interrupt until a
receive-timeout interrupt drains RX, framing finishes, and command transmission
becomes eligible again.

ACL and SCO data packets use UART1's independent 256-byte transmit FIFO
without waiting for an idle RX line. After each step drains and parses ready RX
bytes so already-arrived packets retain earlier serial numbers, deferred
service writes up to 256 bytes of a new ACL or SCO frame into the TX FIFO on
the first pass even while an incoming packet is mid-assembly or bytes remain in
RX. Once bytes enter the TX FIFO with THRE armed, later passes wait for a THRE
interrupt (IIR cause 2) before refilling the next 256-byte chunk so the owner
does not trickle a few bytes per loop. A 251-byte LE ACL packet or a 14-byte Radio Frequency Communication (RFCOMM)
credit grant enters the TX FIFO in one wake, and a 1,026-byte Classic ACL
packet fills the FIFO in full-FIFO THRE bursts. Transmit offsets advance
only by accepted bytes, while uncertain writes retain the frame and forbid
retransmission.

Because UART1's register page (`0x02501000`) is mapped `Device-nGnRnE`,
accesses stay in program order without per-byte barriers. The radio owner uses
plain `a733_mmio_read32` and `a733_mmio_write32` inside its UART callbacks and
issues `a733_mmio_dsb_sy()` at setup, teardown, `serve()`, and GIC boundaries.

### UART1 FIFO CPU floor under polled MMIO

The FIFO loop in [drivers/uart/a733_uart.c](../../drivers/uart/a733_uart.c)
checks `LSR` (`0x02501014`) before reading each byte from `RBR` (`0x02501000`),
and checks `USR` (`0x0250107c`) before writing each byte to `THR`
(`0x02501000`), matching Linux `sunxi-uart-ng`. Each byte performs two
synchronous `Device-nGnRnE` Advanced Peripheral Bus (APB) transactions to
`APB_UART` (50 MHz, 20 ns cycle at 3.125 Mbaud). Each synchronous APB round
trip takes roughly 165 to 170 ns (8 to 8.5 APB cycles), establishing a hardware
memory-mapped I/O (MMIO) floor of 330 to 340 ns per byte.

Caching callback pointers, register addresses, flags, and running counts across
the inner loop leaves roughly 15 to 25 ns per byte for loop and indirect-call
instructions plus 5 to 7 ns per byte of amortized per-burst overhead (`IIR`
read, deadline checks, and trailing empty `LSR` read). Total FIFO CPU cost sits
near 345 to 370 ns per byte (about 9% of core 0 at 252 kB/s Classic Serial Port
Profile and about 5% at 135 kB/s LE). Going below the 330 to 340 ns per byte
APB floor requires UART1 Direct Memory Access (DMA request 15).

Queuing a command, ACL frame, or SCO frame arms the THRE interrupt directly, so
work published after a transport pass wakes the owner without waiting for any
scheduler tick.

## Protocol progress and absolute wake deadlines

During `serve()`, [apps/os/bluetooth.c](../../apps/os/bluetooth.c) computes a
compact state hash (`progress()`) across H4 cursors, HCI state, Classic state,
LE scan/advertising/link/security queues, and the event ring head. `serve()`
loops until one pass leaves that hash unchanged, then sets `ble.blocked` if any
link or response is waiting on event-ring space and checks once more before
sleeping so an application read between the two checks cannot miss a wake.

`os_bluetooth_next_deadline(until)` returns the minimum of `until` and every
active Bluetooth timer without performing hardware I/O. It covers the PM3 wake
gap, controller restart delay, close timeout, H4 partial-frame and transmit
deadlines, HCI command deadlines, LE scan expiry, LE link/GATT/security/update
timers, and Classic profile/audio/reconnection deadlines (`os_classic_deadline`).
The shared radio owner feeds this minimum to `sunstone_deadline_wait_until` so
idle Bluetooth causes zero periodic timer wakeups.

## The receive guard preserves the authenticated total bound

For HFP synchronous audio, the HCI scheduling contract spans from controller
event emission to actual ACL Connection Request classification. UART1 is 8N1
with a 128-byte FIFO trigger and a four-character receive timeout. If bytes
arrive spaced just under four character times apart, the trigger can wait
nearly four character times per byte across 128 bytes. `configure_synchronous`
in [apps/os/bluetooth.c](../../apps/os/bluetooth.c) therefore computes the
hardware trigger reserve as
`4 × ceil(128 × 10 × 1,000,000 / actual_baud)` microseconds (1,639 µs at 3.125
Mbaud, 3,414 µs at 1.5 Mbaud).

`configure_synchronous` adds that trigger reserve to the radio task's 1 s
supervision window (`os_task_rows[OS_TASK_RADIO].window_us`) to form
`bt.hfp_latency_us` and passes `synchronous_current` as the HCI authority
callback. On every UART1 interrupt while HFP is configured, `os_bluetooth_irq`
stamps `bt.hfp_irq_at`, and both `synchronous_current` and the GIC rearm path
fault the service if an interrupt waits longer than the 1 s service window.
Because UART1 uses automatic RTS/CTS, a Wi-Fi pass longer than one half-FIFO
wire time (410 µs at 3.125 Mbaud) holds the controller with zero byte loss.
Incoming ACL admission requires the 2 s response timeout plus `bt.hfp_latency_us`
(about 1 s) to stay below the controller's read-back Connection Accept Timeout
(5 s by default).

## Stop preserves the existing retirement proof

The quiesce callback (`quiesce_step` in `apps/os/bluetooth.c`) stops admission
and wakes the radio owner without performing device I/O. The owner disconnects
LE links, stops Classic and sends `HCI Reset` (`bt_hci_stop`), masks and
synchronizes `INTID 35`, de-asserts RTS (`a733_uart_hold_rx`) until RX stops,
flushes and drains UART1 until `LSR_TEMT`, asserts reset for 10 µs, clears the
gate, drives PM3 low, restores `APB_UART` if changed, and releases pin and
clock leases before the radio owner powers off the module
([bluetooth-return.md](bluetooth-return.md)). Faults retain unreleased
resources and halt further device service.

## A measurement build times the Bluetooth owner on core 0

Configuring `SUNSTONE_A733_BLUETOOTH_MEASURE=ON` pins the radio owner, UART1,
and SDIO interrupts to core 0. `ss_bluetooth_measurement` snapshots UART
interrupts, FIFO byte counts, HCI events, ACL packets, and 24 MHz counter CPU
time for FIFO transfers, HCI dispatch, and owner dispatch. The CPU accounting
generation detects interrupts or context switches during a sample, excluding
interrupted samples from CPU time totals while keeping them in total counts.

In central measurement runs, scan-report and notification latency start when H4
finishes framing the last packet that produced the event and end when the
application reads the event, measuring framing through application delivery
(excluding radio airtime and UART wire time). The ATT receive store reserves
8-byte timestamp slots beside its payload budget when measurement is enabled.

In `STREAM_EXACT` mode, the [central fixture](../../apps/bluetooth-check/le.c) also
records LE pacing telemetry, including receive connection-event count
(splitting consecutive packets separated by at least 2.5 ms), peak packets per
event, mean and maximum inter-packet spacing within and across events, and
transmit pacing from `ss_ble_tx_pacing` (`Number Of Completed Packets` event
count, completed packet count, zero-credit stalls in `bt_le`, and busy
client-slot stalls in `apps/os/bluetooth.c`).

Linker maps quantify Bluetooth code and static writable memory (summing the
Bluetooth owner, protocol objects, and TinyCrypt while excluding alignment,
shared runtime code, task stacks, and ledger allocations).

| Image | Bluetooth instructions | Static writable bytes | Application Bluetooth declarations | Shared UART instructions |
| --- | ---: | ---: | ---: | ---: |
| LE HID and SD storage, ELF `8b3dede6c5e1a6ed` | 85,700 B | 4,248 B | 19,545 B | 8,196 B |
| Classic HID and serial measurement, ELF `bc7cbd1672c81e1c` | 230,788 B | 38,048 B | 1,444 B | 8,212 B |

On the AIC8800D80, the 22-record H4 receive store for LE holds
22 × (1,025 payload bytes + 64 metadata bytes), rounding the 23,958-byte
request to 24,576 bytes in the ledger. The Classic measurement fixture reserves
65,536 bytes (including 4 KiB ledger rounding per allocation) for one ACL link,
one L2CAP link (42,896 bytes before rounding), three dynamic channels, one
RFCOMM registry entry, one security connection, and one link key, plus 24,576
bytes for the timestamped H4 receive store
([H4 allocation](#the-le-service-sizes-h4-storage-after-controller-identification),
[Classic declaration](bluetooth-classic-api.md#connecting-and-reading-input)).

The vendor Bluetooth driver lists 115,200, 921,600, 1,500,000, and 3,250,000
baud, defaulting the D80 loader to 1,500,000 baud in the mode patch
([vendor rate enumeration][aic-uart-rates], [D80 config][aic-d80-config],
[mode patch][aic-mode-patch]).

### APB_UART selects the wire rate from its existing parents

UART1 is clocked by `APB_UART`. A733 User Manual v1.00 §4.1.6.69 lists five
mux parents (`SYS_CLK24M`, `RTC_32K`, `RC16M`, `PERI0_600M_BUS`, and
`PERI0_480M_BUS`) followed by a five-bit integer divider (1 through 32).
Section 4.1.6.6 derives 600 MHz from `PLL_PERI0` 2X (1.2 GHz) and 480 MHz from
its own integer divider. Sections 18.10.6.2 and 18.10.9.3 through 4 define the
UART baud rate as `APB_UART / (16 × divisor)` using the 16-bit integer in `DLL`
and `DLH`, with no fractional divider
([pinned CCU driver](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/clk/sunxi-ng/ccu-sun60iw2.c#L95-L122),
[APB_UART mux](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/clk/sunxi-ng/ccu-sun60iw2.c#L465-L468),
[UART divisor](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/uart/sunxi-uart-ng-core.c#L1077-L1087)).

| Requested Mbaud | Parent MHz | APB divider | UART divisor | Generated Mbaud | Signed error |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1.500 | 24 | 1 | 1 | 1.500 | 0 ppm |
| 2.000 | 480 | 15 | 1 | 2.000 | 0 ppm |
| 2.500 | 480 | 12 | 1 | 2.500 | 0 ppm |
| 3.000 | 480 | 10 | 1 | 3.000 | 0 ppm |
| 3.125 | 600 | 12 | 1 | 3.125 | 0 ppm |
| 3.250 | 480 | 9 | 1 | 3.333333 | +25,641 ppm |
| 4.000 | 600 | 9 | 1 | 4.166667 | +41,667 ppm |

The bottom two rows exceed the UART driver's 5,000 parts per million (ppm)
error bound. Holding
`PLL_PERI0` at its admitted operating point makes 3.125 Mbaud (600 MHz divided
by 12 divided by 16) the highest exact host rate within the vendor's 3.25 Mbaud
ceiling ([board clock audit](../clock-audit.md#current-sunstoneos-rates-against-vendor-top-and-hardware-limits)).

The firmware loader and Bluetooth service share the 3,125,000 baud default
(`AIC8800_BT_UART_DEFAULT_BAUD`), overridable via
`SUNSTONE_A733_BLUETOOTH_UART_BAUD` for exact rates from 1,500,000 to 3,250,000
baud. For rates above 1,500,000 baud, `open_port` leases `PLL_PERI0` shared and
`APB_UART` and `UART1` exclusive, confirms integer PLL operation and checks
that all seven main UARTs are gated and in reset before switching the mux, and
restores the inherited mux after closing UART1. If `APB_UART` cannot be leased
or the controller does not respond, startup fails without silently lowering the
baud rate and records the fault in `fault_detail`. Board run
`1796981362451654746-ee590f71` completed HCI identification, a GATT exchange,
and 100 ordered notifications at 3.125 Mbaud and returned cleanly after
restoring `APB_UART` ([vendor baud override][aic-baud-override],
[radio evidence](../evidence/radio.jsonl)).

An 8N1 link carries up to 312,500 wire bytes per second at 3.125 Mbaud (150,000
at 1.5 Mbaud), giving about 2,441 (or 1,172) 128-byte trigger bursts per
second. Shorter bursts interrupt on the four-character receive timeout. The
owner drains up to 256 bytes per wake with per-byte line status and parses in
64-byte slices while keeping `INTID 35` masked until staging empties.

## Throughput ceilings and binding limits

Every Bluetooth stream traverses two serial links in series, namely UART1 H4
between the A733 and the AIC8800D80, and the radio air interface between the
AIC8800D80 and its peer. At 3.125 Mbaud, the air interface limits every
streaming direction in both Classic BR/EDR and Bluetooth LE. At 1.5 Mbaud,
UART1 limits both.

### Controller parameters reported on the board

Board runs in [docs/evidence/radio.jsonl](../evidence/radio.jsonl) establish
the AIC8800D80 limits used in the ceiling calculations.

- **Controller identity and Classic buffers (`1796889884602105660-0be27cca`).**
  HCI and Link Manager Protocol (LMP) version 13 (Core 5.4), manufacturer ID
  2875, Classic ACL buffer size 1,021 bytes with 9 buffers, and SCO buffer size
  255 bytes with 4 buffers.
- **LE buffers (`1796968521972344817-dd7470ae`).** LE ACL buffer size 251 bytes
  with 14 buffers.
- **LE transport (`1796970287571737987-c8282741`,
  `1796982443528697982-34595b42`, `1796982983692025351-2701c6f9`).** LE 2M
  physical layer (PHY) and 251-octet, 2,120 µs Data Length Extension in both
  directions.
- **LE minimum connection interval (`1796982037729993630-85ac353a`,
  `1796982443528697982-34595b42`, `1796982983692025351-2701c6f9`).** When the
  host requests 7.5 ms in either role, the AIC8800D80 reports success and
  applies 13.75 ms (11 units of 1.25 ms).
- **Controller-to-host flow control (`1796918557860911347-7d253014`).** The
  controller refuses `HCI Host Buffer Size` with status `0x11`, so receive flow
  control relies on UART1 hardware RTS/CTS.

### UART1 H4 wire ceiling

At 3.125 Mbaud in 8N1 framing (10 bits per byte), UART1 carries at most
`3,125,000 / 10 = 312,500` wire bytes per second per direction (150,000 at 1.5
Mbaud).

- **Classic Serial Port Profile (`N1 = 1,012` bytes).** Each RFCOMM Unnumbered
  Information with Header check (UIH) frame without a credit byte adds 5 bytes
  of RFCOMM header and frame check sequence (RFCOMM 1.2 §5.4), 4 bytes of L2CAP
  Basic header (Core 5.4 Vol 3 Part A §3.1), and 5 bytes of H4/HCI ACL header
  (Vol 4 Part A §2, Vol 4 Part E §5.4.2), totaling `1,026` wire bytes and
  `1,021` ACL payload bytes (matching the controller's ACL buffer size).
  - Transmit wire ceiling is `312,500 × 1,012 / 1,026 = 308,236 B/s` (147,953
    B/s at 1.5 Mbaud).
  - Receive wire ceiling includes reverse 8-byte HCI `Number Of Completed
    Packets` events (Vol 4 Part E §7.7.19) returned on UART RX for each
    coalesced 14-byte RFCOMM credit grant sent on UART TX. Coalescing 8 credits
    per grant in a 32-slot window adds 1 byte per received frame (`1,027` wire
    bytes), giving `312,500 × 1,012 / 1,027 = 307,936 B/s`.
  - At `N1 = 667` bytes (`681` wire bytes), the transmit ceiling is
    `312,500 × 667 / 681 = 306,076 B/s`.
- **Bluetooth LE (244-byte ATT payload, `ATT_MTU = 247`).** Each Attribute
  Protocol (ATT) Write Command or Notification adds 3 ATT header bytes (Vol 3
  Part F §§3.4.5.3 and 3.4.7.1), 4 L2CAP bytes, and 5 H4/HCI bytes, totaling
  `256` wire bytes (one full UART1 FIFO).
  - Wire ceiling is `312,500 × 244 / 256 = 297,852 B/s` (142,969 B/s at 1.5
    Mbaud). On TX, `Number Of Completed Packets` events travel on RX and
    consume no TX airtime.
  - For 200-byte ATT notifications (`212` wire bytes), the wire ceiling is
    `312,500 × 200 / 212 = 294,811 B/s`.

### Classic BR/EDR air-interface ceiling

Classic BR/EDR divides time into 625 µs time-division duplex slots (Core 5.4
Vol 2 Part B §2.2.1). A five-slot ACL packet followed by the mandatory one-slot
reply takes 6 slots (`3,750 µs`, or `266.67` cycles per second). Packet payload
limits follow Core 5.4 Vol 2 Part B §6.5 Table 6.8, and `bt_acl.c` enables all
3-slot and 5-slot 2M/3M EDR packet types supported by `Read Local Supported
Features` (Vol 4 Part E §7.1.5).

- **3-DH5 (1,021-byte max ACL payload).** Raw ACL ceiling is
  `1,021 / 0.00375 = 272,267 B/s` (`2,178.1 kbit/s`). One 1,012-byte RFCOMM
  frame uses `1,021` ACL bytes with zero fragmentation, and 9-byte reverse
  credit grants fit inside the mandatory one-slot reply (`DH1` carries 27
  bytes, `2-DH1` carries 54, `3-DH1` carries 83). The unidirectional 3-DH5 SPP
  payload ceiling is `1,012 / 0.00375 = 269,867 B/s`.
- **2-DH5 (679-byte max ACL payload).** Raw ACL ceiling is
  `679 / 0.00375 = 181,067 B/s`. A 667-byte RFCOMM frame (`676` ACL bytes)
  yields `667 / 0.00375 = 177,867 B/s`. Sending 1,012-byte frames over 2-DH5
  fragments each 1,021-byte packet into one 2-DH5 (6 slots) and one 2-DH3 (4
  slots), taking 10 slots (`6,250 µs`) and capping throughput at
  `1,012 / 0.00625 = 161,920 B/s`.

Board run `1796983320498800501-e7b44724` sustained `201,021 B/s` across 524
KiB, exceeding the 181,067 B/s raw 2-DH5 limit and proving 3-DH5 negotiation.
At 3.125 Mbaud, 3-DH5 airtime (`269,867 B/s`) binds Classic SPP in both
directions below the 307.9 to 308.2 kB/s UART1 ceiling.

### Bluetooth LE air-interface ceiling

On the LE 2M PHY (`2 Msym/s`, 4 µs per octet), each Data Channel PDU adds 2
preamble octets, 4 access-address octets, 2 header octets, and 3 Cyclic
Redundancy Check (CRC) octets (Core 5.4 Vol 6 Part B §§2.1 and 2.4.1), spaced
by Inter-Frame Space `T_IFS = 150 µs` (§4.1.1).

- A 251-octet unencrypted Link Layer (LL) Data PDU occupies `262` octets on air
  (`1,048 µs`), or `266` octets (`1,064 µs`) with a 4-octet encryption Message
  Integrity Check (MIC).
- A reverse empty acknowledgement PDU occupies `11` octets (`44 µs`).
- One unidirectional data-plus-ACK cycle takes
  `1,048 + 150 + 44 + 150 = 1,392 µs` unencrypted (`1,408 µs` encrypted) and
  delivers `244` ATT payload bytes (`251 - 4` L2CAP `- 3` ATT).
- The continuous 2M PHY ATT payload ceiling with zero inter-event guard is
  `244 / 0.001392 = 175,288 B/s` unencrypted (`173,295 B/s` encrypted). For
  200-byte ATT notifications (`207` LL octets = `872 µs`, `1,216 µs` per
  cycle), the continuous ceiling is `200 / 0.001216 = 164,474 B/s`.

Inside a connection interval `T_CI` (Core 5.4 Vol 6 Part B §§4.5.1 and 4.5.10),
`N` unidirectional packets use `N × 1,392 - 150 µs` on air, leaving
`T_CI - (N × 1,392 - 150) µs` for the controller's event-closing and antenna
scheduling guard (typically 2 to 3 ms on single-antenna combo controllers).

| Connection interval | Theoretical max `N` (`guard`) | Theoretical max rate | Rate with ≥2 ms guard (`N`, `guard`) |
| --- | --- | ---: | --- |
| 7.50 ms (`7,500 µs`) | 5 (`690 µs`) | 162,667 B/s | 130,133 B/s (4 pkts, `2,082 µs`) |
| 13.75 ms (`13,750 µs`, AIC floor) | 9 (`1,372 µs`) | 159,709 B/s | 141,964 B/s (8 pkts, `2,764 µs`) |
| 30.00 ms (`30,000 µs`) | 21 (`918 µs`) | 170,800 B/s | 162,667 B/s (20 pkts, `2,310 µs`) |
| 50.00 ms (`50,000 µs`) | 36 (`38 µs`) | 175,680 B/s | 165,920 B/s (34 pkts, `2,822 µs`) |

At the AIC8800D80's 13.75 ms floor, 10 packets need `13,770 µs` and do not fit,
making 9 packets (`159,709 B/s`) the hard physical limit and 8 packets
(`141,964 B/s`) the limit with a 2.76 ms guard. Board run
`1796982443528697982-34595b42` at 13.75 ms achieved `135,213 B/s` RX (7.62
packets per event) and `131,877 B/s` TX (7.43 packets per event).

The fixed-guard column assumes a constant 2 to 3 ms per-event guard independent
of `T_CI`. Proportional air-time duty cycles, per-packet scheduling overhead,
or high-level host-stack pacing (such as BlueZ D-Bus per-packet calls) hold
sustained throughput near 74 to 80% of the continuous 2M ceiling (130 to 140
kB/s, or 1.75 to 1.88 ms per packet) even at 50 ms. Run
`1796981362451654746-ee590f71` (`157,222 B/s` over 100 200-byte notifications)
predates `interval_summary` logging and measured across 99 inter-packet
intervals without the trailing inter-event idle gap. `pacing` telemetry in
`apps/bluetooth-check` separates within-event spacing, inter-event gaps,
packets per event, and TX controller credit stalls directly.

At 3.125 Mbaud, the LE 2M air interface and controller or peer pacing bind both
directions below the 297,852 B/s UART1 ceiling. The controller's 14 LE ACL
buffers hold `14 × 1,392 µs = 19.5 ms` of 2M airtime, while UART1 refills each
256-byte packet in `819 µs`, preventing TX starvation under full-duplex UART
service.

### Summary of binding limits at 3.125 Mbaud

| Path | UART1 H4 ceiling | Air-interface ceiling | Binding limit |
| --- | ---: | ---: | --- |
| Classic SPP RX (`N1 = 1,012`, 3-DH5) | 307,936 B/s | 269,867 B/s | BR/EDR 3-DH5 air |
| Classic SPP TX (`N1 = 1,012`, 3-DH5) | 308,236 B/s | 269,867 B/s | BR/EDR 3-DH5 air |
| Classic SPP RX (`N1 = 667`, 2-DH5) | 302,522 B/s | 177,867 B/s | BR/EDR 2-DH5 air |
| LE 2M RX / TX, 244 B ATT, 13.75 ms | 297,852 B/s | 159,709 B/s (9 pkts) / 141,964 B/s (8 pkts) | LE 2M air and controller or peer pacing |
| LE 2M RX / TX, 244 B ATT, 50.00 ms | 297,852 B/s | 175,288 B/s (continuous) / 165,920 B/s (fixed 2 ms guard) | LE 2M controller or peer pacing (~130 to 140 kB/s observed) |
| LE 2M RX, 200 B ATT, continuous | 294,811 B/s | 164,474 B/s | LE 2M air |

## Host checks cover idle waits and retained failure

The [controller restart check](../../checks/bt-restart.py) exercises task
requests, interrupts arriving before or after a request, an interrupt during
service, delayed GIC rearm, withheld scan credits, and controller restart with
an unserved interrupt. It checks wait bins and maxima for UART1 and the
synchronous audio subset.

The [transport check](../../checks/event-uart-h4.py) runs the production
`a733_uart.c`, `bt_h4.c`, FreeRTOS kernel, and deadline timer against modeled
UART and GIC hardware. It verifies zero wakes during one idle second, single-wake
handling of both short bursts and half-full FIFOs, burst ordering, TX suffixes,
full-duplex ACL TX during active RX, backpressure, deadlines, faults, and
non-destructive `RFL` queries with pending `BUSY`, plus four negative mutations
that confirm failures when polling returns, `RFNE` gating is removed, FIFO RX
is capped to one parser slice, or `RFL` is replaced by destructive `USR` reads.

The [UART reference](../uart.md) pins A733 User Manual v1.00 §18.10 and Linux
Board Support Package (BSP) revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` (`sunxi-uart-ng.h`
SHA-256 `20d584972c8d32a2f48f19af15a182f371571be16dc497cbd6a12cd88747c84a`).
Section 18.10 defines the four-character receive timeout in IIR, `USR` in
§18.10.9.13, and `UART_RFL` in §18.10.9.15. Host checks prove software behavior
against modeled registers, while physical interrupt timings with concurrent
loads, physical headset interoperability, and silent-controller fault recovery
require board qualification.

[aic-uart-rates]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.h#L380-L415
[aic-d80-config]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_8800d80.c#L324-L339
[aic-mode-patch]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.c#L690-L719
[aic-baud-override]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.c#L947-L1012
