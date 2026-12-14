# Bluetooth board checks

Build `sunstone-a733-os-bluetooth-check` with `SUNSTONE_APPLICATION=bluetooth-check`
and `SUNSTONE_A733_BLUETOOTH_MEASURE=ON`. The radio owner runs on core 0
so the throughput cases can collect their interrupt timings.

Start the peer tool first: it writes the run's fixture record, which the board reads as `/input/peer`.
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
