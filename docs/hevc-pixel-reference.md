# Compare captured HEVC pictures with a CPU decoder

[`tools/hevc-pixel-reference.py`](../tools/hevc-pixel-reference.py) is an
offline host comparator for two decoded 640 × 480 High Efficiency Video Coding
(HEVC) Main-profile 8-bit pictures (one Instantaneous Decoder Refresh (IDR)
picture and one predicted P picture). Each picture uses packed `NV12` layout
with 307,200 luma (`Y`) bytes followed by 153,600 interleaved chroma (`U`, `V`)
bytes, totaling 460,800 bytes per file. (The current OS `hevc-decode` check in
`apps/vdec-check/return-check.c` decodes four 2048 × 1080 pictures verified by
`apps/vdec-check/return-host.py`.)

Run the offline comparator after capture using the frozen bitstream clip and
the two saved `NV12` files.

```sh
~/.cache/sunstoneos/venv/bin/python3 -B tools/hevc-pixel-reference.py \
  --clip /path/to/frozen/input.h265 \
  --picture0 /path/to/capture/picture-0.nv12 \
  --picture1 /path/to/capture/picture-1.nv12 \
  --output ~/.cache/sunstoneos/build/video-1031/pixel-comparison
```

Substitute the paths from the target capture, and pass a new directory to
`--output`. The tool reads local files only and opens no board or network
connection. It copies the compared bytes into the output directory alongside
the CPU reference output, exact commands, tool versions, SHA-256 hashes and
logs.

The comparator requires one Main-profile 8-bit 640 × 480 HEVC stream. It runs
FFmpeg's software HEVC decoder on one host CPU thread with hardware
acceleration disabled (`-hwaccel none`) and passthrough frame timing
(`-fps_mode passthrough`) so FFmpeg neither duplicates nor drops frames. The
clip must decode to exactly two pictures, or the tool fails.

A passing run requires every `Y`, `U` and `V` byte in both pictures to match.
`result.json` records `pixels_equal`, per-picture hashes and per-plane error
counts. Any pixel mismatch, truncated copy, invalid stream or tool error exits
nonzero while retaining the first differing byte offset and maximum absolute
error in the report.

Before citing pixel equality as board evidence, verify that the report's clip
and copy hashes match the authenticated capture record, and keep the run log,
image hash and source revision together. `result.json` always sets
`physical_qualified` to `false` because offline pixel equality cannot prove
native execution, interrupt delivery, Direct Memory Access (DMA) confinement,
cache visibility, transaction drain or fault recovery.

## Check the comparator with altered CPU output

```sh
~/.cache/sunstoneos/venv/bin/python3 -B checks/hevc-pixel-reference-host.py \
  --clip ~/.cache/sunstoneos/evidence/hevc-decode-20261020/two-pictures.hevc \
  --output ~/.cache/sunstoneos/build/video-1031/pixel-comparator-check
```

This host test runs against CPU-decoded copies to verify exact matches,
single-byte `Y`/`U`/`V` corruptions in each picture, swapped pictures, size
errors, extra decoded pictures, wrong resolution, failed `ffprobe` inspection
and CLI failure reports. It validates the comparator script itself and supplies
no board evidence.

## FFmpeg executes only on the host

[The source record](hevc-pixel-reference-sources.json) documents the host
FFmpeg and `ffprobe` binaries, source package and license. No FFmpeg library
or binary is linked into any SunstoneOS board image. Every comparison records
the executable hashes and version strings used. Pass `--ffmpeg` and
`--ffprobe` to select an alternate host build and retain its source and
license metadata with the evidence.
