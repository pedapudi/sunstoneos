# Compare exact GPU linear-layer programs

`gpu-linear-replay` submits the 148 recorded matrix-multiplication grids from a
reference Mimus speech-recognition run over the raw SunstoneOS GPU compute
queue and compares multiple compiled shader variants on identical weights and
inputs. For every job, the CPU verifies every integer output sum and every lane
completion tag before submitting the next job. See
[gpu-linear-replay.md](../../docs/designs/gpu-linear-replay.md) for the exact
integer bounds, timing definitions, and port 3-1 board measurements.

## Prepare inputs and compile shader variants

Start with the recorded model weight files from Mimus revision `8f80cd030` and
the `GPUTIME` trace captured in board record `1793563721079634350-e908cac3`,
then generate the binary case list and the overlay model file with appended
full-range boundary probe weights.

```sh
python3 -B "$mimus/sunstoneos/apps/os/placement.py" \
  --models "$base" "$overlay" --cores a76 --workers 8 \
  --placement retuned --subsampling-rows 640 --queue-replay "$out/grids.json"
python3 -B apps/gpu-linear-replay/prepare.py "$out/grids.json" "$overlay" "$out/replay" \
  --trace "$trace"
```

Compile the baseline control from `sunstoneos/shaders/pvr_mimus_linear.cl` in
that Mimus checkout using profile 3 and pristine Mesa `86c7176d`. Compile
`checks/pvr-compute-linear-tiled.cl` using profile 4. Pass
`tools/gpu-program-compile.py compile --session --queue-program` for every
variant and place each `program.h` under its capture directory name below.

| Directory | Mesa compiler | Predication flag |
| --- | --- | --- |
| `control` | Pristine | `--no-predicated-cf` |
| `tiled-pristine` | Pristine | `--no-predicated-cf` |
| `tiled-overlay` | PowerVR Compiler (PCO) compute and prefetch patches | `--no-predicated-cf` |
| `tiled-predicated` | PCO compute and prefetch patches | Default |
| `tiled-indexed` | Complete SDK workload overlay | Default |

## Build and run

Configure with `SUNSTONE_A733_OS=ON`, `SUNSTONE_APPLICATION=gpu-linear-replay`,
and `SUNSTONE_GPU_LINEAR_REPLAY_PROGRAMS` pointing to the parent directory of
the five variant captures, then build `sunstone-a733-os-gpu-linear-replay`.
Pass the three input files to the board runner as
`--input base-model=$base --input $out/replay/overlay-with-edge.bin --input $out/replay/cases.bin`
(read by the application at `/input/base-model`, `/input/overlay-with-edge.bin`,
and `/input/cases.bin`) and decode the result with `apps/gpu-linear-replay/host.py`.

The default five-program result (`GLR1`) is 2,016 bytes, consisting of a
16-byte header followed by a 40-byte row for each of five programs across ten
shapes (`MAX_SHAPES = 10`, covering the nine distinct recorded grid shapes plus
one full-range boundary verification job). Allow up to 90 seconds on the board.

## Compare the expanded operand layout

To run the three-program operand-layout comparison
([gpu-operand-layout.md](../../docs/designs/gpu-operand-layout.md)), compile
[pvr-compute-linear-unpacked.cl](../../checks/pvr-compute-linear-unpacked.cl)
twice under profile 4. Build `unpacked-moves` with the complete SDK workload
overlay, and build `unpacked-forwarded` with the experimental
[indexed coefficient patch](../../sdk/mesa/experiments/pco-indexed-smadd.patch)
added on top ([SDK patch series](../../sdk/mesa/README.md)). Both expanded
captures must share identical SPIR-V hashes. Keep the `tiled-indexed` capture
as the packed baseline.

Configure with `SUNSTONE_GPU_LINEAR_REPLAY_LAYOUT=ON` and point
`SUNSTONE_GPU_LINEAR_REPLAY_PROGRAMS` at the directory containing
`tiled-indexed`, `unpacked-moves`, and `unpacked-forwarded`. Using the same
three input files and `host.py` decoder, this build produces a 1,216-byte
`GLR2` result and completes within 65 seconds. Each cohort checks all 148
recorded grids plus one full-range boundary job. The decoder excludes the
boundary job from timing totals while keeping it in the retirement receipt job
count.

## Estimate a CPU and GPU channel split

Given a decoded board `result.json`, estimate the maximum time saving from
running GPU channels concurrently alongside remaining CPU channels across each
measured matrix shape.

```sh
python3 -B apps/gpu-linear-replay/placement.py "$entry/run/result.json" tiled_indexed
```

This analytical script scales recorded CPU linear time by multiply-accumulate
(MAC) count assuming independent CPU and GPU progress and omits operand layout
and read-out costs.
