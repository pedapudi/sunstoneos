# all-services

This application exercises every SunstoneOS service concurrently for a configured duration or until the OS stops it. It records activity in 10-second rows and cumulative totals, then publishes a 31,208-byte version-4 binary result (`struct result` in `result.h`). Its target use is a 2,000-second resident soak run from microSD to catch thermal drift, resource leaks, and rare hardware faults ([How long a run is](#how-long-a-run-is)).

Current status is implemented and host-checked (`checks/all-services.py`). The image builds and links, and it has no board run yet.

## Workers

A worker runs whenever its OS service opens and its configuration supplies required input. If a service is absent or fails bring-up, or if no USB device attaches during the run, that worker is recorded as `not available`. If the configuration omits an optional input (Neural Processing Unit graph, Hands-Free Profile peer, Local Area Network peer, or capture frame count), the worker is recorded as `no input`. A failing worker stops alone with a detail code while the other workers continue.

The main task runs on core 6 (a Cortex-A76 core) with a 64 KiB guarded stack (`ss_main_task`) and polls every worker state machine except storage and Wi-Fi. Storage runs on a Cortex-A55 task with a 32 KiB static stack because card operations block.

| Worker | Activity | Recorded metrics |
| --- | --- | --- |
| NPU | Runs ShuffleNet graphs back to back and compares each output against the reference vector. | Job counts, mismatches, latency histogram (0.27% bins), and per-row peak latency. |
| HFP | Runs the Bluetooth Hands-Free Profile audio gateway for repeated host-peer voice activations. | Frames, empty or damaged slots (`lost`), OS queue drops (`markers`), activations, segments, tone checks, peak frame gap, and `bluetooth_irq_wait` (max and octave histogram from UART1 interrupt to radio-owner handling, overall and during HFP audio). |
| GPU | Submits 65-element vector-add jobs from `apps/queue-add` serially and checks every output word. | Jobs, failures, mismatches, `PARKED` and `BUSY` returns, and kick-to-done latency. |
| DMA | Runs 4 KiB RAM-to-RAM transfers through the DMA0 copy service serially and checks every byte. | Copies, bytes, mismatches, and per-copy latency. |
| Capture | Requests `capture_frames` mono samples over I2S (Inter-IC Sound) at `capture_hz`. Each [finite capture](../../docs/i2s-stream.md) waits for whole periods. | Captures, frames, nonzero samples, failures, requested audio duration (`payload_us`), nominal duration of all periods (`transfer_us`) and measured time from request to delivery. |
| Storage | Writes, reads back, and verifies a 28,160-byte rolling file every 10-second row, and writes `/all-services.bin` every row and at completion. | Writes, mismatches, failures, write and read durations, and mount state. |
| Wi-Fi | Sends one 1,472-byte UDP (User Datagram Protocol) datagram to the LAN peer every `wifi_period_us` and checks the echoed token and byte pattern. Reopens the socket after link loss once DHCP assigns a new address. | Bytes sent and received, errors, bad echoes, round-trip time, and link outages. |
| SSH | Runs the OS Secure Shell server (`include/sunstone_ssh.h`) for shell and SFTP (SSH File Transfer Protocol) access once networking is up. | OS service with no separate worker counters. |
| USB host | Exercises each host class. Storage reads up to 64 logical blocks from block 0 repeatedly and verifies identical bytes within one attachment. Input counts keyboard and mouse events. Serial checks device identity once per second. Camera acquires and releases frames. Absent devices are retried each row. A failed host (`SS_USB_HOST_FAILED`) fails the worker with detail 6 (`USB host failed`). | Sectors read, failures, re-read mismatches, input events and drops, serial attachments and recovered halts, and camera frames and bytes. |

The result also records CPU clocks (`ss_clock_info`), one-second thermal policy samples, the longest interval between main-task polls, and OS pool snapshots for leak detection. The application needs no traffic on the USB0 host channel.

When the configured `seconds` window expires, the application reserves an 8-second progress window to close HFP (6 s) and write the final result (2 s). An external OS stop (`reboot`, `reboot usb`, or `halt`) parks the application immediately and closes its services ([application guide](../../docs/application-guide.md)), so a run with `seconds` set to 0 writes no final result.

## Building

Configure with `tools/configure.py` under `~/.cache/sunstoneos/build/` and build the image. `SUNSTONE_COMPOSE_ARTIFACTS` supplies the NPU reference vectors used by `compose-measure`. The link wraps `board_radio_client_poll` and `board_radio_client_wait` so the Wi-Fi worker runs on the radio client task at Exception Level 1 (EL1, kernel privilege).

```sh
tools/configure.py SRC BUILD -DPython3_EXECUTABLE=$HOME/.cache/sunstoneos/venv/bin/python3 \
  -DSUNSTONE_EXTERNAL_APPLICATIONS= -DSUNSTONE_A733_OS=ON -DSUNSTONE_IRQ_FP_UNSAVED=ON \
  -DSUNSTONE_APPLICATION=all-services \
  -DSUNSTONE_COMPOSE_ARTIFACTS=$HOME/.cache/sunstoneos/inputs/npu-board/session-artifacts.json
cmake --build BUILD --target sunstone-a733-os-all-services -j8
checks/all-services.py
```

## Inputs

Place input files under `/input/` on the target volume.

| File | Contents | Producer |
| --- | --- | --- |
| `config` | 32-byte run configuration. Setting `--seconds 0` runs until stopped, and `--capture-frames 0` disables capture. | `apps/all-services/host.py config OUT --inputs npu,hfp,lan --seconds 0 --segment-ms 6000 --capture-hz 16000 --capture-frames 16000 --wifi-period-us 10000` |
| `models`, `vectors` | NPU graph pack and input vectors when `--inputs` includes `npu`. | `tools/npu-app-image.py` and `apps/cpu-npu-concurrency/vectors.py --region` |
| `hfp-peer` | 20-byte HFP peer record when `--inputs` includes `hfp`. | `tools/bluetooth_hfp_peer.py --input FILE` |
| `lan-peer` | 16-byte private peer record (mode `0600`) built from `SUNSTONE_LAN_PEER` when `--inputs` includes `lan`. Keep the address out of Git and committed records. | `apps/all-services/host.py prepare-peer OUT` |
| `authorized_keys` | Optional OpenSSH `.pub` file overriding the card's `/sunstone/ssh/authorized_keys` for tests. | OpenSSH key file or `tools/sunstone.py card init` |

## Running

On the bench, pass each file with `--input NAME=FILE` so the runner stages it at `/input/NAME` ([board runner](../../docs/board-runner.md#the-bench-volume)), and pass `--wifi NAME` for `/sunstone/wifi/network`. Because the image links USB host classes, submission requires `--approved-by coordinator`.

```sh
tools/board.py submit BUILD/sunstone-a733-os-all-services.elf --kind cpu-return --port 3-3 \
  --input config=config.bin --input models=models.region --input vectors=vectors.region \
  --input hfp-peer=hfp.bin --input lan-peer=lan-peer.bin --wifi NAME --run-seconds S \
  --decode-application --approved-by coordinator --hypothesis TEXT --reference PATH#ANCHOR
```

For microSD boot, place the image in a boot slot and the input files on the card's FAT32 partition ([boot slots](../../docs/boot-slots.md#the-cards-files)). Write Wi-Fi credentials with `tools/sunstone.py card init`.

```sh
tools/card-boot.py --image ELF --link-check BUILD/os-image/sunstone-a733-os-all-services/link-check.json \
  --stage2 ... --stage2-elf ... --boot0 ... --allocation ... --backup ... --card-image ... --card ... --output BUNDLE
apps/os/card.py files TARGET --firmware-for ELF --radio-profile radio-profile.bin \
  --file input/config=config.bin --file input/models=models.region --file input/vectors=vectors.region \
  --file input/hfp-peer=hfp.bin --file input/lan-peer=lan-peer.bin
```

## How long a run is

The standard soak uses `seconds` set to 2,000. That length splits into a 1,000-second warmup to reach thermal steady state and a 1,000-second steady evaluation window.

**Thermal steady state.** In the six-core matrix-multiply soak at top operating points (queue entry `1797210438139215892-8153d0fa`, 608 s, 125 ms thermal rows), temperatures rose from 38.5 °C to a 65.2 °C peak by 390 s, while 30-second means climbed from 61.1 °C at 180 s to 64.0 °C at 600 s. Three 60-second means centered at 90, 330, and 570 s fit a single exponential time constant of 181 to 205 s across the five sensors (GPU 181 s, CPU-L 187 s, CPU-B 196 s, DDR 196 s, NPU 205 s). Using the slowest 205 s constant and the 25.7 °C rise, a sensor is within 0.5 °C of steady state at 810 s, within 0.2 °C at 1,000 s ($25.7 \times e^{-1000/205}$), and within 0.1 °C at 1,140 s. Slower ambient or enclosure time constants remain unmeasured.

**Event volume.** In the 1,000-second steady window, the slowest board-paced class is the 10-second storage write, yielding 100 writes. By the rule of three ($3/n$ at 95% confidence), 100 error-free writes bound the per-write failure rate below 3%. Finding a 1-in-10,000 defect requires targeted stress tests rather than an 83-hour soak. Projected counts in the 1,000-second window (from the 20-second run `1797234388447005838-2f22289e` and default configuration) are listed below.

| Class | Rate | Count in 1,000 s window |
| --- | --- | --- |
| GPU jobs | 3,443/s | 3.4 million |
| DMA copies | 1,147/s | 1.1 million |
| NPU jobs | 265/s | 265,000 |
| HFP mSBC frames | 133/s | 133,000 |
| Wi-Fi datagrams (`wifi_period_us` 10,000) | 100/s | 100,000 |
| Captures, thermal samples, USB serial identity reads | 1/s | 1,000 each |
| HFP voice activations (6 s segments) | 1 per 6 to 7 s | about 150 |
| Storage rolling writes and result writes | 1 per 10 s | 100 each |

Set `--run-seconds` to 2,000 plus boot time and the 8-second close window. HFP setup (up to 120 s) finishes in the warmup half. Network-paced events such as WPA group-key rekeys and DHCP lease renewals are verified in host checks or on networks configured with short timers.

**Leak detection.** Starting every 10 s, the application calls `ss_pool_usage` ([sunstone_app.h](../../include/sunstone_app.h)) to record memory-ledger bytes and metadata (`apps/os/large.c`), kernel heap bytes (`apps/os/shared-heap.c`), C heap bytes (newlib `mallinfo`), task count, deadline owner slots (`runtime/deadline.c`, retained for each task's lifetime), and open files (`apps/os/storage.c`). When the 64-entry snapshot array fills, it keeps every second entry and doubles the sampling period, retaining 32 to 64 evenly spaced snapshots for any run duration (51 snapshots, 40 s apart, for 2,000 s). `host.py` flags a pool as climbing when every snapshot in the last third of the steady window exceeds every snapshot in the first third. For pure noise with $k = 8$ samples per third, the false-positive probability is $1 / \binom{16}{8} = 1 / 12{,}870$. A single step increase inside the steady window also triggers this check and needs manual inspection. Fixed-capacity driver rings (USB, Bluetooth, NPU, GPU) cannot grow, so leaks there surface as `BUSY` returns or worker failures.

**Counter wraparound.** FreeRTOS ticks (`TickType_t`) and OS microsecond timestamps are 64-bit. The remaining 32-bit counters wrap well past a 2,000-second run.

| 32-bit counter | Location | Time to wrap at rates above |
| --- | --- | --- |
| GPU queue timeline serial | `drivers/gpu/pvr_compute_queue.c` (`timeline_serial`) | 14.4 days |
| Application GPU job sequence | `main.c` (`struct gpu` `sequence`) | 14.4 days |
| GPU latency histogram bin | `result.h` (`histogram`) | about 24 days |
| DMA latency histogram bin | `result.h` (`histogram`) | about 43 days |
| lwIP and TinyUSB millisecond clocks | `network/net_lwip.c` (`sys_now`), `drivers/usb/a733_usb.c` (`tusb_time_millis_api`) | 49.7 days |
| NPU job count | `result.h` (`npu_totals.jobs`) | 187 days |

`pvr_compute_queue.c` refuses submissions with `GPU_QUEUE_REFUSED` when its 32-bit timeline serial is exhausted instead of wrapping. lwIP and TinyUSB use modular difference comparisons that tolerate wraparound.

## What the host runs during the run

- **HFP peer.** Run `tools/bluetooth_hfp_peer.py --input hfp.bin --msbc TONE --voice --activations 0 --segment-seconds 6` while holding `~/.cache/sunstoneos/locks/bluetooth-peer.lock`.
- **LAN echo peer.** Run `apps/all-services/host.py serve-peer lan-peer.bin --seconds S --out peer.json` while holding an exclusive lock on `~/.cache/sunstoneos/locks/lan-peer.lock` so concurrent card boots do not cross-pair. The peer echoes only datagrams matching the run token and omits IP addresses from `peer.json`.
- **USB mass storage.** Attach a USB flash drive to the host port. The application reads sectors and never writes to it.

## Reading the result

Run `apps/all-services/host.py decode FILE` to print JSON. The `pools` object reports snapshots and leak verdicts across the steady window, and any climbing pool fails the run. The OS exposes the result over USB0 after exit and writes `/all-services.bin` on writable media. To retrieve a saved file from a card without running workloads, boot a configuration created with `--read-back` and no other inputs.

## What is missing

- SunstoneOS provides an application TCP API (`include/sunstone_tcp.h`), whereas no public UDP socket API exists yet. The Wi-Fi worker therefore runs at EL1 inside the radio client task.
- The GPU queue stops accepting jobs after its 32-bit timeline serial exhausts (14.4 days at 3,443 jobs/s).
- Concurrent NPU execution alongside Wi-Fi station traffic and I2S capture remains unmeasured on hardware ([one OS image](../../docs/designs/one-os-image.md#shared-hardware)).
