# Bluetooth board checks

Build `sunstone-a733-os-bluetooth-check` with `SUNSTONE_APPLICATION=bluetooth-check`,
`SUNSTONE_A733_OS_RADIO_SCAN=ON`, `SUNSTONE_A733_OS_CLASSIC_PROFILES=ON`
and `SUNSTONE_A733_BLUETOOTH_MEASURE=ON`. The radio owner runs on core 0
so the throughput cases can collect their interrupt timings.

Start the peer tool and use its fixture inputs with `tools/session.py build`.
Supply a four-byte input before the fixture inputs. Its bytes are ASCII
`B`, ASCII `T`, version 1 and the case number below. For example,
`printf 'BT\001\001' > selector.bin` selects the ordinary LE case.
Grant `radio` and `bluetooth` and use `--device-profile radio-scan --clock-grant`.
Pass the selected decoder with `--decoder` and reserve its output with
`--result-bytes`.

| Case | Workload and peer | Decoder in `apps/bluetooth-check/` | Result bytes |
| --- | --- | --- | --- |
| 1 | LE discovery and GATT exchange with `tools/bluetooth_peer.py`, or the peripheral exchange with `tools/bluetooth_central.py` | `host.py` | 400 central, 320 peripheral |
| 2 | LE security, bond reload and HID reports with `tools/bluetooth_hid_peer.py` | `hid_host.py` | 128 |
| 3 | Two simultaneous LE links with a native peripheral and `tools/bluetooth_peer.py`. Use the decoder's CLI to prepare both board inputs. Run the native peripheral with selector 1 and the same decoder. | `le_links_host.py` | 160 test board, 320 native peer |
| 4 | Classic HID or serial transfer with `tools/bluetooth_classic_peer.py` | `classic_host.py` | 96 basic exchange, 960 serial stream |
| 5 | A2DP source or sink, or AVRCP media control, with `tools/bluetooth_audio_peer.py` | `classic_audio_host.py` | 80 |
| 6 | HFP gateway and SCO tone capture with `tools/bluetooth_hfp_peer.py` | `classic_hfp_host.py` | 128 |
| 7 | LE timing and stream measurement with the LE peer tools | `host.py` for central, `peripheral_exact_host.py` for the exact-interval peripheral | 712 measured central, 776 streamed central, 872 exact-interval central, 400 exact-interval peripheral |

The application reads the selector after the OS authenticates the session
inputs. One declaration sets the controller host and queue capacities for
that lifetime. Each case keeps its own fixture data and result layout.
The LE HID case covers both pairing roles and the RAM-backed bond reload
in one run. Classic peer roles and the native LE peripheral require
their own sessions.

The scratch-card bond check uses the same image in a session that grants
card writes (`--device card-write`). Supply approved storage bounds first,
the case 2 selector second and the card fixture third. Reserve 168 bytes
for its result. The runner admits the card-enabled executable through
its storage-write checks.
[Card bond procedure](designs/bluetooth-le-api.md#the-application-stores-bonds-and-ccc-updates)
