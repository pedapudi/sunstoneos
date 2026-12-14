# Vulkan compute and buffer copy

The test dispatches 64 invocations. Each reads a 32-bit word from a storage
buffer and replaces it with `17 * word + 23` modulo 2³². A second submission
waits on the first submission's binary semaphore at the transfer stage.
It copies 24 transformed words, starting at source word 7, to destination
word 4. The host waits on a fence for each submission. It checks all 100 words
across the two buffers, including the guard words the GPU should leave alone.

## Run on a host

Set `B` to a directory under the SunstoneOS build cache. Run from the repository
root with the cached Mesa source, SPIR-V tools and a host Vulkan ICD.

```sh
cache="$HOME/.cache/sunstoneos"
mesa="$cache/build/gpu-vulkan/mesa-src"
host="$cache/gpu-producer-host"
app=apps/vulkan-compute-transfer
mkdir -p "$B"
LD_LIBRARY_PATH="$host/usr/lib/x86_64-linux-gnu" "$host/usr/bin/spirv-as" \
    --target-env vulkan1.1 "$app/transform.comp.spvasm" -o "$B/transform.comp.spv"
LD_LIBRARY_PATH="$host/usr/lib/x86_64-linux-gnu" "$host/usr/bin/spirv-val" \
    --target-env vulkan1.1 "$B/transform.comp.spv"
cc -std=c11 -O2 -Wall -Wextra -Werror -I "$mesa/include" \
    "$app/workload.c" "$app/host.c" -ldl -o "$B/compute-transfer"
"$B/compute-transfer" /usr/lib/x86_64-linux-gnu/libvulkan_lvp.so "$B/transform.comp.spv"
```

A passing result records two fence completions and zero differing words.
Mesa's PowerVR DRM no-op shim can record the compute and transfer job streams.
It acknowledges their fences without executing either job, so the test
reports 64 compute differences and 24 transfer differences. Mesa
86c7176d implements the copy in
`src/imagination/vulkan/rogue/pvr_blit.c:1563`.

## Run on SunstoneOS

Follow the [static SDK build](../../sdk/mesa/README.md) with application
`vulkan-compute-transfer` and image target
`sunstone-a733-os-vulkan-compute-transfer`. The main task runs on core 6. Pass
`transform.comp.spv` to the runner as `--input shader.spv=PATH`; the application
reads it as `/input/shader.spv`, and without an `/input/mode` file it runs this
transfer workload, whose result is 288 bytes. The application declares its
largest result, 640 bytes (`ss_result_bytes`). The little-endian fields in `workload.h` record the Vulkan
status, its source line when there is a failure, the submission and fence
counts, and the comparison results. The GPU receipt accounts for the two
completed jobs.

## Filter eight RGBA images in one submission

`filter.comp` applies a 32-tap horizontal filter to each 128 × 64 RGBA image.
One invocation reads the taps in source order and accumulates four channel
sums. The CPU rewrites the same input allocation before each round and checks
every output channel against integer arithmetic. Each sample and weight is a
positive integer, and the maximum sum is below 2²⁴. The resulting floats are
exact for this input range.

The fixture records one command buffer per image and submits all eight with
one fence. It reports the total GPU KICK count and measures queue submit and
submit-to-fence time for four rounds after a warmup. CPU preparation and
verification are outside those intervals. Each round contributes eight jobs
to the receipt, including the warmup. Each measured job performs 1,048,576 MACs.

Compile and validate `filter.comp` for Vulkan 1.1 with `glslangValidator -V
--target-env vulkan1.1 -S comp` and `spirv-val --target-env vulkan1.1`.
Append `--filter` to the host command and pass the compiled filter shader.
For the board, pass the shader as `shader.spv` and a four-byte file holding
`fir1` as `--input mode=PATH`; the result is 320 bytes. Set
`--decoder apps/vulkan-compute-transfer/host.py`.

A `mode` of `fir2` selects the dispatch comparison, with a 640-byte result. It runs the
same eight command buffers behind one final fence per round. The batched
condition sends all eight buffers in one Vulkan call. The serial condition
makes one call for each command buffer. Mesa merges consecutive sync-free
submit records within a call, so separate calls preserve the serial boundary. The
conditions share the pipeline and buffers, rewrite the same input for each
round, and alternate order. The receipt counts both warmups and all measured
jobs. Its decoder requires 5 KICKs for the batched condition and 40 for the
serial condition. The Vulkan submit-call time includes any waits inside Mesa.
Use `--dispatch-compare` for the host fixture.

The explicit `fir3` and `fir4` inputs are for a filter shader that accepts the
image number in the low three push-constant bits and tests bit three to
restrict source addresses to four rows. The CPU repeats the same four input
rows across the full source span and verifies the ordinary output layout.
The two modes select full and four-row addressing respectively. They both
use the 320-byte result and one batch per round. The corresponding host
arguments are `--locality-full` and `--locality-short`.

A `mode` of `fir5` selects the CDM framing comparison, with a 640-byte result. Both
conditions record the same eight dispatches and use one KICK and fence per
round. The first records eight command buffers. The second records one buffer,
and Mesa emits one compute fence, stream terminate sequence and firmware
completion UPDATE for the eight dispatches. The receipt must count 45 firmware
jobs while exact verification covers all 80 images. Use `--framing-compare`
for the host fixture.

The register reservation experiment builds the driver with the
[DOUTU reservation patch](../../sdk/mesa/experiments/fir-reservation-probe.patch).
Use the full-address locality shader and set `PVR_SUNSTONE_TEST_FIR_RESERVE=1`
before creating the compute pipeline in the high-reservation condition.
The frozen experiment at `3272af958` selects these conditions with
`fir3` and `fir5` in its private fixture. Both use the same executable
and compare 1,310,720 words. [Reservation evidence](../../docs/evidence/gpu-fir-locality.jsonl)

The board input was compiled with the host-only Ubuntu `glslang-tools`
package `16.2.0-2` (AMD64), SHA-256
`2ad3ea819da071f1eff681415d35bc0af03e076ed5ff3993bffb558095adbb4d`.
The package records the compiler's BSD-3-Clause and other component
licenses in `/usr/share/doc/glslang-tools/copyright`. The resulting
filter SPIR-V has SHA-256
`ef28bb3590a4b65d169460cefdcd138f5a723986d4b49a50c32cfda2daff1edf`.
[Ubuntu package source](https://us.archive.ubuntu.com/ubuntu/pool/universe/g/glslang/)

## Verify FP16 vector arithmetic

`fp16.comp.spvasm` exercises `UNPCK.F16F16` (`.rpt=2`), three-phase
`p0: unpck.f16f16; p1: fmad; p2_pck: pck.f16f16` groups, paired dual-issue
FP32 `FMAD` groups, and `PCK.F16F16` (`.rpt=2`, round-to-nearest-even) over
4,096 invocations (`f16vec4` storage buffer inputs and outputs). Each round
dispatches one compute job covering directed edge cases (RTNE rounding ties,
signed zeros, binary16 subnormals, minimum normals, negative cancellation) and
deterministic finite inputs across five rounds (one warmup and four measured
rounds, 163,840 halfwords verified bit-for-bit against an IEEE-754 binary16
CPU reference).

Assemble `fp16.comp.spvasm` with `spirv-as --target-env vulkan1.1` and
validate with `spirv-val --target-env vulkan1.1`. Pass `--fp16` to the host
fixture. For the board, pass `fp16.comp.spv` as `shader.spv` and a four-byte
`mode` file holding `fp16`; the result is 320 bytes. Use
`apps/vulkan-compute-transfer/host.py`.
