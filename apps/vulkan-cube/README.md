# Off-screen Vulkan cube

The board and the llvmpipe reference run the same Vulkan draw in `cube.c`.
They alternate between two live framebuffers. Each has a 64 × 64 linear
BGRA8 colour attachment and a D16 depth attachment. Each face has one colour.
The vertex shader
takes a column-major matrix in push constants. The 60 matrices rotate the cube
by 6° per frame about Y and keep a 180°/7 tilt about X. The projected coordinates
use the 1/16-pixel grid that PVR advertises (`pvr_physical_device.c:744` in Mesa
86c7176d). The matrix coefficients and a 1/16-pixel X shift keep projected cube
edges off pixel centres. Both drivers receive the same matrix bytes and SPIR-V
modules.

The board links Mesa through `sunstone-mesa-vulkan`. Its application runs on
core 6, a Cortex-A76. It times the call to `vkCreateGraphicsPipelines` with an
empty pipeline cache. For each frame it records the time from `vkQueueSubmit`
through the successful return of `vkWaitForFences`. These intervals include
host work and observation of the other submission. The board submits a pair
of draws to two graphics queues. The first draw waits at the vertex shader
for the next timeline value. The application checks the first fence before
the second queue submits the draw that signals that value. It then waits for
both fences and reads back the counter. The GPU service runs one job at a
time. The llvmpipe reference uses one queue and omits this dependency.

After both fences signal the application checks all four bytes of each pixel.
The result counts discrepancies within
one pixel of a projected visible face edge and discrepancies everywhere else.
A byte-identical run has zero in both counts across 245,760 pixels. Check the
separate GPU receipt for 60 completed frames.

The board records temperatures from Vulkan initialization through cleanup,
including NPU queue close when present. The report includes the last
sample before the window opens and samples every 125 ms during the window.
Its success flag records whether Vulkan finished all frames without an
error and the worker completed all requested inferences. The runner checks
temperature coverage, pixel values, inference outputs and timing separately.

## Inputs

Run the host producer with a directory outside the source checkout.

```sh
python apps/vulkan-cube/host.py --out "$B/reference"
```

The producer uses the cached SPIR-V tools and Mesa headers. It loads the
system llvmpipe Vulkan driver directly. Use `--mesa` for a different Mesa
source directory and `--icd` for the path to the llvmpipe driver. The producer
prints the device name and each input's SHA-256. It writes five files, which
the application reads under their own names from `/input/` on the volume: pass
each to the runner as `--input PATH`.

1. `cube.vert.spv` contains the vertex shader.
2. `cube.frag.spv` contains the fragment shader.
3. `matrices.bin` contains 60 little-endian matrices of 16 IEEE-754 binary32 values each.
4. `reference.bgra` contains the 60 reference frames in row order without padding.
5. `edge-mask.bin` contains one bit per pixel in frame and row order, least significant bit first. A set bit means the pixel centre is less than one pixel from a visible face edge.

With these five inputs the application returns a 1,732-byte result.
`host.py` decodes it. Version 3 appends the requested queue count and the number of
first fences pending before the producer submit. Version 2 sampled that
fence after an independent second submit. Version 1 used serial draws. Each of the 60 waits has a 200 ms limit, and the first Vulkan call starts the
GPU. The decoder reports the first differing
pixel with its frame number, coordinates and both BGRA values. A Vulkan error
records its result code, the source line in `cube.c` and the number of frames compared.
A completed frame can still be waiting for its comparison. The [board measurement](../../docs/evidence/gpu-vulkan-on-board.jsonl)
records the A76 compilation time, pixel comparisons and GPU receipt.

## Run one NPU inference per draw pair

Build the same application with `-DSUNSTONE_NPU_WAKE_TIMING=ON` to record
NPU interrupt times. For a single input, use the [published ShuffleNetV2 graph](../../docs/designs/npu-full-model.md)
and the artifact map in `$ARTIFACTS`. Verify the graph, input and reference
against the catalogue before packing them in a fresh directory.

```sh
printf '%s\n' '{"npu_models":["shufflenet-v2-published"]}' > "$B/models.json"
python apps/cpu-npu-concurrency/vectors.py --artifacts "$ARTIFACTS" \
  --models "$B/models.json" --name shufflenet-v2-published --output "$B/reference.c"
python tools/npu-external-pack.py --artifacts "$ARTIFACTS" \
  --models "$B/models.json" --output "$B/pack"
```

Add `--input models="$B/pack/models.region" --input vectors="$B/pack/vectors.region"`
to the five cube inputs. The pack contains the reference, so the application
does not link `reference.c`. Supplying only one of the two files fails the run.

For a graph with two inputs, pack two sets of verified inputs and references
separately with `tools/npu-external-pack.py`. Check that the two
`models.region` files match and use one of them. Concatenate the two
`vectors.region` files in draw order. Each record holds the input tensors
back to back, followed by the single output reference. The reference and
the next record each start on a 4 KiB boundary. The worker checks the file
length against the graph’s tensor sizes and rejects identical references
so that reusing the previous output fails the comparison.

A worker on the NPU interrupt core keeps the graph resident. It reuses
the single input or alternates between the two records on successive draw
pairs. Before each submission it sets every output byte to the bitwise
complement of the expected byte, so the comparison catches unwritten bytes.
After submission it signals the main task to start drawing. It waits for
the NPU fence, acquires the output and compares every byte before accepting
another pair. It drains the last job and closes the queue even if Vulkan
returns an error. The main task allows 750 ms for each acknowledgment.
Failure 7 reports the last startup site. Values 10, 11 and 12 identify
service open, queue open and tensor registration. Failure 20 reports
the zero-based draw pair, or the requested pair count for shutdown.

Version 4 uses 2,704 bytes. It adds a job count, 30 sets of timestamps, a
mismatch mask and the worker core. Bit zero marks a mismatch on the first
pair. Record the hashes of both uploaded files with the run because the
result omits the graph identity and tensor sizes. ShuffleNetV2’s two
reference bytes are 0 and 255. Both saturate, so equality gives little
evidence of classification accuracy.

For each pair `npu_overlap_us` measures the intersection of two intervals on
the 24 MHz virtual counter.

- The NPU interval starts when the queue accepts the job and ends at entry
  to the interrupt that wakes the worker.
- The draw interval starts just before the first Vulkan submit and ends
  after the second fence wait returns.

`npu_full_pairs` counts draw intervals inside the corresponding NPU intervals.
These intervals include queue delays and CPU work. They cannot establish
simultaneous execution inside the two devices.

By default the runner requires 60 completed frames with byte-identical pixels. For
versions 3 and 4 it also requires all 30 first fences to be pending before
the corresponding signal submissions. Version 4 must report 30 matching NPU
outputs, an interrupt timestamp for every job and positive overlap for at
least one pair. Partial overlap counts.

## Sustain rendering and alternating inference

To reuse the same graph, queues, pipeline and framebuffers for 360 rotations,
add an eighth input to the two-input graph run.

```sh
printf '360\n' > "$B/rotations"
```

Pass `--input "$B/rotations"`. Only these four bytes select the long run.
A malformed file, a missing graph or a single-input graph fails the run.
Allow for setup, shutdown and 10,800 inferences in the runner deadline.
Each pair retains the same acknowledgment, NPU job and Vulkan fence limits.

The first rotation ends at timeline value 2³² − 1. The next pair waits for
2³², so truncating the wait to 32 bits could release the first draw early.
Every pair checks the pending fence and reads back the signalled value.
The runner requires all 21,600 frames and 10,800 outputs to match, every
first fence to be pending, an interrupt timestamp per job and positive
overlap on at least one pair.

Version 5 uses 1,792 bytes. Each matrix record accumulates pixel differences
and the longest submit-to-fence time across rotations. The result includes
the first mismatching inference index when applicable, overlap counts,
total overlap and the longest draw and inference intervals. Elapsed time
starts before Vulkan initialization and ends after the NPU queue closes.
It includes command recording, comparisons, cleanup and any delays during
the run. Failure 21 identifies the pair with inconsistent timestamps.

## Observe CPU cooling between draw pairs

For a returning bench image, build the alternating inference run with
`-DSUNSTONE_THERMAL_PERF_PASSIVE_MC=44000 -DSUNSTONE_NPU_WAKE_TIMING=ON`.
Use the same eight inputs as the sustained run. The [mixed accelerator
trial](../../docs/designs/concurrent-accel.md#passive-cooling-with-live-queues)
uses the same 44 °C software trip. The hardware alarms, critical limit and
accelerator operating points keep their normal settings.

Start with both CPU sensors below 42 °C, all five sensors fresh and both
CPU clusters at their top rates. Between draw pairs the application
checks for throttling and allows 2 s to observe the intermediate CPU
clocks. Once the worker submits the paired inference, the main task
immediately submits the draws. The worker waits for its own fence and
records the thermal state after acquiring the output.

Only the cooling image wraps `os_gpu_vulkan_admit`. During the selected
pair the wrapper samples thermal policy on entry to the first admission
call and on its successful return. This covers either queue submitting
first to the GPU service. The driver waits for fresh NORMAL readings
before admitting the render. The application checks for restored CPU
clocks after both fences signal, then finishes the rotation and renders
another full rotation on the same queues.

The 20 s restoration budget includes time in Vulkan. The main task checks
elapsed time after both fences. It cannot interrupt a blocked submission. Each
fence wait retains its 200 ms limit. The worker allows 25 s between
commands. Each acknowledgment has a 750 ms limit. During clock changes
the application checks every 5 ms because a clock change can finish
after the thermal policy notification.

Version 7 uses 2,840 bytes. The decoder requires CPU throttling at
admission entry and after NPU output acquisition, with the NPU interrupt
between those readings. A later NORMAL sample must accompany successful
admission. The report includes the interval between the two admission
observations, which can include scheduling delays. It cannot establish
how long the task slept. All clock, voltage, pixel, timeline and inference
checks apply. A run without a step in 360 rotations or without admission
during throttling fails to establish coverage. Check the separate thermal
window, device retirement and final rail readbacks. Hardware alarms and
production trips need separate tests.

Version 6 uses 2,696 bytes. It checks an application pause with the NPU
interrupt before drawing resumes and contains no admission observations.
