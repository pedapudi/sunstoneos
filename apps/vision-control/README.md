# Run vision and control together

Use the two saved 1080p captures named in [reference.py](reference.py) and
the [pinned NPU simulator](../../docs/npu.md). Set `B` to a build directory
under `~/.cache/sunstoneos/build` and `R` to a new directory on tmpfs.

```sh
A=apps/vision-control
python3 -B "$A/reference.py" "$R"
python3 -B tools/npu-external-pack.py --artifacts "$R/artifacts.json" --models "$A/models.json" --output "$R/pack"
python3 -B tools/configure.py "$PWD" "$B" -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=vision-control \
  "-DSUNSTONE_APPLICATION_vision-control_ROOT=$PWD/$A"
cmake --build "$B" --target sunstone-a733-os
```

Use the [board queue](../../docs/board-runner.md) with the returning ELF,
`--kind npu --decoder apps/vision-control/host.py --reference docs/designs/concurrent-accel.md#vision-and-control`
and four inputs.

```sh
--input models="$R/pack/models.region" --input jpeg="$R/0.jpg" --input jpeg2="$R/1.jpg" --input refs="$R/refs"
```

The decoder reports correctness errors separately from missed deadlines.
Inspect `deadlines_met`, GPU progress and the stage times of the oldest frame.
If retirement prevents publication, use the OS failure record. Replay covers
neither live capture nor actuator timing. Both images yield the same two
output bytes, so this workload cannot measure classification accuracy.
