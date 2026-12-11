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
Each compile uses `apps/gpu-program/compile.py compile --session --queue-program`.
Use these capture directory names.

| Directory | Mesa compiler | Predication |
| --- | --- | --- |
| `control` | Pristine | `--no-predicated-cf` |
| `tiled-pristine` | Pristine | `--no-predicated-cf` |
| `tiled-overlay` | PCO compute and prefetch patches | `--no-predicated-cf` |
| `tiled-predicated` | PCO compute and prefetch patches | Default |
| `tiled-indexed` | Complete workload overlay | Default |

Configure `SUNSTONE_A733_OS=ON`, `SUNSTONE_A733_OS_GPU=ON`,
`SUNSTONE_APPLICATION=gpu-linear-replay` and
`SUNSTONE_GPU_LINEAR_REPLAY_PROGRAMS` set to the common directory of the five
captures. Build `sunstone-a733-os-gpu-linear-replay`. Build its returning
session with `--device gpu --clock-grant --run-us 90000000
--return-reserve-us 5000000 --result-bytes 2016` and use `host.py` as the
decoder. Pass the base model, `replay/overlay-with-edge.bin` and
`replay/cases.bin` as its three inputs, in order.

With a decoded board result, estimate the potential saving from running GPU
channels alongside the remaining CPU channels in each measured job shape.

```sh
python3 -B apps/gpu-linear-replay/placement.py "$entry/run/result.json" tiled_indexed
```

The estimate scales the recorded CPU linear time by MAC count and assumes
independent CPU and GPU progress. It omits layout and readout overhead.
