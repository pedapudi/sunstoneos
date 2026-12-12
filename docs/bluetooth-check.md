# Bluetooth board checks

Build `sunstone-a733-os-bluetooth-check` with `SUNSTONE_APPLICATION=bluetooth-check`,
`SUNSTONE_A733_OS_RADIO_SCAN=ON`, `SUNSTONE_A733_OS_CLASSIC_PROFILES=ON`
and `SUNSTONE_A733_BLUETOOTH_MEASURE=ON`. The radio owner runs on core 0
so the throughput cases can collect their interrupt timings.

Start the peer tool and use its fixture inputs with `tools/session.py build`.
Supply a four-byte input before the fixture inputs. Its bytes are ASCII
`B`, ASCII `T`, version 1 and the case number below. For example,
`printf 'BT\001\001' > selector.bin` selects the ordinary LE case.
Grant `radio` and `bluetooth` and use `--device-profile radio-scan`.
Use the selected decoder with `--decoder`.

| Case | Workload and peer | Result decoder in `apps/bluetooth-check/` |
| --- | --- | --- |
| 1 | LE discovery and GATT exchange with `tools/bluetooth_peer.py`, or the peripheral exchange with `tools/bluetooth_central.py` | `host.py` |
| 2 | LE security, bond reload and HID reports with `tools/bluetooth_hid_peer.py` | `hid_host.py` |
| 3 | Two simultaneous LE links with a native peripheral and `tools/bluetooth_peer.py`. Use the decoder's CLI to prepare both board inputs. | `le_links_host.py` |
| 4 | Classic HID or serial transfer with `tools/bluetooth_classic_peer.py` | `classic_host.py` |
| 5 | A2DP source or sink, or AVRCP media control, with `tools/bluetooth_audio_peer.py` | `classic_audio_host.py` |
| 6 | HFP gateway and SCO tone capture with `tools/bluetooth_hfp_peer.py` | `classic_hfp_host.py` |
| 7 | LE timing and stream measurement with the LE peer tools. The exact-interval peripheral exchange uses its dedicated decoder. | `host.py` or `peripheral_exact_host.py` |

The application reads the selector after the OS authenticates the session
inputs. One declaration sets the controller host and queue capacities for
that lifetime. Each case keeps its own fixture data and result layout.
The LE HID case covers both pairing roles and the RAM-backed bond reload
in one run. Classic peer roles and the native LE peripheral require
their own sessions.

The scratch-card bond check uses the same application target with
`SUNSTONE_A733_OS_SD_WRITE=ON`. Supply approved storage bounds first,
the case 2 selector second and the card fixture third. The runner admits
the card-enabled executable through its storage-write checks.
[Card bond procedure](designs/bluetooth-le-api.md#the-application-stores-bonds-and-ccc-updates)
