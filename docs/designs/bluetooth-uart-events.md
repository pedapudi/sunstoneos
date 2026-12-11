# Bluetooth H4 and its native owner use deferred UART interrupts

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

On transmitter-empty service, pending RX withholds TX and disables its
interrupt. A receive-timeout interrupt ends a short burst. After the owner
drains RX, completes framing and releases records, the transport rearms TX
when its eligibility predicates permit it. Deferred transmitter-empty service
fills up to the full 256-byte UART TX FIFO on one wake and continues an ACL or
SCO payload immediately after its header in the same wake, so a 251-byte LE ACL
packet or a 14-byte RFCOMM credit grant takes one TX interrupt. Counts advance
only the accepted suffix; uncertain writes retain the frame and prohibit
retransmission.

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
connection interval and reads notifications as they arrive. The scan and
notification latency starts when H4 finishes framing the last packet that
caused the application event. The application samples the counter when it
takes that event. This measures timestamped events from framing through
application receipt. Radio airtime and waiting for the UART to deliver the
packet occur before the timestamp. The ATT receive store appends a timestamp
to the completed PDU and reserves timestamp memory beside its ordinary
payload budget.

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

## Host checks cover idle waits and retained failure

The [transport check](../../checks/event-uart-h4.py) executes the actual
UART/H4, FreeRTOS kernel and precise timer with modeled UART and interrupt
effects. It records zero wakes during one idle second and services both a
short burst and a half-full FIFO in one wake each. The checks cover burst
ordering, suffixes, backpressure, deadlines, faults and a FIFO query with
pending BUSY. Forty-one active/retired timer pairs exercise the application
query. Six negative controls include the shorter FIFO read that leaves the
half-full burst incomplete after one wake.

The [native binding check](../../checks/os-headset-uart-events.py) executes the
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

The [wire admission check](../../checks/os-headset-uart-profile.py) starts with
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
