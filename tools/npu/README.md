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
uses Python with ONNX (tested with 1.12.0). For example, run
`python3 tools/npu/import_onnx.py fragment.onnx --formats f16,f16,q12 > sum.nb`.
The matrix path accepts one default-domain IR 8, opset 17 float32 matrix operation with static
equal shapes. Choose the target formats explicitly. Supply raw codes to the
generated graph. Quantizing a floating-point model can change its results.

## Supported inputs

| Compile arguments | Raw input | Raw output |
| --- | --- | --- |
| `relu ROWS COLS F` | Signed Q12 or Q13, selected by F | Same scale |
| `add ROWS COLS`, `sub ROWS COLS` | Two finite binary16 matrices | Signed Q12 |
| `mul ROWS COLS` | Signed Q13 followed by signed Q12 | Signed Q12 |
| `conv W H IN OUT XS XZ WS WZ YS YZ` | One NCHW image of affine UINT8 codes | UINT8, OUT channels, (H−2) × (W−2) |

The CLI reads exact little-endian tensor bytes. Q12 means a signed 16-bit
integer multiplied by 2⁻¹². Concatenate dense row-major operands in input
order. The two-input profiles flush half subnormals and round through
binary32 before nearest-even conversion and saturation. The descriptor
reserves 13 bits per positive dimension and 7 per tile dimension. The
current tile rule takes up to 127 columns and fills up to 320 elements.
It refuses a tile taller than 127. Encodable dimensions alone do not
establish that a given shape has run on a board.

Convolution uses stride one, a valid 3×3 kernel and one tile. W and H range
from 3 through 16, IN from 1 through 4 and OUT from 1 through 8. Pass each
scale and zero point in input, weight, output order. Feed `compile conv`
OIHW bytes followed by one little-endian int32 bias per output in units of
XS × WS. All scales are positive. The binary32 product must be normal and
the combined multiplier (XS × WS) / YS must be normal and below 2. The
encoder rejects kernels that could overflow the accumulator. Convolution
uses the C or CLI interface. For ONNX Conv, use IR 7, opset 11 and
`--affine XS XZ WS WZ YS YZ` with [explicit kernel shape, strides,
padding and inline float32 weights and biases](../npu-conv-fixture.py).
The importer rounds weights and biases to nearest even and clamps weight codes.

## Embedding and validation

`make -C tools/npu lib` builds a static library. [npucc.h](npucc.h) declares
the buffer API. Keep disjoint buffers alive for the call. Keep the compiled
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
with its [five cases](../../apps/npu-graphs/models-compile.json). Set
`SUNSTONE_NPU_GRAPHS_ARTIFACTS` to the combined graph variants and conv8
artifact map and `SUNSTONE_NPU_GRAPHS_MODELS` to that case list. Leave the
queue study disabled. The build authenticates each expected graph and
tensor against [the catalogue](../npu-fixtures.json). FreeRTOS recompiles
each graph and compares every byte before registration. The receipt checks
the actual NPU results against the simulator and records shutdown.
Keep the build identity with the receipt to distinguish the two modes.

The [reference tools](../../docs/npu-compiler.md) remain necessary for full
models and independent comparison. [Issue 12](https://github.com/pedapudi/sunstoneos/issues/12)
tracks the missing operations, quantization, multi-operation scheduling,
hardware parity and performance. No implicit CPU fallback is available.
