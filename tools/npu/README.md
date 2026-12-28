# Compile and emulate A733 graphs

The compiler builds an unpatched network binary graph (NBG) in caller memory.
The host CLI validates it with the same decoder, checksum code and assembler
as the OS. Registration repeats admission on an OS-owned copy. Only the
application may choose to submit a graph. Compiling or inspecting opens no device.

From the repository root, use a little-endian host with Make and a C11 compiler.

```sh
make -C tools/npu
cc="${SUNSTONE_CACHE:-$HOME/.cache/sunstoneos}/build/npu-toolkit/npucc"
"$cc" compile relu 16 176 13 > graph.nb
"$cc" inspect graph.nb
"$cc" emulate graph.nb < input.i16 > output.i16
```

The compiler and emulator need no container. The optional [ONNX importer](import_onnx.py)
uses Python, NumPy and ONNX (tested with ONNX 1.24.0). For example, run
`python3 tools/npu/import_onnx.py fragment.onnx --formats f16,f16,q12 > sum.nb`.
The matrix path accepts the matrix operations below in the default domain
(IR 8, opset 17, float32). The inputs and output must have identical static shapes. Choose the target formats explicitly. Supply raw codes to the
generated graph. Quantizing a floating-point model can change its results.

## Supported inputs

| Compile arguments | Raw input | Raw output |
| --- | --- | --- |
| `relu ROWS COLS F` | Signed Q12 or Q13, selected by F | Same scale |
| `add ROWS COLS`, `sub ROWS COLS` | Two finite binary16 matrices | Signed Q12 |
| `mul ROWS COLS` | Signed Q13 followed by signed Q12 | Signed Q12 |
| `mul-add ROWS COLS`, `mul-add-rhs ROWS COLS` | Q13, Q12, finite binary16 | Signed Q12 |
| `add-mul-rhs ROWS COLS` | Two finite binary16 matrices, Q13 | Signed Q11 |
| `sigmoid ROWS COLS` | Finite binary16 | Signed Q15 |
| `tanh ROWS COLS` | Finite binary16 | Binary16 |
| `swish ROWS COLS` | Signed Q13 | Signed Q13 |
| `linear 8 176 176 XS YS` | Signed INT16, scale XS | Signed INT16, scale YS |
| `conv W H IN OUT XS XZ WS WZ YS YZ` | One NCHW image of affine UINT8 codes | UINT8, OUT channels, (H−2) × (W−2) |

The CLI reads exact little-endian tensor bytes. Q12 means a signed 16-bit
integer multiplied by 2⁻¹². Concatenate dense row-major operands in input
order. The matrix operations flush half subnormals and round through
binary32 before nearest-even conversion and saturation. The descriptor
reserves 13 bits per positive dimension and 7 per tile dimension. The
current tile rule takes up to 127 columns and fills up to 320 elements.
It refuses a tile taller than 127. Encodable dimensions alone do not
establish that a given shape has run on a board.

For inputs x, z, w the chains compute (x × z) + w, w + (x × z) and
w × (x + z), respectively. The intermediate rounds and saturates to Q12
before the second operation. Its position changes the SRAM address fields.
The compiler rounds the intermediate allocation up to 256 bytes, keeping
logical strides unchanged. It rejects chains that cannot fit the intermediate,
the 96 KiB reserved region and the image cache in 512 KiB of on-chip SRAM.
For ONNX pass `--formats q13,q12,f16,q12` or `--formats f16,f16,q13,q11`
according to input and output order.

For ONNX Sigmoid, Tanh and Swish use `--formats f16,q15`, `f16,f16` and
`q13,q13` respectively. Express Swish as x × Sigmoid(x).

### Dense projection

The board application supplies quantized weights and scales to
`npu_projection`. The library emits two hardware transposes around a 1×1
kernel. The CLI takes parameters on stdin in this order.

1. INT8 weights in 176 output rows of 176 input features each.
2. One INT32 bias per output, in units of XS × channel scale.
3. One positive binary32 weight scale per output. The combined multiplier
   XS × channel scale / YS must round to a normal binary32 value below 2.

The host accepts a float32 MatMul followed by a bias Add (IR 7, opset 11).
Use `--calibrate rows.npy` with float32 samples shaped [M, 176]. Supply
`--weight-scales scales.npy` to preserve the 176 original channel steps.
Otherwise [calibration](quantize.py) derives them from per-channel peaks.
Only the 8 × 176 input and 176 × 176 weight tile is supported. Inspect the
compiled tensor scales before encoding new inputs.

### Convolution

Convolution uses stride one, a valid 3×3 kernel and one tile. W and H range
from 3 through 16, IN from 1 through 4 and OUT from 1 through 8. Pass each
scale and zero point in input, weight, output order. Feed `compile conv`
OIHW bytes followed by one little-endian int32 bias per output in units of
XS × WS. All scales are positive. The binary32 product must be normal and
the combined multiplier (XS × WS) / YS must be normal and below 2. The
encoder rejects kernels that could overflow the accumulator and weight
offsets outside signed INT8. For ONNX Conv, use IR 7, opset 11 and
`--affine XS XZ WS WZ YS YZ` with [inline float32 weights and biases](../npu-conv-fixture.py).
The importer rounds to nearest even and rejects unrepresentable codes.

## Embedding and validation

`make -C tools/npu lib` builds a static library. [npucc.h](npucc.h) declares
the buffer API. Supply a word-aligned `npu_buffer` of `NPU_PROJECTION_BYTES`
(52,104 bytes) for a projection or `NPU_SMALL_BYTES` (5,832 bytes) otherwise.
A zero return means there is no usable graph. The emulator needs a separate
`npu_workspace`. Keep these buffers disjoint and off small task stacks. Keep the compiled
graph and index alive across pending `ss_npu_register_graph` calls until
the OS accepts or rejects it. A local timeout does not release either one.
See [the registration contract](../../include/sunstone_app.h).
Use one build directory per active compiler configuration. Pass `BUILD=...`
for another architecture, checkout or set of flags. Keep the warm default
directory for subsequent edits.

The functional emulator checks a canonical encoding before it evaluates
the operation. It decodes convolution weights, biases and the stored
multiplier. It cannot recover the individual weight scale. It models
output codes, not device timing, arbitrary instruction streams or memory
faults. `inspect` can admit a wider range of existing graphs than the
emulator executes. For a whole graph pack, run `"$cc" inspect models.region`.
This checks the OS index and admits each stored graph, counting aliases
separately from payloads. Admission cannot establish numerical accuracy.

Enable `SUNSTONE_NPU_GRAPHS_COMPILE` in the [graph application](../../apps/npu-graphs/cmake/application.cmake)
with its [12 cases](../../apps/npu-graphs/models-compile.json). Set
`SUNSTONE_NPU_GRAPHS_ARTIFACTS` to the combined graph variants, conv8 and
linear-i16-per-row artifact map and `SUNSTONE_NPU_GRAPHS_MODELS` to that
case list. The projection uses the [pinned source parameters](../npu-conformance-references.json)
under the cache root alongside `sources/`. Leave the queue study disabled. The build authenticates each expected graph and
tensor against [the catalogue](../npu-fixtures.json). The application calls the library to generate
each graph and compares every byte before registration. The receipt checks
the actual NPU results against the simulator and records shutdown.
Keep the build identity with the receipt to distinguish the two modes.

The [reference tools](../../docs/npu-compiler.md) remain necessary for full
models and independent comparison. [Issue 12](https://github.com/pedapudi/sunstoneos/issues/12)
tracks the missing operations, quantization, multi-operation scheduling,
hardware parity and performance. No implicit CPU fallback is available.
