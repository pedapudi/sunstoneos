# Compile and emulate A733 graphs

The compiler builds an unpatched network binary graph (NBG) in caller memory.
The host CLI validates deployable graphs with the same decoder, checksum
code and assembler as the OS. Registration repeats admission on an OS-owned copy. Only the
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
Use static float32 tensors in the default domain. 3×3 convolutions and relative shift use IR 7, opset 11.
Matrix projections accept that version or IR 8, opset 17. The other paths
use IR 8, opset 17. See `--help` for accepted format tuples. The compiler rejects
unknown graphs. The caller supplies input codes in the chosen format.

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
| `deep R C` | Q13, Q12, Q13 | Q10 ReLU of w × (x × z + w) |
| `softmax 16 32` or `softmax 16 64` | Binary16 rows | Binary16 probabilities |
| `layernorm R C IN_FL OUT_FL` | Signed fixed point, beta then gamma as binary32 on compiler stdin | Signed fixed point |
| `glu R C [I] O` | QI split along columns (default Q13) | QO with half as many columns |
| `matmul [B ...] R K C AF BF YF` | Two batched signed matrices [B,R,K] and [B,K,C] | Signed [B,R,C] |
| `floor R C`, `exp R C`, `sin R C` | Binary16 | Binary16 |
| `gather R C N` | Binary16, N constant INT32 row indices on compiler stdin | N rows |
| `resize W H C`, `pad W H C [F]` | NCHW image, binary16 or signed QF (default Q13) respectively | Double both dimensions or zero-pad one pixel per side |
| `concat W H LEFT RIGHT` | Two binary16 NCHW images, batch one, LEFT and RIGHT channels | One image with LEFT + RIGHT channels |
| `relative-shift 4 128` | FP32 [4,128,255] | FP32 [4,128,128], host only |
| `reciprocal R C F` | Signed QF | Saturated Q15 |
| `linear 8 K N XS YS` | Signed INT16, scale XS | Signed INT16, scale YS |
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

For ONNX Concat use `--formats f16,f16,f16` and channel axis 1 or −3.
The inputs must have equal height and width and follow graph input order.
The two copy commands put the right channels directly after the left ones.
Width, height and the combined channel count use 13 bits. Each half of
the 416 KiB scratch space holds two channel planes, so a plane can occupy
at most 106,496 bytes in this lowering.

The [relative shift](../npu-relative-shift-fixture.py) takes `--formats f32,f32`.
Only the standalone host accepts this canonical FP32 graph. Pack and device
admission still exclude FP32 ports.

### Dense projection

The board application supplies quantized weights and scales to
`npu_projection`. The library emits two hardware transposes around a 1×1
kernel. The CLI takes parameters on stdin in this order.

1. INT8 weights in N output rows of K input features each.
2. One INT32 bias per output, in units of XS × channel scale.
3. One positive binary32 weight scale per output. The combined multiplier
   XS × channel scale / YS must round to a normal binary32 value below 2.

The host accepts float32 MatMul followed by a bias Add, or Gemm with
unit alpha and beta and an untransposed input. Supply one constant bias
per output as [N] or [1,N]. For constant weights stored as [N,K], use a
Transpose before MatMul or set Gemm transB to 1. Both layouts compile
to the same projection with no runtime weight transpose.
Use `--calibrate rows.npy` with float32 samples shaped [M, K]. Supply
`--weight-scales scales.npy` to preserve the original channel steps.
Otherwise [calibration](quantize.py) derives them from per-channel peaks.
The eight-row profile supports K × N of 176 × 176, 176 × 352, 176 × 704 and 704 × 176.
Standalone MatMul accepts two runtime matrices with zero to four matching
batch dimensions, without broadcasting. For ONNX use `--formats qA,qB,qY`
with fractions 0 through 15 and Y ≤ A + B. Each product has square output of width 8 or 16,
K up to 64 and whole 64-byte operand planes. Inspect the
compiled tensor scales before encoding new inputs.

### Convolution

The single convolution uses stride one, a valid 3×3 kernel and one tile. W and H range
from 3 through 16, IN from 1 through 4 and OUT from 1 through 8. Pass each
scale and zero point in input, weight, output order. Feed `compile conv`
OIHW bytes followed by one little-endian int32 bias per output in units of
XS × WS. All scales are positive. The binary32 product must be normal and
the combined multiplier (XS × WS) / YS must be normal and below 2. The
encoder rejects kernels that could overflow the accumulator. UINT8 weight
offsets wrap modulo 256 in the compressed stream. The zero point recovers the
original unsigned codes. For ONNX Conv, use IR 7, opset 11 and
`--affine XS XZ WS WZ YS YZ` with [inline float32 weights and biases](../npu-conv-fixture.py).
The importer rounds to nearest even and rejects unrepresentable codes.
For a single UINT8 convolution or the two-stage network, use
`--calibrate images.npy` to derive tensor scales from finite float32
NCHW training images. Each range includes zero. The importer sums products
in height, width, channel order in binary32. Other reduction orders can
change the last bits of a scale. Use explicit scales to reproduce a deployment.

For INT8 use `--affine XS XZ YS YZ`. The importer derives a symmetric
weight scale per output. For two independent convolutions supply both sets
of arguments in graph order. The CLI uses `conv-i8`, `dual-i8` and `dual-u8`.

For the [two-stage fixture](../npu-two-stage-fixture.py) use `subsample2`
with the same two argument sets as `dual-u8`. The padded stride-2 stages
apply ReLU and feed the first output directly into the second convolution.
Shapes are 1×8×8 → 2×4×4 → 2×2×2. Both output zero points must be zero
and the shared tensor must have the same scale on both sides.

## Compile the Mimus encoder

[mimus.py](mimus.py) emits `npu_graphs.region`, `npu_layers.region` and
`npu.json` for [the pinned Mimus application](../../apps/mimus/source.json).
The CPU still handles feature extraction, positions, the output head and
decoding. The compiler emits 16 layers of entry projections, streaming
attention, output projection and gate, temporal convolution and final
feed-forward blocks, plus a folded subsampler. Each attention graph runs
twice per query tile. Slots share read-only graph bytes.

Set `MIMUS` to the trusted Mimus checkout. Supply the original base and
overlay model files. Choose **one** way to obtain calibration.

```sh
loader="$MIMUS/sunstoneos/tools/npu-mimus-linear.py"
python3 tools/npu/mimus.py extract --npucc "$cc" --pack npu_graphs.region \
  --layers npu_layers.region --output calibration.json

# Or measure fresh ranges from training data alone.
python3 tools/npu/mimus.py calibrate --loader "$loader" --models base.mimus overlay.mimus \
  --window inputs.npy positions.npy --output calibration.json
```

Each `--window` supplies two float32 arrays. Save the valid input rows
before each Mimus encoder layer as [16,T,176]. Save that layer's projected
relative position table as [16,4,44,2T−1], centered on zero. Repeat the
option for additional utterances. The first 128-row tile determines the
weight steps. All windows contribute to activation ranges and attention
mask constants. Include long speech so the running attention sum sees
multiple tiles. Subsampling uses the deployed fixed-point formats.

```sh
python3 tools/npu/mimus.py build --npucc "$cc" --loader "$loader" \
  --models base.mimus overlay.mimus --calibration calibration.json --output package
"$cc" inspect package/npu_graphs.region
```

Choose a new output directory. The builder publishes both regions
and their manifest in a single rename after inspection. An interrupted host
build leaves an existing package intact. The build reads no reference executable. The exported calibration contains
formats, channel steps, compression dictionaries, mask constants and slot
sharing choices. It also records the attention reciprocal variant. Fresh
calibration uses `attention-rounded` to check a nonnegative denominator
against the rounding midpoint with up to eight fractional bits. It generates
compression codes from the weights. It can change probabilities and words. Deploy the two matching
regions together after checking the hashes in `npu.json`. See the
[comparisons and limits](../../docs/status/npu.md).

## Embedding and validation

`make -C tools/npu lib` builds a static library. [npucc.h](npucc.h) declares
the buffer API. Supply word-aligned storage. `NPU_GRAPH_BYTES` (2,389,084)
covers the subsampler, `NPU_PROJECTION_BYTES` (205,480) covers a dense
projection and `NPU_SMALL_BYTES` (11,744) covers the small board examples.
A zero return means there is no usable graph. The emulator reuses one
`npu_workspace` (4,247,292 bytes on the tested host). Keep these buffers disjoint and off small task stacks. Keep the compiled
graph and index alive across pending `ss_npu_register_graph` calls until
the OS accepts or rejects it. A local timeout does not release either one.
See [the registration contract](../../include/sunstone_app.h).
Use one build directory per active compiler configuration. Pass `BUILD=...`
for another architecture, checkout or set of flags. Keep the warm default
directory for subsequent edits.

To use the library in a SunstoneOS application, add these lines after
`add_sunstone_application(my-app ...)` in its CMake file.

```cmake
include("${SUNSTONE_SOURCE_ROOT}/tools/npu/application.cmake")
sunstone_npu_compiler(my-app EMULATOR)
```

Omit `EMULATOR` for compilation alone. Both paths run in the application
and need no NPU service until the application submits a graph.

Call `npu_encoder_block` to compile the same quantized encoder inputs as the
CLI without stdio. Supply the operation name, fractional positions in CLI
order and one word-aligned parameter span from `stage.inputs` in
[mimus.py](mimus.py). The function borrows the span until it returns.
Attention takes no tensor bytes. Reuse the same graph buffer after the
caller finishes consuming each result. The subsampler determines the
largest parameter span (`NPU_ENCODER_INPUT_BYTES`, 1,805,892 bytes).

Pass `NULL` as the last argument of `npu_encoder_block` or `npu_emulate`
to run uninterrupted. For cooperative cancellation, pass a borrowed
`struct npu_cancel` with a callback and context. A nonzero callback result
stops the call and returns zero. Discard the output and reuse the buffers
after return. Calls check on entry and before reporting success. The
subsampler also checks between kernels and during each emulated frame.
Other blocks may run to completion before noticing a request. A callback
can read a deadline or a synchronized flag. This affects CPU work only.
The service still owns any graph already submitted to the NPU.

The functional emulator checks a canonical encoding before it evaluates
a source-built graph. It decodes convolution weights, biases and the stored
multiplier. It cannot recover the individual weight scale. It models
output codes, not device timing, arbitrary instruction streams or memory
faults. `inspect` can admit a wider range of existing graphs than the
emulator executes. For a whole graph pack, run `"$cc" inspect models.region`.
This checks the OS index and admits each stored graph, counting aliases
separately from payloads. Admission cannot establish numerical accuracy.

The [legacy interpreter](legacy.c) also executes the published UINT8
ShuffleNetV2 graph. It verifies the [catalogue](../npu-fixtures.json)
SHA-256 because some older command flags are still unknown. It reads the
actual coefficients and descriptors, checks the order of reads and writes
in the memory pool and circular SRAM, then evaluates the graph using the
same workspace. It polls for cancellation between operations and output
channels. Other legacy binaries are rejected. For the container-free
[84-job comparison](../../docs/npu-conformance.md), run
`python3 tools/npu-conformance.py replay` from the repository root.

Enable `SUNSTONE_NPU_GRAPHS_COMPILE` in the [graph application](../../apps/npu-graphs/cmake/application.cmake)
with [basic operations](../../apps/npu-graphs/models-compile.json),
[additional operators](../../apps/npu-graphs/models-operators.json) or
[shaders](../../apps/npu-graphs/models-shr.json). Set
`SUNSTONE_NPU_GRAPHS_ARTIFACTS` to the combined graph variants, conv8 and
linear-i16-per-row artifact map and `SUNSTONE_NPU_GRAPHS_MODELS` to that
case list. The projection uses the [pinned source parameters](../npu-conformance-references.json)
under the cache root alongside `sources/`. Leave the queue study disabled. The build authenticates each expected graph and
tensor against [the catalogue](../npu-fixtures.json). The application calls the library to generate
each graph and compares every byte before registration. The receipt checks
the actual NPU results against the simulator and records shutdown.
The receipt records the shared output capacity and each graph's size and
compilation time, including dispatch and quantization. It excludes the
comparison, registration and execution. The buffer size excludes the stack
and source tensors.

To compare several examples with one registration, use
`tools/npu-catalogue.py add --samples N` for a single-input,
single-output graph. Supply N inputs and N expected outputs concatenated
in the same order. The synchronous test application compares all bytes.
Its per-graph time includes every example and intervening task delays.

The [reference tools](../../docs/npu-compiler.md) still cover unsupported
models and provide independent comparisons. [Issue 12](https://github.com/pedapudi/sunstoneos/issues/12)
tracks broader lowering, numerical differences, hardware qualification
and performance. No implicit CPU fallback is available.
