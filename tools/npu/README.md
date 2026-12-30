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

The ONNX, LiteRT, LeNet, ShuffleNet and Mimus commands build and reuse
`npucc` automatically in one incremental build per checkout, as does
`npu-conformance.py replay`. Pass `--compiler PATH` (`--npucc PATH` for Mimus)
to pin a binary. An unsupported graph fails explicitly. There is no
automatic fallback to the SDK or the CPU.

For a trusted directory-format SDK graph refused for a shader word store,
`npucc normalize sdk.nb > graph.nb` converts full-mask scalar INT32 and
explicit-address FP32 output stores to the native raw-word layout. It
requires unquantized, tightly packed outputs and separate program and
state rows. It verifies the source checksums and runs OS admission on
the result before emitting any bytes. It preserves the SDK graph's port
types and arithmetic. Check them against the original model separately.

The compiler and emulator need no container. For instruction-level checks,
`npucc emulate-binary STEPS FILE [OFFSET BYTES]` reads native shaders,
transfers and bindings directly from a graph or a region slice.
For a convertible SDK scalar store it tries the same conversion as
`normalize` in memory. The original file and OS admission rules stay
unchanged. Host replay
uses load and store instructions to identify writable images and follows
circular SRAM transfers. [Issue 41](https://github.com/pedapudi/sunstoneos/issues/41)
tracks mixed-engine replay and independent arithmetic. The CLI also
decodes image descriptors, split output channels, byte addition, mixed
copy and rescale tiles, byte lookups, mean and pooling. The [stream processor
decoder](sp_binary.c) follows conversions, half reductions, row broadcasts,
pointwise arithmetic, activation tables and LSTM gates. Shaders,
transfers and stream operations share the same port and scratch buffers. It
accepts known instruction sequences and rejects unknown ones. It checks the
five stream-processor programs for Softmax. Convolution and Softmax share
arithmetic with the graph emulator. Supply the same input bytes as `emulate`
and a positive budget per dispatch in instructions, cells or multiply-adds. It fails on an
unsupported operation or exhausted budget. For a standalone self-test,
`make -C tools/npu check-sh` executes integer, half conversion and FP32 shader instructions
on the host. The [interpreter](sh_eval.h) checks branches, addresses and arithmetic
for the covered kernels. Folded divide, logarithm and sine pairs use host
math. Device approximations can differ in the low bits.
It does not model timing or scheduling.

The optional [ONNX importer](import_onnx.py)
uses Python, NumPy and ONNX (tested with ONNX 1.24.0). For example, run
`python3 tools/npu/import_onnx.py fragment.onnx --formats f16,f16,q12 > sum.nb`.
Use a static graph in the default domain. The importer checks
the model against the installed ONNX schemas before inlining tensor
constants and resolving Identity aliases. It rejects unsupported operators,
formats and shapes. See `--help` for format tuples.

### Connected graphs

Compile on the host. An application supplies the named input buffers on
the board and submits the resulting pack to the NPU.

```sh
python3 tools/npu/import_onnx.py model.onnx --sequence model --fuse
python3 tools/npu/import_tflite.py model.tflite --sequence lite
```

Without precision flags the importer keeps the declared storage. It can
inline local ONNX functions and use standard definitions at the model's
opset. Dense numeric `ai.onnx.ml` Binarizer, ArrayFeatureExtractor and
Scaler lower to comparisons, indexing and arithmetic. Numeric
[TreeEnsemble v5](trees.py) walks all trees in parallel, one level at a
time. Supply finite leaf weights. NaN input features follow each node's
missing-value flag. Averages divide by the total tree count. For targets
with no contribution, min and max start at the finite type extremes.
Quantized average
and global average pooling accept both channel orders.
The [typed lowering](tensor_ops.py) handles scalar results, packed
views, permutations, joins, signed-stride slices, Split, runtime Gather, GatherElements and GatherND,
casts, reductions, floating-point and integer expressions and [matrix products and
image windows](../../docs/npu-compiler.md#matrix-products-and-windows). A split or normalization
can expose several results. Inference Dropout preserves the input and returns
an all-true mask when requested (opset 9 onward). Omit `training_mode` or
bind it to false. The importer translates older ONNX inference schemas
when the ONNX converter supports them. Pre-13 LogSoftmax normalizes the
flattened suffix. DepthToSpace supports both DCR and CRD order.
For recurrent cells, pass alpha and beta in activation order, skipping
functions that do not consume each parameter. Specify both values for
Affine and ScaledTanh to avoid runtime-dependent defaults.
TopK preserves index order on ties. Scatter
reductions retain all updates to a repeated index. For Col2Im, a known
block shape uses per-axis gathers. When the shape can vary, the NPU maps
each column back to pixel coordinates and adds overlapping values. The [spectral
lowering](spectral.py) factors DFT and STFT into matrix products and
chooses a chirp convolution when it needs fewer multiply-adds. A live DFT
axis can select among transforms with the same output shape. For
`MelWeightMatrix`, supply the five filter parameters as constants or
with `--bind`. The compiler computes the triangular filters once. TensorScatter
supports circular updates with signed 64-bit positions. RoiAlign needs
a fixed positive sampling ratio. DequantizePacked decodes Q4_0, Q4_1,
Q5_0, Q5_1, Q8_0, Q8_1, IQ4_NL and MXFP4. For statically empty inputs,
the importer can remove empty Concat operands and supply the result of
a reduction or matrix product without allocating the empty buffer.
Device ports have positive extents. The compiler records independently inferred
empty results in `plan.json` under `empty_outputs`. They return zero bytes
without a transfer. An all-empty plan has no device pack and needs no submit.
On layouts above six dimensions the planner can merge contiguous axes that
readers never distinguish. The port's `onnx_shape` preserves the original shape.
Fusion keeps public and shared values alive.
Binary64 add, subtract, multiply, divide and remainder use integer arithmetic on the
NPU, with round-to-nearest-even and gradual underflow. Arithmetic produces
a quiet NaN on invalid operations. Exp, Expm1, Log, Log1p and Erf use these
operations for range reduction and polynomial approximation. They require many
more dispatches than FP32. Use `emulate(..., steps=N)` to check a sequence
against its actual shader and transfer instructions.
LiteRT supports scalar Fill with constant dimensions, batched gather,
scatter-add with repeated indices and floating Gelu in both approximation modes.
Unsorted segment sum, product, minimum and maximum take FP32 or INT32 data
and a fixed segment count. INT32 IDs may vary between runs. Negative IDs
skip a slice. All other IDs must be below the count.
Floating Conv3D uses NDHWC inputs and DHWIO filters. Supply bias separately
as one value per output channel.
LiteRT FP32 SVDF, RNN and LSTM (including unidirectional sequences) expose their
state as `stateN_in` and `stateN_out`, where N is the variable tensor
index. Zero the inputs for a new stream. Feed each output back into its
matching input for the next window. Keep separate buffers for each stream.
Integer SVDF accepts INT8 feature weights. Time weights and history use
the same signed width, 8 or 16 bits. Both weight arrays and INT16 history
use zero point 0. For INT8 history, add its zero point before saturation
and subtract it before applying the time filter. Initialize the state
with the codes the application expects, including for asymmetric history.
A one-step filter needs no previous state. RNN supports ReLU
and tanh in either sequence layout. LSTM accepts both
sequence layouts, coupled gates and cell clipping. Projection, layer normalization
and diagonal recurrent weights are unsupported.
Quantized LiteRT dense layers accept multiple rows and optional bias.
With `keep_num_dims`, the last dimension holds the features. Otherwise
the importer groups consecutive values into rows of the filter width.
For signed Q31 Softmax, `i16 q31` writes signed probability codes with
zero at −32768. The next stage can rescale them as integers. An explicit
transpose into NHWC before a spatial kernel can expose a planar input
directly. Check the generated input shape before packing pixels.

The same lowering consumes unquantized LiteRT graphs in their original axis
order. See [conformance](../../docs/npu-conformance.md#typed-graphs) for
the difference between host and device checks.

Use the plan's `input_formats` and `output_formats` to distinguish the
model's `onnx_type` from its port storage. Each INT2, INT4, UINT2, UINT4,
FP4 or FP8 value occupies one byte at the port with the code in the low
bits. The importer unpacks sub-byte initializers. [Numeric conversion](numeric.py)
uses device expressions for casts and quantization. The sequence compiler
converts 64-bit integers directly to floating point with ties to even.
The reverse conversion truncates toward zero. Binary64 scans use
ordered steps and contractions use pairwise reductions. The emulator reads graph ranges
directly from `models.region` without copying each graph to a temporary file.

Use `--shape image=1,3,224,224` to fix dimensions for a live ONNX input.
Repeat the flag for other inputs. Dimensions with the same symbolic name
must agree throughout the graph. Each compiled plan uses one shape.
Live Slice and Pad controls can vary within fixed output dimensions.
The caller must supply controls consistent with that shape. LiteRT
Slice accepts −1 to select the rest of an axis. A computed reduction
axis can vary when the alternatives share a result shape.
A zero extent is valid when the compiler can eliminate the empty operand.
For example, `--shape past=1,0` removes an empty cache from a first-step
concatenation. No buffer is needed for that input.
Use `--bind parameters.npz` to supply fixed values
such as reduction axes or split lengths. The archive keys must be input
names and each array must match its declared type and dimensions. For
example, `numpy.savez("parameters.npz", axes=numpy.array([-1], dtype="int64"))`
sets an input named `axes`. Supply exactly the inputs listed in `plan.json`.
The emulator rejects extra inputs, including specialized controls.
Private shape calculations need no buffer. A public constant
or a constant operand that needs a port uses a device copy from embedded
data. The copy takes no runtime input. Changing a bound value requires
recompilation. Leave changing data such as row indices unbound.

For integer-base `Pow`, bind fixed nonnegative integral exponents to use
the integer kernel even if the source stores them as floats. Live floating
exponents and fractional powers of integer bases remain unsupported.

When declared shapes determine the effect of a private shape parameter,
the compiler can derive it. For example, reducing `[3,2,2]` to `[3,1,2]`
while keeping dimensions determines axis 1. If axes are ambiguous,
bind them explicitly or use the runtime scan axes described below.
A live boolean `If` can select between matching fixed tensors when both
branches are safe to evaluate eagerly. Both paths run on every invocation.
A fixed branch, a loop with a known trip count
and invariant continuation, or a fixed-length scan can be expanded
before scheduling. RNN, GRU and LSTM can use forward, reverse and
bidirectional scans with per-example sequence lengths. The compiler
projects all input steps together and unrolls state updates. FP16 and
FP32 inputs use FP32 states internally. Scheduled work grows with the
declared step count. Runtime-dependent termination needs another path.

Known ONNX sequence positions and optional presence resolve at compile time.
For a static `SequenceMap`, the compiler expands the body only at used
positions. Outputs from the same position share one invocation. Sequence
inputs must have equal lengths. Tensor arguments are shared across positions.
Graph inputs and outputs still use tensors. A selection can flow through
casts and pointwise operations that preserve its shape and live count.
Transpose can move the selected axis. Explicit squeeze and unsqueeze
can change fixed singleton axes. A constant ONNX reshape must preserve
the products of dimensions on each side of the selected axis. Slice
and pad fixed axes only. Concatenating along a fixed axis requires every
operand to come from the same selection. LiteRT `WHERE` and `UNIQUE`
can feed gathers, slices, elementwise operations and reductions while
the compiler tracks one shared count.

For `Compress`, `NonZero` and `Unique`, leave the selected dimension
symbolic if its length can change. If you declare a length, the host emulator
and generated C accessors reject a different count. The pack reserves space
for the largest possible result and returns a count. The emulator compacts
the valid rows. In C, call `npu_model_rows` after acquiring the fence.
Each row starts `stride_bytes` after the previous one and contains `count`
items of `item_bytes` each. Zero items is valid. The view borrows output
storage until the next submission. A reduction along fixed axes keeps the
live count. Across the selected axis, ONNX sum, product, L1, L2 and sum
of squares replace padding with the reduction identity. An empty selection
gives one for a product and zero for the sums and norms. FP32
`ReduceMean` divides by the live count times the remaining reduced
extents and returns NaN for an empty selection (opset 12 or later).

A selection can supply Gather indices or rows of a matrix product.
The compiler masks unused indices before lookup. Matrix contractions
and normalization must use fixed axes. Elementwise broadcasts can
expand other axes while retaining one shared count.

LiteRT `WHERE` and a terminal transpose of ONNX `NonZero` return one row of
INT64 coordinates per match. In the borrowed view, each item contains all
coordinates of one match. The count can vary between submissions.

ONNX `Unique` shares one length across values, first positions
and counts. Inverse indices keep the
original length. LiteRT `UNIQUE` preserves first occurrence order.
LiteRT `NON_MAX_SUPPRESSION_V4` and `NON_MAX_SUPPRESSION_V5` take a
constant limit and return zero-padded indices and a scalar valid count.
V5 also returns scores and takes a constant sigma. Positive sigma
decays scores between selections.

ONNX `NonMaxSuppression` uses the same interface for its selected
`[batch, class, box]` rows. Keep the maximum boxes per class constant
when possible. Each winner needs a new suppression pass. A live limit
reserves passes for every box, even when few survive at runtime.

For other intermediate selections, a fixed output or `Range`, declare the exact
positive result length. A constant mask can
also supply the count. Each submission must yield that many elements.
The emulator and generated input bindings check the nonzero count on
public masks and their reshapes. A selection beyond the axis is an error.
For `Range`, the length replaces the limit input and the step must be finite and nonzero.

Device tensors have one to six positive extents. The plan records
scalars separately from one-element vectors. A model that needs an
unimplemented operation, runtime allocation or a custom function with no
definition fails compilation. There is no automatic CPU fallback.

For two runtime matrix products with an intervening ReLU, run

```sh
python3 tools/npu/import_onnx.py network.onnx --sequence network \
  --formats q13,q13,q13,q10,q10,q9
```

Specify the formats of the three graph inputs in declaration order, then
each node result in topological order after resolving constants and aliases.
In this example the first product and ReLU both emit Q10. The compiler
fuses them only when the ReLU is the product's sole consumer and the
product is private. The second product reads the Q10 output directly.
The [sequence compiler](sequence.py) accepts branches and several named
outputs. It assigns formats in source order, then schedules private producers
beside their readers so independent branches do not interrupt fusion.
Each stage needs one result. The loader requires disjoint inputs within a
stage. Repeated application inputs get separate bindings. For a repeated
internal operand the compiler emits a device copy and shares it across users.
Identical programs and coefficients occupy one entry in the pack. Each
use keeps its own registration, tensor bindings and place in the schedule.

Use `before>after` to convert a named tensor once on the device for every
consumer, including graph outputs. Quote the argument to protect `>` from
the shell. For example, `--formats 'f16,f16>q12,q12>f16,q12'` takes a
binary16 image, converts the MaxPool result to Q12 for both ReLU and
GlobalAveragePool, then returns the ReLU result in binary16 and the mean
in Q12. The second conversion clamps at zero in the same pass. The first
can do so only when ReLU is its sole reader. On a graph input, `before`
specifies the application buffer format.

To calibrate a network from float32 samples, run

```sh
python3 tools/npu/import_onnx.py classifier.onnx --sequence classifier --calibrate train.npy
```

With explicit formats, `--fuse` keeps the intermediate of a private
Mul-Add or Add-Mul pair in SRAM when the tensors have the same shape
and fit. An explicit conversion or another reader keeps the intermediate
visible. Add after Mul needs a binary16 conversion of the product when
the two operations run as separate stages.

For UINT8 and INT8 convolution, `--fuse` keeps private chains in one device graph.
The encoder counts each core's bytes with and without a zero symbol,
including padding, and writes the smaller bank. Regenerate native graphs
when the compiler changes their layout. The emulator checks canonical
encoding before executing a graph.
A filter bank used by several bands occupies one span when the packed
bytes agree, including bias and kernel order. Each band still reads it.
A visible result or a second reader ends the chain. When the next
group reads a whole image, the planner can assemble it in SRAM from
successive bands. It charges for extra filter reads and repeated rows
before deciding whether to avoid a round trip to DRAM. If a final Add
combines the projection with the original input, in either order, the
compiler can keep the rounded projection in SRAM. Each band reads the matching
rows of the original input. If the two live bands and filters cannot
fit, the graphs exchange the same codes through linked ports.
Calibrated convolution can absorb private ReLU and 2×2 or 3×3 MaxPool. AveragePool
and GlobalAveragePool can lower to depthwise filters.

For a static UINT8 or INT8 classifier, keep the model's scales. The
[optional TFLite translator](import_tflite.py) uses the Python packages
`tflite` and `flatbuffers` in addition to NumPy and ONNX. For an RGB
classifier, keep the original interleaved pixels through the first
convolution with `--keep-rgb`.

```sh
python3 tools/npu/import_tflite.py --keep-rgb model.tflite --sequence classifier
```

The compiler builds the ONNX graph in memory. Replace `--sequence classifier`
with `model.onnx` to inspect or edit the intermediate model instead.

For an affine input this emits an ONNX transpose with permutation `[0,3,1,2]`.
The compiler folds it into a private UINT8 input convolution.
Feed NHWC bytes when the input dimensions in `plan.json` start with
`3,width,height` (fastest first). Omit `--keep-rgb` for planar affine input.
Plain UINT8 pixels that enter a typed graph through Cast keep LiteRT order.
See [device measurements](../../docs/npu-conformance.md#interleaved-rgb).

The importer expands constant LiteRT `DENSIFY` tensors at compile time.
It follows the stored traversal order, including blocked sparse dimensions.
Omitted entries have code zero. The dense tensor retains its quantization.

The LiteRT importer defaults to integer rescaling for INT8 and UINT8
filters, Add, Mul, byte Softmax and same-type Quantize. Use `--single-round` to allow
faster kernels where the application tolerates changed output codes.
Keep the `sunstone.rounding=q31` metadata when editing the graph.
For byte convolution the compiler computes the accumulator range that
can change a final byte. The NN engine stores signed 16-bit results. To
retain a wider interval, `conv-acc` repeats each filter with bias offsets
spaced 65,535 apart. Each clipped result contributes the part of the sum
inside its interval. The requantization shader adds them, restores the origin
and performs both Q31 rounding steps. Outside the covered interval the
final byte is already saturated. If this layout cannot fit or would cost
too much traffic, the dot shader keeps the full sum in registers.

For a private accumulator followed immediately by requantization,
`conv-requant-i8` and `conv-requant-u8` pass the planes to the shader
in SRAM. Each tile holds complete filters. The next tile reuses the same
space after the shader finishes. The planner keeps the separate stages
if a filter cannot fit beside the caches or if extra input reads would
cost as much as spilling the planes to external memory.

For INT8 input the planner includes the cost of converting to offset
binary. It shifts input codes, weights and zero points by 128 so the
centered values stay unchanged. Signed output keeps the original scale.
The [comparison](../../docs/npu-conformance.md#integer-convolution)
separates the effects of rounding from agreement with the device.
Broadcast Add and Sub align both byte operands with twenty fractional bits
before rescaling. Mul scales the centered product. The compiler uses a lookup
when a scalar or channel constant makes the result a function of one byte.
For equal byte operands, `npucc` accepts `shape DIMS...` (outermost first)
in place of `W H C`. The command grid can fold outer axes into planes
while each tensor link retains its original dimensions.

By default the translator requires all model outputs. To compile a subgraph,
pass `--output-tensors` followed by the TFLite tensor indices in the desired
order, after the two paths. The resulting ports are `y`, `y1`, and so on.
Only operators needed to produce those tensors are translated.

For a detector ending in `TFLite_Detection_PostProcess`, use
`--cpu-detection boxes.h` in place of `--output-tensors`. The NPU graph
ends at the byte box and score rows (`y` and `y1`). The application CPU
decodes boxes and runs fast non-maximum suppression with one class per
box. Use UINT8 anchors with UINT8 rows, or float anchors with both
rows produced by dequantizing INT8 or UINT8 codes.

Add `tools/npu` to the include path and include the generated `boxes.h`.
After completion, keep both outputs readable until the call returns.
Give each concurrent call separate scratch and output arrays.

```c
static unsigned work[NPU_DETECTION_WORK];
struct npu_detection hits[NPU_MAX_DETECTIONS];
unsigned count = npu_detect(&npu_detection_model, y, y1, work, hits);
```

The first `count` records contain unclipped corners, scores and zero-based
foreground categories in descending score order.

Both byte types support ordinary and depthwise convolution, global means,
2×2 and 3×3 MaxPool, asymmetric nearest resize, 2× half-pixel bilinear
resize, channel padding and contiguous channel slices. INT8 uses planar input and symmetric filters
with one scale or a scale per output channel. Saturation can implement
a fused ReLU, ReLU6 or ReLU_N1_TO_1 when the output range matches the
clamp. Otherwise a lookup clips the rounded codes.
Add and Mul accept equal shapes. Image Mul also accepts one gain per
channel. Quantized LiteRT indexing and reordering preserve the codes.
Comparisons round each operand in units of 1/256. Batch products, Sum
and Mean accumulate centered INT32 values before integer rescaling.
Private chains of pointwise operations with scalar constants between
dequantization and quantization use a single 256-entry lookup. Each
explicit quantization still rounds. A visible intermediate ends the chain.
Both byte types support Softmax with the same type on both ports.
ONNX MatMulInteger and QLinearMatMul accept signed or unsigned bytes
with tensor, row or column zero points. The shader centers both inputs
in INT32 and accumulates modulo 2³². QLinearMatMul computes
`(a_scale * b_scale) / y_scale` with a rounding step after each operation
at the declared scale precision. Use positive scales with finite, normal
intermediates. The shader multiplies the signed sum by the full gain
significand, rounds once to nearest with ties to even, then adds the
output zero point and clips. For products wider than 53 significant bits
this can differ from an interpreter that rounds through binary64.

Standalone QuantizeLinear and DequantizeLinear convert FP32, FP16 and
BF16 to and from signed or unsigned 8- and 16-bit codes. Dequantization
also accepts INT32 with zero offset. Supply positive normal scales and
matching zero points per tensor, axis or block. Scales may be live inputs.
Quantization rounds ties to even before adding the zero point, then clips
to the destination range.

For constant INT4, UINT4 and FP8 weights, the importer evaluates Cast,
QuantizeLinear and DequantizeLinear at compile time. The device reads
the expanded weights at the declared floating precision. Live low-bit
ports remain unsupported.

The translator rescales differing Concat inputs before the join. A private
conversion can write directly into a contiguous slice of the result.
When all inputs to a
channel join are private filter outputs, `--fuse` can place their planes
directly in the result. Asking for an intermediate keeps it accessible
through a linked job. See [Inception](../../docs/npu-conformance.md#inception).
ONNX accepts QLinearConv and Conv between DequantizeLinear and QuantizeLinear
with explicit byte zero points, constant filters and optional INT32 bias
in accumulator units. Both forms use integer convolution. A float32
interpreter can round differently, especially when the bias nearly cancels
the sum. The TFLite INT8 path uses the original weight scales and raw bias
codes. ONNX dequantization instead requires the bias scale to equal the
input scale times the weight scale. Sigmoid outputs use scale 1/256 and
zero point 0 for UINT8 or −128 for INT8.
The A733 rounds at different points from TFLite. See the
[MobileNet comparison](../../docs/npu-conformance.md#mobilenet).

Use rows or NCHW images for one input. For several inputs, supply an
`.npz` archive keyed by ONNX input name. Stack complete input tensors
along axis zero when calibrating runtime Add, Mul or MatMul. Pair examples
in order or share one tensor across all examples of the other operand.
The compiler propagates samples through each stage. Dense projections,
runtime MatMul, Mul and ReLU use signed INT16 fixed-point tensors.
Softmax emits binary16 and can feed later operations. Add accepts
binary16 operands or equal byte images. The compiler shares each needed
conversion among its readers. An exposed intermediate keeps its original
format. The first reader determines the format of a shared graph input.
The `linear-q` command takes
the same arguments as `linear` and requires normal power-of-two scales.

Convolutions share affine UINT8 tensors. A private, adjacent ReLU
sets the output zero point to zero so that saturation clips negative
values. A private Flatten along axis 1 followed by constant-weight
Gemm or MatMul can consume the final image directly. The `classifier`
command takes the same dimensions and affine parameters as `conv`.
Its 1×1 kernel reads all C × H × W bytes of one image as channels and
produces one UINT8 score per output. This requires fewer than 16,384
input bytes and the usual convolution weight and SRAM limits.

The compiler compares tensor shapes, formats, quantization and allocation
sizes before publishing a sequence. It rejects incompatible links.
Read `input_formats` and `output_formats` in `plan.json` for the external
ports. For format 5 multiply each signed INT16 code by 2 to the power
of minus `fraction`. For format 2 subtract `zero` from each UINT8 code
and multiply by `scale`.

Give the application `models.region` and use `npu.json` as its declaration.
To override the application default in CMake, pass
`-DSUNSTONE_APPLICATION_<name>_NPU_DECLARATION=/path/to/npu.json`.
Clear the override with `-USUNSTONE_APPLICATION_<name>_NPU_DECLARATION`
when switching back to that application's default.
For fixed links, compile the generated `edges.c` once when present and call
`ss_npu_queue_open`. For links selected at runtime, omit `edges.c` and pass the edges from
`plan.json` to [ss_npu_queue_open_linked](../../include/sunstone_npu_queue.h).
Register the slots in order. Call `ss_npu_queue_register_sequence` only
for a job spanning multiple slots. A fused graph opens the queue with zero
sequences and submits its one handle. The minimum queued depth is two. Increase
`in_flight` if the application needs more. The plan maps ONNX names
to zero-based [slot, port] pairs. Supply every binding before submission
and acquire the handles before reading the outputs. For host execution,
put `tools/npu` on the Python path and call
`sequence.emulate(Path('network'), compiler, inputs)`. Inputs and results
are dictionaries of raw tensor bytes by name.

For C callers, `python3 tools/npu/bindings.py network > model.h` generates
named accessors for either importer. Register the slots into
`ss_npu_handle parts[NPU_MODEL_SLOTS]` in pack order. For example, this
producer runs one table image through an already registered sequence.
It borrows the horizontal line logits until the next submission.

```c
#include "model.h"

int table_rows(struct ss_npu_queue *q, const ss_npu_handle *parts, ss_npu_handle job,
               const float *image, struct ss_npu_tensor *logits)
{
    struct ss_npu_fence done;
    if (!npu_model_input(q, parts, "image", image, 3 * 360 * 300 * sizeof *image)) return 0;
    if (ss_npu_queue_submit(q, job, (struct ss_npu_fence){0},
                            SS_NPU_QUEUE_TIMEOUT_MAX_US, &done) != 1) return 0;
    if (ss_npu_queue_wait(q, done) != 1 || ss_npu_queue_acquire(q, done) != 1) return 0;
    return ss_npu_queue_release(q, done) && npu_model_output(q, parts, "h_on_logit", logits);
}
```

The input helper copies and marks every destination of a shared input.
On failure stop the example and follow the queue recovery contract.
A failed wait or acquisition leaves ownership with the queue.

## Supported inputs

| Compile arguments | Raw input | Raw output |
| --- | --- | --- |
| `convert DIMS... IN OUT` | Finite binary16 (`f16`) or signed `q0`–`q126` | Signed `q0`–`q112` from binary16, or `f16` from signed codes |
| `convert DIMS... u8 SCALE ZERO qF` | Affine byte or signed QF, either direction | Swap the formats for the reverse conversion. Use `i8` for signed bytes |
| `relu DIMS... F` or `relu DIMS... IN OUT` | Signed QF or a `convert` input | Same scale or a `convert` output |
| `add` or `sub` followed by `DIMS... [x DIMS...] [qY\|f16]` | Two finite binary16 tensors | Signed QY (default Q12) or binary16 |
| `mul DIMS... [x DIMS...] [qA qB qY]` | Signed QA and QB | Signed QY, defaults 13, 12, 12 |
| `mul-add` or `mul-add-rhs` followed by `DIMS... [qX qZ f16 qM qY]` | QX, QZ, finite binary16 | QY via QM, defaults X=13, Z=M=Y=12 |
| `add-mul-rhs DIMS... [f16 f16 qW qM qY]` | Two finite binary16 tensors, QW | QY via QM, defaults W=13, M=12, Y=11 |
| `sigmoid DIMS... [IN OUT]` | Finite binary16 (default) or QI | QO (default Q15) or binary16 for binary16 input |
| `tanh DIMS... [IN OUT]` | Finite binary16 (default) or QI | QO or binary16 for binary16 input (default) |
| `swish DIMS... [qI qO]` | QI (default Q13) | QO (default Q13) |
| `deep R C` | Q13, Q12, Q13 | Q10 ReLU of w × (x × z + w) |
| `expression INPUTS RANK DIMS... OP A [B] ...` | Equal-shaped finite binary16 tensors, operands numbered from zero | Last operation's binary16 result |
| `expression-f32 INPUTS RANK DIMS... [const SIZES...] OP A [B [C]] ...` | Binary32 operands, then optional constant buffers on compiler stdin | Binary32, or BOOL with `expression-f32-bool` |
| `expression-TYPE INPUTS RANK DIMS... [const SIZES...] OP A [B [C]] ...` | Signed and unsigned 8-, 16-, 32- or 64-bit integers or `bool` | Same type, or BOOL for a comparison |
| `bitcast FROM TO DIMS...` | Unquantized types with the same byte width, including `f64` | ONNX `BitCast` preserves shape and every bit, including NaN payloads |
| `cast FROM TO DIMS...` | Integer and boolean types above, plus `f16`, `f32` and `bf16` except with `i64` or `u64` | Same shape with new element type |
| `cumsum` or `cumprod` followed by `TYPE AXIS REVERSE EXCLUSIVE DIMS...` | `f32`, `i32`, `u32`, `i64` or `u64`, zero-based axis, two 0/1 flags | Same shape and type |
| `reduce-TYPE sum DIMS... to OUT_DIMS...` | Contiguous rows of `i32`, `u32`, `i64` or `u64` | One wrapping sum per row of the same type |
| `reduce-f32 OP DIMS... to OUT_DIMS...` | Contiguous rows, `sum`, `mean`, `max` or `min` | One binary32 value per row. Use `reduce` for binary16 |
| `expand TYPE RANK DIMS... OUT_DIMS...` | Packed tensor | Broadcast to the target shape |
| `slice TYPE AXIS START COUNT STEP DIMS...` | Packed tensor with a nonzero signed step | Selected elements of one axis |
| `softmax DIMS... [cols=N\|row]` | Binary16 rows | Binary16 probabilities |
| `softmax-f32 DIMS... [cols=N]` | Binary32 rows with optional negative infinity masks | Binary32 probabilities, zero for a fully masked row |
| `softmax-u8 DIMS... XS XZ [cols=N\|row] [u8 [q31]]` | Affine UINT8 rows | Binary16 or UINT8 probabilities (scale 1/256, zero point 0) |
| `softmax-i8 DIMS... XS XZ [cols=N\|row] [i8 [q31]]` | Affine INT8 rows | Binary16 or INT8 probabilities (scale 1/256, zero point −128) |
| `layernorm DIMS... IN_FL OUT_FL` | Signed fixed point, beta then gamma as binary32 on compiler stdin | Signed fixed point |
| `glu R C [I] O` | QI split along columns (default Q13) | QO with half as many columns |
| `matmul-i32` or `matmul-u32` followed by `[A ...] R K x [B ...] K C` | Two 32-bit matrices, or use `linear-i32` or `linear-u32` with the right matrix on stdin | Low 32 bits of each product sum |
| `matmul [B ...] R K C AF BF YF` | Two batched signed matrices [B,R,K] and [B,K,C] | Signed [B,R,C] |
| `floor DIMS...`, `exp DIMS...`, `sin DIMS...` | Binary16 | Binary16 |
| `gather R C N` | Binary16, N constant INT32 row indices on compiler stdin | N rows |
| `gather-axis [TYPE] AXIS RANK DIMS... [INDEX_DIMS...]` | `f16` by default, `f32`, `i32`, `u32`, `i64`, `u64` or `f64`, constant INT32 indices on stdin | Replace the selected axis with the index shape |
| `gather-i32 TYPE AXIS RANK DIMS... [INDEX_DIMS...]` | Same data types with runtime INT32 indices, or `gather-i64` for INT64 | Same shape rule as `gather-axis` |
| `gather-elements TYPE INDEX_TYPE AXIS RANK DIMS... INDEX_DIMS...` | Runtime index per result cell, matching dimensions outside the axis | Index shape |
| `gather-nd TYPE INDEX_TYPE BATCH_DIMS RANK DIMS... INDEX_DIMS...` | Runtime tuples in the last index dimension, matching batch prefixes | Index shape without tuple length, followed by unindexed dimensions |
| `scatter-elements TYPE INDEX_TYPE AXIS RANK DIMS... INDEX_DIMS... MODE` | Data, indices and updates. Updates match the index shape | Data shape |
| `scatter-nd TYPE INDEX_TYPE 0 RANK DIMS... INDEX_DIMS... MODE` | Data, index tuples and one update slice per tuple | Data shape |
| `resize W H C [OUT_W OUT_H]` | Binary16 NCHW image | Nearest neighbors, default 2× |
| `pad W H C [F [TOP LEFT BOTTOM RIGHT [CODE]]]` | Signed QF NCHW image (default Q13) | Crop or fill a constant border |
| `spatial-f32 MODE N C H W M OH OW KH KW SH SW DH DW TOP LEFT GROUP` | NCHW image. Use `conv` for live OIHW filters, `filter` or `filter-bias` for embedded FP32 data, or `max`, `avg`, `avg-pad` for pools | FP32 [N,M,OH,OW]. Only `avg-pad` counts padded samples |
| `maxpool W H C K S` | Finite binary16, NCHW batch one | Binary16 maxima in K × K windows |
| `maxpool-u8 W H C K S SAME SCALE ZERO` | UINT8, NCHW batch one | Maxima for valid windows (0) or SAME_UPPER (1), preserving codes |
| `mean-u8 W H C XS XZ YS YZ` | Byte image | One mean per plane, with exact centered integer sum up to 2²⁴ |
| `resize-u8 W H C OUT_W OUT_H SCALE ZERO` | Byte image | Nearest neighbor with floor rounding |
| `slice-u8 W H C START COUNT SCALE ZERO` | Byte image | COUNT planes from zero-based START |
| `mul-u8 W H C AS AZ BS BZ YS YZ [channel]` | Two images or one image and C gains | Rescaled products |
| `add-i8-q31 W H C AS AZ BS BZ YS YZ` | Two signed images | Integer rescaled sums |
| `mul-i8-q31 W H C AS AZ BS BZ YS YZ [channel]` | Two signed images or one image and C gains | Integer rescaled products |
| `avgpool-i8`, `avgpool-u8 W H C SCALE ZERO` | INT8 or UINT8 image | Average raw codes per plane, rounding ties away from zero |
| `depthwise-i8 W H C OW OH STRIDE LEFT TOP XS XZ YS YZ` | Signed 3×3 filters with stride 1 or 2, W ≥ 4 and at most one cell of padding per side | C signed planes |
| `depthwise5-i8 W H C OW OH STRIDE 0 0 XS XZ YS YZ` | Signed 5×5 filters with stride 1 or 2 on a padded input | C signed planes |
| `dot-i8 W H K OUT GROUPS XS XZ YS YZ` | K signed bytes per point, GROUPS is 1 or OUT | OUT signed planes |
| `lookup X XS XZ Y YS YZ DIMS...` | X and Y each `u8` or `i8` | Read 256 output codes from stdin in raw byte order |
| `avgpool W H C KW KH S I O` | Signed QI, NCHW batch one | Signed QO means in KW × KH windows |
| `concat-axis AXIS RANK DIMS... [DIMS...]` | One to eight binary16 tensors of equal rank | Join along the selected axis |
| `constant TYPE DIMS... [affine SCALE ZERO]` | No runtime input. Supply the packed output bytes on compiler stdin | One typed tensor |
| `concat-data TYPE SCALE ZERO MASK BYTES AXIS RANK DIMS...` | Bit i selects an embedded tensor. Supply their bytes in input order on stdin. Leave at least one live input | Equal-type join with constants |
| `concat-u8 SCALE ZERO AXIS RANK DIMS... [DIMS...]` | Byte tensors with a common scale and zero point | Join along the selected axis, preserving codes |
| `join-u8 YS YZ AXIS RANK XS XZ DIMS... [XS XZ DIMS...]` | One affine per source | Convert and join contiguous ranges |
| `sigmoid-u8 SCALE ZERO DIMS...` | Byte codes | Probabilities in steps of 1/256 |
| `transpose-u8 SCALE ZERO COLS RANK DIMS... OUT_DIMS... [blocks PLANES CELL]` | PLANES matrices with COLS columns of CELL bytes each. PLANES and CELL default to 1 | Transpose each matrix, then expose the requested shape |
| `concat W H LEFT RIGHT` | Two binary16 NCHW images, batch one, LEFT and RIGHT channels | One image with LEFT + RIGHT channels |
| `relative-shift H T` | FP32 [H,T,2T−1] | FP32 [H,T,T] |
| `reciprocal DIMS... F` or `reciprocal DIMS... f16` | Signed Q0–Q15 or binary16 | Saturated Q15 or binary16 |
| `linear R K N XS YS` | Signed INT16, scale XS | Signed INT16, scale YS |
| `conv W H IN OUT XS XZ WS WZ YS YZ [K PAD STRIDE [GROUPS [maxpool]]]` | One NCHW image of affine UINT8 codes | UINT8, OUT channels |

These byte commands also accept `-i8` for signed codes where shown with `-u8`.
The CLI reads exact little-endian tensor bytes. Q12 means a signed 16-bit
integer multiplied by 2⁻¹². Concatenate dense row-major operands in input
order. Use one to six positive extents for `DIMS...`, outermost
first on the CLI and innermost first in C. Pointwise kernels use 13-bit
width and height, 14-bit channels and one operation per higher-dimensional
slice. Their tiles hold at most 320 elements, with 7 bits per axis. ReLU
preserves the signed 32-bit scale position. For fixed-point Add and Sub
outputs, Y must lie in [−126,111]. For Mul the corresponding range for
Y − A − B is [−126,112].
These bounds keep scale and clamp calculations representable in binary32.

The ONNX sequence compiler accepts any axis order on packed byte tensors
of rank one to six. Each transpose exchanges two adjacent groups of axes.
Leading axes count independent matrices and trailing axes form one cell.
For example, swapping the two middle axes of [2,3,5,7] uses two matrices
of 3×5 cells, each seven bytes wide. More complex permutations need at most
rank minus one linked transposes. A forward row pitch must fit signed 28 bits.

For binary16 sums and differences, use `f16,f16,f16` in ONNX. The stream
processor rounds ties to even and flushes subnormals to signed zero.
Magnitudes of 65520 or more round to infinity. Keep results below that
threshold when the next operation requires finite inputs.

`expression` runs one shader. Use `add sub mul min max` with two operands
or `floor neg abs relu` with one. Number the results consecutively after
the inputs. For example, `expression 2 1 1024 mul 0 1 abs 2` computes
the absolute product of two vectors. Every value must contribute to the
result. Each step rounds to binary16 with ties to even, flushes subnormals
and zeros to positive zero and saturates at ±65504. The instruction
encoder accepts eight inputs, ten live values and 256 value indices.

For integer inputs up to 32 bits and FP32, `read` after the output
shape supplies a rank and dimensions for each runtime operand. For
example, `expression-f32 2 2 5 7 read 2 5 1 1 7 sub 0 1` subtracts a
seven-element row from a five-element column. The compiler reads
both directly. When operands need incompatible row widths, the
sequence compiler inserts explicit broadcasts.

For example, `expression-i16 2 1 8 add 0 1 gt 2 0` adds two eight-element
vectors with INT16 wraparound and compares each sum with the first input.
Each result byte is zero or one. Boolean expressions and casts treat any
nonzero byte as true.

Binary32 `isnan`, `isinf`, `isposinf` and `isneginf` inspect the raw
bits. Use `expression-f32-bool` to store the mask or feed it to `where`
to replace invalid values before arithmetic. Both alternatives execute.
Ordered comparisons with NaN are false. Inequality is true.
The emulator rejects NaN in ordinary arithmetic. FP32 remainder handles
NaNs, infinite dividends and zero divisors by returning NaN. For finite
nonzero results, `fmod` follows the dividend while `mod` and `floor-mod`
follow the divisor. An exact zero takes the dividend sign except for
`floor-mod`, which takes the divisor sign.

Integer `div` truncates toward zero. For a nonzero remainder, `mod`
takes the sign of the divisor and `fmod` takes the sign of the dividend.
All three operations require nonzero divisors. The quotient of `div`
must fit its type. The source emulator rejects violations. The device
runs a fixed number of steps per element and does not report arithmetic
errors. LiteRT `FLOOR_DIV` rounds down on signed 8-, 16- and 32-bit
integers. `FLOOR_MOD` also accepts signed 64-bit integers.

`expression-i64` and `expression-u64` pair two registers per value,
allowing five live values. Both support comparisons, `where`, `min`, `max`,
`add`, `sub`, `mul`, `and`, `or`, `xor`, `not`, `div`, `mod` and `fmod`.
Casts between INT64 and UINT64 preserve both words. Widening to either
type requires a single packed input image.
Floating-point casts to integers truncate toward zero, map NaN to zero
and saturate at INT32 limits (UINT32 for a UINT32 destination). Narrow
stores then retain the low 8 or 16 bits. Conversion to bfloat16 rounds
ties to even and excludes 32-bit integer sources to avoid double rounding.

`dot-i8` reads OUT filter rows from stdin. Pad K signed weights to a
multiple of 16 bytes with zeros. Append four little-endian INT32 words
to each row, in order, for the Q31 multiplier, signed shift, bias minus
XZ times the sum of the weights, and a reserved zero. The compiler
checks the accumulator range including the shift before emitting code.
Both depthwise commands use the same trailer. Before appending it, pad
each filter on the right and bottom with zeros. Store 3×3 as four rows
of four bytes and 5×5 as six rows of eight bytes. For 3×3, OW and OH
determine trailing padding. For 5×5 the importer adds any missing border
once with `windows-i8` and a 1×1 window. Both use XZ for input padding.
Append `out-u8` to either depthwise command or `dot-i8` to store unsigned
bytes. Supply YZ in unsigned coordinates. To convert signed codes without
changing the represented values, keep YS and add 128 to the signed YZ.

The stream processor converts between binary16 and signed codes with one
power-of-two scale. It rounds ties to even, saturates signed results and
flushes half subnormals to zero. The limits keep the scale normal and the
largest scaled finite half representable in binary32.

For Sigmoid, Tanh and Swish, fixed-point input and output positions
are independent from 0 through 15. For example, `sigmoid 16 176 f16 q12`
takes binary16 and `swish 16 176 q11 q13` takes signed Q11.
The ONNX importer accepts Swish with unit alpha or `x * Sigmoid(x)`.

For Add, Sub and Mul, specify both shapes separated by `x` when they
differ. Missing and singleton dimensions broadcast from the right. A row that fits one
seven-bit tile can be loaded once into the stream processor and reused
for the entire image. For [one scalar per row](../../docs/npu-conformance.md#row-broadcasts),
the image shader reads column zero and reuses its first lane across
each vector. Both operand orders work. The same shader broadcasts across
adjacent crossed axes in one launch per outer slice. The shader converts
through signed INT32, so Add and Sub require Y ≤ 14 and Mul requires
Y − A − B ≤ 0 on this path. Binary16 outputs and other shapes and
scales use a launch per common contiguous slice, down to one element for a
broadcast on the innermost axis. All paths read packed inputs without expanding them.

Floor, Exp, Sin and Reciprocal pack elements into an image with 16-bit
width and height. A second dispatch handles a short final row when needed.
Both ports keep the original shape. The tensor byte count must fit 32 bits,
and the device must have room for the page-rounded allocations.

`exp` and `sin` use the same shaders as the ONNX importer. On 3-1 they
matched an [independent math reference](../../docs/npu-conformance.md#finite-binary16-inputs)
for every finite binary16 input, with saturation and subnormal flushing.
Use `exp-reference` and `sin-reference` only to compare against the
original SDK binaries. For the original Sin, `emulate` predicts the SDK
simulator by default. Use `npucc emulate --device-sin graph.nb` or
`NPU_SIN_DEVICE` with `npu_emulate_with_sin` to model the A733 rounding
of the two Sin factors. That choice has no effect on the new shaders.

Gather uses a separate row for each index and batch. The flattened width,
the input row count times the batch count and the output row count times
the batch count must each fit 16 bits. The CLI accepts zero-based axes and
scalar or shaped indices. Negative indices count from the end. Invalid
constant indices fail compilation. For a bad runtime index the shader
selects a safe address before loading and clears that result row. Valid
ONNX inputs must stay in range.

GatherND and GatherElements take two runtime inputs with the same data and
index types as Gather. If a batch of input or output rows exceeds the
16-bit image height, the shader addresses each row as a separate plane.
Image widths still use 16 bits. Each tensor must fit a 32-bit byte count.
GatherND checks each coordinate before forming the
row address. A bad tuple clears its entire slice. GatherElements clears only
the affected cell. Its INT64 indices need two image columns per data column.
The ONNX importer crops smaller non-indexed extents before GatherElements.

ScatterElements and ScatterND take `f32`, `i32` or `u32` data and updates
with `i32` or `i64` indices. Each output word starts with its original
value. The shader scans the selected axis or the list of tuples in order,
skipping out-of-range indices. ONNX requires unique targets for `none`.
For duplicates use `add`, `mul`, `min` or `max`. Integer arithmetic wraps.
Floating reductions exclude NaNs. Addition and multiplication flush
binary32 subnormals to zero.

Resize maps each output coordinate x
to floor(x × input extent / output extent). Width and height use 16 bits.
Each image must fit a 32-bit byte count. ONNX Resize accepts one NCHW
image with `--formats f16,f16`, asymmetric coordinates and floor rounding.
Supply constant sizes or scales that select the same pixels as those sizes.
Pad defaults to a one-pixel zero border on a
single image. Negative counts crop. Top and left range from −15 to 16
because the NN reads at signed five-bit offsets. Both input and output
spatial dimensions must fit 13 bits. Eight cores encode up to 2,040
channels. The CLI takes a signed INT16 fill code. The ONNX importer
rounds a constant fill to the nearest code at the selected position
(ties to even) and rejects overflow.

CumSum and CumProd scan a fixed axis in order, starting at the far end
for reverse scans. Exclusive scans store the accumulator before each
operation, starting with zero for sums and one for products. Integers
wrap at the declared width. Floating-point scans use sequential binary32
arithmetic with subnormals flushed to zero. Negative axes are valid.
A private scalar axis input can select among all fixed scans at runtime.
Supply a valid axis. Binding it at compile time avoids computing unused
prefixes. The importer widens half and bfloat16
inputs to binary32 and rounds each output once.

Softmax and LayerNormalization reduce the final axis by default. They
preserve shape and process up to 64 rows per block, with up to 8,191
columns. For Softmax, `cols=N` reduces each contiguous group of N values.
ONNX before opset 13 reduces the suffix starting at the requested axis.
Newer opsets require trailing singleton axes for a contiguous reduction.
The `row` option flattens the output to [1, elements] and reduces once.
Softmax and LayerNormalization reuse scratch across independent row groups.
LayerNormalization accepts Q1–Q15 inputs and Q1–Q31 outputs. GLU takes
Q0–Q15, up to 8,191 rows and an even number of columns up to 8,190.
When its halves cannot use aligned SRAM slices, the stream processor
reads them directly using the input row pitch.
See [measured coverage](../../docs/npu-conformance.md) for hardware results.

For inputs x, z, w the chains compute (x × z) + w, w + (x × z) and
w × (x + z), respectively. The first operation rounds ties to even
and saturates to signed QM before the second operation. Mul uses the
same scale limits as a standalone Mul. For Add after Mul, both Y and
Y − M must lie in [−126,111] so the two multipliers stay normal and
the sum stays finite in binary32. The two passes use the last axis as
columns and combine all outer axes into rows. Each count must fit 13 bits.
The graph ports retain the original shape.
The compiler rounds the intermediate allocation up to 256 bytes, keeping
logical strides unchanged. It rejects chains that cannot fit the intermediate,
the 96 KiB reserved region and the image cache in 512 KiB of on-chip SRAM.
For ONNX list x, z, w, the intermediate and the output in that order.
The CLI defaults correspond to `--formats q13,q12,f16,q12,q12` and
`--formats f16,f16,q13,q12,q11`.

For ONNX Sigmoid, Tanh and Swish use `--formats f16,q15`, `f16,f16` and
`q13,q13` respectively. Express Swish as x × Sigmoid(x).

For ONNX MaxPool use `--formats f16,f16` and a 2×2 or 3×3 window.
AveragePool takes `--formats qI,qO` and a window up to 15 per axis
with at most 192 taps including padding to groups of nine. Both use
stride one or two on both axes, no image padding, unit dilation and
floor output sizes. GlobalMaxPool and GlobalAveragePool use the full
image as the window under the same limits. This single-kernel mode
returns pooled values. Use a typed sequence for indexed MaxPool,
MaxUnpool or LpPool.

With `--calibrate images.npy`, AveragePool and GlobalAveragePool use
affine UINT8 images. Each window axis can span 1 to 7 pixels. Stride,
padding and dilation follow the rules above. A depthwise filter uses
code 255 for every tap and zeros outside the window. The input image
and compressed filters must fit the convolution cache. The compiler
calibrates the actual means and quantizes each stage separately, even
with `--fuse`. An SDK export that collapses consecutive averages into
one reduction can skip intermediate rounding and saturation.

With `--formats qI,qO`, AveragePool rounds the reciprocal of the window area to a signed byte
with up to twelve fractional bits. Powers of two use a unit tap with
an exact shift. The combined right shift I + tap position − O must
be between 0 and 126. The device rounds the sum once to nearest even
and saturates to INT16. For example, a 3×3 average uses 114/1024 per
tap. Average pooling takes up to 2,040 channels. A maximum needs no
filter stream and takes up to 16,383 channels. Each spatial
axis must fit 13 bits. The coefficient cache must fit 416 KiB.

For Concat, give one shape per input, outermost dimension first. For
example, `concat-axis 2 3 2 3 5 2 3 7 2 3 2` produces [2,3,14].
All dimensions outside the selected axis must match. Use the same
`f16` or `qN` format for every floating-point port. Byte tensors must
agree on signedness, scale and zero point. The compiler
copies each contiguous run directly to its output offset and advances by
the full output stride between runs. An active row pitch has 28 signed
bits and an active plane stride has 28 unsigned bits. The compiler
splits long runs and groups of more than 8,191 planes into multiple
launches. The ONNX sequence planner splits wide joins into ordered
groups. The short CLI form joins two NCHW images along
the channel axis.

The [relative shift](../npu-relative-shift-fixture.py) takes `--formats f32,f32`.
The pad shader uses groups of four columns by two rows. T must be even.
Two copies of a T × T tile must fit in each half of 416 KiB of SRAM.
H must fit the transpose plane field, and pool offsets must fit 32 bits.
Unquantized FP32 ports are available for shader and transpose graphs.

### Dense projection

The board application supplies quantized weights and scales to
`npu_projection`. The library emits two hardware transposes around a 1×1
kernel. The CLI takes parameters on stdin in this order.

1. INT8 weights in N output rows of K input features each.
2. One INT32 bias per output, in units of XS × channel scale.
3. One positive binary32 weight scale per output. The combined multiplier
   XS × channel scale / YS must round to a normal binary32 value below 2.

The host accepts float32 MatMul with constant weights and an optional Add,
or Gemm with an untransposed input. It folds alpha and beta into the
parameters. Supply a scalar bias or one value per output. For constant weights stored as [N,K], use a
Transpose before MatMul or set Gemm transB to 1. Both layouts compile
to the same projection with no runtime weight transpose.
Use `--calibrate rows.npy` with float32 samples shaped [M, K]. Supply
`--weight-scales scales.npy` to preserve the original channel steps.
Otherwise [calibration](quantize.py) derives them from per-channel peaks.
K and N each range from 1 through 8,191. The compiler uses a single
NN pass when both transposed matrices and the compressed kernel cache
fit in 416 KiB of SRAM, including scratch space and burst padding.
For larger projections the compiler splits rows and groups output channels
into banks. Each strip reuses the same encoded banks. Each dot product
covers all K features before rounding. The load window starts at 8 KiB and can
borrow the store scratch space up to the input ring size. A row too
wide for double buffering splits into column tiles.
The 8×512 by 512×512 projection uses three load tiles of 3, 3 and 2 rows.

For two runtime operands use `matmul [A ...] R K x [B ...] K C AF BF YF`
or `matmul-relu` with the same arguments. The compact form in the table
uses matching batches. Up to four batch axes broadcast from the right.
ONNX uses `--formats qA,qB,qY` with signed 32-bit positions.
The descriptor stores the combined right shift A + B − Y. A normal
binary32 multiplier no larger than one allows shifts from 0 through 126. The channel fields allow R and K through 16,383. The 16-bit
byte stride allows C below 32,768 if folding the matrix into up to four
equal rows brings the width below 8,192. The compiler can fold adjacent
left matrices into one operation when they share a right operand.

### Convolution

For a single convolution, append `K PAD STRIDE` to `conv` or `conv-i8`.
The defaults are `3 0 1`. Use a square kernel of size 1, 3, 5 or 7,
stride 1 or 2 and zero padding up to half the kernel width per side.
Pass one value or `TOP,LEFT,BOTTOM,RIGHT` for `PAD`. The ONNX importer
resolves `VALID`, `SAME_UPPER` and `SAME_LOWER` independently on each axis.
Each output extent is ⌊(input + before + after − K) / STRIDE⌋ + 1.
The input and the output before stride reduction each use 13-bit axes.
The compiler accepts up to 16,383 input and output channels, subject to
per-bank storage in [conv.h](conv.h). Ordinary per-tensor UINT8 filters
can split across output channels. A pointwise filter used on one spatial
tile can stream coefficients through a small staging area.

The A733 has 512 KiB of on-chip SRAM. The SDK reserves the first 96 KiB
for image streaming, leaving 416 KiB for explicit images and filter caches.
An external image may be larger. The engine can refill two tiles from
DRAM, including the filter halo on every channel. A private result passed
through an SRAM ring needs room for every live byte. [The planner](vision.py) chooses where a chain writes
out an intermediate. It compares the read and write cost with reloading
filters and recomputing the rows shared by neighboring bands. It keeps
the cheapest plan up to each cut. For filters through 7×7 and standalone
maxima in a private chain, including a chain inside a branch, each band
works backwards from the final rows through the stride and receptive field.
Only image edges receive padding. If both images fit but a private
pointwise filter bank does not, the planner can keep the images whole.
It divides the output channels at the hardware's existing input passes.
Each group writes separate planes. The C encoder checks that both live
images and each group of filters fit before publishing the result.

For UINT8 convolution followed by 2×2 max pooling, append `K PAD 1 1 maxpool`.
The NN computes every convolution result, then keeps the largest code
in each non-overlapping 2×2 window. An odd final row or column drops out.
For an overlapping 3×3 maximum, use `maxpool3` instead. Its stride is
two and SAME_UPPER extends the trailing edges first. Convolution stride
two alone keeps the upper left result of each window.

For ONNX, follow a stride-one ungrouped UINT8 Conv with optional Relu
and MaxPool. Use either pooling mode above. Calibration derives the output range from pooled
windows. With `--affine`, Relu needs an output zero point of zero so that
UINT8 saturation clips negative results. Only private intermediates can
be folded into the same operation.

For depthwise UINT8 append a group count equal to both channel counts,
or set ONNX Conv `group` to that count. Supply [OUT, 1, K, K] weights.
Each filter reads one input plane. The hardware requires a spatial
filter in depthwise mode, so the compiler centers 1×1 filters in 3×3
zero filters and pads the input by one pixel.

Pass each scale and zero point in input, weight, output order. Feed `compile conv`
OIHW bytes followed by one little-endian int32 bias per output in units of
XS × WS. All scales are positive. The binary32 product must be normal and
the combined multiplier (XS × WS) / YS must be normal and below 2. The
encoder rejects kernels that could overflow the accumulator. UINT8 weight
offsets wrap modulo 256 in the compressed stream. The zero point recovers the
original unsigned codes. For ONNX Conv, use
`--affine XS XZ WS WZ YS YZ` with [inline float32 weights and biases](../npu-conv-fixture.py).
The importer rounds to nearest even and rejects unrepresentable codes.
For a single UINT8 convolution or the two-stage network, use
`--calibrate images.npy` to derive tensor scales from finite float32
NCHW training images. Each range includes zero. The importer sums products
in height, width, channel order in binary32. Other reduction orders can
change the last bits of a scale. Use explicit scales to reproduce a deployment.

For INT8 use `--affine XS XZ YS YZ`. The importer derives a symmetric
weight scale per output. For two independent valid 3×3 convolutions supply both sets
of arguments in graph order. The CLI uses `conv-i8`, `dual-i8` and `dual-u8`.

For the [two-stage fixture](../npu-two-stage-fixture.py) use `subsample2`
with the same two argument sets as `dual-u8`. The padded stride-2 stages
apply ReLU and feed the first output directly into the second convolution.
Each stage halves width and height, rounding up. Each input needs at
least three rows and columns. The first input, intermediate and
larger of the two kernel caches must fit together in 416 KiB.
Both output zero points must be zero
and the shared tensor must have the same scale on both sides.

## Compile the Mimus encoder

[mimus.py](mimus.py) emits `npu_graphs.region`, `npu_layers.region` and
`npu.json` for [the pinned Mimus application](../../apps/mimus/source.json).
The CPU still handles feature extraction, positions, the output head and
decoding. The compiler emits 16 layers of entry projections, streaming
attention, output projection and gate, temporal convolution and final
feed-forward blocks, plus a folded subsampler. Only query blocks with at least one
valid row run attention. Slots share read-only graph bytes.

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
option for additional utterances. The valid rows of the first 128-row tile
determine the weight steps. All windows contribute to activation ranges
and attention mask constants. Calibration excludes unused tile rows but
keeps the temporal convolution's 15 zero rows at each end.
Include long speech so the running attention sum sees multiple tiles.
Subsampling uses the deployed fixed-point formats.

```sh
python3 tools/npu/mimus.py build --npucc "$cc" --loader "$loader" \
  --models base.mimus overlay.mimus --calibration calibration.json --output package
"$cc" inspect package/npu_graphs.region
```

The default schedule keeps channel-major data through elementwise Swish
and straight from the temporal filter into the projection. Each pointwise
filter sees 64 by 2 positions in one tile. The three attention projections
share one normalized input. Q and V transpose each head during export.
K already has the required frame order. The context projection reads each
head in channel order during import. Attention reads the position matrix
with a 190-code row step and uses one factor per query directly in SRAM.
Tensor layout at graph boundaries,
coefficient order and rounding stay the same. For a byte comparison against the deployed
pack, pass `--reference-layout` to `mimus.py build` or directly after
`npucc compile` for an encoder block. The emulator checks the entire
regenerated graph in either layout.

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
covers the subsampler and limits the CLI's dense graph size.
`NPU_PROJECTION_BYTES` (431,624) covers a single-pass dense projection.
`NPU_SMALL_BYTES` (11,744) covers the small board examples.
A zero return means there is no usable graph. The emulator reuses one
`npu_workspace` (4,247,292 bytes on the tested host). For fused image graphs the CLI grows host scratch to fit the larger of
the encoded graph and its live tensor storage. This does not enlarge
the embedded workspace. Keep these buffers disjoint and off small task stacks. Keep the compiled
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
CLI without stdio. After the output buffer, pass `NPU_ENCODER_NATIVE` for
normal use or `NPU_ENCODER_REFERENCE` for the deployed layout. Then supply
the operation name, fractional positions in CLI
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

### Rebuilding the published LeNet classifier

With the [two LeNet files](../../docs/npu-conformance.md#lenet)
installed, run the following from the repository root.

```sh
python3 tools/npu/lenet.py --compiler "$compiler" "$graph" rebuilt
"$compiler" emulate rebuilt/logits.nb < "$input" | "$compiler" emulate rebuilt/softmax.nb
```

Use the path to `npucc` for `compiler`, the published `lenet.nb` for `graph`
and the sample `lenet.dat` for `input`. The rebuild extracts the four quantized
banks from the pinned graph. It fuses the first two convolutions with max
pooling and flattens both dense layers into pointwise convolutions. All
three intermediate images fit in SRAM. The two native graphs share a
ten-code UINT8 tensor with the original Softmax scale and zero point.
The [host replay](../../docs/npu-conformance.md#lenet) describes
the reference outputs.

### Rebuilding the published ShuffleNetV2 filters

[ShuffleNetV2](shufflenet.py) can recover the 60 quantized filter banks
from the pinned binary. Extraction checks the graph digest. Compilation
then needs only the editable NumPy archive and the model recipe.

```sh
tool=tools/npu/shufflenet.py
fixture="${SUNSTONE_CACHE:-$HOME/.cache/sunstoneos}/inputs/npu-board/session-fixtures/fixture_3"
python3 "$tool" extract "${fixture}_model_0.bin" filters.npz
python3 "$tool" compile filters.npz stages
python3 "$tool" fuse stages classifier.nb
npucc emulate classifier.nb < "${fixture}_input_0.bin" > result
cmp result "${fixture}_reference_1.bin"
python3 tools/npu-conformance.py replay --shuffle-stages classifier.nb
```

To pin a particular build, pass `--compiler PATH` before the subcommand.
For bank i, `wi` stores UINT8 OIHW weights and `bi` stores INT32 bias in
accumulator units. `convi` holds group count, stride, padding and the
input, weight and output zero points. `multiplieri` stores the combined
binary32 scale. Many scales give the same ratio. The original training
weights and calibration samples remain unknown.

The 60 banks produce 61 stages because one depthwise filter needs two
slices. `fuse` emits one graph. It reuses external storage after the
last read, alternates adjacent images between the ends of SRAM and
writes each branch into its own interleaved channels where possible.
The C compiler rebuilds each descriptor and checks that an earlier
operation wrote each input. See the
[board comparisons](../../docs/npu-conformance.md#rebuilt-shufflenetv2).

For per-stage debugging, pass the directory to `replay --shuffle-stages`
or use `python3 "$tool" pack stages models.region` for separate submissions.
The latter needs application code to rearrange channels. Rebuild the
directory when the compiler changes how filters are grouped.

The [legacy interpreter](legacy.c) also executes the published UINT8
ShuffleNetV2 graph. It verifies the [catalogue](../npu-fixtures.json)
SHA-256 because some older command flags are still unknown. It reads the
actual coefficients and descriptors, checks the order of reads and writes
in the memory pool and circular SRAM, then evaluates the graph using the
same workspace. It polls for cancellation between operations and output
channels. The host build also emulates the pinned [LeNet classifier](../../docs/npu-conformance.md#lenet).
The host CLI also emulates the [MobileNet](../../docs/npu-conformance.md#mobilenet)
and [Inception](../../docs/npu-conformance.md#inception) SDK classifiers
and planar UINT8 filter chains that keep each complete intermediate in
SRAM. These can include depthwise pooling and a dense projection encoded
as a square filter. Each pass must consume the preceding tensor in full.
For packed residuals, `inspect` and `emulate` share the device loader's
checks on padded channels, live SRAM and row coverage. Other legacy binaries are
rejected. For the container-free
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
