# Run vision and control together

Replay alternates a 1080p webcam view of a desk with the SDK dog photograph.
[reference.py](reference.py) uses FFmpeg to encode the photograph as a
1080p JPEG and decode its reference planes. For the desk it uses the
archived JPEG and VE0 planes. The native compiler rebuilds ShuffleNetV2 from
the pinned graph's filter banks. Its emulator must produce different outputs
for the two processed images. The [original replay](../../docs/designs/concurrent-accel.md#vision-and-control)
provides independent expected values (`ff00` and `00ff`).

Use Python with NumPy and a C compiler. The script builds and reuses
`npucc` unless you supply `--compiler PATH`. Use `--published` for the
original graph and its Docker simulator. For CAM1, add `--model-only`
to skip image processing and simulation.

Set `B` to a build directory under `~/.cache/sunstoneos/build` and `R` to a
new directory on tmpfs.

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
and the four replay inputs below. Allow `--run-seconds 120`. All modes
link the USB camera service, so the [runner](../../docs/board-runner.md)
requires `--approved-by coordinator` after USB review. Only USB webcam mode
starts the USB host.

```sh
--input models="$R/pack/models.region" --input jpeg="$R/0.jpg" --input jpeg2="$R/1.jpg" --input refs="$R/refs"
```

The decoder reports correctness errors separately from missed deadlines.
Replay drops a slot if the next release arrives before the NPU commits
the job. The worker reclaims queued drops without reading their outputs.
Jobs already committed can finish late. Inspect `deadlines_met`, GPU
progress and the stage times of the oldest frame.
If retirement prevents publication, use the OS failure record. Replay covers
neither live capture nor actuator timing. Alternating outputs expose a
stale result from the previous frame. The [model](../../docs/npu-complete-nn.md)
has no documented class labels, so a match cannot establish classification
accuracy.

## Measure the control output

This optional bench mode uses a series resistor between header pin 36
(PD2 output) and pin 32 (PD1 input) to limit current if both pins drive
during reset. Leave both pins free of other devices. Fit and remove the
link with power disconnected. Remove it before changing images. Create the marker with
`printf '36-32\n' > "$R/loopback"` and add `--input loopback="$R/loopback"`.
Without the marker the control task leaves the header alone.

After each command store the task toggles pin 36. The return interrupt on
pin 32 timestamps the edge. The decoder reports the longest delay from
scheduled release through interrupt entry in `control.loopback`, including
output service and interrupt latency. A missing return stops the loop.
A late edge counts against the 1 ms deadline. The strobe marks command
completion and carries no actuator value.

## Use a USB webcam

Connect a webcam that supports 1920 × 1080 MJPEG at 30 fps on TYPEC24.
Keep the four inputs for the two checked warmup frames. Create the marker
with `printf 'uvc\n' > "$R/camera"` and add `--input camera="$R/camera"`.
A malformed marker or an unavailable camera fails the run. The first frame
primes capture. Frames assembled before the shared start time are discarded.

For live frames, inspect `processed_fps`, `sequence_gaps` and `no_slot_drops`.
Age runs from USB host assembly to inference completion. For the slowest
frame, `assembly_to_receipt` ends when the worker acquires the frame.
`copy_release_decode` includes the JPEG copy, USB release and decoding.
A minute passes the timing check only with at least 1,800 on-time results,
no late results, gaps or reported assembly drops, and on-time control.
The drop count covers frames without an assembly slot from stream startup.
USB cannot report losses at the sensor. `last_output` gives the last two
model bytes without a reference.

## Use CAM1

Use an OV5647 module on CAM1. For 1920 × 1080 with a 24 MHz sensor input
clock, run `printf 'f24\n' > "$R/camera"` and supply only these inputs.

```sh
--input models="$R/pack/models.region" --input camera="$R/camera"
```

For a 25 MHz module, use `fhd` for 1920 × 1080 or `csi` for 640 × 480.
All three settings use automatic exposure and analogue gain. For fixed
VGA settings at 25 MHz, use `fix` for 500 lines at 2× gain. The decoder
reports the requested clock profile, resolution and exposure mode. The
first two frames warm up inference. They do not establish that exposure
has settled.

The CPU reads a centered 896 × 896 crop at 1080p or 448 × 448 at VGA.
The [planar RGB helper](../../include/sunstone_csi_camera.h) averages
each color in a 4 × 4 or 2 × 2 Bayer block directly into the 224 × 224
tensor. It applies no color correction.

The application processes frames as they arrive. The same 30 fps target
applies. Age starts when the CSI interrupt handler observes DMA completion
and ends when inference returns. It excludes exposure. For the slowest
frame, `dma_done_irq_to_receipt` includes queue time and service handoff.
`receipt_to_infer_start` includes packing the tensor and releasing the frame.
`dma_drops` counts overwritten and truncated frames through shutdown.
`sequence_gaps` counts missing starts between processed frames. Live model
outputs have no reference.
