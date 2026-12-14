# One native task owns radio startup and the network

The radio driver ([a733_radio.h](../include/a733_radio.h), `struct a733_radio`)
runs the AIC8800 station over SDIO: the [radio platform](radio-platform.md)
(power, pins, SDC1), SDIO setup, silicon identity, firmware loading, runtime
messages, Wi-Fi management, packet service and the network task
([network-task.md](network-task.md)). One owner task makes every platform,
protocol and network polling call. One native FreeRTOS composition passed with
modeled MMIO and explicit firmware/association checkpoints. Physical radio
operation remains unqualified.

This document is for platform and driver developers. The driver supplies
coordination and ownership. The existing controller, firmware and protocol
workers implement their respective hardware and wire formats.

## Startup builds one resource and protocol graph

`a733_radio_init` requires an initialized radio platform that has not started
acquiring resources. It copies the immutable configuration and keeps its owner
task, expected silicon identity, firmware spans and runtime callback context.
Firmware bytes remain immutable through verification, use and fault.

The owner task advances every startup stage:

1. Poll the actual platform until it has acquired clocks, rails and pins,
   observed its supplies, enabled the module and enumerated its SDIO card.
2. Borrow that card once and initialize the existing transport.
3. Perform function setup and the bootstrap write, then read silicon identity
   through the real transport. The firmware engine checks that observed
   identity against the configured expectation before accepting ownership.
4. Verify the pinned firmware artifacts and perform the existing bounded upload.
   A start confirmation permits runtime attachment; it does not establish
   association, Bluetooth readiness or a secure network.
5. Attach the actual runtime and exclusive receive dispatcher, initialize Wi-Fi
   management and attach packet service.

Startup through the firmware's start confirmation is bounded by
`bootstrap_deadline`. Once the firmware has started, the station has no
deadline of its own (`A733_RADIO_NO_DEADLINE`): each operation (scan, connect,
security, disconnect, stop) is bounded by the deadline its caller passes. The
OS sets the bootstrap bound at 120 s from the radio's construction
(`apps/os/radio_profile.c`).

Every constructor consumes fresh private storage. A failed partial construction
cannot be retried over existing workers. The station, platform, managers and
firmware spans must be independent, and callbacks are bounded and
non-reentrant.

## The network task runs in the same owner

`a733_radio_start_network` activates the network task
(`aic8800_netdev_activate`) on the station's owner task, and each later station
poll runs one network step (`aic8800_netdev_poll`) on that task. It creates no
second radio worker. The network task exists only in the event-driven owner,
which builds with `SUNSTONE_A733_RADIO_IRQ`; without it, `start_network`
refuses.

The configuration must name its actual transport, dispatcher and owner task.
Packet authorization and usable entropy providers remain prerequisites. A
station reporting NETWORK means the network task is active; whether it holds an
address is a separate query (`net_address`). `a733_radio_park_network` returns
the network to the management layer: the first call stops the task's passes and
a later call parks it once its last transfer has left. The link-loss recovery
primitives (`a733_radio_link_down`, `retire_security`, `rearm_security`,
`resume_network`) let the board owner reassociate after a link loss
([board-radio.md](board-radio.md)).

## Association and security require explicit authorization

Management readiness permits scan, association and disconnection requests. The
driver preserves the lower workers' channel, beacon, connection and open-port
authority requirements. These owner APIs do not give application tasks direct
radio access.

WPA2 attachment uses the actual RSN implementation and requires an initialized
security profile with its observed AP information, key material and production
entropy callback. The runtime binding challenge likewise requires a successful
real platform-ID callback. The driver supplies neither an identity stub nor an
entropy fallback.

Port authorization can admit ordinary data frames before
`a733_radio_start_network` attaches the network; an access point may send a
broadcast immediately after the port opens. While the station is in its
management or bootstrap stage, each poll discards one such frame after
dispatcher polling and counts it in `discarded_data`. A held frame would
otherwise stop the transport receive parser. The supplicant could then never
reach its authorized state, and network attachment would never become ready.
EAPOL frames remain owned by the supplicant. A parked network discards ordinary
frames in the same way.

The hardware entropy source has not completed production security qualification.
Deterministic fixture entropy establishes only software control flow. It does
not qualify WPA2, TCP sequence unpredictability or a secure physical network.

## A Bluetooth client shares the firmware generation

The firmware upload applies the Bluetooth patch before it loads the Wi-Fi
image, so a full station also brings up the module's Bluetooth controller.
`a733_radio_bootstrap` reports the completed firmware generation of a full
station as it does for a bootstrap-only one, in the management and online
stages. Those Wi-Fi stages leave the firmware, runtime and dispatcher
unchanged, so a Bluetooth client keeps its H4 binding through them. The call
requires the station's owner task, so the client runs on that task after the
station poll ([native Bluetooth](history/bluetooth-native-20261213.md#attachment-to-a-wi-fi-module-owner)).
The client never polls or fails the station; a station fault ends the client.

## A fault is the radio's alone; a stop drains the accepted operation

A failure (a platform guard, a transport or protocol fault, or
`a733_radio_fail` for a prerequisite that failed outside the driver) stops the
host and protocol workers, closes network admission and runs the platform's
failure shutdown: PM1 low, the SDC1 clocks off with its reset asserted, then
BLDO5 off where the hardware still answers. The radio keeps only its own clock
token and rail token; other services' clocks, rails and the PMIC go on. The
station stays FAILED, and `fail_line`/`fail_stage` name where the failure was
decided. The OS service reports the radio unavailable until the next boot.

`a733_radio_stop` closes admission and advances shutdown through the owner
task. It takes one absolute deadline; a later request can shorten it but never
extend it. Each poll completes only the accepted SDIO operation; no later
firmware, card, scan or network command is submitted. The physical result
stays in the platform's stop record. `A733_STATION_DOWN` requires the
platform's positive shutdown readbacks; an expired operation or failed readback
is a fault. The board owner copies the terminal report without resuming
ordinary polling, and erases its credential copies on either terminal result.

When Bluetooth shares the module, SDIO drains while its protocol owner closes
the HCI connections. `a733_radio_stop_held` validates the existing firmware
generation and live resources without reopening admission, and
`a733_radio_stop_release` authorizes the later physical shutdown. Before
release, the module remains available to that HCI close. WLAN shutdown alone
does not establish a quiet Bluetooth UART peer; `a733_radio_peer_stopped`
requires the PM2 reset described in [the platform contract](radio-platform.md).
Physical module shutdown and PM2 reset behavior remain unqualified.

## The focused composition reuses existing protocol evidence

The [native fixture](../checks/a733-radio.c) runs actual platform,
PMIC, rail, pin, clock, SDIO and card workers against modeled registers. It uses
real FreeRTOS tasks. It has no event-driven owner, so it attaches no network; the
network task has its own host checks ([network-task.md](network-task.md)).

The fixture executes station startup through transport setup, identity and
firmware claim. It then supplies the existing completed-upload checkpoint to
those lower workers. Their current card, transport owner and borrowed platform
generation remain unchanged. Existing firmware authentication and upload cases
are not replayed.

After actual runtime, dispatcher and Wi-Fi attachment, the fixture supplies the
existing management and association checkpoint to the Wi-Fi worker. It does
not write station readiness or replace dispatcher ownership. Network start must
refuse without the event-driven owner and leave the station whole. A platform
guard failure while a received frame is in flight must fail the station and name
the deciding line. Provider-backing alias admission and wrong-task polling are also refused.

After open-port authorization and before network start, the fixture delivers
one broadcast ARP frame. The station must discard it, and network start must
then succeed with the transport ready. The driver without this discard fails
the station in the same case. Both runs are preserved under
`~/.cache/sunstoneos/evidence/audit-radio-20261020/`, in `checks-final/session/`
and `checks-negative4/session/`.

The fixture's 2026-10-16 version, which also exchanged one TCP payload through
FreeRTOS+TCP, passed once. Its preserved executable has SHA-256
`9d3b52249a9a102697aca8c344530d53b087d876b24f484e220582ea6bf3165b`.
Inputs, build configuration, copied executable and output are retained under
`~/.cache/sunstoneos/evidence/radio-session-20261016/initial/`.
The input manifest includes the compile dependency closure. The evidence runner
also preserves firmware, source references, linker and emulator identities.

Prior component evidence remains in these directories beneath
`~/.cache/sunstoneos/evidence/`:

- `radio-platform-20261016/initial/`: actual shared-resource and card composition.
- `radio-firmware-20261016/`: artifact authentication and upload protocol.
- `radio-association-20261016/`: management/association transitions and retention.
- `radio-network-20261016/`: socket behavior and packet ownership of the removed
  FreeRTOS+TCP service.
- `radio-dispatch-20261016/`: exclusive receive ownership and copied events.

The new composition cannot establish physical RF operation or complete
uninterrupted boot-to-network execution on the board. Its checkpoint assumptions,
modeled entropy and physical admission requirements remain explicit.
