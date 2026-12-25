# Bluetooth LE application interface

SunstoneOS applications can connect as a Bluetooth Low Energy (LE) central or
advertise as an LE peripheral, with LE Secure Connections encryption in both
roles. Board checks in [docs/bluetooth-check.md](../bluetooth-check.md) and
[docs/evidence/radio.jsonl](../evidence/radio.jsonl) qualify central Generic
Attribute Profile (GATT) client operations (`1796919001405714410-6eddf6f0`),
peripheral GATT server operations (`1796933909321172563-ef1228c2`), encrypted
Human Interface Device over GATT Profile (HOGP) input, and persistent bond
storage.

All public LE declarations and functions live in
[include/sunstone_ble.h](../../include/sunstone_ble.h). Classic inquiry and
profiles use [include/sunstone_classic.h](../../include/sunstone_classic.h)
([bluetooth-classic-api.md](bluetooth-classic-api.md)). Reference line numbers
below cite Zephyr v4.2.1 (`include/zephyr/bluetooth/`) and NimBLE 1.8.0
(`nimble/host/include/host/`), and section numbers cite Bluetooth Core
Specification 5.4.

## Requests in, events out

The Bluetooth controller service runs all Host Controller Interface (HCI),
Logical Link Control and Adaptation Protocol (L2CAP), Attribute Protocol (ATT),
and Security Manager Protocol (SMP) state machines on the shared radio owner
task ([apps/os/bluetooth.c](../../apps/os/bluetooth.c)). No application
callbacks execute on the radio owner, keeping its stack usage and timing
independent of application code.

One application task posts nonblocking requests and consumes events from a
fixed-size ring buffer.

- **Requests.** Each request validates its arguments and queues one operation,
  returning `1` when accepted, `0` when busy (retry after the next event), or
  `-1` on invalid arguments or controller failure. Procedure outcomes arrive in
  events. `ss_ble_bond_remove` is the sole blocking call because it waits for
  the owner to erase the cached key between passes.
- **Events.** The owner pushes `struct ss_ble_event` records (carrying an event
  type, link index, status, and up to `SS_BLE_DATA_MAX` bytes of payload) into
  the ring declared by the application. The first task to call
  `ss_ble_event_wait_until` or `ss_ble_event` owns the ring across controller
  restarts. Both the main task and worker tasks can sleep on
  `ss_ble_event_wait_until(until_us)` using an absolute microsecond deadline.
  It returns `1` while an event is queued, `0` on timeout, and `-1` on wrong
  reader, observed shutdown, or terminal controller failure after the queue
  drains. `ss_ble_event(&event)` copies and removes the oldest record,
  returning `1` on success or `0` when empty or called by another task.
  Notification index 0 remains reserved for the application.

Zephyr dispatches per-object callbacks (`bt_conn_cb`, `bt_gatt_discover_func_t`)
on its host thread, and NimBLE dispatches one tagged `struct ble_gap_event`
callback per Generic Access Profile (GAP) procedure (`ble_gap.h:169-220,1315`).
SunstoneOS adopts NimBLE's single tagged event stream and moves it across a
ring queue so application work stays on application tasks.

Declare the profile at file scope. Start from the application task once
the radio is ready. A return of `0` means busy. Wait for readiness and
retry within the application deadline. Stop on a negative result.
See the [working example](../../apps/bluetooth-check/le.c) for request and event handling.

## A full ring

Halting UART1 reads when the application event ring fills would stall every HCI
event behind the blocked packet, including `Command Complete` and
`Disconnection Complete` for other links, causing commands to time out. The
radio owner therefore drains UART1 continuously and applies per-class
backpressure rules.

- **Asynchronous Connection-Less (ACL) data.** Bluetooth Core 5.4 Vol 4 Part E
  §§4.2 and 7.3.38 through 7.3.40 define controller-to-host flow control via
  `HCI Host Buffer Size`. Although the AIC8800D80 lists those commands in its
  supported-commands bitmap (octet 10, bits 5 through 7), board run
  `1796918557860911347-7d253014` confirmed that the controller refuses `HCI
  Host Buffer Size` with status `0x11` (Unsupported Feature or Parameter Value)
  for three distinct parameter sets (matching its own SCO buffers `251, 255, 1,
  4`, two ACL packets `251, 0, 2, 0`, and Zephyr's `69, 0, 10, 0`). The service
  therefore relies on per-link receive stores without HCI receive credits.
- **Per-link receive store without HCI flow control.** Each link allocates
  room for seven Protocol Data Units (PDUs) of size `max(att_mtu, 65) + 4`
  bytes. Six slots guarantee space for the six protocol classes that allow at
  most one outstanding PDU at a time (ATT response, peer indication, peer ATT
  request, indication confirmation, SMP PDU, and LE signalling PDU, per Core
  5.4 Vol 3 Part F §3.3.2, Part H §3.2, and Part A §4), so those are never
  dropped. Unbounded peer streams (notifications and ATT Write Commands) share
  remaining space and are dropped when full, incrementing the link overflow
  count and reporting lost notifications in `event.dropped` on the next
  `SS_BLE_EVENT_NOTIFICATION`. Because that event may already have been waiting
  when overflow began, `dropped` gives the count lost without pinpointing exact
  sequence positions. Applications that require lossless delivery size `events`
  for peer bursts or use confirmed indications.
- **Advertising reports.** Reports arriving when data ring entries are full are
  dropped and counted in `event.dropped` on the next `SS_BLE_EVENT_SCAN_REPORT`
  or `SS_BLE_EVENT_SCAN_DONE`.
- **Reserved link and procedure entries.** Beyond the declared `events` data
  slots, the ring automatically adds `SS_BLE_LINK_EVENTS` (6) reserved slots
  per link (connection, disconnection, parameter update, parameter request,
  parameter update completion, and transport change), 1 slot for `SCAN_DONE`,
  2 slots for `ADV_STARTED` and `ADV_DONE` when `SS_BLE_PERIPHERAL` is set, and
  `SS_BLE_SECURITY_EVENTS` (3) slots per link (prompt, encrypted, bonded) when
  security is enabled. A link index becomes reusable only after the application
  reads its terminal `DISCONNECTED` or failed `CONNECTED` event.

## Declaration

Linking `ss_ble` starts Bluetooth automatically at boot. The declaration macros
in [include/sunstone_ble.h](../../include/sunstone_ble.h) define `ss_ble` and
its static backing arrays. Applications that choose declarations at run time
define `const unsigned ss_bluetooth_runtime_declaration = 1;` and call
`ss_bluetooth_declare(le, classic)` from the main task before the controller
opens UART1.

```c
/* roles, links, data event entries, unique scan table entries, ATT_MTU */
SS_BLE_DECLARE(SS_BLE_CENTRAL, 2, 64, 256, 247);
```

- **`links`.** Maximum concurrent LE connections. Each link gets its own state,
  receive store, and four ATT transmit slots (slot 1 reserved for server
  responses and indication confirmations, and slots 0, 2, and 3 pipelined for
  client requests and server notifications so UART1 TX stays fed while LE ACL
  credits remain).
- **`events`.** Ring slots for data events and scan reports, on top of the
  automatically reserved link and procedure slots.
- **`scan_unique`.** Capacity of the host-side duplicate-advertiser filter
  table.
- **`att_mtu`.** Maximum Transmission Unit offered in `Exchange MTU`, from 23
  to `SS_BLE_ATT_MTU_MAX` (517, matching Linux `BT_ATT_MAX_LE_MTU` and carrying
  the 512-byte maximum attribute value from Core 5.4 Vol 3 Part F §3.2.9).

`SS_BLE_DECLARE_SERVER` attaches a GATT server attribute table and per-link
Client Characteristic Configuration (CCC) array. `SS_BLE_DECLARE_SECURE` and
`SS_BLE_DECLARE_SECURE_SERVER` add an input/output (IO) capability and bond
table capacity (0 permits unbonded pairing). Opening more connections than the
controller firmware supports fails with HCI status `0x09` (Connection Limit
Exceeded).

<a id="order-of-work"></a>

## Central

- **Scan.** `ss_ble_scan(const struct ss_ble_scan *)` configures passive or
  active scanning, interval and window in 0.625 ms units, duration in
  milliseconds, and pre-queue filters for advertised service universally unique
  identifier (UUID), peer address, minimum Received Signal Strength Indicator
  (RSSI), and unique reporting. Setting `unique = 1` runs the host filter
  (`drivers/bluetooth/bt_unique.c`) keyed on address and address type (plus bit
  2 for scan responses) because the AIC8800D80's internal duplicate filter
  evicts addresses once nearby advertisers exceed its small table. Once the
  `scan_unique` table fills, additional advertisers pass through unfiltered and
  increment `reports_unfiltered`.
- **Connect and parameters.** `ss_ble_connect(address_type, address, params,
  timeout_ms, &link)` reserves a link slot and queues connection setup.
  `SS_BLE_EVENT_CONNECTED` reports success, agreed `ATT_MTU`, role, and current
  parameters (plus raw `initial_interval` and `initial_latency` in measurement
  builds), or a nonzero failure status. `SS_BLE_EVENT_DISCONNECTED` reports
  closure. `SS_BLE_EVENT_PARAMS_UPDATED` reports applied parameter changes, and
  `SS_BLE_EVENT_PARAM_REQUEST` lets the application reply with
  `ss_ble_param_reply`. On an open link, `ss_ble_update_params(link, params,
  timeout_ms)` updates parameters via the Link Layer procedure (Core 5.4 Vol 6
  Part B §5.1.1) or LE L2CAP signalling fallback (Vol 3 Part A §4.20),
  reporting the method and outcome in `SS_BLE_EVENT_PARAM_UPDATE_DONE`. If a
  sent update times out, the owner disconnects the link so a late response
  cannot collide with a future update.
- **GATT client.** `ss_ble_gatt(link, const struct ss_ble_gatt_op *)` executes
  primary service discovery, characteristic discovery, descriptor discovery,
  read (including automatic `Read Blob` up to 512 bytes), read by UUID, write
  with response, and write without response. Subscriptions write `0x0001`
  (notify) or `0x0002` (indicate) to the characteristic's CCC descriptor (`0x2902`).
  Because ATT permits one outstanding request per bearer (Vol 3 Part F §3.3.2),
  a second concurrent request returns `0` (busy). Results arrive as
  `GATT_SERVICE`, `GATT_CHARACTERISTIC`, `GATT_DESCRIPTOR`, and `GATT_VALUE`
  events followed by `GATT_DONE`. Discovery paces the next ATT request until
  the previous response's events fit in the ring. Incoming `INDICATION` events
  are automatically confirmed once queued. A 30 s ATT transaction timeout
  disconnects the link.

### Link-layer data length and PHY

At setup, the radio owner checks local supported commands and LE features,
reading maximum transmit and receive octets when Data Length Extension (DLE) is
present. On each new link, it reads remote LE features, requests the 2M
physical layer (PHY) when both sides support it, and requests the controller's
maximum transmit length and duration (Core 5.4 Vol 4 Part E §§7.8.3, 7.8.21,
7.8.33, 7.8.46, 7.8.49 and Vol 6 Part B §5.2). These procedures run
asynchronously without blocking GATT traffic, and 1M-only peers remain usable
on 1M PHY.

`SS_BLE_EVENT_TRANSPORT` delivers `struct ss_ble_transport` with per-direction
limits and active PHYs. A zero `length_status` indicates command acceptance,
while the subsequent `Data Length Change` event updates effective octets and
times.

Board run `1796982443528697982-34595b42` sustained 13.75 ms connection
intervals with zero peripheral latency, 2M PHY, and 251-octet Data Length
Extension in both directions while exchanging and verifying 64 KiB each way
between the board and BlueZ (244-byte ATT payloads plus a final 144-byte
payload). Exact 7.5 ms operation remains open because the AIC8800D80 enforces a
13.75 ms floor.

In the measurement fixture, `--stream --hold-interval-ms` (or `--exact-7p5` for
7.5 ms) declines peer updates that alter interval or latency, waits for exact
transport criteria before starting bursts, and verifies that the link
`timing_generation` token matches from stream start through disconnection. The
reverse-role fixture connects BlueZ to the board's GATT server, where the board
requests 7.5 ms as peripheral and BlueZ opens Write Command and notification
sockets via the [BlueZ GATT API](https://bluez.readthedocs.io/en/latest/gatt-api/).

### Concurrent link fixture

See [docs/bluetooth-check.md](../bluetooth-check.md) for inputs. Case 3 of
`bluetooth-check` opens two simultaneous central links, one to a second native
`bluetooth-check` peripheral (identified by a per-run scan-response nonce) and
one to an emulated BlueZ peripheral (identified by a per-run service UUID).
Both links overlap across three rounds of discovery, 300-byte read, and write
operations sharing the controller's LE ACL credits. In board run
`1796968521972344817-dd7470ae`, the two links overlapped for 324.785 ms with
zero dropped frames. Both started at 13.75 ms after 7.5 ms requests, and the
BlueZ link later moved to 50 ms on peer request
([radio evidence](../evidence/radio.jsonl)).

## Peripheral

**Sharing the radio with headset audio.** One radio carries both LE links and
Classic HFP synchronous voice. An LE peripheral can request nonzero peripheral
latency with `ss_ble_update_params` to skip idle connection events. Concurrent
physical HID input and headset audio remain open for board qualification.

**Advertising.** `ss_ble_advertise` copies interval bounds (0.625 ms units,
`0x0020` to `0x4000`) and up to 31 bytes each of advertising and scan-response
data, then sends parameters, advertising data, scan response data, and enable
(Core 5.4 Vol 4 Part E §§7.8.5 through 7.8.9). `ADV_STARTED` reports enable
status and `ADV_DONE` reports completion. Connectable advertising reserves one
link slot until stopped or consumed by a connection, after which the owner
issues an idempotent disable before releasing the procedure. SunstoneOS
serializes advertising, scanning, and connection initiation as one active GAP
procedure at a time.

**Coexistence with Bluetooth Classic.** An application can declare both LE and
Classic services (such as an LE keyboard and a Classic headset). Both share one
HCI command slot and H4 stream, with the Classic host stepping the transport
and offering each record to LE first. Credits stay separate because the
AIC8800D80 reports dedicated LE ACL buffers in `LE Read Buffer Size` (Core 5.4
Vol 4 Part E §7.8.2). If a controller reported zero LE buffers (a shared pool),
the LE host would fault to prevent double-counting Classic credits.
`Number Of Completed Packets` events can list handles from both hosts, and each
host credits only its own handles. Shutdown closes LE links before Classic
closes its links and resets the controller.

**Server attribute table.** `SS_BLE_DECLARE_SERVER` binds a static
`struct ss_ble_attribute` table whose 1-based handles match array positions.
Each characteristic declaration precedes its value entry, notify or indicate
values precede their CCC descriptor, and static read-only descriptors (such as
HID Report Reference `0x2908`, HOGP 1.1 §3.1) follow the CCC. Peripherals
declare a Generic Access service with device name and appearance (Core 5.4 Vol
3 Part C §12, Part F §3.2, Part G §§3.1 through 3.3). The radio owner answers
discovery, reads, Read Blob offsets, and writes on the ATT bearer using the
negotiated MTU, returning ATT security errors when link security is below an
attribute's requirement. Prepared writes are unsupported.

**Application access and server updates.** The radio owner serves stored
attribute values directly. `ss_ble_gatt_set` updates a stored value and reports
publication with `VALUE_SET`, while peer writes queue `WRITTEN`. Deferred
attributes queue `READ_REQUEST` or `WRITE_REQUEST` with a unique `token` and
`offset`, answered by `ss_ble_gatt_reply` within the 30 s ATT timeout (ending
with `REPLIED`). CCC bits belong to each connection, start at zero, and restore
automatically after encrypted reconnect using a stored Long-Term Key (LTK, Core
5.4 Vol 3 Part G §3.3.3.3). `ss_ble_notify` and `ss_ble_indicate` verify the
matching CCC bit and link security, allowing at most one unconfirmed indication
per link until `INDICATED` arrives.

## Security

The radio owner runs the Security Manager Protocol (SMP) on fixed L2CAP channel
6, processing SMP packets even when ATT events wait on ring space. The
controller generates P-256 key pairs, Diffie-Hellman shared keys, and nonces over
HCI, while the host computes `f4`, `f5`, `f6`, and `g2` (Core 5.4 Vol 3 Part H
§§2.2.6 through 2.2.9 and §2.3.5.6) using TinyCrypt AES-CMAC from Zephyr
v4.2.1. Only LE Secure Connections with 16-byte keys are accepted.

Call `ss_ble_secure(link, level)` to request `SS_BLE_ENCRYPTED` or
`SS_BLE_AUTHENTICATED`. Centrals start pairing or re-encrypt with a matching
stored LTK, while peripherals send an SMP Security Request. Peripherals can
disable incoming pairing outside user pairing windows with `ss_ble_pairable(0)`,
answering new Pairing Requests with Pairing Not Supported (`0x05`) while still
allowing bonded peers to re-encrypt. Declared IO capability selects Just
Works, Numeric Comparison, or Passkey Entry. The application handles
`PASSKEY_DISPLAY`, `PASSKEY_REQUEST`, and `NUMERIC_COMPARE` via
`ss_ble_security_reply(link, token, accept, passkey)`. `SS_BLE_EVENT_ENCRYPTED`
reports the achieved security level, whether a stored key was reused, and the
peer's identity address (identifying bonded peers that connect with rotating
Resolvable Private Addresses, RPAs).

Each incoming ATT PDU is tagged with the link's security level at its first ACL
fragment so a plaintext request queued before encryption cannot gain encrypted
permissions later.

### The application stores bonds and CCC updates

A successful `SS_BLE_EVENT_BONDED` carries a `struct ss_ble_bond_record` with
identity address, optional Identity Resolving Key (IRK), LTK, security level,
and (on follow-up events) updated CCC bits. The application persists records
from its own task using `ss_ble_bond_save(fs, path, record)`, which appends a
52-byte version-1 record and syncs the file. Because the radio owner holds no
storage handles, images using the OS storage service encode and decode records
with `ss_ble_bond_encode` and `ss_ble_bond_decode` and read or write through
[include/sunstone_storage.h](../../include/sunstone_storage.h), as demonstrated
in [apps/bluetooth-check/bond_store.c](../../apps/bluetooth-check/bond_store.c).

`ss_ble_bond_load(fs, path)`, `ss_ble_bonds_clear()`, and
`ss_ble_bond_import(record)` manage the cached bond table while no links,
connection attempts, or advertisements are active. To delete one peer's cached
key while other links remain open, call `ss_ble_bond_remove(type, address)`.
The radio owner erases that identity and its CCC values between passes and
refuses removal (`-1`) if a link to that peer is currently open. Callers update
their own bond file separately. When a peer connects using a Resolvable Private
Address, the owner resolves it against cached IRKs, selects the candidate LTK,
and restores saved CCC values once link encryption succeeds.

## HID input through the SDK

The HID-over-GATT client in [include/sunstone_hogp.h](../../include/sunstone_hogp.h)
runs in the application task. After `SS_BLE_EVENT_ENCRYPTED` succeeds, call
`ss_hogp_start` with caller-owned `struct ss_hogp_service` and
`struct ss_hogp_report` arrays and forward every BLE event for that link to
`ss_hogp_event`. The client discovers HID services, reads each Report Map
(`SS_HOGP_MAP`), reads Report Reference descriptors to locate input reports,
subscribes to their CCC descriptors in Report Protocol (`SS_HOGP_READY`), and
delivers notifications as `SS_HOGP_INPUT` with service handle, Report ID,
payload bytes, and drop count.

Case 2 of `bluetooth-check` tests both pairing roles, in-memory bond reload,
and HID Report Protocol against an emulated BlueZ keyboard and mouse. On a
microSD card boot, the pairing run (`1796967804437487012-3c5ce9a9`) saved a
52-byte bond file to the scratch card's FAT32 partition, and a fresh Allwinner boot ROM USB mode (FEL) boot
(`1796967858319896069-d6161329`) opened the card read-only, restored encryption
from that file, verified both protected HID reports, and performed zero card
writes. Physical LE keyboards and mice remain open for hardware qualification
([radio evidence](../evidence/radio.jsonl)).

[ble_gatts.c](https://github.com/apache/mynewt-nimble/blob/nimble_1_8_0_tag/nimble/host/src/ble_gatts.c#L759) · [adv.c](https://github.com/zephyrproject-rtos/zephyr/blob/v4.2.1/subsys/bluetooth/host/adv.c)
