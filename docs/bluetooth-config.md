# Configure the controller for incoming Bluetooth connections

The Host Controller Interface (HCI) worker in
[drivers/bluetooth/bt_hci.c](../drivers/bluetooth/bt_hci.c) implements bounded,
one-time configuration sequences for Bluetooth Classic incoming connections and
synchronous headset audio. Each sequence sends controller commands over the
Universal Asynchronous Receiver-Transmitter (UART) H4 transport, checks every
completion, and reads back every writable setting. After configuration, the
[Asynchronous Connection-Less (ACL) worker](bluetooth-incoming.md) controls
peer admission. Controller configuration establishes event routing and scan
timing, while pairing and service authorization happen in upper security and
profile layers.

## Firmware and UART ownership precede configuration

The [radio firmware engine](radio-firmware.md) verifies and uploads Bluetooth
ADID data, patch code, and the mode table over Secure Digital Input Output
(SDIO). Firmware start confirmation confirms that the radio module booted its
software, while HCI Reset and identification establish communication over
UART1.

The integrated Bluetooth service ([apps/os/bluetooth.c](../apps/os/bluetooth.c))
leases UART1, pins PG6 through PG9, wake pins PM3 and PM4, and clocks, then
enables deferred interrupts on Generic Interrupt Controller (GIC) `INTID 35`
through `bt_h4_irq_enable`. It runs UART1 at 3,125,000 baud by default (or a
configured exact rate down to the 1,500,000 baud vendor default) with automatic
Request to Send and Clear to Send (RTS/CTS) flow control. H4 validates the
live firmware and UART generation callback on every step.

Configuration starts through either `bt_hci_configure_incoming` or
`bt_hci_configure_outgoing_audio` immediately after the six Reset and identity
commands finish (`command_tag == 6`). Admission requires idle command state,
empty receive storage, no claimed ACL owner, and verified Basic Rate and
Enhanced Data Rate (BR/EDR) support plus every required command bit in the
controller's supported-commands bitmap.

## Eight commands establish controller settings

Every command uses a distinct opcode and requires a matching command tag, exact
Command Complete return length, and status `0x00`. Command Status does not
satisfy a configuration stage. Any timeout, transport error, refused command,
or mismatched readback faults `bt_hci` and retains ownership for external
teardown.

In its Classic-only mode (`synchronous_audio == 0`), `bt_hci_configure_incoming`
runs eight commands in order.

| Command | Required behavior |
| --- | --- |
| Set Event Mask, `0x0c01` | Enable only the Classic events consumed by stack owners and clear all other bits |
| Set Event Filter, `0x0c05` | Clear all filters with parameter `0` to disable automatic connection acceptance |
| Write Connection Accept Timeout, `0x0c16` | Write the configured timeout in 625-microsecond slots |
| Read Connection Accept Timeout, `0x0c15` | Verify the exact written slot count |
| Write Page Scan Activity, `0x0c1c` | Write the configured page scan interval and window |
| Read Page Scan Activity, `0x0c1b` | Verify both exact written values |
| Write Scan Enable, `0x0c1a` | Enable page scan only (`0x02`) |
| Read Scan Enable, `0x0c19` | Verify readback `0x02` before publishing configured state |

Setting `synchronous_audio = 1` in `struct bt_hci_incoming_config` extends
`bt_hci_configure_incoming` to twelve commands after confirming
`bt_hci_synchronous_supported`. Before enabling page scan, it adds four
commands. These are Write Synchronous Flow Control Enable (`0x0c2f`, parameter
`1`), Read Synchronous Flow Control Enable (`0x0c2e`, expecting `1`), Write
Default Erroneous Data Reporting (`0x0c5b`, parameter `1`), and Read Default
Erroneous Data Reporting (`0x0c5a`, expecting `1`).

For hosts that initiate connections and enable page scan later during
Hands-Free Profile (HFP) reconnection, `bt_hci_configure_outgoing_audio` runs a
six-command sequence (`0x0c01`, `0x0c15`, `0x0c2f`, `0x0c2e`, `0x0c5b`,
`0x0c5a`). It leaves page scan disabled and reads the controller's existing
Connection Accept Timeout without overwriting it, checking that
`receive_latency_us` leaves room below that timeout. The OS radio owner uses
`bt_hci_configure_outgoing_audio` in `configure_synchronous`
([apps/os/bluetooth.c](../apps/os/bluetooth.c)).

The base Classic event mask is `0x042f980000e184bc`. It enables Connection
Complete, Connection Request, Disconnection Complete, Authentication Complete,
Encryption Change, Read Remote Supported Features Complete, Hardware Error,
Flush Occurred, PIN code and link-key events, Synchronous Connection Complete
and Changed, Encryption Key Refresh Complete, and the Secure Simple Pairing
(SSP) events consumed by the security worker. Command Complete, Command Status,
and Number Of Completed Packets are unmaskable. Unconsumed events (such as
Quality of Service, clock offset, or remote version) stay masked so they cannot occupy H4
receive slots. `bt_hci_configure_outgoing_audio` also unmasks inquiry and
Remote Name Request events, and setting `low_energy = 1` sets bit 61 (LE Meta
Event) so a shared LE host continues receiving its events.

Fresh HCI Reset starts with all scans disabled. In `bt_hci_configure_incoming`,
page scan turns on only after the event mask, filter clear, timeout readback,
page activity readback, and any synchronous audio readbacks succeed. Inquiry
scan stays disabled.

Accept timeout values use the mandatory HCI range `0x00a0` through `0xb540`
slots (100 ms to 29 s). Page intervals must be even values from `0x0012`
through `0x1000` slots, and page windows range from `0x0011` through the chosen
interval. Both the overall configuration deadline and the per-command timeout
apply, with no automatic retry or rollback on failure.

## Receive timing remains authenticated through ACL service

`struct bt_hci_incoming_config` copies a `service_generation`, a
`receive_latency_us` bound, and a `current` callback that authenticates that
bound against the live firmware and UART lifetime. `bt_hci` runs `current` at
admission and before every subsequent step, faulting before UART access if the
callback returns anything other than `1`.

`receive_latency_us` spans from controller event emission to actual ACL
Connection Request classification, covering wire time, FIFO trigger delay,
staging backlog, task scheduling, final configuration commands, and ACL
handoff. In the integrated OS, `configure_synchronous` and
`synchronous_current` in [apps/os/bluetooth.c](../apps/os/bluetooth.c) compute
this bound as four half-FIFO wire times (the worst-case 128-byte trigger plus
four-character receive timeout) plus the 1 s radio task supervision window, and
fault if any UART1 interrupt waits past that service window.

`bt_hci_incoming_bound` admits an incoming ACL response policy only when the
following inequality holds (computed by subtraction to avoid integer overflow).

```
response_timeout_us + receive_latency_us < read_back_accept_timeout_slots * 625
```

`response_timeout_us` covers queuing Accept or Reject Connection Request and
receiving terminal Connection Complete. Controller configuration and this
latency bound verify timing only and do not authenticate any remote peer
address.

## Preserve requests through the owner transfer

An incoming Connection Request can arrive after `Write Scan Enable` succeeds
and before `Read Scan Enable` completes. `bt_hci` keeps any owned record,
partial frame, or staged bytes intact so `bt_acl_init` can inherit them during
configured handoff. Calling `bt_acl_init` without prior incoming configuration
still requires empty receive storage.

All validation finishes before `bt_hci` and `bt_acl` link their pointers. The
single owning task assigns both without intermediate callbacks or fallible
operations. `bt_hci` records its own address (`self`) and `acl_owner` so byte
copies or duplicate claims cannot drive the controller.

The caller enables incoming ACL policy and reserves permitted peer addresses
before the first ACL step. Any request retained across handoff goes through the
same peer check as later arrivals, and unreserved peers receive Reject
Connection Request. Configuration never grants implicit peer admission,
pairing, encryption, or Protocol/Service Multiplexer (PSM) authorization.

## Validate configuration and handoff together

The host check [checks/bt-config.py](../checks/bt-config.py) runs the real
UART, H4, HCI, and ACL code against modeled controller replies that advertise
supported commands and execute the full configuration sequence. It tests
complete and partial requests across handoff, accepted and rejected peers, ACL
credits, retained key requests, readback mismatches, command ordering, command
credits, expired deadlines, and lost scheduling authority. It also compiles
HCI, ACL, Logical Link Control and Adaptation Protocol (L2CAP), Service
Discovery Protocol (SDP), Radio Frequency Communication (RFCOMM), the SDP
server, and the HFP Audio Gateway against shared headers.

Protocol definitions follow Bluetooth Core 5.4, Volume 4, Part E, sections
6.27, 7.3.1, 7.3.3, 7.3.13 through 7.3.14, and 7.3.17 through 7.3.20 in the
[official specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/host-controller-interface-functional-specification.html).
The AddressSanitizer and UndefinedBehaviorSanitizer check and native consumer
compilations passed, with archived outputs under
`~/.cache/sunstoneos/evidence/bluetooth-config-20261016/batch1/`. Board runs
qualify `bt_hci_configure_outgoing_audio` with an emulated HFP peer in
[docs/evidence/bluetooth-voice-recognition.jsonl](evidence/bluetooth-voice-recognition.jsonl),
while physical headset configuration and interoperability remain open.

```sh
python3 checks/bt-config.py \
  --source ~/.cache/sunstoneos/sources/bluetooth-hci \
  --spec ~/.cache/sunstoneos/sources/bluetooth-incoming/hci-Core-54.html \
  --output /absolute/new/evidence-directory
```
