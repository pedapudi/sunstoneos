# Network and SDIO owners wait for events

The native Secure Digital Input Output (SDIO) event path is implemented and
host-tested. The network stack runs directly inside the radio owner task
([network-task.md](../network-task.md)), and the integrated OS builds the
native SDIO interrupt binding with `SUNSTONE_A733_RADIO_IRQ=1`. An image must
select its generated Generic Interrupt Controller (GIC) interrupt ID (INTID)
194 route, source binding, and owner wait to use interrupt-driven SDIO.
Physical interrupt delivery, First-In First-Out (FIFO) service margin, and
interrupt retirement under load remain unqualified on the board.

## Native SDIO retains the image's interrupt ownership

The [radio source record](../../drivers/net/radio-sdio-reference-sources.json)
pins the vendor Linux kernel at `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`.
Its `bsp/drivers/mmc/sunxi-mmc.c` establishes the three-part interrupt sequence
for the A733 SD/MMC Host Controller (SMHC1).

1. `sunxi_mmc_exe_cmd` (lines 2755–2770) writes the per-request interrupt mask
   together with persistent SDIO and card-detect enables before the command
   argument, memory barrier, and command start.
2. `sunxi_mmc_irq` (lines 1271–1365) reads masked controller status and
   Internal DMA Controller (IDMAC) status, records completion and error bits,
   acknowledges those sources, finishes the transfer, and separately signals a
   card function event.
3. `sunxi_mmc_enable_sdio_irq` (lines 2132–2149) preserves unrelated mask bits
   when toggling the persistent SDIO function interrupt.

The native driver ([drivers/storage/sunxi_sdio.c](../../drivers/storage/sunxi_sdio.c))
uses SMHC1 internal DMA for block data transfers (CMD53). Binding events
enables global interrupts in `GCTRL` and programs the request mask before each
command. For DMA transfers, the host tracks both controller data completion and
IDMAC completion while response, byte-count, busy, and late-error checks still
govern success. For commands without a data phase (such as single-byte CMD52
register reads and writes), the worst-case command and response window is 351
card clocks (48-bit command, 255-clock response timeout, 48-bit response). Once
the card clock reaches 88.4 MHz (including 200 MHz SDR104, where 351 clocks
take 1.8 µs), that window is shorter than one 3.97 µs interrupt-and-wake cycle,
so `sunxi_sdio_poll` waits in place instead of sleeping for an interrupt.

A733 User Manual V1.00 sections 11.3.8.13–17 define the interrupt mask, raw
status, and FIFO watermarks. Event preparation programs and reads back a
receive watermark of 15 words and a transmit watermark of 240 words for the
256-word FIFO because the transmit reset value of 0 supplies no trigger. At
25 MHz on four data lines, the 256-word (1,024-byte) FIFO holds 81.92 µs of
data, leaving about 76.8 µs of service margin at either watermark. This
arithmetic bounds the hardware buffer alone and does not establish FreeRTOS
scheduling latency or rely on automatic card-clock suspension. Any late FIFO
overflow or underrun becomes a retained failure.

Platform admission excludes independent GIC handlers and competing module
writers. The generated image table defines the interrupt group, priority,
target CPU, and handler. Its Exception Level 3 (EL3) installer routes
level-sensitive Shared Peripheral Interrupt (SPI) INTID 194 to CPU0 at Secure
priority `0xd8` while preserving the common return path. The native owner
verifies the readable level configuration, CPU route, Nonsecure priority
(`0xb0`), and initial disabled, inactive, and unpending state. Because group
registers read as zero from Nonsecure Exception Level 1 (EL1), group setup is
verified in the EL3 installer. A refused binding clears no inherited pending
state and grants no controller access.

When INTID 194 fires, the interrupt handler masks the SPI in the GIC and
notifies the owner without reading any SMHC1 register. The owner task reads and
acknowledges raw status, services any PIO FIFO data, updates enabled sources,
rechecks status, and rearms the SPI. A kernel critical section prevents a
notification from being lost during a race with rearm or sleep, and delayed GIC
disable propagation is observed without reissuing the disable. The platform
event-preparation interface retains ownership, lifetime, and serialized
host-access checks across startup, operation, and shutdown.

SDIO function interrupt bit 16 stays latched in software while received packets
drain. Only bit 16 is masked in the controller while command and transfer
interrupts stay active for the CMD53 reads that drain it. The transport
acknowledges bit 16 immediately before each AIC8800 receive-status read,
matching the vendor order where `sunxi_mmc_irq` writes raw status back (lines
1342–1346) before `mmc_signal_sdio_irq` (line 1359) invokes
`aicwf_sdio_hal_irqhandler` in `aicwf_sdio.c` to read function 1 register 4
(lines 1549–1558). Any card interrupt asserted after that register read stays
latched. When the status read reports empty and bit 16 has not reappeared since
acknowledgement, the idle owner sleeps for the next function interrupt. Arming
rereads raw status after unmasking so an interrupt raised during arming wakes
the owner immediately. If bit 16 reappeared, the owner keeps the declared
protocol observation deadline.

This acknowledgement order is required by the controller hardware. A733 User
Manual section 11.3.8.15 marks `SMHC_RINTSTS` bit 16 write-1-to-clear without
stating whether the controller reasserts it while the card holds `DAT1` low.
Acknowledging after an empty read would lose interrupts if the controller does
not reassert. Two board runs that stalled during a pairwise key addition
(`1794738427185556712-c450b701` and `1794762013628333724-64b494b3`) showed that
exact symptom. Both read an empty status, acknowledged bit 16, saw no new
latch, and received no interrupt for 6 seconds, whereas every passing run saw
the confirmation pending on its first read.

Controller reset, clock-update completion, and `DAT0` busy release have no
guaranteed completion interrupt on this path, so they wait on 50 µs absolute
deadlines capped by the enclosing operation limit. AIC8800 credit polling and
function-ready checks keep their declared protocol intervals, and power-rail
settling keeps its original absolute bounds. No periodic kernel tick paces the
bound native owner.

Both normal shutdown and failure abort invoke interrupt retirement before
gating controller clocks. Retirement masks GIC delivery, clears and verifies
the controller interrupt mask and global enable, observes GIC disable
propagation, and waits for any active handler to return before clearing stale
pending state. Software never clears an active interrupt directly. If
retirement verification fails, the owner retains clocks, power, handler, and
backing storage so DMA cannot touch freed memory. The event binding changes no
voltage, rail, or firmware behavior, and images without the binding keep the
polling reference path.

## Host checks cover idle sleep and publication races

`checks/event-misc-sdio.py` runs the production SMHC1 controller and interrupt
owner under the host FreeRTOS kernel. The owner stays asleep across a full idle
second. Test cases cover command completion, a transmit larger than the FIFO, a
receive tail below the watermark, function-bit retention during CMD53, a rearm
race, delayed GIC disable propagation, missing completion, late error, and
initial binding refusal. A mutation that restores tick polling fails the check.
Separate cases run the full platform resource graph to confirm that normal and
failed shutdowns always run interrupt retirement, and the AIC8800 transport
case checks idle receive sleep and credit cadence. Native builds enable the
binding across seven production source files.

The dedicated radio client registers its own precise wait. Scan-only sessions
keep that client blocked until quiesce or session end. A network client checks
its copied reply queue and ready software admissions before sleeping, waking on
network activation, reply publication, request-queue capacity, restored
admission after clean link recovery, and release of a contended client gate.
The generic reply publisher preserves application notification index 0. The
client honors its declared absolute exchange limit until completion, then waits
under the session limit. The owner also merges any deadline supplied by the
shared Bluetooth consumer. A matured shared deadline gets one immediate service
pass, and an unchanged expired deadline then refuses the wait. Host client
cases verify idle sleep, copied replies, capacity publication, restored
admission, ready work, and both notification-index paths.

A bounded board pass publishes ready work whenever it stops after making
progress, changes orchestration stage, or consumes an event while the transport
still holds a receive record. The dispatcher queue holds four events. A scan
burst that fills those four slots leaves the next record held in the transport,
and a held transport reports no new work while its function interrupt remains
masked. Without that ready-work publication, the owner slept until the scan's
1-second command deadline and the transport failed in `MANAGEMENT` (board run
`1794712987077481541-5b26ea3e`). The next wait consumes the hint before arming
a timer. Shutdown and abort exclude inactive socket and protocol timers. Due
Robust Security Network (RSN) Wi-Fi security callbacks run under supplicant
serialization even while receive sleeps for a function interrupt, and only
active protocol states arm timers so completed authorization or retirement
records cannot spin in an immediate retry loop. Focused board-poll and
transport checks cover these transitions.

The scan application's status consumer waits up to its original work deadline
with `ss_wait_until`. The radio owner publishes each changed completion state
before notifying the consumer and suppresses repeated states. The consumer
checks its finish deadline before accepting completion. Host checks exercise
the real application, status publisher, and absolute OS wait across publication
races, preemption gaps, early notifications, and expiry, with separate
compatibility cases for relative waits and private return reserves.
