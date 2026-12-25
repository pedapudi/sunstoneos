# Recorded-audio transcription through native USB

**Historical pre-split image.** This document records the standalone `a733-mimus-usb` image, wire protocol, host launcher (`tools/usb-mimus.py`), and October 2026 physical 32-recording parity evidence from before application-kit separation. Those standalone targets and host scripts no longer live in the SunstoneOS repository. Current recognition builds run Mimus as an [external application](mimus.md) on the unified [OS image](os-image.md), where eight-worker CPU and NPU configurations meet the 0.05× warm performance target ([application acceptance](status/mimus.md)).

The standalone `a733-mimus-usb` image combined FreeRTOS, the A733 USB0 device driver ([usb.md](usb.md)), and the Mimus engine without Linux. The host uploaded model and Waveform Audio File Format (WAV) files into fixed RAM slots, started recognition, polled status, and retrieved formatted transcripts while keeping both models resident in RAM across clips. [Paced utterance replay](mimus-replay.md) extended the same command set with command `0x16` and passed FreeRTOS emulator parity while leaving USB-command replay untested on hardware.

## Task ownership and recovery

The standalone runtime ran three active tasks plus one idle replay task.

- **Recognition task (priority 3).** Owns the committed model and WAV buffers during inference and runs the recognizer.
- **USB task (priority 4).** Serves TinyUSB requests and transfers one recognition request at a time through a static queue.
- **Paced capture task (priority 4).** Blocks between `0x16` replay requests.
- **Recovery task (priority 5).** Renews the EL3 secure timer and enforces liveness deadlines.

Atomic state publication returned asset ownership to USB only after recognition finished and destroyed all temporary heap objects. While recognition owned the buffers, USB rejected asset writes, commits, and new start commands.

The first start loaded the models from committed RAM slots, verified per-tensor cyclic redundancy checks (CRCs), and retained both the model and recognizer across subsequent starts. Accepting command `0x11` for slot 0 or slot 1 marked the retained engine stale before any `0x12` write could modify model bytes, forcing the next start to destroy the old objects and reload. A failed request also marked the retained engine stale. Each recording reset the 16 MiB recognition arena and ran an independent formatting sequence with a final flush.

A start that loaded the model logged `LOAD load_us=<time> verify_crc=1`. Whole-recording outputs added `TIMING total_us=<time> compute_us=<time>`, where `total_us` covered WAV parsing through final formatting without model load and `compute_us` covered recognition compute alone, plus `yields` in the `MEMORY` line.

Four independent bounds governed recovery.

- **Secure EL3 timer (2 seconds).** Returns to boot ROM if renewal stops.
- **Recognition deadline (180 seconds).** Enforced by the recovery task across loading, inference, and result formatting.
- **USB progress watchdog (5 seconds).** Verifies that the USB task completes an iteration every 5 seconds so a wedged USB task cannot live forever while the recovery task renews EL3. This check was implemented in code without physical fault injection.
- **Host lease (30 seconds, boot mode 4).** Returns to ROM after 30 seconds without a dispatched host request. Valid status polling kept a session alive, and the explicit recovery command disconnected and returned to ROM immediately.

## RAM and input integrity

| Address | Capacity | Purpose |
| --- | --- | --- |
| `0x41000000` | Application layout | Monitor, kernel, tasks, and 4 MiB allocator heap |
| `0x42000000` | 20 KiB | Retained result, log, and USB event trace |
| `0x43000000` | 8 MiB | Base model, asset 0 |
| `0x43800000` | 8 MiB | Punctuation overlay, asset 1 |
| `0x44000000` | 2 MiB | WAV recording, asset 2 |
| `0x46000000` | 16 MiB | Recognition arena |

Uploading into these separate slots overwrote any one-shot combined bundle previously staged at `0x43000000`. Each upload declared its exact byte length and CRC-32. Write chunks had to arrive sequentially at the next expected offset within the declared length, and commit required every byte plus a matching CRC-32. Recognition required all three slots to be committed. Beginning an upload (`0x11`) invalidated only the targeted slot so successive recordings replaced slot 2 while keeping both models in RAM.

Before connecting over USB, the host checked prepared model hashes against `inputs.json` and matched each model and WAV combination against its saved host reference using the same logical bundle hash as `prepare-mimus.py`.

## Application commands

Requests and responses used the [USB0 message header](usb.md#application-protocol). Every numeric field was little-endian `uint32`, only one request could be in flight at a time, and every application reply began with a 4-byte status word.

| Status | Meaning |
| --- | --- |
| 0 | Success |
| 1 | Invalid length, slot, or bounds |
| 2 | Recognition owns the assets |
| 3 | Unexpected chunk or result offset |
| 4 | CRC mismatch |
| 5 | Incomplete assets or unavailable result |

The payload descriptions below omit that leading status word.

| Command | Value | Request body | Successful response body |
| --- | --- | --- | --- |
| Application status | `0x10` | Empty | State, generation, result length, committed-slot bit mask |
| Begin asset | `0x11` | Slot, byte length, CRC-32 | Empty |
| Write asset | `0x12` | Slot, offset, up to 2,040 data bytes | Empty |
| Commit asset | `0x13` | Slot | Empty |
| Start recognition | `0x14` | Empty | Empty |
| Read result | `0x15` | Log offset | Up to 2,044 log bytes |
| Start paced replay | `0x16` | Empty | Empty |

State codes were `0` (idle), `1` (busy), `2` (completed), and `3` (failed). Each accepted start incremented the generation counter and cleared the retained log, so the host read results before starting the next upload. Input-parsing and model-load errors produced readable failed results, while internal assertions returned to ROM through the recovery monitor.

## Build and run

These archived commands show how the pre-split `a733-mimus-usb` target was built and launched against the [C++ runtime prerequisites](runtime.md), pinned Mimus worktree, and pinned TinyUSB source.

```sh
set -e
cache="$HOME/.cache/sunstoneos"
cmake --build "$cache/build/qemu-virt" --target a733-mimus-usb -j 16
/usr/lib/llvm-21/bin/llvm-objcopy -O binary \
  "$cache/build/qemu-virt/a733-mimus-usb.elf" \
  "$cache/build/qemu-virt/a733-mimus-usb.bin"
"$cache/venv/bin/python" tools/usb-mimus.py \
  --fel "$cache/build/sunxi-a733/sunxi-fel" \
  --inputs "$cache/inputs/mimus-bench" \
  --reference "$cache/evidence/mimus-host.json"
```

Repeating `--wav PATH --reference HOST_JSON` processed multiple clips in one boot, checking feature and log-probability CRCs, frame counts, text, punctuation, capitalization, and formatted output through the [parity checker](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/checks/mimus-parity.py).

For a preserved DDR lifetime, the launcher accepted the cold DDR record (`D`), current returning platform survey (`S`), and intervening returning runs (`R`).

```sh
SUNSTONE_USB_PORT=3-3 "$cache/venv/bin/python" tools/usb-mimus.py \
  --fel "$cache/build/sunxi-a733/sunxi-fel" \
  --inputs "$cache/inputs/mimus-bench" \
  --reference "$cache/evidence/mimus-host.json" \
  --ddr-evidence "$D/session.json" \
  --platform-survey "$S/session.json" \
  --warm-return "$R/session.json"
```

`validate_platform_admission` bound those records to the locked port, USB node identity, launcher gates, and reviewed FEL binary before any FEL transfer, and copied the image, FEL binary, references, and admission files into the evidence directory before connecting so later edits could not alter the admitted run. Because `mode=mimus-usb` records were excluded from `--warm-return` continuity chains, Mimus always ran last in a multi-launch sequence. Any transport or protocol error stopped communication immediately and quarantined the USB instance without automatic retry. `--finish recover` issued the explicit recovery command after the last clip, while `--finish lease` let the 30-second host lease expire and verified the recorded lease-expiry return.

## Validation scope

The pre-split host fixture `checks/mimus-service.cc` ran the asset service against queue stubs and fixed RAM mappings, testing length/offset rejection, CRC failure, ownership locking during recognition, two generations, success and error logs, and staleness marking on model-slot replacement versus WAV replacement. `checks/mimus-warm.py` exercised warm model reuse and reload triggers on the bench bundle.

Host-measured request latency ran from start request (after WAV upload) through result retrieval, including model load when cold, recognition compute, status polling, and USB result readback while excluding WAV upload, audio capture, and host reference comparison.

## Host admission evidence

The pre-split check `checks/mimus-usb-session.py` modeled FEL and native USB transports around the real launcher and admission helpers. Its 2026-10-28 archive (`~/.cache/sunstoneos/evidence/sol-mimus-session-1028`) recorded ten cases (legacy and warm admission, wrong port, missing continuity, changed FEL binary, legacy marker refusal, FEL loss, native loss, launch interruption, and returned failure) plus a `frozen-source` case proving the launcher consumed its copied artifacts after originals were replaced. On two modeled recordings, both baseline and updated launchers executed 7,199 native exchanges, 7 FEL requests, 2 model uploads, and 1 launch with byte-identical upload and transcription helpers (`baseline.json` and `final-metrics.json`).

## Physical integration evidence

On 2026-10-16, one boot of the single-core 494 MHz NEON USB image transcribed 32 distinct development recordings (the bench clip, one integration clip, and 30 duration quantiles from 598 `replay_devother` clips, excluding held-out `test-clean` and `test-other` sets). Every clip matched its host reference on feature CRC, log-probability CRC, frames, words, punctuation, capitals, and formatted text.

- **Audio and compute range.** Total audio was 260.504 s (clips ranging from 2.675 s to 29.84 s), with single-core 494 MHz compute times from 5.497 s to 84.048 s. The bench clip took 19.588 s of compute and 20.259 s end-to-end from start request to result readback.
- **Memory peaks.** Inference arena peak reached 4,152,832 bytes inside its 16 MiB slot, and the C allocator reservation peak stayed at 106,880 bytes across all 32 clips (including free blocks and metadata).
- **Transport and negative tests.** The boot completed 13,690 framed native exchanges without transport errors, verified negative responses for incomplete start, bad offset, bad upload CRC, and busy-state writes or starts, polled status during recognition, uploaded both models once, and replaced only slot 2 per clip.
- **Lease recovery.** Closing the host interface after the 32nd clip returned the board to ROM with automatic access after 31.733 s (including re-enumeration), reporting stage 5, status 1, and `USB host lease expired`. A prior two-clip run verified the explicit recovery command.
- **Image identity.** Raw binary 421,344 bytes, SHA-256 `a9608fb8e46583f6e61703453161a9fb38e5d2f5d331b90c2b7764cef33593f8`, Executable and Linkable Format (ELF) SHA-256 `cf5d2c7822db97ffaae0922d0ca6eb8b292762362330dc885ec33c4655110043` (417,520 B text/read-only data, 3,808 B initialized data, and 4,521,600 B reserved RAM including the 4 MiB heap).

Raw archives live under `~/.cache/sunstoneos/evidence/` (`mimus-usb-parity32-20261016/`, `mimus-usb-20261016/`, `mimus-host-native-qualification/`) with input manifests in `~/.cache/sunstoneos/inputs/mimus-native-qualification*.json`. A subsequent review moved one-shot input verification inside the application deadline while leaving the USB image byte-identical (`review-artifacts.json`). That 2026-10-16 image loaded the model on every start, so warm reuse, `LOAD`/`TIMING` records, and rate-limited yielding were checked only in host and emulator fixtures for that standalone image.
