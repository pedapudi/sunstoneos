# Native board radio application

The board radio application connects the native platform, firmware session,
CE entropy reservoir, WPA2 supplicant and the network task
([network-task.md](network-task.md)), which runs in the radio owner. Physical operation
and source entropy quality remain unqualified. This document assumes familiarity
with FreeRTOS task ownership and the existing radio session.

The constructor runs during serialized boot after the actual task handles and
shared providers exist. The application borrows the native USB provider's clock
registry, counter, register mutex, pins, rails and PMIC. The existing PMIC task
continues polling its provider. The radio application creates no second PMIC,
clock registry or module power writer.

The supplied immutable profile retains pinned firmware spans, RF/channel
authority, an observed WPA2 target, its RSN information, the PMK, IPv4 settings
and the configured client task. Beacon and entropy records must match their
consumers. Numeric records identify external authority; the application does
not establish that authority. Missing SID access or entropy qualification
refuses construction.

The board session authenticates the pointer-free startup profile at `0x43000000`
by size and SHA-256 digest. Firmware spans lie within the separately retained
read-only range `0x43010000..0x43100000`. Boot authority must establish those
mappings and exclude uploads, DMA and remote writers throughout the lifetime.
The existing firmware engine verifies the pinned artifact lengths and hashes.

The startup profile occupies 1,872 bytes. The scanning station uses runtime
version 7, or supervised upload version 8, which converts to version 7 after
authentication. Admission refuses every other version, in the shared validator
and in both conversions, so a refused profile fails at admission rather than
after the radio has started. Versions 3 to 6 were the full station (3 and 4 a
client with one outgoing TCP exchange, 5 and 6 a listener; 4 and 6 the supervised
uploads). Their exchanges ran on the FreeRTOS+TCP socket service, which was
removed on 2026-12-09, so an admitted full station would have started the radio
and then failed once online. The version numbers stay defined so that an old
profile on disk is recognised as refused and not misread. The appended
network fields preserve every preceding field offset, including the checked
response length at byte 1,336 and response data at byte 1,596.

| Offset | Wire field | Meaning |
| --- | --- | --- |
| 1,856 | `uint8_t network_dhcp` | Zero selects fixed IPv4; one selects DHCP. |
| 1,857 | `uint8_t network_dns[4]` | Optional IPv4 DNS server; all zero leaves it unspecified. |
| 1,861 | `uint8_t network_reserved[3]` | Byte 0 is the stage limit (0 to 7). Byte 1 is one on stage limits 5 to 7, which declare the unqualified bring-up entropy, and zero otherwise. Byte 2 must be zero. |
| 1,864 | `uint32_t address_timeout_ticks` | DHCP address acquisition timeout in FreeRTOS ticks. |
| 1,868 | `uint32_t lease_cap_ticks` | Maximum DHCP lease lifetime in FreeRTOS ticks. |

The profile's Wi-Fi configuration also carries the station power-save mode in
its `power_save` byte (see [station power save](radio-wifi.md#power-save-is-the-openers-choice-and-off-by-default)).
Zero keeps power save off, and the three following reserved bytes must be zero.

Fixed addressing requires both timing fields to be zero. DHCP requires both
to be nonzero and no greater than half the runtime maximum tick value. The
board uses 64-bit ticks, so every nonzero 32-bit wire value meets that upper
bound. Startup widens these values to `TickType_t` and passes the policy,
DNS server and timers to the actual network configuration. The profile digest
covers the appended fields. The supervised preparation tool and result
observer enforce the same wire policy and fixed response-length offset.

Native startup allocates one actual cached-pool CE page, obtains a CE token
from the shared registry and constructs the real entropy client under the
common pool mutex. Other CE clients must use that same session and mutex.
The production profile admits only an already qualified, unchanged health-test
epoch. It supplies external characterization and successful startup-test
records, assessed thresholds, the observed chip ID and their evidence digest.
Health reconfiguration is refused because it would invalidate that epoch.
Current physical CE has no such qualification; nonzero fields alone do not
establish it. The authenticated launch authority must refuse unsupported claims.

The runtime identity callback copies the four chip-ID words obtained by the
board's admitted EL3 boot reader. It performs no EL1 SID access and issues no
new secure monitor call. The retained identity storage remains independent of
the radio session. The pinned Allwinner SID implementation selects secure
access for secure systems; its weak direct-read fallback is insufficient
authority for this application.

One radio task polls the actual entropy adapter before advancing the session.
It waits for a completed entropy refill, submits the observed WPA2 target,
attaches security after the real association indication and activates the actual
IPv4 stack after the supplicant authorizes the controlled port. Startup,
association and security retain fixed deadlines. Transient transport activity
defers attachment before consuming supplicant or network storage.

Within one iteration, `board_radio_poll` repeats complete session polls while
the SDIO controller, transport, platform or session reports progress. It stops
at the first poll that only waits, on any non-pending result, or after a
500-microsecond elapsed-time budget. That budget is checked between steps, so
one bounded session step may extend it; the owner then sleeps one tick. Each
repeated session poll performs its own platform liveness and deadline checks.
The loop removes tick waits between advancing credit, status, length and
record-parsing steps without spinning on hardware that is not ready.

Before the network starts, each iteration consumes at most one copied
dispatcher event and one diagnostic record. The application retains the latest
copies and counts; this prevents station-event backpressure from blocking
startup.

A link loss fails the session; the owner does not reassociate.

The client task submits each request to the owner and is woken with its result.
The network task exists only in the event-driven owner (`SUNSTONE_A733_RADIO_IRQ`,
the OS image); the board image refuses the address stage. Entropy failure
closes admission before another radio iteration and retains the actual session.
Client, session and external board failures set the shared watchdog revocation
bit before publishing application failure. Failed owner iterations call only
the entropy and platform retention APIs; they cannot submit CE work or return
to healthy hardware polling. Existing replies remain receivable.

The firmware engine sends each of the 2,880 written patch-table pairs as its
own padded 512-byte CMD53 transfer and each 1 KiB image chunk as a padded
1,536-byte transfer. Firmware loading therefore moves about 2.04 MB over the
bus, although the four pinned blobs contain about 391,000 bytes. At the one-bit
400 kHz identification rate, this data alone takes 40.8 seconds.
With the smallest command, polling and confirmation framing it takes at least
46.7 seconds. That exceeds the supervised profile's 40-second bootstrap
deadline before power-up, card setup or controller latency.

The normal board and Bluetooth module constructors now request the existing
four-bit 25 MHz mode before their first platform poll. Enumeration still uses
one bit at 400 kHz. The session refuses a requested mode that reaches READY
without four-bit width and a 25 MHz card clock, before borrowing the card or
setting up the firmware transport. A low-speed fallback cannot silently enter
an upload that misses its deadline. The platform retains its existing PERI0
parent lease and rate/gate/status checks; it never enables a shared parent.

The lower bound is computed from the pinned artifacts, the engine framing, the
admitted module clock and the profile's bootstrap offset; no host check
computes it. The slow path fails the bound. With four-bit width, the bus lower
bound is 0.242 seconds; the recognition-headset profile compares it with a
30-second bound. The deadlines
and source-default per-pair writes remain unchanged. The result excludes actual
controller, firmware and scheduling latency and cannot establish completion.
Electrical operation still needs the [SDIO qualification](radio-sdio-qualification.md).

The check also counts the minimum controller polls for both supported
confirmation-length encodings. Even at four bits, one poll per 1 ms tick needs
at least 33.311 seconds before setup and parsing. The Bluetooth owner therefore
uses the same bounded advancing-poll pattern while its own module bootstraps.
It stops batching when the dispatcher becomes initialized, refreshes the local
time before bootstrap/HCI deadline decisions, and keeps one poll per iteration
after bootstrap. An attached headset leaves polling to the board radio owner.

The transport counts only consumed successful CMD53 transactions that moved
nonzero bytes. The counter saturates and never wraps. The radio owner publishes
that count and the current bounded operation/session deadline under one short
atomic lock. The watchdog supervisor receives no feed permission on contention,
missing progress or application fault. It must require a strictly increasing
count and enforce the immutable board session cap before each reload.

The focused check executes application coordination and the changed session
busy admission with explicit lower-worker observations. It does not replay
existing firmware, association, security or network suites. Native compilation
and the complete board image link cover the real providers separately. Software
checkpoints do not establish physical radio or entropy qualification.

The selected batch passed both AddressSanitizer/UndefinedBehaviorSanitizer host
executables and compiled the application, session, transport, entropy adapter
and platform for AArch64. The profile cases use actual SHA-256 and refuse a
changed digest, mismatched chip ID, missing qualification evidence, health
reconfiguration and overlapping firmware spans. Coordinator cases exercise
current deadline publication and metadata-only owner polling after fault.

`checks/board-radio.py` builds the application twice. Without
`SUNSTONE_A733_RADIO_IRQ` it checks that the address stage is refused. With it,
a fake network task at `network/net.h`, over the real socket rings
(`network/sockring.c`), serves the address stage (the resolve, then the park of
the network), the HTTP data stage and the local exchange, including a frame
stream that fills the transmit ring. The session case proves
that a busy transport leaves supplicant storage fresh before later attachment.

Inputs, artifacts, tool identity and logs are preserved under
`~/.cache/sunstoneos/evidence/board-radio-20261017/resume1/`.
The coordinator executable has SHA-256
`cba7a93af5328268b7227c54ffdd408fb4e432714df4f2126577db783df1e57d`.
The earlier host link failure remains in `initial/`. The continuation reused
its verified successful SHA-256 object and completed only unfinished steps.
Host fixtures model lower protocol observations; unused native callback-table
boundaries abort if invoked. Scan events are the exception: each sighting is a
SCANU_RESULT_IND record as the firmware delivers it, which the real SDIO codec,
Wi-Fi scan parser and dispatcher turn into the event the application takes, so
the event carries no frame pointer and the beacon is its payload, as on the
board. A fixture that filled the event's metadata by hand once supplied a frame
pointer the dispatcher never sets, and hid that the association stage read no
RSN element on the board. These checks do not execute the native startup
constructor or qualify physical CE, SID, RF, WPA2 or IPv4 operation. The complete
native board image supplies the real constructor and provider linkage.

No host check covers the authenticated fixed and DHCP profiles, reserved
bytes, missing timers, incompatible sizes and versions, supervised conversion,
DNS digest coverage or copied-result decoding. The layout preserves the response
at byte 1,596 and aligns the appended policy to byte 1,856. DHCP acquisition,
DNS traffic and physical radio operation require separate network and board
evidence. Recorded software results are in
[board-radio.jsonl](evidence/board-radio.jsonl).

On 2026-10-17, with FreeRTOS+TCP, the combined supervised board image linked
that stack's DHCP/DNS implementation, whose DNS source used the native IP-task
bind and close helpers. The
board's local string header declares the five runtime string functions required
by DNS. All 157 linked objects and 403 compiler dependencies are preserved under
`~/.cache/sunstoneos/evidence/board-addressing-20261017/central/`.
The image SHA-256 is
`542cf2dca10fb9b14765a195d39174476a230982e2b86c660b3fa1e681c74cde`.
The link establishes native composition. It supplies no physical radio evidence;
bounded DNS timing also remains unqualified as recorded in
[the network evidence](history/radio-network-freertos-tcp.md).
