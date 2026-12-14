# all-services

An application that uses every service of the OS image at the same time in one session, for as long as the session runs.
It records what each service did in 10-second rows and in totals, and publishes them as one 27,984-byte result.
Its purpose is the resident proof: one card-booted session that uses every service together for at least 10 minutes.

Status: the image builds and links, and the host check passes (`checks/all-services.py`). It has not run on a board.
The image's admission refuses two of the combinations that the full session needs (see "What is missing").

## Workers

Each worker runs only when the session grants its service. A worker whose service is not granted is recorded as
`not granted`. A granted worker whose configuration gives it no input (the NPU graph, the HFP peer or the LAN peer) is
recorded as `no input`. A failing worker stops alone and records a detail code, and the other workers continue. Every
worker except storage and Wi-Fi is a state machine that the main task polls; the main task runs on core 6, an A76.

| Worker | What it does | What it records |
|---|---|---|
| NPU | Runs shufflenet jobs back to back and compares each output with the reference (copied from compose-measure). | Jobs, mismatches, a latency histogram with 0.27 % bins, and the largest latency per row. |
| HFP | Runs the Bluetooth hands-free gateway for the host peer's repeated voice activations (copied from compose-measure). | Frames, lost frames, markers, activations, segments, tone checks, and the largest frame gap per row. |
| GPU | Runs vector-add jobs through the GPU queue one after another (the program from `apps/queue-add`) and checks every output element. | Jobs, failures, mismatches, PARKED and BUSY submits, and kick-to-done latency. |
| DMA | Makes 4 KiB RAM-to-RAM copies through the DMA0 copy service one after another and verifies each copy. | Copies, bytes, mismatches, and the latency of each copy. |
| Capture | Takes I2S captures of the session's frame count one after another (`grant->capture_frames` at `capture_hz`). | Captures, frames, non-zero samples, failures, and each capture's time against the duration of its frames. Each capture starts and stops the stream (`apps/os/audio.c` `capture_step`), so the buffer cannot overrun and no overrun count exists. |
| Storage | Writes a 28,160-byte rolling file every row, reads it back and compares it. It also writes the result file `/all-services.bin` every row and at the end. It runs as a task on an A55 core, because each file call waits for the card. | Writes, mismatches, failures, write and read times, and the mount state. |
| Wi-Fi | Sends one 1,472-byte UDP datagram to the LAN peer every `wifi_period_us` and checks each echo's token and pattern. It runs on the radio's client task at EL1 (`station.c`), because the OS has no socket call for applications yet. | Bytes sent and received, errors, bad echoes, and round-trip time. |
| USB host | Uses each granted USB host class through its own call. Storage reads sectors 0 to 63 in turn, and a later read of a sector must match its first read. Input counts keyboard and mouse events. Serial reads the device identity once a second. Camera acquires and releases frames. | Sectors read, failures, re-read mismatches, input events and drops, serial attachments, and camera frames and bytes. |

The result also records the CPU clock the session granted (`ss_clock_info`), the thermal policy sampled every second, and
the longest gap between two passes of the main task. The device word in the result shows whether the session granted the
USB0 host channel (the `usb-device` bit); the application needs nothing from that channel.

The run ends at the configured window (`seconds`), at the OS's stop, or at the session's finish less the 8 s that the
application declares as its progress window. Those 8 s are the HFP close (6 s) plus the final result write (2 s).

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

The application uses no heap. Its static data is 90,076 bytes of its 2 MiB `.app_bss` region.

## Inputs, in order

1. The card's write bounds, when the session grants `card-write`. They must be the coordinator-approved bounds for the
   card in the board (`tools/storage_bounds.py`).
2. The 32-byte configuration, from `host.py config OUT --inputs npu,hfp,lan --seconds 0 --segment-ms 6000
   --capture-hz 16000 --wifi-period-us 10000`. `--seconds 0` runs until the OS stops the application.
3. The NPU graph pack (`models.region`) and its input vectors (`vectors.region`), when `--inputs` names `npu`. Make
   them as for compose-measure with `tools/npu-app-image.py` and `apps/cpu-npu-concurrency/vectors.py --region`.
4. The HFP peer's 20-byte record, when `--inputs` names `hfp`. `tools/bluetooth_hfp_peer.py --input FILE` writes it.
5. The LAN peer's 16-byte record, when `--inputs` names `lan`. `host.py prepare-peer OUT` writes it from the address in
   the environment variable `SUNSTONE_LAN_PEER`, with mode 0600. The address stays out of the repository and of any record.

## The session

The session for every service together is:

```
tools/session.py build BUILD/sunstone-a733-os-all-services.elf --out SESSION --npu npu.json \
  --input bounds.bin --input config.bin --input models.region --input vectors.region --input hfp.bin --input lan-peer.bin \
  --device gpu --device bluetooth --device radio --device usb-device --device card-write \
  --device audio-i2s --capture-samples 16000 --device usb-storage \
  --device-profile radio-scan --run-us 0 --result-bytes 27984 --decoder apps/all-services/host.py
```

- `--run-us 0` makes the session unbounded, which needs `usb-device`.
- `--capture-samples 16000` is one second at 16 kHz, so each capture lasts about one second.
- The command has no `--clock-grant`, because admission refuses a CPU clock grant beside audio or the radio in the
  resident lifetime (`apps/os/grants.c:73` and `apps/os/grants.c:75`).

`session.py` refuses this command today (see "What is missing"). The largest session that builds and that the image
admits as resident (`tools/session.py check SESSION --image ELF --admit --lifetime resident`) leaves out `radio` and
`audio-i2s`, and the input order stays the same:

```
  --device gpu --device bluetooth --device usb-device --device card-write --device usb-storage
```

The card slot follows compose-measure's recipe. The radio stage limit is 3 for the Bluetooth controller alone and 8 for
the Wi-Fi station serving traffic:

```
apps/os/card.py cold-session SESSION/template/session.bin --image ELF \
  --link-check BUILD/os-image/sunstone-a733-os-all-services/link-check.json --sid W0 W1 W2 W3 \
  --output CARD/cold.bin --radio-stage-limit 3 --radio-asset CARD/radio.bin
tools/boot-slots.py plan --allocation ALLOC --card-image CARD_IMAGE --image CARD/runtime.bin@0x41000000 \
  --entry 0x41000000 --os-session CARD/cold.bin --asset CARD/radio.bin@0x43000000 --asset CARD/bounds.bin@0x44000000 \
  --asset CARD/inputs.bin@0x44200000 --area CARD/area.bin@0x80000000 --output PLAN
```

`CARD/runtime.bin` and `CARD/area.bin` come from `card.flat_runtime` and `card.flat_area` (`apps/os/card.py`).
`CARD/bounds.bin` is the first input. `CARD/inputs.bin` holds the other inputs at their session addresses from
0x44200000, as compose-measure's preparation script places them.

## What the host runs during the session

- The HFP peer: `tools/bluetooth_hfp_peer.py --input hfp.bin --msbc TONE --voice --activations 0 --segment-seconds 6`.
  It must hold the lock `~/.cache/sunstoneos/locks/bluetooth-peer.lock` for its whole run.
- The LAN echo peer: `host.py serve-peer lan-peer.bin --seconds S --out peer.json`. It echoes only datagrams that carry
  the run's token, and it records counts without any address.
  It must hold an exclusive lock on `~/.cache/sunstoneos/locks/lan-peer.lock` for its whole run: a card boot's peer
  pairs with the first board request in a time window, so two peers at once can pair with each other's board.
- A USB mass-storage device on the USB host port, when the session grants `usb-storage`. The application reads it and
  never writes it.

## Reading the result

`host.py decode FILE` prints the result as JSON. The result reaches the host through the USB0 host channel when the
session ends. A card session also leaves the result in `/all-services.bin` on the card. A later session whose
configuration has `--read-back` and no other input returns that file and runs nothing.

## What is missing

- The image's admission refuses the NPU beside the Wi-Fi station in every lifetime (`apps/os/grants.c:69`).
  `tools/session.py:493` refuses the same combination earlier.
- `tools/session.py` writes no RAM-copy (DMA) record (`tools/session.py:38`). Without that record the image constructs
  no copy service, and the DMA worker records `not granted`.
- The OS has no socket call for applications (network-stack.md, stage 4). For that reason the Wi-Fi worker runs at EL1
  inside the radio's client task.
- A card-booted session with the Wi-Fi station needs the station's credentials. The way they reach a card-booted session
  is not established here.
