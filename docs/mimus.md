# Mimus as an external SunstoneOS application

Mimus is an automatic speech recognizer that runs natively on SunstoneOS without Linux. Following the [OS layering boundary](layering-audit.md), the [Mimus port](https://github.com/pedapudi/mimus/tree/port/sunstoneos) owns the application code, recognition engine, text formatter, and preparation tools under `sunstoneos/`. SunstoneOS supplies the [application kit](designs/app-abi.md) (`include/sunstone_app.h`) and device services.

Pass `-DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=mimus` to build `sunstone-a733-os.elf` against the pinned Mimus checkout. Leave `SUNSTONE_APPLICATION` empty to build an OS-only image. See [build commands](os-image.md#build-an-os-image) for full configure and build steps. Mimus also provides a standalone `sunstoneos/CMakeLists.txt` entry point that accepts `SUNSTONEOS_DIR`.

## Engine and model

[The optional source record](../apps/mimus/source.json) selects a published revision of `port/sunstoneos`. The keyboard reader wakes on Bluetooth events or local commands. The keyboard and headset share a two-minute pairing window. Selecting headphones by name replaces the saved device only after Hands-Free audio connects.

Inside that checkout, `sunstoneos/apps/mimus/source.json` pins the engine separately. At configure time, CMake verifies that `firmware/` and `host/` match the pinned engine tree with no uncommitted changes. The native application also links cJSON 1.7.19 through `MIMUS_CJSON_DIR`.

Mimus runs the P4 all-int8 reference speech model and its punctuation overlay. Its preparation tool updates the Orange Pi target metadata and hash references while keeping the model weights byte-identical. At runtime, the application reads `/input/base.mimus` and `/input/overlay.mimus` through the OS file service and verifies tensor cyclic redundancy checks (CRCs) on load.

## Runtime

The application chooses between batch file transcription and live headset operation based on whether a recording file is present on the volume.

- **File-backed recognition.** When a 16 kHz mono Waveform Audio File Format (WAV) file exists at `/input/recording.wav`, `sunstoneos/apps/mimus-board/recognition-ss.cc` runs local recognition, closes any open accelerator context, parks its worker tasks, and publishes the transcript through `ss_finish`. Load, recognition, and accelerator ownership errors report through `ss_fail_value`. An optional corpus build (`SUNSTONE_MIMUS_CORPUS`) accepts a multi-clip batch and keeps the loaded engine warm across clips.
- **Interactive headset mode.** Without `/input/recording.wav`, the application captures audio over Bluetooth Classic Hands-Free Profile (HFP), segments utterances locally, and types formatted text as a Bluetooth Low Energy (LE) keyboard. It exposes speech and keyboard state through OS observability and serves a status and control web page. An optional remote inference host can stream partial text during speech. On host failure, the application falls back to local recognition and holds conflicting text for review when it cannot reconcile with text already typed. See `sunstoneos/apps/mimus-board/README.md` in the pinned Mimus checkout for runtime controls and pairing steps.

### Execution backends

Central processing unit (CPU) recognition is the default backend. Two build options select an accelerator, and each image supports at most one accelerator.

- **NPU (`SUNSTONE_MIMUS_NPU`).** Loads the compiled neural processing unit (NPU) graph and layer packs through the OS file service and opens an NPU queue owned by the encoder task on `ss_npu_core()`. Subsampling and all 16 conformer encoder layers run on the NPU, while the audio front end and decoder stay on the CPU.
- **GPU (`SUNSTONE_MIMUS_GPU`).** Builds an exact-sum linear hook on the graphics processing unit (GPU) compute queue and takes `-DSUNSTONE_MIMUS_GPU_MODEL_DIR` for build-time tensor placement. Before accepting any GPU output, the CPU recomputes every sum to verify exact integer parity.

### Companion application measurements

The [pinned build](status/mimus.md) reproduced the CPU, NPU and checked GPU results of the revisions below. For corpus comparisons, read NPU lines by field name. The idle report is separate from frame, job and saturation counts. The [cooperative GPU experiment](https://github.com/pedapudi/mimus/tree/port/sunstoneos-gpu-cooperative) uses a separate shader interface and remains on its own branch.

- **Warm 32-clip corpus (`84f1301cf` and `451983b09`).** Build with `SUNSTONE_MIMUS_CORPUS` and eight workers, and pack all 32 recordings using the `MIMUSC01` header layout described below. Select CPU or NPU once per batch. Compare every clip's recording ID, frame count, feature CRC, and transcript, and match log-probability CRCs against the corresponding backend reference. Sum `TIMING total_us` across clips and report model preparation separately. Revision `451983b09` adds this warm summary to `sunstoneos/tools/corpus-qualification.py`.
- **Attention query reuse (`c6337f812`).** Keeps each 64-row attention query block resident in its NPU graph slot across key tiles. Compare all 32 log-probability CRCs, saturation counts, and formatted outputs against the prior NPU batch, and score CPU transcript parity separately.
- **GPU verification timing (`10d8d48df` and `9f2c6df58`).** On the 512-frame GPU input, `10d8d48df` adds timing for CPU verification, queue wait, and kick-to-completion intervals. Revision `9f2c6df58` vectorizes CPU verification with Arm NEON instructions while keeping the `scalar_us` field name for the full verifier. Because device execution overlaps CPU waits, those stage intervals do not sum to total recognition time.

## Checks

The external Mimus gate declares recognition and NPU host checks in `sunstoneos/gate.json`. Pass `--application CHECKOUT` to the SunstoneOS integration gate to include them. In Mimus, `check-ss.py`, `check-keyboard.py`, `check-web.py`, and `check-remote.py` test the modeled device paths on the host.

The CPU stage check reads `inputs/mimus-bench` and `inputs/mimus-stages`
under the cache root. Keep the four WAVs and matching simulator tensors
together. See `docs/design/npu-recognition.md` in the application checkout
for the clip lengths and reference engine. No old build or board run directory
is needed to run the check.

## Physical evidence and remaining work

[Application acceptance](status/mimus.md) records the board results and timing boundaries. On port 3-1, earlier builds with eight CPU workers and with NPU assistance transcribed the 512-frame recording. The NPU run requires `npu_graphs.region` and `npu_layers.region` alongside `base.mimus`, `overlay.mimus`, and `recording.wav`. Compare `TIMING total_us` and both transcripts, require `verify_crc=1`, and match the log-probability CRC to the selected backend. For this 145-graph pack, also require 772 NPU jobs and 90,112 subsampling values because the transcript alone cannot prove that the NPU executed.

### Reproducing the two-length stress and 1,024-frame board checks

- **Alternating 90- and 512-frame stress check.** Configure with `SUNSTONE_MIMUS_CORPUS`, `SUNSTONE_MIMUS_RACE_STRESS`, and `SUNSTONE_MIMUS_WORKERS=8`, using the same model and NPU graph packs. Pack `/input/recording.wav` with a little-endian `<8sIII` header (`MIMUSR01`, clip count `2`, duration `30000000` microseconds, jitter seed `1101`), followed by each clip's `<II` pair of encoder frame count and WAV byte length and the complete WAV bytes. Use the 90-frame clip from `1793516356151336408-cac6790a` followed by the 512-frame clip from `1797917407238779442-fcf738b1`. Verify both transcripts and formatted outputs, and require `RACE` parity with worker mask `ff`. The single-result decoder reports accelerator counters for the last clip only.
- **Warm 1,024-frame check.** Pack `/input/recording.wav` with a little-endian `<8sI` header (`MIMUSC01`, count `2`) followed by the same `<II` plus WAV record layout. Use the 90-frame clip for warmup. For the second record, concatenate the 512-frame pulse-code modulation (PCM) payload twice inside one WAV header with the updated byte length (654,720 samples), which reproduces the pinned `s1024` features. Require feature CRC `80c3655f` and NPU log-probability CRC `a6749170` from `mimus-cpu-stages.py`. The frozen decoder adds the host transcript for this clip to the two standard references. Verify punctuation marks and capitalization separately. See [board record](evidence/mimus.jsonl) `1797922275709117299-090b2107`.

Physical Bluetooth headset pairing and capture, BLE keyboard delivery, and network-to-local fallback still require board qualification.
