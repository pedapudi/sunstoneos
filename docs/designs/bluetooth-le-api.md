# Bluetooth LE application interface

Applications can connect as a central or advertise as a peripheral. Both roles
support LE Secure Connections. The [board checks](../bluetooth-check.md)
demonstrate central GATT client operations
(`1796919001405714410-6eddf6f0`) and peripheral GATT server operations
(`1796933909321172563-ef1228c2`). The SDK also includes application-managed
bonds and a HID-over-GATT client.
[Radio evidence](../evidence/radio.jsonl)

The declarations and calls are in [sunstone_ble.h](../../include/sunstone_ble.h).
Classic inquiry with profile selection uses
[`ss_classic_connect_discovered`](bluetooth-classic-api.md).

Line references are to Zephyr v4.2.1 (`include/zephyr/bluetooth/`) and NimBLE
1.8.0 (`nimble/host/include/host/`); section references are to the Bluetooth
Core Specification 5.4.

## Requests in, events out

The Bluetooth controller service performs HCI, L2CAP, ATT and Security
Manager procedures on the radio owner task. One application task posts
requests and consumes events. The owner uses declared buffers and stored
values without running application callbacks.
[Controller service](../../apps/os/bluetooth.c)

- **Requests.** Each queued call checks its arguments and posts one request. Queued operations return 1
  once posted, 0 if busy and -1 if invalid. Read the returned event for the
  procedure result. Bond removal waits for the owner to update the table.
- **Events.** The service queues fixed-size records (`struct ss_ble_event`, a
  type, a link number and a payload of at most one ATT_MTU) in a ring of the
  size the application declares. The first task to wait or read after LE
  declaration owns the queue across controller restarts. Main or a worker
  can call `ss_ble_event_wait_until(until_us)` with an absolute microsecond
  deadline. It returns 1 for a queued event, 0 on timeout or −1 on error
  or observed shutdown. The wait reports terminal controller failure once
  the reader has drained the queue. `ss_ble_event(&event)` takes the oldest
  record and returns 0 if the queue is empty or another task owns it.
  The radio owner keeps reading the controller when the ring is full.
  Use the wait call for LE events. Notification index 0 belongs to the
  application.

Zephyr and NimBLE run the application's code on the host's own thread: Zephyr
through per-object callbacks (`bt_conn_cb`, `bt_gatt_discover_func_t`), NimBLE
through one event function per GAP procedure (`ble_gap_event_fn`,
`ble_gap.h:1315`) whose `struct ble_gap_event` carries a type
(`BLE_GAP_EVENT_CONNECT`, `_DISC`, `_NOTIFY_RX`, `_ENC_CHANGE`;
`ble_gap.h:169-220`).
This interface takes NimBLE's single tagged event stream and delivers it through
the queue, so the radio owner's stack depth and timing never depend on the
application.

## A full ring

Stopping the UART would hold every HCI event behind the one that found no room,
including Command Complete and Disconnection Complete for every link: one slow
reader would stall the other links, and the service's own commands would time
out. The service therefore reads every record at once and applies the mechanism
the specification gives each kind of event.

- **ACL data** (notifications, indications, read and discovery results)
  waits in each link's receive store until the reader has room for its
  events. The specification's mechanism for holding the controller is HCI
  controller-to-host flow control (Vol 4 Part E 4.2; Host Buffer Size, Set
  Controller To Host Flow Control and Host Number Of Completed Packets,
  7.3.38 to 7.3.40). The controller lists all three in its supported commands
  (octet 10, bits 5 to 7) but refuses Host Buffer Size with status 0x11
  (Unsupported Feature or Parameter Value) for every value tried, so the
  service does not use it. No vendor source for this controller sends the
  command (the vendor's `aic8800_btlpm` handles sleep only, and Linux's host
  does not use controller-to-host flow control), so the refusal has likely
  never met a vendor host. Run `1796918557860911347-7d253014` sent three sets
  in one session, each answered by its own Command Complete, each refused with
  0x11:
  - 251, 255, 1, 4: the synchronous fields as the controller's own SCO
    buffers; refutes that a zero synchronous buffer is what it refuses;
  - 251, 0, 2, 0: two ACL packets; refutes that a total of one is what it
    refuses;
  - 69, 0, 10, 0: Zephyr v4.2.1's values for a host-only build with SMP and one
    connection (`subsys/bluetooth/host/hci_core.c`, `set_flow_control`).
- **Without flow control** the controller sends each packet as it has it, and
  the service copies it into the link's store at once. The store keeps room for
  one PDU of each kind that the protocol limits to one outstanding at a time:
  the response to this host's ATT request, an indication, the peer's ATT
  request, the confirmation of this host's indication, a Security Manager PDU
  and an LE signalling PDU (Vol 3 Part F 3.3.2, Part H 3.2, Part A 4). These
  are never lost. Notifications and ATT commands, which the protocol lets the
  peer send without limit, enter only beside that room. When it is full they
  are dropped with all their packets, counted in the session's status, and the
  link's next `NOTIFICATION` event carries the number dropped. That event can be
  one already waiting when the drops began, so the count says how many were
  lost, not exactly where. The store holds
  seven PDUs of the largest size the link accepts: ATT_MTU, or 65 bytes for
  the Security Manager if that is larger, plus the 4-byte L2CAP header. A
  reader that needs every notification declares enough data entries for the
  peer's bursts, or uses indications, which the peer sends one at a time.
- **Advertising reports** are lossy by nature: one that finds no free entry is
  dropped, and the next `SCAN_REPORT` or `SCAN_DONE` event carries the number
  dropped.
- **Link and procedure events** have reserved entries. Each link reserves
  one entry per kind for connection, disconnection, parameter change,
  parameter request, parameter update completion and transport change.
  The service queues one event of each kind until the reader takes it.
  The link releases its number after the reader takes its terminal event,
  either `DISCONNECTED` or a failed `CONNECTED`. The ring also reserves
  one entry for scan completion and, for peripheral declarations, two
  entries for advertising start and completion. A secure declaration
  adds one entry per link for each of pairing prompt, encryption result
  and bond update.

## Declaration

The OS starts Bluetooth during initialization when the image links `ss_ble`.
The declaration macro defines that constant and allocates storage for its
links, events and unique scan table.

An application configured for a runtime declaration calls
`ss_bluetooth_declare` from its main task before controller configuration.
The controller waits for the declared LE and Classic requirements before
opening UART1.

```c
/* roles, links, event entries, advertisers a unique scan tells apart, ATT_MTU */
SS_BLE_DECLARE(SS_BLE_CENTRAL, 2, 64, 256, 247);
```

- **links:** connections at once; each has its own state, receive store and
  transmit frames in the declared storage. Each link holds four ATT transmit
  frames: one reserved for ATT server responses and indication confirmations,
  and three pipelined for ATT client requests and server notifications so UART
  TX stays continuously fed while controller LE ACL credits are available.
- **events:** ring entries for data events and scan reports. The ring adds the
  entries that link events need (previous section).
- **scan_unique:** the table of the unique-report filter.
- **att_mtu:** offered in Exchange MTU, 23 to 517. 517 carries the largest
  attribute value, 512 bytes (Vol 3 Part F 3.2.9), in any ATT PDU; Linux uses
  the same limit (`BT_ATT_MAX_LE_MTU`).

`SS_BLE_DECLARE_SERVER` adds the server table to the same declaration. A
connection beyond the controller's own limit fails with status 0x09
(Connection Limit Exceeded). LE Read Buffer Size reports packet storage and
credits, which the links share. The application declaration sizes the link
records. The controller decides each connection's admission. The `SS_BLE_DECLARE_SECURE` and
`SS_BLE_DECLARE_SECURE_SERVER` variants add an IO capability and the number
of bonds the application can store. Declare zero bonds for unbonded pairing.

<a id="order-of-work"></a>

## Central

- **Scan:** `ss_ble_scan(const struct ss_ble_scan *)`: passive or active,
  interval, window and duration, and filters applied before a report is queued:
  advertised service UUID, address, minimum RSSI, and unique reports. Unique
  reports use the host filter keyed on address and address type, as Core 5.4
  Vol 6 Part B 4.4.3.5 defines a duplicate; this controller's own filter forgets
  advertisers. The filter's table comes from the declaration's `scan_unique`
  entry count. Zephyr and NimBLE expose duplicate filtering as one flag
  (`BT_LE_SCAN_OPT_FILTER_DUPLICATE`, `bluetooth.h:2522`; `filter_duplicates` in
  `struct ble_gap_disc_params`, `ble_gap.h:437`), which sets the controller's
  filter; neither header describes a host table.
- **Connect.** `ss_ble_connect(address_type, address, params, timeout_ms, &link)`
  assigns a link number on a successful post. `CONNECTED` reports connection
  success and parameters or the reason for failure. `DISCONNECTED` reports the
  reason an open link ended. `PARAMS_UPDATED` reports a change and the
  application answers `PARAM_REQUEST` with `ss_ble_param_reply`. The service
  unmasks the HCI LE Remote Connection Parameter Request event. In measurement
  builds, `CONNECTED.initial_interval` and `initial_latency` come from the
  controller's LE Connection Complete event. The `params` field contains the
  current parameters when the service publishes `CONNECTED`, after the
  ATT MTU exchange. A parameter update can occur between those events.
  An application can post `ss_ble_update_params(link, parameters, timeout_ms)`
  on an open link. A peripheral uses the Link Layer procedure when available
  and falls back to LE signalling if the controllers lack support. See
  Core 5.4 Vol 6 Part B §5.1.1 and Vol 3 Part A §4.20.
  `PARAM_UPDATE_DONE` names the method and reports its result separately from the
  connection update result and supplies the parameters the controller
  reports after the procedure. A result the owner observes at or after the
  caller's deadline yields a timeout. The owner disconnects if it sent the request. The
  disconnection prevents a late response from completing another update on
  the same handle. Incoming parameter requests retain their separate reply path.
- **GATT client:** `ss_ble_gatt(link, const struct ss_ble_gatt_op *)` with one
  of: discover primary services (all or by UUID), characteristics, descriptors;
  read by handle, by UUID, or long; write with or without response; subscribe
  and unsubscribe (a write of the Client Characteristic Configuration
  descriptor). ATT allows one outstanding request per bearer (Vol 3 Part F
  3.3.2), so a second request on the link returns busy. Results arrive as
  `GATT_SERVICE`, `GATT_CHARACTERISTIC`, `GATT_DESCRIPTOR` and `GATT_VALUE`
  events, one per entry, and `GATT_DONE` ends the operation. The service sends
  the next request of a discovery only once the previous response's events are
  queued, so a long discovery waits for the reader instead of filling the ring.
  `DISCONNECTED` ends any operation on the link. Incoming
  `NOTIFICATION` and `INDICATION` events carry the handle and value, and the
  service confirms an indication once its event is queued. The operations follow
  Zephyr's `bt_gatt_discover`, `bt_gatt_read`, `bt_gatt_write` and
  `bt_gatt_subscribe` (`gatt.h:1889-2286`) and NimBLE's `ble_gattc_*`
  (`ble_gatt.h:356-579`).

### Link-layer data length and PHY

The radio owner reads the controller's supported commands and LE features.
If the controller supports Data Length Extension, its LE Read Maximum Data
Length response supplies the local transmit and receive limits. LE Read
Buffer Size remains the independent HCI packet credit limit.

For a supported connection, the radio owner reads the peer's LE features,
requests 2M only when both ends support it, and then requests the
controller's reported transmit length and airtime. The asynchronous PHY
procedure does not block application data. A 1M-only peer keeps the 1M PHY,
and a refusal or timeout leaves the current connection usable. The source
for the procedure is Core 5.4 Vol 4 Part E §§7.8.3, 7.8.21, 7.8.33, 7.8.46
and 7.8.49 and Vol 6 Part B §5.2. The HCI command and event layout tests use
Zephyr v4.2.1.

`SS_BLE_EVENT_TRANSPORT` reports the limits and PHY supplied by the
controller, including each direction separately. Acceptance of the LE Set
Data Length command records command status. The later Data Length Change
event reports the effective packet lengths and times. The result can
therefore show an accepted request with the previous effective values.

A central `bluetooth-check` run held a 13.75 ms connection interval, zero
peripheral latency, 2M PHY and 251 link-layer octets in both directions.
The board and BlueZ verified 64 KiB each way
(`1796982443528697982-34595b42`). Requests for an exact 7.5 ms interval
still need board qualification. BlueZ sends notifications and the board
sends Write Commands. [Radio evidence](../evidence/radio.jsonl)
The bursts use 244-byte ATT values and a final 144-byte value. Each side
verifies the other side's data using the run's seed and sequence numbers.

The host fixture's `--stream --hold-interval-ms` mode requires the specified
interval with zero peripheral latency, 2M PHY and 251 link-layer octets in
both directions. `--exact-7p5` selects the 7.5 ms minimum. The fixture
declines peer proposals that change the interval or permit skipped events.
It requests a central connection update if the interval or latency differs
and starts both bursts after observing the required conditions. A link
generation in the SDK events counts changes to interval, peripheral latency,
PHY and data length. The decoder requires the start and disconnection
generations to match even if a later update restored the initial values.

The reverse-role fixture connects from BlueZ to the board's GATT service.
The board requests 7.5 ms as a peripheral and indicates readiness after
observing the exact interval, zero latency, 2M PHY and 251 octets in both
directions. BlueZ acquires a Write Command socket and a notification socket
for the two 64 KiB streams. The controller's initial and applied
parameters, the update method and the stable stream witness are captured
without changing adapter-wide settings. [BlueZ GATT API](https://bluez.readthedocs.io/en/latest/gatt-api/)

### Concurrent link fixture

See the [Bluetooth board checks](../bluetooth-check.md) for the run's inputs.

The concurrent LE case of `bluetooth-check` connects to a native GATT peripheral
and an emulated BlueZ peripheral. The native `bluetooth-check` peer publishes
a per-run nonce in its scan response. The BlueZ peer advertises a per-run
service UUID. Both links stay open while the application posts discovery,
read and write requests to both. Each peer supplies a separately seeded
300-byte value. The result records overlap time, disconnection reasons,
shared controller packet credits, and each link's initial, current and
requested intervals. In the board run the links overlapped for 324.785 ms
through all three operation rounds. Both started at 13.75 ms after 7.5 ms
requests. The native peer retained that interval and the BlueZ link later
moved to 50 ms (`1796968521972344817-dd7470ae`).
[Radio evidence](../evidence/radio.jsonl)

## Peripheral

**Sharing the radio with headset audio.** One radio carries LE links and the
synchronous audio of a Classic headset. A peripheral can request latency with
`ss_ble_update_params` to skip connection events while idle. Qualify the applied interval and latency with
concurrent HID input and headset audio, measuring input delay and audio loss.

**Advertising.** `ss_ble_advertise` copies the interval range and up to 31
bytes each of advertising and scan response data. The radio owner sends
parameters, advertising data, scan response data and enable, in that order
(Core 5.4, Vol 4 Part E §§7.8.5–7.8.9). It reports enable or refusal in
`ADV_STARTED` and termination in `ADV_DONE`. A connectable advertisement
reserves a link until it stops or an incoming connection consumes it.
Connection Complete identifies the peripheral role and implicitly disables
legacy advertising (§7.7.65.1 and §7.8.9). The owner also issues an idempotent
disable before releasing the procedure. A late event from an earlier procedure
carries no advertising set identifier. If no link is reserved, the owner
disconnects that handle. The application can advertise again after
`ADV_DONE`. Zephyr v4.2.1 uses the same commands in
[`le_adv_start_legacy`](https://github.com/zephyrproject-rtos/zephyr/blob/v4.2.1/subsys/bluetooth/host/adv.c)
and supports automatic resumption. SunstoneOS exposes one explicit procedure
at a time and serializes advertising, scanning and initiation.

**With Bluetooth Classic.** An application may declare LE and Classic services
together, such as a keyboard (LE) and a headset (Classic). The controller has
one command slot, one transmit slot and one event stream for both, and the
Classic host steps them. Each received record goes to the LE host first, which
takes its own events, acknowledgements and data; the rest are the Classic
host's. Packet credits stay apart because the controller gives LE buffers of
its own: LE Read Buffer Size returns a nonzero count (Core 5.4 Vol 4 Part E
7.8.2). With a count of zero the pool would be shared, and the LE host then
faults, because each host would count the same buffers as its own. One Number Of
Completed Packets event can list links of both hosts, so each reads its own
entries. At a stop the LE links end first, then the Classic host closes its
links and resets the controller.

**Server table.** `SS_BLE_DECLARE_SERVER` adds the attribute table and
per-link Client Characteristic Configuration (CCC) storage to `ss_ble`.
Table order assigns 16-bit handles starting at one. Services declare group
ranges, characteristic declarations point to the next value handle, and
notify or indicate characteristics have a CCC descriptor. Other descriptors
follow the value they describe and hold a stored value that peers only read,
as the Report Reference of a HID report does (HID over GATT Profile 1.1
§3.1). A peripheral
declares a Generic Access service with its device name and appearance
(Vol 3 Part C §12, Part F §3.2, Part G §§3.1–3.3). The radio owner responds
to discovery, reads and writes on the fixed ATT bearer, using the negotiated
MTU for response packing and offsets for Read Blob (Vol 3 Part F §3.4).
The server does not support prepared writes. A protected attribute
returns an ATT security error if the request arrived below its required
security level. The security procedure is independent of the GATT server.

**Application access.** NimBLE 1.8.0
[`ble_gatts_register_chr`](https://github.com/apache/mynewt-nimble/blob/nimble_1_8_0_tag/nimble/host/src/ble_gatts.c#L759)
registers the same on-wire attribute types and dispatches values through an
access callback. The radio owner serves SunstoneOS stored values directly.
`ss_ble_gatt_set` posts a replacement and `VALUE_SET` confirms publication.
A peer write queues `WRITTEN`.
Deferred values send `READ_REQUEST` or `WRITE_REQUEST` with a reply token
and offset. `ss_ble_gatt_reply` completes the request within the 30 s ATT
transaction timeout (Vol 3 Part F §3.3.3). `REPLIED` marks the queued
response. Deferred writes use Write Request.
The link retains a request when the event ring is full. Write Commands can
be dropped and counted under the receive-store policy above.

**Server updates.** Client Characteristic Configuration (CCC) bits belong to
the connection. They start at zero and are restored after the peer proves a
stored long-term key (Vol 3 Part G §3.3.3.3). The owner checks the matching bit before sending
`ss_ble_notify` or `ss_ble_indicate` and reports a refused operation in its
completion event. Only one indication may await confirmation per link
(Vol 3 Part F §§3.3.2, 3.4.7). Its `INDICATED` event marks confirmation.

## Security

The radio owner runs the Security Manager Protocol (SMP) on its fixed L2CAP
channel. It takes complete SMP packets even while an ATT request waits for
application queue space. The controller generates a P-256 key pair, the shared
Diffie-Hellman key, and nonces with HCI. The host uses NimBLE's AES-CMAC
message layouts for f4, f5, f6 and g2 (Core 5.4 Vol 3 Part H
§§2.2.6–2.2.9 and 2.3.5.6). Bluetooth uses TinyCrypt from the Zephyr v4.2.1
manifest, with AES schedules on the radio owner's stack. One pairing holds the
controller's private key until it obtains the shared key. Each pairing reads
a fresh local public key.

`ss_ble_secure(link, level)` requests encryption or authenticated encryption.
The central starts pairing or uses a sufficient stored long-term key (LTK).
The peripheral sends a Security Request so the central can make that choice.
Secure declarations also accept peer-initiated pairing. A peripheral stops
accepting it with `ss_ble_pairable(0)`: a Pairing Request is then answered
with Pairing Not Supported before any key is made, while a peer with a stored
key still encrypts. A device without a display uses it to pair only while its
user has opened a pairing window. The declared IO
capability and the pairing exchange select Just Works, Numeric Comparison or
Passkey Entry. The application gets the six-digit value in `PASSKEY_DISPLAY`
or `NUMERIC_COMPARE`. It responds to `PASSKEY_REQUEST` and `NUMERIC_COMPARE`
with the event token in `ss_ble_security_reply`. The `ENCRYPTED` event gives
the security level and indicates whether the link reused an LTK; if it did, the
event carries the saved identity address, which tells the application which
peer returned when that peer connects with a rotating private address. Pairing
requires LE Secure Connections with a 16-byte key.

The radio owner tags each received ATT PDU with the security level at its
first ACL fragment. A request received before encryption cannot gain the
permissions of a request received after encryption by waiting in the queue.

### The application stores bonds and CCC updates

A successful `BONDED` event carries an identity address, optional Identity
Resolving Key (IRK), LTK and security level. Later `BONDED` events carry CCC
changes for the same bond. The application writes each record with
`ss_ble_bond_save(fs, path, record)` in its own task. Save appends a
versioned record and synchronizes the file. The radio owner has no file
descriptor and issues no storage requests. The bond file contains key
material and belongs in application-controlled storage. On the OS's volume,
which the storage service owns, the application encodes the record with
`ss_ble_bond_encode` and writes it through the file calls
(`include/sunstone_storage.h`); it restores with `ss_ble_bond_decode`,
`ss_ble_bonds_clear` and `ss_ble_bond_import`, as
`apps/bluetooth-check/bond_store.c` does.

`ss_ble_bond_remove(type, address)` forgets one peer's key while other links stay up, which `ss_ble_bonds_clear` and
`ss_ble_bond_load` cannot. The radio owner reads the table whenever a link connects or pairs, so the call posts the identity
to the owner and waits while the owner erases the key and its CCC values between its passes over the links. The controller
holds no key (the host answers each LTK request), so nothing there forbids it. The key of a peer whose link is open is
refused, because that link may be restoring or saving with it. The cached table changes; a file the application keeps is the
application's to rewrite.

`ss_ble_bond_load(fs, path)` replaces the runtime table while the application
has no active links, initiations or advertisements. The loader applies the
last key and the later CCC records for each identity. The radio owner resolves
a peer's resolvable private address using the cached IRKs when it connects.
SMP still uses the addresses from the connection exchange. A matching
identity selects the candidate LTK. Successful link encryption establishes
that the peer also has the key. The service restores saved CCC values after
that proof.

## HID input through the SDK

The HID-over-GATT client in `include/sunstone_hogp.h` runs in the application
task. After the link encrypts, call `ss_hogp_start` with arrays sized for the
HID services and input reports the application supports. Forward the link's
Bluetooth events to `ss_hogp_event`. The client discovers HID services,
reads each Report Map and reads Report Reference descriptors to identify
input reports. It writes the matching CCC descriptors to subscribe in Report
Protocol. Each input event gives the service handle, Report ID, report bytes
and notification drop count. The application interprets the bytes against the
Report Map. The client also runs discovery and subscription after reconnect.

The LE HID case of `bluetooth-check` exercises both pairing roles and HID Report
Protocol. It saves and reloads a bond through the SDK file API on a
RAM-backed FAT32 volume for the read-only returning session. A board run
qualified Just Works in both roles and encrypted reconnect with the reloaded
bond. BlueZ emulated the keyboard and mouse.

The SD-write build of the fixture uses the FAT32 data partition of a scratch
card. The pair phase creates a fresh bond file through the SDK, then
syncs the file and unmounts and closes the card before the runner retires the
session. The restore phase starts from FEL with a fresh runtime. It opens
the card with writes disabled, clears the live bond table, and loads the
same file before connecting. It requires the stored-key encryption event
and both protected HID reports. It fails on a new bond event or any card
write. One BlueZ fixture process retains its bond across both sessions. The
fixture requests the 7.5 ms minimum interval in Core 5.4 Vol 6 Part B 4.5.1.
The SD result records the negotiated interval, including peer updates.

The pair and restore phases passed on port 3-3
(`1796967804437487012-3c5ce9a9` and `1796967858319896069-d6161329`).
The restore verified stored-key encryption, both reports and zero card
writes. Qualify pairing, reconnect and Report Protocol on physical keyboards
and mice. [Radio evidence](../evidence/radio.jsonl)
