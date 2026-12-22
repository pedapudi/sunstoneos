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

The application declares its 1,732-byte result (`ss_result_bytes`); `host.py`
decodes it. Version 3 appends the requested queue count and the number of
first fences pending before the producer submit. Version 2 sampled that
fence after an independent second submit. Version 1 used serial draws. Each of the 60 waits has a 200 ms limit, and the first Vulkan call starts the
GPU. The decoder reports the first differing
pixel with its frame number, coordinates and both BGRA values. A Vulkan error
records its result code, the source line in `cube.c` and the number of frames compared.
A completed frame can still be waiting for its comparison. The [board measurement](../../docs/evidence/gpu-vulkan-on-board.jsonl)
records the A76 compilation time, pixel comparisons and GPU receipt.
