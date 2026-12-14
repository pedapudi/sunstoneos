# One native task owns radio startup and the network

The native radio session connects the actual radio platform lifetime to SDIO
setup, silicon identity, firmware loading, runtime messages, Wi-Fi management,
packet service and the network task ([network-task.md](network-task.md)). One native FreeRTOS composition passed
with modeled MMIO and explicit firmware/association checkpoints. Physical radio
operation remains unqualified.

This document is for platform and driver developers. The session supplies
coordination and ownership. The existing controller, firmware and protocol
workers implement their respective hardware and wire formats.

## Startup retains one resource and protocol graph

The [session API](../include/a733_radio_session.h) requires an initialized
[radio platform](radio-platform.md) that has not started acquiring resources.
It copies the immutable profile and retains its owner task, expected silicon
identity, firmware spans and runtime callback context. Firmware bytes remain
immutable through verification, use, fault and external recovery.

One recorded FreeRTOS task advances every startup stage:

1. Poll the actual platform until it has acquired clocks, rails and pins,
   observed its supplies, enabled the module and enumerated its SDIO card.
2. Borrow that actual card once and initialize the existing transport.
3. Perform function setup and the authorized bootstrap write, then read silicon
   identity through the real transport. The firmware engine checks that observed
   identity against the configured expectation before accepting ownership.
4. Verify the pinned firmware artifacts and perform the existing bounded upload.
   A start confirmation permits runtime attachment; it does not establish
   association, Bluetooth readiness or a secure network.
5. Attach the actual runtime and exclusive receive dispatcher, initialize Wi-Fi
   management and attach packet service.

The session calls `a733_radio_platform_live` directly before advancing any
borrowed protocol work. There is no configurable readiness callback or omitted
production guard. The same task must satisfy both the session's task identity
and the platform adapter's scheduler and execution-context checks.

Every constructor consumes fresh private storage. A failed partial construction
cannot be retried over existing workers. Session, platform, managers and firmware
spans must be independent. Trusted callback backing must also remain separate
and live; callbacks are bounded and non-reentrant. Admission and copied outputs
also use the actual PMIC provider’s exclusion callback to protect its adapter,
lock and counter backing.

## Runtime renewal pauses work until both owners accept the bound

The platform has a fixed lifetime deadline. Startup uses a separate absolute
bootstrap deadline within that lifetime. Runtime uses bounded leases that may
extend only within the same fixed lifetime.

Before attempting renewal, the session authenticates the current platform bound.
The transport then verifies its old deadline and its actual drained boundary:
no pending controller request, retained aggregate, packet transmission or
unfinished binding action may cross renewal. Only that API can extend the
transport deadline.

After transport renewal succeeds, the session obtains the same bound from the
actual platform guard. A busy guard pauses all protocol polling and command
admission until the platform accepts it. Failure retains the entire graph.
The transition never replaces the borrowed card generation or revives an
expired active operation.

Lease duration and renewal margin are immutable session settings. A transfer or
consumer that prevents a drained boundary until expiry causes retained failure.
The session does not extend deadlines merely to preserve apparent progress.

## The network task runs in the same owner

`a733_radio_session_start_network` activates the network task
(`aic8800_netdev_activate`) on the session's owner task, and each later session
poll runs one network step (`aic8800_netdev_poll`) on that task. It creates no
second radio worker. The network task exists only in the event-driven owner,
which builds with `SUNSTONE_A733_RADIO_IRQ`; without it, `start_network`
refuses.

The configuration must name its actual transport, dispatcher and owner task.
Packet authorization and usable entropy providers remain prerequisites. A
session reporting NETWORK means the network task is active; whether it holds an
address is a separate query (`net_address`). `a733_radio_session_park_network`
returns the network to the management layer: the first call stops the task's
passes and a later call parks it once its last transfer has left. A link loss
fails the session; nothing reassociates.

## Association and security require explicit admission

Management readiness permits separately authorized scan, association and
disconnection requests. The session preserves the lower workers' channel,
beacon, connection and open-port authority requirements. These owner APIs do
not grant application tasks direct radio access.

WPA2 attachment uses the actual RSN implementation and requires an initialized
security profile with its observed AP information, key material and production
entropy callback. Initializing that profile consumes its private lifetime;
a failed subsequent attachment retains the session rather than replacing keys.
The runtime binding challenge likewise requires a successful real platform-ID
callback. The session supplies neither an identity stub nor an entropy fallback.

Port authorization can admit ordinary data frames before
`a733_radio_session_start_network` attaches the network; an access point
may send a broadcast immediately after the port opens. While the session is in
its management or bootstrap stage, each poll discards one such frame after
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
image, so a full session also brings up the module's Bluetooth controller.
`a733_radio_session_bootstrap` reports the completed firmware generation of a
full session as it does for a bootstrap-only one, in the management and
online stages. Those Wi-Fi stages leave the firmware, runtime and dispatcher
unchanged, so a Bluetooth client keeps its H4 binding through them. The call
requires the session's owner task, so the client runs on that task after the
session poll ([native Bluetooth](history/bluetooth-native-20261213.md#attachment-to-a-wi-fi-module-owner)).
The client never polls or retains the session; a session fault ends the
client.

The radio platform's native adapter accepts one added admission before the
scheduler starts (`a733_radio_platform_native_extend`). It runs only after
the owner's own admission accepts, and both must accept. A Bluetooth client
that adds the wake pins to a platform another owner built authenticates them
there.

## Faults close admission and preserve outstanding work

A failed actual platform guard stops the host and protocol workers, closes
network admission and retains resource tokens, firmware, receive records and
packets. The network task is marked failed and takes no further pass, so the
failed path performs no further radio MMIO.

`a733_radio_session_stop` permanently closes session admission and advances
shutdown through the existing owner task. It accepts one absolute deadline,
clipped to the supervisor return bound and platform lifetime. Repeated requests
cannot extend it. Each poll completes only the accepted SDIO operation; no
later firmware, card, scan or network command is submitted. The physical result
stays in the platform's stop record, and protocol records and buffers remain
pinned. `A733_SESSION_DOWN` requires the platform's positive shutdown readbacks.
An expired operation or failed readback remains a retained fault.

The board owner copies the terminal report without resuming ordinary polling.
It erases its independent credential copies on either terminal result. A
retained fault preserves the session's accepted transfer buffers, protocol
records and CE storage unchanged. Full protocol erasure requires positive
`A733_SESSION_DOWN`; uncertain ownership cannot authorize an erase.

When Bluetooth shares the module, SDIO drains while its protocol owner closes
the HCI connections. `a733_radio_session_stop_held` validates the existing
firmware generation and live resources without reopening admission.
`a733_radio_session_stop_release` permanently authorizes the later physical
shutdown. Before release, the module remains available to that HCI close.
WLAN shutdown alone does not establish a quiet Bluetooth UART peer;
`a733_radio_session_peer_stopped` requires the separately authenticated PM2
reset contract described in [the platform contract](radio-platform.md).

Shutdown releases no object storage and permits no reinitialization. Full
station and association compositions additionally retain CE entropy and DMA
ownership; the OS return adapter reports that missing CE drain as a fault
after WLAN stop. Independent hardware recovery remains required for stalled
MMIO. Physical module shutdown and PM2 reset behavior remain unqualified.

## The focused composition reuses existing protocol evidence

The [native fixture](../checks/a733-radio-session.c) runs actual platform,
PMIC, rail, pin, clock, SDIO and card workers against modeled registers. It uses
real FreeRTOS tasks. It has no event-driven owner, so it attaches no network; the
network task has its own host checks ([network-task.md](network-task.md)).

The fixture executes new session startup through transport setup, identity and
firmware claim. It then supplies the existing completed-upload checkpoint to
those lower workers. Their current card, transport owner and borrowed platform
generation remain unchanged. Existing firmware authentication and upload cases
are not replayed.

After actual runtime, dispatcher and Wi-Fi attachment, the fixture supplies the
existing management and association checkpoint to the Wi-Fi worker. It does
not write session readiness or replace dispatcher ownership. The session then
renews the actual runtime/platform bounds. Registry contention between
transport renewal and platform authentication must pause all protocol progress
until both bounds agree. Network start must refuse without the event-driven
owner and leave the session whole. A platform guard failure while a received
frame is in flight must retain the session's resources and name the deciding
line. Provider-backing alias admission and wrong-task polling are also refused.

After open-port authorization and before network start, the fixture delivers
one broadcast ARP frame. The session must discard it, and network start must
then succeed with the transport ready. The session code without this discard
retains the session in the same case. Both runs are preserved under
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
