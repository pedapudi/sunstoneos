# all-services

An application that uses every service of the OS image at the same time, for as long as its configuration says or
until the OS stops. It records what each service did in 10-second rows and in totals, and publishes them as one
27,984-byte result. Its purpose is the resident proof: one card-booted OS that uses every service together for at
least 10 minutes.

Status: the image builds and links, and the host check passes (`checks/all-services.py`). It has not run on a board.

## Workers

The application uses a service by calling it, so every worker runs that has what it needs. A worker whose service does
not open (no such hardware on this board, or its bring-up failed) is recorded as `not available`, and so is the USB
host worker when no device attached in the whole run. A worker whose configuration gives it no input (the NPU graph, the HFP peer, the LAN peer
or the capture frame count) is recorded as `no input`. A failing worker stops alone and records a detail code, and the
other workers continue. Every worker except storage and Wi-Fi is a state machine that the main task polls; the main
task runs on core 6, an A76.

| Worker | What it does | What it records |
|---|---|---|
| NPU | Runs shufflenet jobs back to back and compares each output with the reference (copied from compose-measure). | Jobs, mismatches, a latency histogram with 0.27 % bins, and the largest latency per row. |
| HFP | Runs the Bluetooth hands-free gateway for the host peer's repeated voice activations (copied from compose-measure). | Frames, lost frames, markers, activations, segments, tone checks, and the largest frame gap per row. |
| GPU | Runs vector-add jobs through the GPU queue one after another (the program from `apps/queue-add`) and checks every output element. | Jobs, failures, mismatches, PARKED and BUSY submits, and kick-to-done latency. |
| DMA | Makes 4 KiB RAM-to-RAM copies through the DMA0 copy service one after another and verifies each copy. | Copies, bytes, mismatches, and the latency of each copy. |
| Capture | Takes I2S captures of the configured frame count at `capture_hz` one after another; `ss_capture_open` sizes the buffer for that count. | Captures, frames, non-zero samples, failures, and each capture's time against the duration of its frames. Each capture starts and stops the stream (`apps/os/audio.c` `capture_step`), so the buffer cannot overrun and no overrun count exists. |
| Storage | Writes a 28,160-byte rolling file every row, reads it back and compares it. It also writes the result file `/all-services.bin` every row and at the end. It runs as a task on an A55 core, because each file call waits for the card. | Writes, mismatches, failures, write and read times, and the mount state. |
| Wi-Fi | Sends one 1,472-byte UDP datagram to the LAN peer every `wifi_period_us` and checks each echo's token and pattern. It runs on the radio's client task at EL1 (`station.c`), because the OS has no socket call for applications yet. | Bytes sent and received, errors, bad echoes, and round-trip time. |
| USB host | Uses each USB host class through its own call. Storage reads sectors 0 to 63 in turn, and a later read of a sector must match its first read. Input counts keyboard and mouse events. Serial reads the device identity once a second. Camera acquires and releases frames. A class with no device attached answers "no device" and is asked again. A host that failed answers "host failed" (`SS_USB_HOST_FAILED`), and the worker fails with detail 6, `USB host failed`. | Sectors read, failures, re-read mismatches, input events and drops, serial attachments, and camera frames and bytes. |

The result also records the CPU clocks (`ss_clock_info`), the thermal policy sampled every second, and the longest gap
between two passes of the main task. The application needs nothing from the USB0 host channel.

The run ends at the configured window (`seconds`): the application closes HFP (6 s) and writes its result (2 s), and
declares those 8 s as its progress window. The OS's stop (`reboot`, `reboot usb` or `halt`) parks the application where
it is and closes its services for it ([application guide](../../docs/application-guide.md)), so a run that the OS
stops, as with `seconds` 0, writes no final result.

## Building

```
cfg.sh SRC BUILD -DPython3_EXECUTABLE=$HOME/.cache/sunstoneos/venv/bin/python3 -DSUNSTONE_EXTERNAL_APPLICATIONS= \
  -DSUNSTONE_A733_OS=ON -DSUNSTONE_IRQ_FP_UNSAVED=ON -DSUNSTONE_APPLICATION=all-services \
  -DSUNSTONE_COMPOSE_ARTIFACTS=$HOME/.cache/sunstoneos/build/npu-board/session-artifacts.json
cmake --build BUILD --target sunstone-a733-os-all-services -j8
checks/all-services.py --image BUILD/sunstone-a733-os-all-services.elf
```

`SUNSTONE_COMPOSE_ARTIFACTS` names the NPU reference vectors, as for compose-measure. The image wraps
`board_radio_client_poll` so that the Wi-Fi worker runs on the radio's client task.

Stack sizes come from `tools/task-stack-depth.py` on the linked image:

- The storage task's deepest call path is 12,656 bytes, and every task stack also reserves 848 bytes. The stack is
  therefore 13,504 bytes; `checks/all-services.py --image` checks it again on each build.
- The main task's frame is 1,104 bytes, and its deepest proven call (`ss_clock_info`) is 8,000 bytes. With the 848-byte
  reservation that totals 9,952 bytes. The GPU queue's calls have no proof yet, because the tool stops at an indirect call
  in `os_usb_memory_alias`. The main task therefore keeps compose-measure's 16 KiB.

## Inputs

The inputs are files under `/input/` on the volume:

| File | Contents | Made by |
|---|---|---|
| `config` | The 32-byte configuration | `host.py config OUT --inputs npu,hfp,lan --seconds 0 --segment-ms 6000 --capture-hz 16000 --capture-frames 16000 --wifi-period-us 10000`. `--seconds 0` runs until the OS stops the application; `--capture-frames 0` runs no capture. |
| `models`, `vectors` | The NPU graph pack and its input vectors, when `--inputs` names `npu` | As for compose-measure, with `tools/npu-app-image.py` and `apps/cpu-npu-concurrency/vectors.py --region` |
| `hfp-peer` | The HFP peer's 20-byte record, when `--inputs` names `hfp` | `tools/bluetooth_hfp_peer.py --input FILE` |
| `lan-peer` | The LAN peer's 16-byte record, when `--inputs` names `lan` | `host.py prepare-peer OUT`, from the address in the environment variable `SUNSTONE_LAN_PEER`, with mode 0600. The address stays out of the repository and of any record. |

## Running

On the bench, each input is an `--input NAME=FILE` of the runner, which places it at `/input/NAME`
([board runner](../../docs/board-runner.md#the-bench-volume)). The Wi-Fi worker needs a network, which `--wifi NAME`
delivers as `/sunstone/wifi/network`. The application links the USB host class calls, so the run needs
`--approved-by coordinator`:

```
tools/board.py submit BUILD/sunstone-a733-os-all-services.elf --kind cpu-return --port 3-3 \
  --input config=config.bin --input models=models.region --input vectors=vectors.region \
  --input hfp-peer=hfp.bin --input lan-peer=lan-peer.bin --wifi NAME --run-seconds S \
  --decode-application --approved-by coordinator --hypothesis TEXT --reference PATH#ANCHOR
```

From a card, the slot holds the image and the card's FAT32 partition holds the files
([boot slots](../../docs/boot-slots.md#the-cards-files)):

```
tools/card-boot.py --image ELF --link-check BUILD/os-image/sunstone-a733-os-all-services/link-check.json \
  --stage2 ... --stage2-elf ... --boot0 ... --allocation ... --backup ... --card-image ... --card ... --output BUNDLE
apps/os/card.py files TARGET --firmware-for ELF --radio-profile radio-profile.bin \
  --file input/config=config.bin --file input/models=models.region --file input/vectors=vectors.region \
  --file input/hfp-peer=hfp.bin --file input/lan-peer=lan-peer.bin
```

`tools/sunstone.py card init` writes the card's Wi-Fi network files.

## What the host runs during the run

- The HFP peer: `tools/bluetooth_hfp_peer.py --input hfp.bin --msbc TONE --voice --activations 0 --segment-seconds 6`.
  It must hold the lock `~/.cache/sunstoneos/locks/bluetooth-peer.lock` for its whole run.
- The LAN echo peer: `host.py serve-peer lan-peer.bin --seconds S --out peer.json`. It echoes only datagrams that carry
  the run's token, and it records counts without any address.
  It must hold an exclusive lock on `~/.cache/sunstoneos/locks/lan-peer.lock` for its whole run: a card boot's peer
  pairs with the first board request in a time window, so two peers at once can pair with each other's board.
- A USB mass-storage device on the USB host port, for the USB storage class. The application reads it and never
  writes it.

## Reading the result

`host.py decode FILE` prints the result as JSON. The OS keeps the result readable over the USB0 host channel after the
application finishes. On a writable volume the application also leaves it in `/all-services.bin`. A later run whose
configuration has `--read-back` and no other input returns that file and runs nothing.

## What is missing

- The OS has no socket call for applications (network-stack.md, stage 4). For that reason the Wi-Fi worker runs at EL1
  inside the radio's client task.
- The NPU beside the Wi-Fi station and beside I2S capture has not been measured
  ([one OS image](../../docs/designs/one-os-image.md#shared-hardware)).
