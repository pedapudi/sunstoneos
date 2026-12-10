# Off-screen Vulkan cube

The board and the llvmpipe reference run the same Vulkan draw in `cube.c`.
They render a cube on a 64 × 64 linear BGRA8 colour attachment with a D16
depth attachment. Each of the six faces has a single colour. The vertex shader
takes a column-major matrix in push constants. The 60 matrices rotate the cube
by 6° per frame about Y and keep a 180°/7 tilt about X. The projected coordinates
use the 1/16-pixel grid that PVR advertises (`pvr_physical_device.c:744` in Mesa
86c7176d). The matrix coefficients and a 1/16-pixel X shift keep projected cube
edges off pixel centres. Both drivers receive the same matrix bytes and SPIR-V
modules.

The board links Mesa through `sunstone-mesa-vulkan`. Its application runs on
core 6, a Cortex-A76. It times the call to `vkCreateGraphicsPipelines` with an
empty pipeline cache. For each frame it records the time from `vkQueueSubmit`
through the successful return of `vkWaitForFences`. It then compares all four
bytes of every pixel with the reference. The result counts discrepancies within
one pixel of a projected visible face edge and discrepancies everywhere else.
A byte-identical run has zero in both counts across 245,760 pixels. Check the
separate GPU receipt for 60 completed frames.

## Session inputs

Run the host producer with a directory outside the source checkout.

```sh
python apps/vulkan-cube/host.py --out "$B/reference"
```

The producer uses the cached SPIR-V tools and Mesa headers. It loads the
system llvmpipe Vulkan driver directly. Use `--mesa` for a different Mesa
source directory and `--icd` for the path to the llvmpipe driver. The producer
prints the device name and each input's SHA-256. It writes five files to supply
to `tools/session.py build` as repeated `--input` arguments in this order.

1. `cube.vert.spv` contains the vertex shader.
2. `cube.frag.spv` contains the fragment shader.
3. `matrices.bin` contains 60 little-endian matrices of 16 IEEE-754 binary32 values each.
4. `reference.bgra` contains the 60 reference frames in row order without padding.
5. `edge-mask.bin` contains one bit per pixel in frame and row order, least significant bit first. A set bit means the pixel centre is less than one pixel from a visible face edge.

Grant the session the GPU and the CPU clock. Reserve 1,724 bytes for the
result and select `host.py` as its decoder. The 60 fences have 200 ms each.
A `--run-us 16000000` session reserves the remaining four seconds for the
clock start, pipeline creation, recording, pixel checks and teardown. The
five-second return reserve is outside that interval. The decoder reports the first differing
pixel with its frame number, coordinates and both BGRA values. A Vulkan error
records its result code, the source line in `cube.c` and the number of completed
frames. The [board measurement](../../docs/evidence/gpu-vulkan-on-board.jsonl)
records the A76 compilation time, pixel comparisons and GPU receipt.
