# Bluetooth board checks

Build `sunstone-a733-os-bluetooth-check` with `SUNSTONE_APPLICATION=bluetooth-check`
and `SUNSTONE_A733_BLUETOOTH_MEASURE=ON`. The radio owner runs on core 0
so the throughput cases can collect their interrupt timings.

For cases 1 to 7, start the peer tool first. It writes the run's fixture record, which the board reads as `/input/peer`.
The board reads the case from `/input/case`: ASCII `B`, ASCII `T`, version 1 and the case number below.
`python3 apps/bluetooth-check/host.py case NAME FILE` writes it (`host.py` lists the names and the
tool that writes each case's record). Submit the run with
`tools/board.py run IMAGE --input case=CASE --input peer=RECORD`, and add
`--input expected=FILE` (case 4 serial stream, `host.py expected`) or `--input media=FILE`
(case 5 A2DP, the SBC file the audio peer plays) where the case takes one. Pass the selected
decoder with `--decoder`. The application declares the largest case result, 960 bytes.

| Case | Workload and peer | Decoder in `apps/bluetooth-check/` | Result bytes |
| --- | --- | --- | --- |
| 1 | LE discovery and GATT exchange with `tools/bluetooth_peer.py`, or the peripheral exchange with `tools/bluetooth_central.py` | `host.py` | 400 central, 320 peripheral |
| 2 | LE security, bond reload and HID reports with `tools/bluetooth_hid_peer.py` | `hid_host.py` | 128 |
| 3 | Two simultaneous LE links with a native peripheral and `tools/bluetooth_peer.py`. Use the decoder's CLI to prepare both board inputs. Run the native peripheral with selector 1 and the same decoder. | `le_links_host.py` | 160 test board, 320 native peer |
| 4 | Classic HID or serial transfer with `tools/bluetooth_classic_peer.py` | `classic_host.py` | 96 basic exchange, 960 serial stream |
| 5 | A2DP source or sink, or AVRCP media control, with `tools/bluetooth_audio_peer.py` | `classic_audio_host.py` | 80 |
| 6 | HFP gateway and SCO tone capture with `tools/bluetooth_hfp_peer.py` | `classic_hfp_host.py` | 128 |
| 7 | LE timing and stream measurement with the LE peer tools | `host.py` for central, `peripheral_exact_host.py` for the exact-interval peripheral | 712 measured central, 776 streamed central, 872 exact-interval central, 400 exact-interval peripheral |
| 8 | Passive LE scan, controller restart and another scan with Wi-Fi idle. No peer required. | `host.py` | 256 |
| 9 | Host command credit withheld during LE scan setup, then a passive scan. No peer required. | `host.py` | 272 |

## Scan setup timeout with Wi-Fi idle

Use `host.py case le-credit FILE` with `--input case=FILE`,
`--radio-stage-limit 3` and `--decoder apps/bluetooth-check/host.py`.
Both requests use passive scanning and the controller's empty Filter Accept
List (Bluetooth Core 5.4, Vol 6 Part B §§4.3.1 and 4.3.3, Vol 4 Part E
§7.8.10). The controller should send no scan requests or advertising reports.

After the controller accepts LE Set Scan Parameters, the host hides available
command credit from the first scan's enable command. The owner restores the
credit after each admission check. The application verifies that the owner
withheld a credit, then starts a fresh scan on the same controller. The
second scan runs for 100 ms with normal command admission.

The first request should expire after two seconds with status 0x1f.
Its UART transmit count should include only the 11-byte H4 parameter
command. The second request should succeed with 23 bytes, including six
each for enable and disable. Neither request should restart the controller.
The elapsed times include scheduling and command processing. The host
supplies the fault, so this case cannot establish how a controller that
stops returning credits recovers.

## Controller restart with Wi-Fi idle

Use `host.py case le-restart FILE` and pass only `--input case=FILE`,
`--radio-stage-limit 3` and `--decoder apps/bluetooth-check/host.py` as
case options. The [firmware stage](designs/radio-service-stages.md)
leaves SDIO idle after loading the module. The
[controller](designs/bluetooth-bringup.md) uses UART1 at 3.125 Mbaud.
A 100 ms passive scan spans several 11.25 ms windows. The case needs no
advertisements and reports no peer addresses.

The measurement build injects one host dispatch failure after the controller
acknowledges LE Set Scan Enable with scanning disabled (opcode `0x200c`).
The application leaves the scan events queued until Bluetooth reports ready
again. Reading a terminal event during restart could wake the owner and
hide a missing deadline.

The owner closes UART1, waits one second, reopens it and repeats HCI Reset,
identification and LE setup. The decoder checks one restart, the injected
fault, the old scan’s error (`0x1f`) and successful completion of a fresh
100 ms scan. The elapsed time from the first request to reopening includes
command and teardown time. Only the [host model](../checks/bt-restart.py)
isolates the delay. This case covers recovery from a host fault with a
responsive controller. A silent controller and simultaneous Wi-Fi traffic
need separate tests.

## Application lifetime

A case runs until it completes or the OS stops; its waits have no deadline of their own beyond each
operation's. One declaration sets the controller host and queue capacities for
that boot. Each case keeps its own fixture data and result layout.
The LE HID case covers both pairing roles and the bond reload from memory
in one run. Classic peer roles and the native LE peripheral require
their own runs.

The card bond check uses the same image on a card boot: run case 2 twice with the two 49-byte records of
`tools/bluetooth_hid_peer.py --restore-input` as `/input/peer`, first the pairing record and then, after a
reboot, the restore record. The first run writes the bond as `/B<UUID>.BIN` on the volume through the storage
service's file calls and the second restores it from there. The result is 168 bytes; its two write counts are zero,
because the storage service owns the volume and reports none.
[Card bond procedure](designs/bluetooth-le-api.md#the-application-stores-bonds-and-ccc-updates)
