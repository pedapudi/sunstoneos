# Bluetooth LE application interface

The central role is board-qualified in run `1796919001405714410-6eddf6f0`.
The peripheral role is board-qualified in run `1796933909321172563-ef1228c2`.
Security and bonds remain open. The calls below replace the bring-up's
`ss_bluetooth_scan`, `ss_bluetooth_report`, `ss_bluetooth_connect` and
`ss_bluetooth_att_request` ([bluetooth-bringup.md](bluetooth-bringup.md) has
their board runs); the bring-up's duplicate filter is the scan's unique-report
option. BR/EDR inquiry leaves the application interface with them: no
application uses it, and a classic-Bluetooth interface needs its own design.

Line references are to Zephyr v4.2.1 (`include/zephyr/bluetooth/`) and NimBLE
1.8.0 (`nimble/host/include/host/`); section references are to the Bluetooth
Core Specification 5.4.

Applications use Bluetooth LE in three roles: as a central (a robot reading a
sensor tag), as a peripheral (a sensor or a phone companion serving its
readings), and with LE Secure Connections pairing for either. The interface
covers those roles with one request call per operation and one event queue.

## Requests in, events out

The Bluetooth controller service runs on the radio owner task
(`apps/os/bluetooth.c`) and performs every HCI, L2CAP, ATT and Security Manager
step. No application code runs on that task.

- **Requests.** One application task posts requests and takes events. Each call
  checks its arguments, posts one request and returns at
  once: 1 posted, 0 busy (retry after the next event), -1 invalid. A request
  that completes later reports its result as an event that carries the request's
  link and operation.
- **Events.** The service queues fixed-size records (`struct ss_ble_event`, a
  type, a link number and a payload of at most one ATT_MTU) in a ring of the
  size the application declares. `ss_ble_event(&event)` takes the oldest record
  and returns 0 when none is queued. Queuing an event gives the wake hint of the
  task that takes events, so its `ss_wait_until` returns early. A full ring
  never stops the service reading the controller; the next section says what
  happens to each kind of event instead.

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
- **Link events** (connected, disconnected, parameters updated, parameter
  request) are never dropped. The ring holds four entries per declared link,
  one per kind, outside the entries for data, and one more for the end of a
  scan. A kind is queued once until the application takes it: a second
  parameter change waits and is queued after the first is taken, and the link
  layer runs one parameter request at a time (Vol 6 Part B 5.1.7). A link number
  is reused only after its `DISCONNECTED` event is taken. Step 3 adds the
  security events (encryption change and the pairing prompts) on the same
  terms.

## Declaration

A session uses Bluetooth by granting `SS_DEVICE_BLUETOOTH` together with
`SS_DEVICE_RADIO`, as today. The application states what it needs with one
macro, which defines the constant `ss_ble` that the OS reads at start, as
`ss_wifi` does for the Wi-Fi station, and the storage sized from it:

```c
/* roles, links, event entries, advertisers a unique scan tells apart, ATT_MTU */
SS_BLE_DECLARE(SS_BLE_CENTRAL, 2, 64, 256, 247);
```

- **links:** connections at once; each has its own state, receive store and
  transmit frames in the declared storage.
- **events:** ring entries for data events and scan reports. The ring adds the
  entries that link events need (previous section).
- **scan_unique:** the table of the unique-report filter.
- **att_mtu:** offered in Exchange MTU, 23 to 517. 517 carries the largest
  attribute value, 512 bytes (Vol 3 Part F 3.2.9), in any ATT PDU; Linux uses
  the same limit (`BT_ATT_MAX_LE_MTU`).

`SS_BLE_DECLARE_SERVER` adds the server table to the same declaration. A
connection beyond the controller's own limit fails with status 0x09
(Connection Limit Exceeded). Security will add the IO capability and bonding
to the declaration.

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
- **Connect:** `ss_ble_connect(address type, address, parameters, timeout)`
  returns a link number. Events: `CONNECTED` with the parameters,
  `DISCONNECTED` with the reason, `PARAMS_UPDATED`, and `PARAM_REQUEST`, which
  the application answers with `ss_ble_param_reply`. The service unmasks the LE
  Remote Connection Parameter Request event, so every change the peer asks for
  reaches the application (Vol 6 Part B 5.1.7.2; Zephyr's `le_param_req`,
  `conn.h:1735`; NimBLE's `BLE_GAP_EVENT_CONN_UPDATE_REQ`).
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

## Peripheral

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

**Server table.** `SS_BLE_DECLARE_SERVER` adds the attribute table and
per-link Client Characteristic Configuration (CCC) storage to `ss_ble`.
Table order assigns 16-bit handles starting at one. Services declare group
ranges, characteristic declarations point to the next value handle, and
notify or indicate characteristics have a CCC descriptor. A peripheral
declares a Generic Access service with its device name and appearance
(Vol 3 Part C §12, Part F §3.2, Part G §§3.1–3.3). The radio owner responds
to discovery, reads and writes on the fixed ATT bearer, using the negotiated
MTU for response packing and offsets for Read Blob (Vol 3 Part F §3.4).
Prepared writes and pairing belong to later work. An access that requires
encryption or authentication returns the corresponding ATT error in step 2.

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

**Server updates.** CCC bits belong to the connection and start at zero
(Vol 3 Part G §3.3.3.3). The owner checks the matching bit before sending
`ss_ble_notify` or `ss_ble_indicate` and reports a refused operation in its
completion event. Only one indication may await confirmation per link
(Vol 3 Part F §§3.3.2, 3.4.7). Its `INDICATED` event marks confirmation.

## Security

- **Pairing:** LE Secure Connections only (Vol 3 Part H 2.3.5.6). The P-256
  key pair and Diffie-Hellman key come from the controller's LE Read Local
  P-256 Public Key and LE Generate DHKey commands, which its supported-command
  record from stage 1 lists (octet 34, bits 1 and 2). The confirm and key
  functions f4, f5, f6 and g2 use AES-CMAC on the host. The declared IO
  capability selects Just Works, Numeric Comparison or Passkey Entry. Events:
  `PASSKEY_DISPLAY`, `PASSKEY_REQUEST`, `NUMERIC_COMPARE` (answered with
  `ss_ble_security_reply`) and `ENCRYPTED` with the reached level.
  `ss_ble_secure(link, level)` starts pairing or encryption, as Zephyr's
  `bt_conn_set_security` (`conn.h:1504`) and NimBLE's
  `ble_gap_security_initiate` (`ble_gap.h:2350`) do.
- **Bonds:** a bond is one record per peer: the peer's identity address and
  IRK, the long-term key, the security level, and the Client Characteristic
  Configuration values, which persist for a bonded client (Vol 3 Part G
  3.3.3.3). The OS never touches storage from the radio owner. A `BONDED` event
  carries the record; `ss_ble_bond_save(path, record)` writes it from the
  application's task through the SDK file API (`include/sunstone_fs.h`), and
  `ss_ble_bond_load(path)` hands stored bonds to the service before the first
  connection. Because files are append-only, a save appends the record and a
  load keeps each peer's last record. A peer's random private address resolves
  through the controller's resolving list, filled from the loaded IRKs. NimBLE
  divides the work the same way: the host asks the application's store
  (`store_read_cb`, `store_write_cb`, `ble_hs.h:349-352`).

## Order of work

1. Event queue, declaration and central role, with the scan filter moved into
   the service; board run: connect, discover, read, write, subscribe to this
   host's peer.
2. Peripheral: advertising and the declared server table; board run with this
   host as central.
3. Security and bonds; board run pairing with this host, then reconnecting
   encrypted after a restart from the stored bond.
