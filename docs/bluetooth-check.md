# Bluetooth board checks

`sunstone-a733-os-bluetooth-check` is a single multi-case OS image that runs
Bluetooth Low Energy (LE) and Bluetooth Classic board fixtures through the
public SunstoneOS Bluetooth interfaces. Build it with
`-DSUNSTONE_APPLICATION=bluetooth-check` and
`-DSUNSTONE_A733_BLUETOOTH_MEASURE=ON`. The measurement option pins the radio
owner and its interrupts to core 0 so throughput cases can record
interrupt-to-delivery timings without core migrations.

At startup, [apps/bluetooth-check/main.c](../apps/bluetooth-check/main.c) reads
a four-byte selector from `/input/case` containing ASCII `B`, ASCII `T`,
version `1`, and a case number from 1 through 9. It then calls
`ss_bluetooth_declare` to select the exact LE or Classic declaration for that
case before the Bluetooth controller opens UART1.

For cases 1 through 7, start the matching host peer script first so it writes
the run's randomized peer parameters (universally unique identifiers, UUIDs,
nonces, or channel numbers) to a file passed to the board as `/input/peer`. Generate `/input/case` with
`python3 apps/bluetooth-check/host.py case NAME FILE`, where `NAME` is one of
`le`, `le-hid`, `le-links`, `classic`, `classic-audio`, `classic-hfp`,
`le-measurement`, `le-restart`, or `le-credit`. Follow [queued submission](board-runner.md#build-package-submit-and-wait)
with `--input case=CASE`. Add `--input peer=RECORD` for cases 1 through 7 and
`--input expected=FILE` for case 4 serial streams (written by
`host.py expected RECEIVED [SENT] FILE`) or `--input media=FILE` for case 5
Advanced Audio Distribution Profile (A2DP) streams (the Subband Codec, SBC,
file played by the peer). Pass the matching decoder from `apps/bluetooth-check/`
with `--decoder`. The image declares `ss_result_bytes = 960` to fit the largest
result layout.

| Case | Workload and peer | Decoder in `apps/bluetooth-check/` | Result bytes |
| --- | --- | --- | --- |
| 1 | LE discovery and Generic Attribute Profile (GATT) exchange with `tools/bluetooth_peer.py`, or the peripheral exchange with `tools/bluetooth_central.py` | `host.py` | 400 central, 320 peripheral |
| 2 | LE security, bond reload, and Human Interface Device (HID) reports with `tools/bluetooth_hid_peer.py` | `hid_host.py` | 128 |
| 3 | Two simultaneous LE links with a native peripheral and `tools/bluetooth_peer.py` (use the decoder command-line tool to build both board inputs, and run the native peripheral with selector 1 and the same decoder) | `le_links_host.py` | 160 test board, 320 native peer |
| 4 | Classic HID or Serial Port Profile (SPP) transfer with `tools/bluetooth_classic_peer.py` | `classic_host.py` | 96 basic exchange, 960 serial stream |
| 5 | A2DP source or sink, or Audio/Video Remote Control Profile (AVRCP) media control, with `tools/bluetooth_audio_peer.py` | `classic_audio_host.py` | 80 |
| 6 | Hands-Free Profile (HFP) Audio Gateway and Synchronous Connection-Oriented (SCO) tone capture with `tools/bluetooth_hfp_peer.py` | `classic_hfp_host.py` | 128 |
| 7 | LE timing and stream measurement with the LE peer tools | `host.py` for central, `peripheral_exact_host.py` for the exact-interval peripheral | 712 measured central, 776 streamed central, 872 exact-interval central, 400 exact-interval peripheral |
| 8 | Passive LE scan, injected controller restart, and fresh scan with Wi-Fi idle (no peer required) | `host.py` | 256 |
| 9 | Host command credit withheld during LE scan enable, followed by a normal passive scan (no peer required) | `host.py` | 272 |

## Scan setup timeout with Wi-Fi idle

Generate the selector with `host.py case le-credit FILE` and run with
`--input case=FILE`, `--radio-stage-limit 3`, and
`--decoder apps/bluetooth-check/host.py`. Both scans use passive scanning with
the controller's empty Filter Accept List (Bluetooth Core 5.4, Vol 6 Part B
§§4.3.1 and 4.3.3, Vol 4 Part E §7.8.10), so the controller emits no scan
requests and delivers zero advertising reports.

After the controller acknowledges `LE Set Scan Parameters`, the measurement
build temporarily hides Host Controller Interface (HCI) command credits during
the first scan's `LE Set Scan Enable` admission check and restores the credit
immediately afterward. The application verifies that a credit was withheld,
then starts a fresh 100 ms passive scan with normal credit admission on the
same controller instance.

The decoder expects the first scan to time out after 2 s with status `0x1f`
after transmitting only the 11-byte H4 parameter command, and expects the
second scan to succeed with 23 transmitted bytes (11 bytes for parameters plus
6 bytes each for enable and disable) and zero controller restarts. Elapsed
times include scheduling and command processing. Because the host simulates the
credit shortage, this case does not prove recovery from a controller that stops
returning command credits on its own.

## Controller restart with Wi-Fi idle

Generate the selector with `host.py case le-restart FILE` and pass only
`--input case=FILE`, `--radio-stage-limit 3`, and
`--decoder apps/bluetooth-check/host.py`. Radio stage limit 3 loads the wireless
firmware and leaves Secure Digital Input Output (SDIO) idle afterward
([radio-service-stages.md](designs/radio-service-stages.md)). The
[Bluetooth controller](designs/bluetooth-bringup.md) runs over Universal
Asynchronous Receiver-Transmitter 1 (UART1) at 3.125 Mbaud, and a 100 ms
passive scan spans several 11.25 ms scan windows without requiring external
advertisers or recording peer addresses.

The measurement build injects a single host dispatch failure after the
controller acknowledges `LE Set Scan Enable` with scanning disabled (opcode
`0x200c`). The application leaves the scan events queued until Bluetooth
reports `SS_BLUETOOTH_READY` again so reading a terminal event during restart
cannot wake the owner and mask a missing restart timer.

On the fault, the radio owner closes UART1, waits 1 s, reopens UART1, and
repeats HCI Reset, identification, and LE setup. The decoder verifies one
restart, the injected `0x200c` link fault, status `0x1f` on the interrupted
scan, and clean completion of a fresh 100 ms scan. Elapsed time from the first
request to port reopen includes command execution and teardown, while the
[host restart model](../checks/bt-restart.py) isolates the 1 s delay directly.
This case checks recovery from a host fault against a responsive controller. A
silent controller and concurrent Wi-Fi traffic require separate tests.

## Application lifetime

Each case runs until completion or OS stop, using per-operation deadlines
without an extra outer application timeout. One runtime declaration fixes host
roles and queue sizes for that boot. Case 2 covers both central and peripheral
pairing roles plus in-memory bond reload in one run, whereas Classic peer roles
and the native LE peripheral each run as their own board invocation.

The persistent microSD bond check uses the same image across two boots. Obtain
the two 49-byte peer records from `tools/bluetooth_hid_peer.py --restore-input`
and run case 2 with the pairing record first, then reboot and run case 2 with
the restore record. The first boot writes the bond file as `/B<UUID>.BIN` on
the volume through the storage service file calls, and the second boot loads it
back. The result record is 168 bytes and reports zero direct card write counts
because the storage service owns the volume. See the
[card bond procedure](designs/bluetooth-le-api.md#the-application-stores-bonds-and-ccc-updates).
