# Paced utterance replay

Paced utterance replay feeds a 16 kHz mono Waveform Audio File Format (WAV) recording on the sample clock into Mimus's speech segmenter while recognizing completed utterances concurrently. The AArch64 FreeRTOS emulator passes segmentation and recognition parity with the host reference, and six physical paced-replay sessions passed on port 3-1 through the OS application ([application acceptance](status/mimus.md)). Physical USB-command replay (`0x16`) and live microphone or Bluetooth headset capture remain untested.

Because Mimus performs full-utterance feature normalization and self-attention, its energy-based speech segmenter defines the boundaries of each utterance without modifying the recognition model. Segmenting a recording can yield different words and punctuation from transcribing the entire clip as one utterance, so parity always compares identical segmented boundaries between host and target.

## Capture and recognition run independently

Two tasks decouple audio arrival from inference so slow recognition cannot drift the sample clock.

- **Replay capture task (priority 4).** Releases one 20 ms analysis frame (320 samples at 16 kHz) at deadlines derived from absolute sample indices so scheduler jitter never shifts later deadlines. The task tracks maximum frame lateness, processes at most one frame per wake, and yields for at least one tick between frames when catching up.
- **Speech segmenter.** Uses its pinned defaults for noise-floor adaptation, pre-roll, silence detection, trailing audio, and maximum-length splits. A final partial frame is zero-padded for energy analysis only, while recognition receives original samples up to the recording's exact end.
- **Utterance queue and recognition task (priority 3).** A four-entry single-producer, single-consumer (SPSC) queue passes sample offsets into the immutable WAV buffer, which stays owned until both tasks finish. Queue overflow fails the session immediately without overwriting an unread utterance because this recorded fixture does not model a circular microphone ring.

Capture acknowledges completion before replay state or the WAV buffer can be released, and a recognition failure cancels capture and waits for that acknowledgement. A capacity check prevents a partial segment record from being written into the bounded diagnostic log. In the standalone USB image, the 180-second recognition deadline and USB host lease also apply.

The text formatter carries punctuation context across utterances, uses speech sample indices to measure inter-utterance pauses, runs the boundary head when applicable, and flushes the final held punctuation mark after the last utterance. Output stays in the response log and emits no keyboard events.

## Protocol and measurements

In the pre-split [standalone USB protocol](mimus-usb.md), command `0x16` with an empty body starts paced replay of committed assets using the same ownership, generation, polling, and result-read rules as whole-recording command `0x14`.

Each `SEGMENT` record reports its sample interval, speech interval, publication time, completion time, and completion latency measured from speech end. Timestamps use replay start as zero, after model loading completes. A request that loads the model logs `LOAD load_us=<time> verify_crc=1` before the first segment, while a warm request reuses the retained model and omits `LOAD` ([task ownership and recovery](mimus-usb.md#task-ownership-and-recovery)).

Each utterance prints `RESULT`, `TEXT`, and `FORMATTED`, adding `MARKS` and `CAPS` only when the punctuation head ran (matching whole-recording output and the host CLI). Without punctuation scores, the formatter applies its rules to plain words. Any utterance whose punctuation scores mismatch word alignment fails before formatting or publishing. `FLUSH` carries the held punctuation released after the final utterance.

The closing `REPLAY` record reports processed samples, published and consumed utterances, maximum frame lateness, elapsed time, and a terminal state code (`0` running, `1` complete, `2` queue overflow, `3` cancelled, `4` invalid input or backwards clock). A failed session may include earlier completed utterances and must never be treated as a complete transcript.

## Prepare a reference and run

The standalone source files and tools below (`apps/mimus/replay.cc`, `apps/mimus/paced.cc`, `tools/mimus-replay-reference.cc`, `tools/prepare-replay.py`, `tools/usb-mimus.py`) were moved into the external Mimus repository or retired when Mimus became an [external application](mimus.md). These commands preserve the exact pre-split reference and standalone USB workflow.

The host reference links the same segmentation and replay code against Mimus's portable host libraries, advances a logical sample clock without sleeping, and drains every utterance immediately. It supplies deterministic arithmetic and formatting expectations and does not test target timing, heap use, or overload.

```sh
set -e
cache="$HOME/.cache/sunstoneos"
mimus="$HOME/git/mimus-worktrees/sunstoneos"
clang++ -std=c++23 -O2 -Wall -Wextra -Werror -ffp-contract=off \
  -Iinclude -Iplatform/a733 \
  -I"$mimus/firmware/components/asr/include" \
  -I"$mimus/firmware/components/pipeline/include" \
  tools/mimus-replay-reference.cc apps/mimus/replay.cc apps/mimus/paced.cc \
  "$cache/build/mimus-host/asr/libmimus_asr.a" \
  "$cache/build/mimus-host/pipeline/libmimus_pipeline.a" \
  -o "$cache/build/mimus-replay-reference"
python3 tools/prepare-replay.py --inputs "$cache/inputs/mimus-bench" \
  --wav /path/to/recording.wav --runner "$cache/build/mimus-replay-reference" \
  --output "$cache/evidence/replay-reference.json"
```

In the pre-split [standalone USB workflow](mimus-usb.md#build-and-run), running with `--paced` required a paced reference (rejecting whole-recording references) and compared every segment's boundaries, feature and log-probability cyclic redundancy checks (CRCs), frame count, words, punctuation marks, capitalization, formatted fragment, final flush, and completion counts while excluding timing fields from deterministic parity.

```sh
"$cache/venv/bin/python" tools/usb-mimus.py \
  --fel "$cache/build/sunxi-a733/sunxi-fel" \
  --inputs "$cache/inputs/mimus-bench" --paced \
  --wav /path/to/recording.wav --reference "$cache/evidence/replay-reference.json"
```

## Validation evidence

- **Host unit and service checks.** Focused source tests verified sample-deadline enforcement, known speech boundaries, partial final frames, late capture recovery, queue overflow, cancellation, and backwards-clock rejection. The service fixture verified request dispatch and asset ownership for both whole-recording (`0x14`) and paced (`0x16`) commands.
- **QEMU emulator parity (2026-10-16).** The pre-split `a733-mimus-replay-model` target ran both capture and recognition tasks under secure AArch64 QEMU on a 347,957-sample fixture (the bench recording repeated twice with intervening silence and a partial final frame). All four utterances matched the host reference while capture published an utterance concurrently with recognition of the preceding one. Mutating the final segment CRC caused parity rejection, and the checker continued to accept whole-recording records. Raw evidence lives under `~/.cache/sunstoneos/evidence/mimus-paced-20261016/` (`model.json` and `parity.json`).
- **Optional punctuation check (2026-10-24).** [mimus-paced-optional.py](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/checks/mimus-paced-optional.py) exercised the pinned engine's loader and formatter across eight modeled cases covering absent and conflicting scores, scored and unscored words, empty text, short and long pauses, final flush, malformed alignment, and parity-checker rejection of altered score records (`~/.cache/sunstoneos/evidence/mimus-paced-optional-20261024/after/result.json`). Unscored segments skip the score-copy loop and score records without allocation or extra synchronization.
- **Physical board paced replay.** Six fresh OS sessions on port 3-1 passed paced replay of the 3.59 s clip with exact segmented output and normal return, measuring 92.585–92.719 ms of compute (`mimus-acceptance-summary` in [status/mimus.md](status/mimus.md)).

Paced replay does not qualify Inter-IC Sound (I2S) microphones, Bluetooth audio, direct memory access (DMA), circular microphone buffering, or live capture timing. Those requirements remain tracked in the [hardware inventory](hardware.md).
