# Compare exact GPU linear-layer programs

The replay reads two immutable weight files and the binary job list from
`prepare.py`. The queue sees the original grid and projection dimensions.
The CPU checks every result and completion tag before advancing to the
next job. The [design](../../docs/designs/gpu-linear-replay.md) describes
the timing interval, exact integer bound and measured shapes.

Use the recorded-model files for Mimus at revision `8f80cd030` and the
`GPUTIME` output from board entry `1793563721079634350-e908cac3`. Generate
the cases and the overlay input with its appended full-range probe weights.

```sh
python3 -B "$mimus/sunstoneos/apps/os/placement.py" \
  --models "$base" "$overlay" --cores a76 --workers 8 \
  --placement retuned --subsampling-rows 640 --queue-replay "$out/grids.json"
python3 -B apps/gpu-linear-replay/prepare.py "$out/grids.json" "$overlay" "$out/replay" \
  --trace "$trace"
```

Compile the control from that Mimus checkout's
`sunstoneos/shaders/pvr_mimus_linear.cl` with profile 3 and pristine Mesa
`86c7176d`. Compile `checks/pvr-compute-linear-tiled.cl` with profile 4.
Each compile uses `tools/gpu-program-compile.py compile --session --queue-program`.
Use these capture directory names.

| Directory | Mesa compiler | Predication |
| --- | --- | --- |
| `control` | Pristine | `--no-predicated-cf` |
| `tiled-pristine` | Pristine | `--no-predicated-cf` |
| `tiled-overlay` | PCO compute and prefetch patches | `--no-predicated-cf` |
| `tiled-predicated` | PCO compute and prefetch patches | Default |
| `tiled-indexed` | Complete workload overlay | Default |

Configure `SUNSTONE_A733_OS=ON`,
`SUNSTONE_APPLICATION=gpu-linear-replay` and
`SUNSTONE_GPU_LINEAR_REPLAY_PROGRAMS` set to the common directory of the five
captures. Build `sunstone-a733-os-gpu-linear-replay`. Use `host.py` as the
decoder and pass the three input files to the runner as
`--input base-model=$base --input $out/replay/overlay-with-edge.bin
--input $out/replay/cases.bin`; the application reads them as
`/input/base-model`, `/input/overlay-with-edge.bin` and `/input/cases.bin`. The
result is 2,016 bytes: a 16-byte header and a 40-byte row for each of the five
programs and ten shapes (`MAX_SHAPES`, the recorded trace's nine distinct grid
shapes and the boundary job). The run takes up to 90 s.

## Compare the expanded operand layout

Compile [the expanded kernel](../../checks/pvr-compute-linear-unpacked.cl)
twice with profile 4. Use the complete workload overlay for
`unpacked-moves`, then add the [indexed coefficient patch](../../sdk/mesa/experiments/pco-indexed-smadd.patch) for
`unpacked-forwarded`. The pair must have identical SPIR-V hashes.
Keep the prior `tiled-indexed` capture as the packed control.
[SDK patch series](../../sdk/mesa/README.md)

Set `SUNSTONE_GPU_LINEAR_REPLAY_LAYOUT=ON` and point the program directory
at these three captures. Use the same three inputs and decoder; the result is
1,216 bytes and the run takes up to 65 s. Each cohort checks the original
148 grids and one full-range boundary. The decoder excludes the boundary
job from timing and includes it in the receipt count.

## Estimate a CPU and GPU channel split

With a decoded board result, estimate the potential saving from running GPU
channels alongside the remaining CPU channels in each measured job shape.

```sh
python3 -B apps/gpu-linear-replay/placement.py "$entry/run/result.json" tiled_indexed
```

The estimate scales the recorded CPU linear time by MAC count and assumes
independent CPU and GPU progress. It omits layout and readout overhead.
