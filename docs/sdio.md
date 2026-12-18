# Native SDIO controller and card identification

SunstoneOS implements a bounded controller core for the A733 SDC1 register
interface, SDIO card enumeration, and CMD52/CMD53 request construction.
A host register model verifies the implementation. The
native identity application (since removed) connects it to
the board providers and retained result capture. Physical SDC1 access,
radio firmware startup, Wi-Fi traffic, and Bluetooth remain unqualified.
The [radio report](radio.md) lists the firmware and board dependencies.

The SDIO implementation uses SDC1 independently of the microSD controller SD0.
The historical SDC2 identification probe is for future populated boards;
neither current board has eMMC or UFS.

## SDC1 uses the pinned controller variant with explicit initial timing

The [SoC device tree][soc] identifies SDC1 at `0x04021000` with compatible
string `allwinner,sunxi-mmc-v5p3x` and GIC SPI 162. The [controller match
code][controller] selects the corresponding implementation with physical index
1. The attached board's SDC1 version register has not been read by SunstoneOS.
SDC2's earlier diagnostic version does not establish SDC1's revision.

[drivers/storage/sunxi_sdio.c](../drivers/storage/sunxi_sdio.c) accepts a
reported controller version in the 5.x family starting at 5.3.0. An earlier
or later family produces a terminal variant error before reset. This range
selects the implemented register behavior; it is not physical qualification
of every revision in that range.

The platform must admit and retain a stable module clock greater than zero
and no faster than 800 kHz. Preparation clears the newer timing-selection bit,
selects the SDR divide-by-two path and divider zero, and sets one-bit width.
The output clock is therefore at most 400 kHz. The [pinned bootloader timing
implementation][timing] establishes that divider relationship and the version
condition for clearing the selection bit.

After enumeration, an owner may request four-bit default speed with
`sunxi_sdio_widen`. The owner first sets the card's bus-interface register
(CCCR address 7) to four bits. The controller then waits for an idle command
path and card, stops the card clock and calls the platform's module callback.
That callback selects the 400 MHz PERI0 parent with a linear divisor of 8 to 32.
The controller then sets four-bit width and restarts the clock. With divisor 8
the module runs at 50 MHz and the card clock at 25 MHz, the default-speed
maximum for a full-speed SDIO card.

Widening keeps the controller in the old timing mode (NTSR bit 31 clear) and
leaves the delay settings from preparation unchanged. For default speed at
both 400 kHz and 25 MHz, the [pinned bootloader timing implementation][timing]
uses command and data output at 180 degrees (DRV_DL bits 16 and 17 set) and a
sample delay of zero with the delay-enable bit set. The phase fields in NTSR
apply only in the newer 2x timing mode, so widening does not write them. Before
READY, the controller verifies clock control, width, both delay settings and
that NTSR bit 31 is still clear. A failed
step is terminal; the card keeps its four-bit setting and there is no one-bit
fallback. High-speed (50 MHz) timing is not implemented.

Preparation resets the local controller, selects CPU FIFO access, disables DMA
and controller interrupt delivery, applies initial delay settings, and performs
the clock-update commands. It waits across calls for reset and update completion.
It verifies output clock control, width, and timing selection before accepting
requests. The controller's eMMC reset register is not part of this radio path.

Shared resources remain explicit platform prerequisites:

- SDC1 module/bus clocks, reset release, shared storage gates, and the accessible
  register mapping must remain owned throughout controller use.
- PG0–PG5 must have the SDIO pin functions and correct I/O voltage. PG/PM rail
  ownership must remain coordinated with UART, wake signals, and Bluetooth.
- Radio power, enable/reset ordering, and settling time must already be established.
  The supported OCR mask must describe the admitted fixed supply range.
- Independent watchdog recovery must be qualified before a physical peripheral
  sequence. A software callback timeout cannot recover a stalled MMIO read.

The core does not modify CCU, pin, or PMIC registers. These prerequisites need
concrete board bindings before its register operations can run on hardware.

## One owner advances one retained request

[include/sunxi_sdio.h](../include/sunxi_sdio.h) defines offset-based register
callbacks, a barrier, and a monotonic clock. Callbacks must return promptly,
report failure, and avoid reentry. One serialized worker owns all API calls;
the core is not a concurrent task/ISR interface.
Register offsets, command fields and raw-interrupt bits come from
[include/sunxi_smhc.h](../include/sunxi_smhc.h), which the SD/eMMC core also
uses. SDIO stops on the pinned BSP's error mask `0xbbc2`.

Both host and card objects require zero-initialized storage before first use.
Successful initialization sets a permanent guard; later initialization attempts
are refused without mutation or I/O, including during active work or a fault.
There is no disposal API. Storage cannot be cleared or reused while requests,
callback contexts, faults, or hardware access remain owned.

Initialization copies the configuration without I/O. Preparation and request
submission admit work without touching registers. Each poll performs a bounded
step. A condition that has not completed returns control to the worker instead
of spinning. Each poll that changes the controller state or moves FIFO words
increments `progress`, which lets an owner repeat polls while work advances.

At one bit, a poll reads the status register before each FIFO word and moves at
most 16 words. At four bits, one status sample sizes each burst, as in the
SD/eMMC core: a read takes the FIFO fill level, or one word when the level reads
zero but FIFO-empty is clear, and a write takes the free space. At four bits a
poll drains up to the FIFO's depth, 1,024 words. An earlier budget of 128 words
a poll, copied from the SD/eMMC core, protected nothing: owners repeat polls
without yielding while they advance, so it bounded no core time, and each
512 bytes paid a poll's overhead. The owner's pass budget bounds its time on the
core. The board confirmed the
level field: a full FIFO read back as 1,024 words. An overstated level would
raise the raw FIFO underrun/overflow error, which is terminal.

A request remains owned until its completion result is taken. CMD53 buffers
borrow caller storage, and their length must be a multiple of four bytes. With
programmed I/O a buffer may be unaligned; with descriptor DMA it must be
64-byte aligned (see the next section). Input/configuration/output alias checks precede state writes.
Callback context storage must remain independent and alive under the platform
contract; its extent is not known to the core.

Clock observations occur before and after a poll's register work. A regressed
clock, expired absolute deadline, controller error, card-response error, or
callback failure enters terminal `FAULT`. Even a final callback that completes
late produces a timeout. The first error, response, interrupt status, progress,
request, and buffer reference remain available.

Taking a fault result does not release the request or return the controller to
service. Subsequent polls and interrupt acknowledgements perform no callbacks.
There is no automatic reset, abort, resubmission, or power cycle. External
recovery must establish controller/card quiescence before disposing of retained
state or reinitializing it. A write that reports failure may already have taken
effect. The `transferred` count records confirmed software progress; it does not
prove that an unsuccessful operation had no device effects.

## Register accesses inside a controller call are plain

**Why.** With data off the CPU, the register accesses themselves became the
radio owner's largest cost. Run `1796847385247123140-45917259` (SDR104,
200 MHz, a profile build) timed the owner's steps during an upload: a
controller poll took 9.3 µs, about 0.75 µs for each register access through
the whole admission listed in the next section, and the polls took a third of
the owner's 262 µs per frame. The board kernel reads and writes the SMHC with
`readl` and `writel`.

**How.** Each controller call (`sunxi_sdio_poll`, `sunxi_sdio_ack_irq`) starts
with a time read, which passes through `host_time` and checks the owner task,
the stage and the deadline. Inside that call the platform reaches SDC1's own
registers through `read_owned` and `write_owned`: an address check against
SDC1's block and a plain load or store. Device-nGnRnE accesses to one
peripheral reach it in program order. The controller's explicit barriers stay
where the CPU's memory must reach the IDMAC first: before DLBA and before CMD.
Accesses outside a controller call, and every access while the platform is
widening, retiming, stopping or failed, keep the whole admission.

The transport issues a request in the call that admits it, and the controller
goes on past the DMA resets in the same poll when they have cleared, as
`sunxi_mmc_start_dma` does. Before, a CMD53 write took four owner service
steps of about 12 µs each before its command was written.

## CMD53 data moves by descriptor DMA

**Why.** In stage 7 run `15d927b7` the CPU FIFO copy took 1,046 ns per
32-bit word: 3.8 MB/s, against the 12.5 MB/s that four lines at 25 MHz carry.
The cost was not the FIFO. Every word passed the radio platform's whole
register admission (`a733_radio_platform.c:host_access` and
`a733_radio_platform_native.c:read32`):

- six owner-task checks, each of which masks and restores interrupts;
- up to five clock samples, each an ISB, a counter read and a compare-and-swap
  on the clock's shared history word;
- the platform's busy-flag compare-and-swap;
- a DSB SY on each side of the load.

The SD/eMMC core admits once per burst and moves 21.9 MB/s (about 183 ns per
word) through the same kind of FIFO.

The board kernel never moves SMHC data with the CPU: `sunxi_mmc_set_dat`
starts the controller's internal DMA (IDMAC) for every data command
(`sunxi-mmc.c`). The native core does the same for every CMD53 when its
configuration names a descriptor list (`sunxi_sdio_config.dma`), so no data
word passes through the CPU.

**How.**

1. Before the command, the core resets the FIFO, the DMA interface and the
   IDMAC, routes the FIFO to the DMA (GCTRL bit 31 clear), and waits for the
   resets to clear (`sunxi_mmc_start_dma`).
2. It chains the buffer in 4 KiB descriptors, the last pointing at a zeroed
   slot (`sunxi_mmc_init_idma_des`). The largest CMD53, 261,632 bytes, needs 64
   descriptors and the spare slot (`SUNXI_SDIO_DMA_DESCRIPTORS`). It cleans a write's
   buffer lines and invalidates a read's (the device overwrites them), writes DLBA, clears IDST, sets GCTRL's DMA enable and
   writes DMAC `0x82` (fixed burst, IDMAC on). For a read, when the owner waits
   on events, IDIE enables the receive interrupt, as the board kernel does.
3. The transfer is complete when the response, data-over and, for a read,
   IDST's receive bit have been seen, and every used descriptor's OWN bit is
   clear. The core then invalidates a read's buffer. An IDST error bit (fatal
   bus error, descriptor unavailable, card error summary, abnormal summary)
   ends the request with `SUNXI_SDIO_CONTROLLER_ERROR`; `result.dma_status`
   keeps IDST.
4. FTRGL is the board kernel's v5p3x value `0x200700f8`: 8-word bursts, receive
   watermark 7, transmit watermark 248.
5. Quiesce resets the IDMAC, clears GCTRL's DMA enable and reads DMAC back.
   Only DMAC's defined bits (31, 7, 1, 0) must read zero: the reserved bits
   10:8 read `0x200` on the board ([card boot](designs/card-boot.md)).

**Buffers.** With DMA a CMD53 buffer is 64-byte aligned and below 16 GiB, and
the caller owns its length rounded up to 64 bytes, which the cache maintenance
covers. The radio's CMD53 buffers are the transport's receive and command
buffers and the data path's frame; each is aligned to 64 bytes and a whole
number of lines. Before the scheduler starts,
`a733_radio_platform_native_dma` checks each through the page tables (identity
mapping, write-back, inner shareable) and takes the descriptor list from the
Normal non-cacheable boot pool. Its cache maintenance refuses any buffer
outside those three. The list is never released, because a request that
faulted can leave the IDMAC holding it. The radio register filter admits the
IDMAC registers DMAC, DLBA, IDST and IDIE.

Programmed I/O remains for a configuration without a descriptor list, such as
the register models that predate DMA.

## Counted SDIO transfers do not send automatic CMD12

The core accepts CMD3, CMD5, CMD7, CMD52, and CMD53. CMD5 expects an R4 response
without response-CRC checking. CMD3, CMD7, CMD52, and CMD53 enable response-CRC
checking. It validates source-defined R6, R1 error, and R5 error fields without
requiring informational status bits to be zero.

| Operation | Implemented behavior |
| --- | --- |
| CMD52 | One function register byte; optional read-after-write for writes |
| CMD53 byte mode | 4–512 bytes, in whole words; count zero encodes 512 bytes |
| CMD53 block mode | 1–511 counted blocks, each 4–512 bytes in whole words; at most 261,632 bytes |
| Fixed address | Repeated FIFO access to the same card address |
| Incrementing address | Reject transfers crossing the 17-bit card address space |

The [SDIO request builder][sdio-ops] supplies a counted data request without a
stop command. The [Linux controller parser][controller] enables automatic stop
only when a request requires it. The bootloader's generic storage path enables
auto-stop for multiple blocks; that behavior is not applied to SDIO CMD53.
The native core emits neither automatic nor manual CMD12.

The [bootloader PIO path][pio] establishes whole-word CPU FIFO transfers.
Arbitrary byte tails are unsupported in this implementation. CMD52 handles byte
registers and card information. A later DMA or validated partial-word path must
cover other CMD53 lengths before claiming unrestricted SDIO support.

A data request completes only after command completion, a valid response,
data-over status, and the requested FIFO byte count. CMD7 and data writes also
wait for the controller's busy indication to clear. FIFO progress alone does
not establish completion. Late raw controller errors take precedence over a
success result.

PIO uses no DMA descriptors or cache-maintenance operations. The FIFO holds
1,024 words (4 KiB). At 25 MHz with four lines it fills in about 330
microseconds, so a read longer than 8 blocks fills it whenever the owner is away
from the controller that long, for example while it runs other work or another
task runs on its core. A full FIFO stops the card
clock, and the manual (11.3.8.30) says the stop is clean only between blocks,
with the card read threshold (THLD) set to the block size. Without it, the clock
stopped inside a block and the block failed its CRC: a 12-block radio read did
so twice on the board, with RINT bit 7 set and STATUS reporting the FIFO full at
level 1,024 (entries `1796745933851556180-f7f17145` and
`1796746342351083725-88a52d19`). Every read therefore sets THLD's read size to
its block size, with its enable, and reads the register back. Quiesce restores
the value found. The `fifo_threshold` case of `checks/sdio-controller.py` models
a card that outruns the drain: the 12-block read completes with the threshold
and fails its CRC without it.

## At a fast clock a register access ends in the poll that issues it

A request without data ends within the controller's own bound: the 48-bit
command, the response timeout that TMOUT bits 7:0 allow (prepare and retime
write `0xff`, 255 card clocks) and the 48-bit response, 351 card clocks in all.
When that is shorter than one interrupt and wake of the owner on the
interrupt's core, 3.97 us
([service placement](designs/service-placement.md)), the poll that issues the
request reads RINT until the response or an error arrives and ends it there.
That holds from 88.4 MHz of card clock; at the tuned 200 MHz the bound is 1.8 us
and a CMD52 takes about 0.5 us of wire. A response timeout raises an error bit,
and the clock is read once every 16 register reads, so a controller that raises
nothing still stops at the request's deadline. At slower clocks the owner sleeps
until the response interrupt, as before.

A data transfer keeps the response interrupt masked and wakes its owner once, at
data-over or an error. A missing or failed response raises an error bit. At a
fast clock, the poll that sees a write's data-over also waits in place for the
card to release DAT0. In run `cd122e86` a data write took 162 us on average from
issue until the owner saw it end, against about 131 us of wire, so the card
rarely holds DAT0 at data-over, and then only briefly. Before, a held DAT0 cost
a 50 us observation and another owner pass.

Run `1796859945196202895-83abccf1` measured this against run `cd122e86`, with the
same image flags and client. In the first current-flow upload a CMD52 took
5.3 us from issue to the transport seeing it end, against 14.9 us. A transmit
cycle (count reading, write, status read) took one wake, and the owner's time
per transfer fell from 501 us to 135 us. Frames per transfer fell from 8.55 to
1.0 in every phase, though. The frames had been packed while the owner waited
on these wakes. Without that wait the transport sends each frame as soon as it
is queued. The chip then sends single-frame PPDUs and holds no queue to
aggregate, as in the reference upload of
[radio service stages](designs/radio-service-stages.md), which sent 1.1 MPDUs
per A-MPDU at one frame per transfer. The uploads fell to 36 and 77 Mbit/s
(from 78 and 88), and the download to 12 Mbit/s (from 66), with 81 TCP
retransmissions. The owner's time per frame rose from 59 us to 135 us. A
transfer needs a batching rule of its own before this can replace the slower
path.

## SDIO interrupt acknowledgement belongs to the function owner

The raw SDIO interrupt bit is separate from command completion. Polls retain
it in `sdio_pending`; command-status acknowledgements exclude bit 16.
A command completion therefore cannot discard a function interrupt.

The function owner calls `sunxi_sdio_ack_irq` while the host is ready and
immediately before it reads the card's interrupt cause, so a cause raised after
that read leaves the bit set. The core acknowledges only bit 16 and reads back
raw status; a bit set again by then remains pending. The manual does not say
whether the controller sets the bit again while the card holds its interrupt,
so an owner never acknowledges after reading an empty cause. An
acknowledgement failure retains the error and stops further access.

This component polls raw status and keeps controller interrupt delivery disabled.
A GIC binding, ISR notification, and the card's function/master interrupt-enable
registers still need a coordinated lifecycle. The API does not claim to service
Wi-Fi firmware events or clear their device-specific causes.

## Enumeration reads common and function identities with fixed bounds

[drivers/storage/sdio_card.c](../drivers/storage/sdio_card.c) uses the prepared
host exclusively while enumerating an I/O-only card. Its operations are:

1. Query CMD5, intersect the card's operating-condition register (OCR) with the
   admitted supply mask, and poll readiness with an explicit interval and deadline.
   Mixed memory/I/O cards and voltage-switch requests are outside this path.
2. Obtain a nonzero relative card address through CMD3 and select it with CMD7.
3. Read common control register revisions and capabilities through CMD52.
4. Read each function's basic register area and its card-information structure
   (CIS), including manufacturer/device IDs and advertised block-size limits.

The card worker advances at most one host step and admits at most one subsequent
command per call. Each command has a deadline within the overall enumeration
deadline. The shared host clock also catches a timeout after the final response.
Partial identities and the last result remain available after failure.

CIS traversal accepts common function 0 and up to seven I/O functions.
Each structure is bounded to 4,096 examined bytes and 128 tuple headers, within
the 17-bit address range. NULL and end tuples follow the [pinned parser][cis].
Manufacturer tuples need four payload bytes. Function-extension tuples need the
source-defined minimum length for the reported SDIO revision. Unknown tuples
are counted and skipped after bounded reads; their complete contents are not
retained by this identification layer.

A function without its own manufacturer tuple inherits the common identity.
Conflicting duplicate manufacturer tuples, invalid pointers, unsupported
revisions, malformed recognized tuples, or exhausted traversal bounds stop
enumeration. A missing function-extension tuple leaves its capability absent;
block-mode request construction then refuses an unestablished block size.
The source's compatibility workaround for a truncated SDIO 1.1 extension tuple
is not implemented and would currently require a documented follow-up.

[include/sdio_card.h](../include/sdio_card.h) exposes pure CMD52 and CMD53
constructors after enumeration. They validate function numbers, register ranges,
transfer bounds, address increment limits, and advertised block capability.
They do not enable a function or program its current block size. A caller must
complete and verify those operations before submitting the corresponding
CMD53 request. The advertised maximum is not the programmed block size.

## Validation covers the implemented boundaries

The register-model fixture [checks/sdio-controller.c](../checks/sdio-controller.c)
has no retained runner. A sanitizer run of it covered enumeration with two
functions, manufacturer inheritance, CMD52 read-after-write, a 20-byte radio
identity command, byte-mode and block-mode transfers, interrupt reassertion,
CMD7 status and partial FIFO failure. It also covered malformed function-extension tuples, refusal
to reinitialize active or faulted objects, four-bit widening and the error
cases (version rejection, reset timeout, clock regression, R5 errors, missing
and late completion, invalid CIS pointer). The cases and their evidence are in
[the evidence file](evidence/sdio.jsonl). The card layer uses the runtime's
`memset` plus the controller API.

The fixture's later `dma` case, which the integration gate's `sdio-controller`
check runs, moves a block write, the largest radio receive aggregate (112
blocks, 14 descriptors) and a 20-byte byte-mode read by descriptor DMA with no
FIFO access. It checks that the buffer is cleaned before the IDMAC starts and
invalidated only after the data is in place, that an owner waiting on events
sleeps until the receive interrupt after data-over, and that unaligned buffers
are refused. It also covers an IDMAC error and shutdown. Its `fast` case checks
that a CMD52 at 25 MHz ends in a later poll and at 200 MHz in the poll that issues
it, and that a write's response stays masked while its owner waits. It also
checks that a DAT0 held after data-over is waited for in the same poll, and
that a request the controller never answers still ends at its deadline. On the board, stage 7
moved a 4 MiB body by descriptor DMA with no controller fault (entry
`1796805268294727684-663ac163`).

The controller run performed no physical operations or measurements. The
native identity application exists, but fitted rail/pin authority and reusable
shutdown remain unresolved; see its return design (since removed).
Physical qualification needs real shared-resource admission and bounded FIFO
service. Four-bit operation, high-speed timing, arbitrary CMD53 tails,
function setup, firmware upload, network/HCI operation and recovery remain
physically unqualified. Software implementation and physical operation are
separate claims.

## Reference identities

Kernel references use revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`.
Bootloader references use revision `b791be842935b27268ae3d00e943a9075495f30a`.
The native state machines use the register and protocol facts from these files;
Linux and U-Boot execution or allocation code is not linked into SunstoneOS.

| Source | SHA-256 |
| --- | --- |
| Kernel `bsp/drivers/mmc/sunxi-mmc.c` | `52c7f92db77290437b7818f3c3a92a2956c1ab637214794e56220d0dde99ce16` |
| Kernel `bsp/drivers/mmc/sunxi-mmc.h` | `0945ee0ea5e47082c2ff159e578380671f86f4cd797f4fb3a853bc6f8cde0da3` |
| Kernel `bsp/drivers/mmc/sunxi-mmc-v5p3x.c` | `348a6893ae256b2df712813e998ab2b6a13341dd8c57f6fcfb31656fe735d94c` |
| Kernel `drivers/mmc/core/sdio_ops.c` | `23e6cd52c802263e69e95eacc4054a9afcd751da746ef6fa53f8312f93a7aa29` |
| Kernel `drivers/mmc/core/sdio_cis.c` | `5ff82f36a6c15fb9bb8836ec54bb53c44a0be9210e898a0db647bc702716d118` |
| Kernel `include/linux/mmc/sdio.h` | `c2657f975c3f38c5c1071c63c7638913cc227296794010d3745d15e1fe414cbe` |
| Kernel `include/linux/mmc/mmc.h` | `9762e69cbbadb447abe1ba191ad2fc883d645c808024dfd810c12436ad4a695b` |
| Bootloader `drivers/mmc/sunxi_mmc.c` | `890c3c48de3592cb214d4f32195c5e55fe2a03cfcd0d16d13cb2e36f4ca354c5` |
| Bootloader `drivers/mmc/host/sunxi_mmc_host_tm4.c` | `b3d849ca1cb049753d9bcb0d38d90f86c8e9179dd5916a91d91955f8104bc082` |

[soc]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi
[controller]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/mmc/sunxi-mmc.c
[sdio-ops]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/drivers/mmc/core/sdio_ops.c
[cis]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/drivers/mmc/core/sdio_cis.c
[timing]: https://github.com/orangepi-xunlong/u-boot-orangepi/blob/b791be842935b27268ae3d00e943a9075495f30a/drivers/mmc/host/sunxi_mmc_host_tm4.c
[pio]: https://github.com/orangepi-xunlong/u-boot-orangepi/blob/b791be842935b27268ae3d00e943a9075495f30a/drivers/mmc/sunxi_mmc.c
