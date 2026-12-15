# all-services

An application that uses every service of the OS image at the same time, for as long as its configuration says or
until the OS stops. It records what each service did in 10-second rows and in totals, and publishes them as one
31,064-byte result. Its purpose is the resident proof: one card-booted OS that uses every service together for long
enough to catch what only a long run catches, which is 2,000 s of window ([How long a run is](#how-long-a-run-is)).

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
| HFP | Runs the Bluetooth hands-free gateway for the host peer's repeated voice activations (copied from compose-measure). | Frames, lost frames (a slot that arrived empty or damaged), markers (the OS dropped frames because the application's queue was full), activations, segments, tone checks, and the largest frame gap per row. |
| GPU | Runs vector-add jobs through the GPU queue one after another (the program from `apps/queue-add`) and checks every output element. | Jobs, failures, mismatches, PARKED and BUSY submits, and kick-to-done latency. |
| DMA | Makes 4 KiB RAM-to-RAM copies through the DMA0 copy service one after another and verifies each copy. | Copies, bytes, mismatches, and the latency of each copy. |
| Capture | Takes I2S captures of the configured frame count at `capture_hz` one after another; `ss_capture_open` sizes the buffer for that count. | Captures, frames, non-zero samples, failures, and each capture's time against the duration of its frames. Each capture starts and stops the stream (`apps/os/audio.c` `capture_step`), so the buffer cannot overrun and no overrun count exists. |
| Storage | Writes a 28,160-byte rolling file every row, reads it back and compares it. It also writes the result file `/all-services.bin` every row and at the end. It runs as a task on an A55 core, because each file call waits for the card. | Writes, mismatches, failures, write and read times, and the mount state. |
| Wi-Fi | Sends one 1,472-byte UDP datagram to the LAN peer every `wifi_period_us` and checks each echo's token and pattern. It runs on the radio's client task at EL1 (`station.c`), because the OS has no socket call for applications yet. After a lost link it opens a new socket, which the radio completes once the station has an address again. | Bytes sent and received, errors, bad echoes, round-trip time, and outages (links lost and recovered). |
| SSH | The OS's SSH server (`include/sunstone_ssh.h`): the shell, and SFTP on the card's files, for the whole run. It is an OS service, so it has no state or counts in the result. It listens once the network is up; a board without one runs on without it. |
| USB host | Uses each USB host class through its own call. Storage reads sectors 0 to 63 in turn, and a later read of a sector must match its first read. Input counts keyboard and mouse events. Serial reads the device identity once a second. Camera acquires and releases frames. A class with no device attached answers "no device" and is asked again. A host that failed answers "host failed" (`SS_USB_HOST_FAILED`), and the worker fails with detail 6, `USB host failed`. | Sectors read, failures, re-read mismatches, input events and drops, serial attachments, and camera frames and bytes. |

The result also records the CPU clocks (`ss_clock_info`), the thermal policy sampled every second, the longest gap
between two passes of the main task, and snapshots of the OS's pools for the leak check
([How long a run is](#how-long-a-run-is)). The application needs nothing from the USB0 host channel.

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
| `authorized_keys` | The public keys that may log in over SSH, for a test. Without it the card's own `/sunstone/ssh/authorized_keys` decide | an OpenSSH `.pub` file; `tools/sunstone.py card init` writes the card's own |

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

## How long a run is

A run of `seconds` 2000. A run is long to catch four kinds of fault that a short one misses. The length follows from
the two of them that need board time: the board must reach thermal steady state, and the run must then see enough
events of each kind. The other two kinds, leaks and counter wraps, set no length of their own.

**Thermal steady state.** The six-core GEMM soak at the top operating points (board queue entry
1797210438139215892-8153d0fa, 608 s, 125 ms thermal rows) rose from about 38.5 C. It reached its highest reading of
65.2 C by 390 s, but it was still warming: its 30 s mean rose from 61.1 C at 180 s to 64.0 C at 600 s. Three 60 s means
of each sensor, centred at 90, 330 and 570 s, fit one exponential with a time constant of 181 to 205 s (CPU-L 187 s,
CPU-B 196 s, DDR 196 s, NPU 205 s, GPU 181 s). With the slowest, 205 s, and the soak's 25.7 C rise, a sensor is within
0.5 C of its final value after 810 s and within 0.1 C after 1,140 s. The time constant belongs to the board's heat path,
not to the load, so it carries over to this application, whose own rise is not measured. The soak cannot show a slower
second time constant, such as that of the room or the fixture.

**Events.** The run is judged over its second half, the steady window. At 1,000 s into the run a sensor is within
0.2 C of its final value (25.7 C × e^(-1000/205)). The window must also hold enough events of the slowest class that
the board paces. That class is the storage write, one each 10 s row, so 1,000 s gives 100 writes. A class that
completes n events with no failure bounds its failure rate per event below 3/n at 95 % confidence (the rule of
three); 100 writes give 3 %. A fault rarer than that is better found by driving the class faster in a check than by a
longer run: 1 in 10,000 would need 30,000 writes, which is 83 hours. The window's other classes, at the rates of the
20 s run 1797234388447005838-2f22289e or of the configuration:

| Class | Rate | In the 1,000 s window |
|---|---|---|
| GPU jobs | 3,443/s | 3.4 million |
| DMA copies | 1,147/s | 1.1 million |
| NPU jobs | 265/s | 265,000 |
| HFP mSBC frames | 133/s | 133,000 |
| Wi-Fi datagrams (`wifi_period_us` 10,000) | 100/s | 100,000 |
| Captures, thermal samples, USB serial identity reads | 1/s | 1,000 each |
| HFP voice activations (6 s segments) | 1 per 6 to 7 s | about 150 |
| Storage writes and result writes | 1 per 10 s | 100 each |

So `seconds` is twice 1,000 s: 2,000 s. The runner's `--run-seconds` adds the boot and the application's 8 s close
to it. The HFP connection's setup (up to 120 s) falls in the first half.

Events that the access point or the DHCP server paces, the group-key rekey and the lease renewal, cannot set the
length: their periods are set by the network (rekeys are typically hourly, [latent issues](../../docs/audit/latent-issues.md)),
and the record does not count them. They are tested by host checks, or by a run on a network configured with short
periods.

**Leaks.** Every 10 s row at first, the application records each OS-wide pool's in-use count (`ss_pool_usage`,
[sunstone_app.h](../../include/sunstone_app.h)): the memory ledger's held bytes and its entry storage
(`apps/os/large.c`), the kernel heap's allocated bytes (`apps/os/shared-heap.c`), the C heap's allocated bytes
(newlib `mallinfo`), the task count, the deadline owner slots held (`runtime/deadline.c`, never given back while the
task lives) and the open files (`apps/os/storage.c`). The record holds 64 snapshots; when it is full it keeps every
other one and doubles the period, so a run of any length keeps 32 to 64 evenly spaced snapshots. A 2,000 s run ends
with 51, 40 s apart. `host.py` calls a pool climbing when every snapshot in the last third of the steady window is above
every snapshot in its first third. A pool that only fluctuates does that with odds of 1 in C(2k, k) for k snapshots a
third: 8 in a 2,000 s run, 1 in 12,870. A leak is called for certain once it grows by more than its pool's fluctuation
across the window's middle third, about 330 s of a 2,000 s run; a slower leak needs a longer run, in proportion. A pool
that steps up once inside the window and then holds is also called climbing; that is a finding to look at, not
necessarily a leak. Pools with a fixed number of entries inside drivers (USB rings, Bluetooth event slots, NPU and
GPU job slots) are not snapshotted: they cannot grow, so a leak there exhausts them, and the worker records BUSY
submits or fails.

**Counter wraps.** No 32-bit count wraps within a run of a few days, so the length does not depend on them, and the
check is the arithmetic below rather than a board run. Time is 64-bit: the FreeRTOS tick (`TickType_t`) and the OS's
microsecond counts. The 32-bit counts and their wrap times at the rates above:

| Count | Where | Wraps after |
|---|---|---|
| GPU queue timeline serial | `drivers/gpu/pvr_compute_queue.c` `timeline_serial`, the firmware's 32-bit fence value | 14.4 days |
| This application's GPU job number | `main.c` `struct gpu` `sequence` | 14.4 days |
| A GPU latency histogram bin | `result.h` `histogram` | about 24 days |
| A DMA latency histogram bin | `result.h` `histogram` | about 43 days |
| lwIP and TinyUSB milliseconds | `network/net_lwip.c` `sys_now`, `drivers/usb/a733_usb.c` `tusb_time_millis_api` | 49.7 days |
| NPU jobs | `result.h` `npu_totals.jobs` | 187 days |

The GPU queue does not wrap its serial: it refuses jobs once it is exhausted (`GPU_QUEUE_REFUSED`), so a GPU queue
used at this rate stops after 14.4 days. That is beyond any run here and is listed in
[What is missing](#what-is-missing). lwIP and TinyUSB compare their milliseconds by difference, which survives the wrap.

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

`host.py decode FILE` prints the result as JSON. Its `pools` part holds the snapshots and the leak judgement over
the steady window, and a climbing pool is one of the run's failures. The OS keeps the result readable over the USB0 host channel after the
application finishes. On a writable volume the application also leaves it in `/all-services.bin`. A later run whose
configuration has `--read-back` and no other input returns that file and runs nothing.

## What is missing

- The OS has no socket call for applications (network-stack.md, stage 4). For that reason the Wi-Fi worker runs at EL1
  inside the radio's client task.
- The GPU queue's 32-bit timeline serial ends the GPU worker after 14.4 days at 3,443 jobs a second
  ([How long a run is](#how-long-a-run-is)).
- The NPU beside the Wi-Fi station and beside I2S capture has not been measured
  ([one OS image](../../docs/designs/one-os-image.md#shared-hardware)).
