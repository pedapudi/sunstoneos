# Mimus as an external SunstoneOS application

Mimus's `main` branch owns the native application under `sunstoneos/`. Its
recognition engine and formatter come from the same repository's firmware
components. SunstoneOS provides the [application kit](designs/app-abi.md)
and device services.

Set `MIMUS_DIR` to the pinned checkout and select
`SUNSTONE_APPLICATION=mimus` to register it with `add_sunstone_application()`
and build `sunstone-a733-os.elf`. Leave both empty for an OS-only build.
[Build commands](os-image.md#build-an-os-image) cover application selection.
Mimus also provides a `sunstoneos/CMakeLists.txt` entry accepting
`SUNSTONEOS_DIR`.

## Engine and model

[The optional source record](../apps/mimus/source.json) pins application
revision `4999f1032`. Its `sunstoneos/apps/mimus/source.json` pins engine
revision `1f06a285f`. The engine configuration verifies that `firmware/`
and `host/` match the engine input trees and have no uncommitted changes.
The native application links cJSON 1.7.19 through `MIMUS_CJSON_DIR`.

The application retains the P4 all-int8 reference model and punctuation
overlay. The preparation tool adjusts Orange Pi target metadata and its
hash references while preserving the model bodies. The application reads
`/input/base.mimus` and `/input/overlay.mimus` through the file service and
checks tensor CRCs on load.

## Runtime

With a 16 kHz mono WAV at `/input/recording.wav`,
`sunstoneos/apps/mimus-board/recognition-ss.cc` runs local recognition,
closes any accelerator context, stops its workers and publishes the
transcript through `ss_finish`. The application reports load, recognition and
accelerator ownership failures through `ss_fail_value`. An optional corpus
build accepts a batch and keeps the engine warm across its clips.

Without a recording, the application uses Bluetooth Classic Hands-Free
Profile (HFP) input,
segments it locally and delivers text as a Bluetooth LE keyboard. It exposes
speech and keyboard state through OS observability and serves a web page for
control and status. An optional network inference host can stream text back
during speech. The application falls back to local recognition on a host
failure and holds conflicting text for review when it cannot reconcile it
with text already typed. See the pinned Mimus
`sunstoneos/apps/mimus-board/README.md` for controls and access to transcripts
and pairing.

CPU recognition is the default. `SUNSTONE_MIMUS_NPU` loads the graph and
layer packs through the file service and opens an NPU queue owned by the
encoder task. `SUNSTONE_MIMUS_GPU` builds an exact-sum hook using the GPU
compute queue and takes a model directory for tensor placement. Select at
most one accelerator per build. The GPU path checks every device sum with a
scalar CPU sum before accepting the output.

### Companion application measurements

The [warm corpus and GPU comparison](status/mimus.md) use separate Mimus
revisions based on the pinned application. At `84f1301cf`, enable
`SUNSTONE_MIMUS_CORPUS` and eight workers. Pack 32 recordings using
`MIMUSC01` and the record layout below. Select CPU or NPU once per batch.
Compare each recording ID, frame count, feature checksum and transcript.
Use the matching backend for log-probability checks. Sum `TIMING total_us`
and count model preparation separately. Mimus `451983b09` adds the warm
timing summary to `sunstoneos/tools/corpus-qualification.py`.

At `c6337f812`, the NPU encoder reuses each 64-row attention query
until the next query tile. Compare all 32 log-probability checksums,
saturation counts and formatted outputs with the previous NPU batch.
Score CPU transcript parity separately.

On the 512-frame GPU input, `10d8d48df` reports CPU verification, queue
wait and kick-to-completion intervals. Revision `9f2c6df58` vectorizes the
verification. The existing `scalar_us` field measures the full verifier in
both builds. Device work overlaps the CPU wait, so the intervals do not add
up to recognition time.

## Checks

The external gate declares recognition and NPU checks in
`sunstoneos/gate.json`. The OS integration gate includes them when the
external checkout is supplied with `--application`. The application checks
`check-ss.py`, `check-keyboard.py`, `check-web.py` and `check-remote.py` cover
modeled device paths.

## Physical evidence and remaining work

[Application acceptance](status/mimus.md) records the board results and their
timing boundaries. With the pinned sources, eight CPU workers and the
NPU-assisted path both transcribe the 512-frame recording on 3-1. The NPU
run needs `npu_graphs.region` and `npu_layers.region` alongside the same
models and WAV. Compare `TIMING total_us` and the two transcripts, require
`verify_crc=1`, and check the log-probability CRC for the selected backend.
For this graph pack also check 772 jobs and 90,112 subsampling values.
The transcript alone cannot establish whether the NPU ran.

To reproduce the two-length stress check, also enable
`SUNSTONE_MIMUS_CORPUS` and `SUNSTONE_MIMUS_RACE_STRESS` with
`SUNSTONE_MIMUS_WORKERS=8`. Use the same model and graph packs.
For `recording.wav`, pack a little-endian `<8sIII` header
(`MIMUSR01`, 2, 30000000, 1101). Append each `<II` pair of encoder
frames and WAV byte length followed by the complete WAV. Use the 90-frame
input from `1793516356151336408-cac6790a` then the 512-frame input from
`1797917407238779442-fcf738b1`. Check both transcripts and formatted text,
then require `RACE` parity and worker mask `ff`. The single-result decoder
reports only the last clip's accelerator totals.

For the 1,024-frame check, use `<8sI` with `MIMUSC01` and count 2,
then the same record layout. Warm up with the 90-frame clip. For the
second record, duplicate the 512-frame PCM inside one WAV header with
the updated length. The 654,720 samples reproduce the pinned `s1024`
features. Check feature CRC `80c3655f` and the NPU log-probability CRC
`a6749170` from the application's `mimus-cpu-stages.py`. The frozen
decoder extends the two standard references with the host transcript
for this clip. Verify its marks and capitals separately.
[Board record](evidence/mimus.jsonl) `1797922275709117299-090b2107`.

Headset pairing and capture, keyboard delivery and network fallback still
require board qualification.
