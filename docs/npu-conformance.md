# NPU output conformance with the SDK simulator

The physical A733 NPU and source emulator each matched all 84 SDK simulator
jobs. Four rebuilt graphs cover 79 jobs (20 base cases, 55 single-line
changes and four repeats). The five remaining inputs matched through
both the published ShuffleNetV2 graph and a [rebuild from quantized
filters](#rebuilt-shufflenetv2). The original floating-point model is unavailable.

## Pose estimation

On 3-1 a SunstoneOS application submitted each complete [MoveNet
model](sources.md#image-classifier-references) as one linked job. Resize
the NASA portrait to 192² for Lightning or 256² for Thunder using Pillow
bilinear RGB. Compare the 17 triples of FP32 coordinates and confidence
against TFLite Runtime 2.14.0 `BUILTIN_REF`. All 204 bytes matched in each
[run](evidence/npu.jsonl). Times span submission through fence release.
Each row is one observation. Pool sizes come from the runtime planner.

| Model and change | Graphs | Pool | Time | Run |
| --- | ---: | ---: | ---: | --- |
| Lightning baseline | 360 | 116 MiB | 207.157 ms | `1798606003935390462-f4e7d241` |
| Lightning direct depthwise reads | 312 | 46 MiB | 219.472 ms | `1798606274127533668-e637dc0f` |
| Lightning shared reads and fixed links | 305 | 28 MiB | 183.323 ms | `1798607015035949538-c1203c9e` |
| Lightning with shared expressions | 293 | 26 MiB | 183.115 ms | `1798615688041924721-3ffe8010` |
| Thunder with direct broadcast reads | 296 | 52 MiB | 537.251 ms | `1798608200642422195-7191eb99` |

For the 293-graph run we built the host compiler from source with
an empty home directory and cache. The LiteRT importer used the
standard Python dependencies. The emulator and board matched all
204 reference bytes. The same build reproduced the ONNX detector's
four files byte for byte. Neither build used a container or the SDK.
The instruction emulator later replayed both the 293-graph Lightning and
296-graph Thunder packs. Each matched all 204 reference bytes on that
portrait, including execution through byte lookups and bilinear resize.
The 2 MiB saving is measurable. These individual timings establish
no speedup. One photograph checks arithmetic and wiring only.

## Document layout

Bind the [table detector](sources.md#image-classifier-references) input
`image` to [1,3,360,300] and compile with fusion. On a synthetic
three-column, seven-row RGB table in [0,1], the host emulator and ONNX
Runtime 1.32.0 agreed on the signs of all 200 separator logits. Absolute
differences reached 0.002211 for logits, 0.000606 for offsets and
0.000015 for features. In a separate replay of 132,000 final attention
scores, rounding the FP32 product before addition reproduced native
arithmetic. Fusing each multiply and add reproduced ONNX Runtime with
graph optimizations off.

The first partitioned run hit the one-second job deadline. The watchdog
restored ROM access. Four ScatterND grids changed only one coordinate.
Searching just that axis cut the largest search from 265,420,800 to
1,474,560 comparisons. The original timeout did not identify the job.

With automatic channel partitioning and axis updates, [run
1798612937908851186-35c02333](evidence/npu.jsonl) on 3-1 completed
298 graphs in 4.734 s. The slowest took 373 ms. The planned pool was
174 MiB, down from the original 332 MiB. All 3,456,000 feature values
matched host emulation bit for bit. Of 400 head values, 399 differed
from emulation. All five buffers met the preset absolute tolerances
against both references. Maximum errors against ONNX Runtime were
0.003103 for logits (limit 1/256), 0.000602 for offsets (1/1024) and
0.000015 for features (1/32768). All 200 decisions agreed. This single
page checks execution and numerical agreement only.

On the same page, [run 1798635677872931011-0dec1716](evidence/npu.jsonl)
took 3.779 s. A single FP32 activation now feeds four product columns,
and four pointwise filters share each vector of input pixels. The set of
graphs and links stayed fixed. Only 28 biased products and seven spatial
shaders changed. All 400 head values matched the original board result
bit for bit, and all features still matched emulation.

Instruction replay of the same 298 graphs also matched all 3,456,000
feature values from graph emulation. Against that emulator, 399 of the
400 head values differed.
Maximum absolute differences from ONNX Runtime were 0.003046 for logits
and 0.000659 for offsets, rounded up. All 200 decisions agreed.

On the same page the host emulator released each intermediate after
its last reader. Peak resident memory fell from 204,448 to 82,464 KiB
with identical hashes for all five outputs. Streaming each graph to
the pack preserved all four compiled files byte for byte. It cut peak
Python allocations during packing from 5.72 MB to 0.14 MB, with little
effect on peak memory for the entire compile. Reading graph ranges directly
avoided writing 4,663,964 bytes to temporary files. Reading the index once
and reusing a buffer for the largest graph cut peak resident memory of
`npucc inspect` from 6,836 to 2,100 KiB for the 298-graph pack. Its summary
stayed identical.

On 3-1 [run 1798608824567376555-7f1b7c7a](evidence/npu.jsonl) timed a
single 1×1 FP32 projection from 32 to 64 channels over 4×150 pixels.
The scalar, vector, vector and scalar paths took 25,967, 3,937, 3,922
and 25,939 µs respectively. Both outputs matched a matrix product plus
bias on exactly representable inputs. The same run reversed rows 5, 3
and 1 of a [2,6,5] tensor on UINT8, INT16, FP32 and INT64. All 450 bytes
matched. Both thermal checks were clear.

## Host comparison

The December 30 results use ONNX 1.24.0's 1,575 original node cases with
NumPy seed 0, excluding generated function expansions. Each case used
typed sequence compilation with fusion. Check the output shapes and
scalar flags, compare integers exactly and use each case's tolerance
for floats. Refreshing the affected cases raised matches from 1,173 to
1,487. The compiler rejected 82 cases. Both TreeEnsemble and all five
Col2Im cases matched. All seven numeric `TfIdfVectorizer`
cases matched, including skipped tokens. All ten original `Unique` cases
passed, including declared output lengths. For variable outputs compare
the returned shape and values, allowing spare capacity in the device
buffer. All 11 NonMaxSuppression cases matched through both emulators.
All eleven LogCumSumExp cases passed, including NaN prefixes. Four BF16
attention cases and two inverse DFTs exceeded tolerance. Rounding after
each BF16 partial sum reproduced the attention references. We keep the
wider accumulator. The inverse DFTs returned exact zeros where the fixture
had residuals up to 1.91 × 10⁻⁷. The corpus includes training and text.
These counts do not measure parity with the SDK.

The pinned rule generator names 122 standard ONNX operators among 130
aliases. The node cases include a match for 121 of them. For MaxRoiPool,
the two native emulators and the pinned simulator agreed on 32 FP32
results for a 1×4×6×7 input and two 2×2 pooled regions. This checks
one example per name at minimum. It does not cover every combination
of types, attributes or shapes.

Seven names among the rejections also occur in those SDK rules. The
unresolved Dropout and BatchNormalization cases request training.
Equal uses strings and Identity exposes sequence or optional ports.
Pad and Slice have live controls. Binding those controls explicitly
produced the correct empty shapes and preserved a live sibling output.
The two mixed-type Pow graphs failed SDK export. These gaps give little
evidence of missing deployable SDK workloads. Prioritize graph inputs,
operator combinations and actual device placement on exported models.

On 479 binary64 inputs per function, shader replay differed from NumPy
by at most one ULP for Exp, Log and Log1p and two for Expm1. These are
observations on the sample. Each required 1,334 to 1,657 dispatch graphs.
Binary64 Erf matched Python's math.erf within 2.45 × 10⁻¹⁴ absolute error
on 36 inputs including the split at 2.25, signed zeros and subnormals.
It required 3,667 graphs. GeGLU passed the ONNX double case.
Integer scatter means matched exact floor division even at both ends of
the signed and unsigned 32-bit and 64-bit ranges.

Binary replay of the fused MobileNetV1 pack reproduced all 3,003 scores
from the three board inputs. For another build, replay and graph emulation
agreed at all 72 stages on each input. That build differed from the fused
scores in 53 positions. Only the fused comparison uses board results.

An independent decoder checked six blocks in each of eight packed weight
formats, including subnormal scales. Separate checks compared live DFT
axes with NumPy and five batched gather and scatter cases with LiteRT.

All 143 Cast, CastLike, QuantizeLinear and DequantizeLinear cases matched.
Separate checks covered 14,206 values near rounding and range boundaries,
including binary64, FP8 and FP4. Compare NaNs by class. The pinned compiler
rejected four unquantized input probes for INT2, INT4, FP4 and FP8.

Check the decoded tensor descriptors with
[`npu-nbg-census.py`](../tools/npu-nbg-census.py) before comparing an
export with its source. With the pinned compiler's float32 export,
a 2×3 DOUBLE-to-FLOAT Cast reported FP32 input in `nbg_meta.json`.
The binary consumed 12 bytes of FP16. A UINT64 product used INT32 ports.
Both graphs decoded, but only the Cast passed the loader. Decoding
alone does not establish that a graph can run.

Of 13 previously rejected ONNX node cases, the pinned compiler imported
only `test_mod_mixed_sign_float64`. Its binary consumed 12 bytes per
six-element operand instead of the source's 48. On [3-1](evidence/npu.jsonl)
(`1798632961038462815-057253ed`), native floor and truncating remainders
matched all 512 bytes from NumPy for 32 binary64 pairs, including signed
zeros, infinities, subnormals and the maximum finite exponent gap. NaNs
were canonicalized. The 94 graphs and 153 links took 853 µs in one run.
That time has no same-precision SDK baseline.

For 37 further unresolved cases, choose one inference example per
operator, input type signature and output count, excluding the earlier
inputs. The pinned ONNX importer refused 34. It imported the opset 19
inverse DFT and two integer-base, floating-exponent Pow examples, but
none exported to a binary. This leaves gaps in ONNX support. It does
not establish equivalent coverage of all inputs accepted by the SDK.

The native compiler built all twelve small source graphs that produced
SDK binaries in this comparison. With one input set per graph, native
emulation matched 184 elements across 16 outputs. Compare integer values
exactly and floats with absolute tolerance 10⁻⁶ and relative tolerance
10⁻⁵ against LiteRT or independent NumPy calculations. The largest absolute
error was 4.77 × 10⁻⁷ in local response normalization. Three SDK binaries
(multiple activations, TopK and the narrowed product) initially failed OS
admission. See the [updated hardware results](#streaming-and-layout).

On 3-1 the same twelve native builds ran together as 128 linked graphs.
[Run 1798623509231288568-9cd4dd2f](evidence/npu.jsonl) returned
`recognition-failed` because the application required byte equality with
emulation. Two LogSoftmax values differed by one FP32 rounding step and
twelve normalized values by at most two. The saved outputs met the
independent tolerances above. [Run 1798623692535502163-4eb7861d](evidence/npu.jsonl)
applied those criteria on the board. All 184 values passed in 429 µs
with a maximum absolute error of 9.54 × 10⁻⁷. The compiled pack was
unchanged and the two physical runs produced identical 760-byte results.

Replaying the same binaries through the host instruction interpreter and
NumPy views of the 38 transfer descriptors matched all 184 values within
those tolerances. Of 90 shader stages, 89 matched graph emulation exactly.
One intermediate FP32 value differed by one rounding step.

For LiteRT Conv3D the pinned export wrote two FP32 zeros to the bias
offset of its data file. The input model supplied 2.25 and −0.5. To
reproduce, reshape FP32 integers −32 through 27 to [1,3,5,4,1] and 16
evenly spaced weights from −0.75 to 0.75 to [2,2,2,1,2]. Use VALID
padding and unit strides. On [3-1](evidence/npu.jsonl)
(`1798635615295287680-5de50b5f`), all 48 native outputs matched LiteRT
within the tolerances above. None of the SDK outputs did. They matched
the simulator exactly and differed from native by the missing channel
biases within 0.000004. Keep the bias. A second volume with SAME padding,
stride two, depth dilation and ReLU passed native instruction replay.
Replaying the SDK binary through shared scratch memory and packed FP32
dot products matched its simulator on 48 of 48 within tolerance, 37
bitwise. The maximum absolute difference was 3.82 × 10⁻⁶.

On [3-1](evidence/npu.jsonl) (`1798637472138982006-ed19ddf6`), two calls
to LiteRT Soft-NMS and Unique matched all 216 bytes from the 2.14
interpreter without delegates. At IoU threshold 0.5 and sigma 0.3, the
first call reordered two scores and kept three boxes. The second kept
none. The number of distinct integers changed from four to eight.

Instruction replay matched two consecutive LiteRT 2.14 calls to single-step
RNN and both sequence layouts within 1.79 × 10⁻⁷ absolute error. The pinned
importer failed shape inference for single-step and batch-first RNN.
[Run 1798654120116000901-17d932f1](evidence/npu.jsonl) supplied the previous
reference state to the time-first ReLU sequence on 3-1. All 24 outputs,
eight next-state values and 16 scores from four ONNX trees matched exactly
in one 89 µs job. The trees took both missing-value branches on NaN.
[Run 1798653685342113509-38e582db](evidence/npu.jsonl) matched 48 mask
bytes across six FP32 comparisons with NaNs on either input.

Two calls each to SVDF (memory 1 and 4), single-step LSTM, and sequence
LSTM (batch first, time first and coupled gates) matched all 432 FP32
values in instruction replay against LiteRT 2.14 without delegates.
[Board 3-1](evidence/npu.jsonl) ran the batch-first graph twice on distinct
2×3×3 inputs, passing both 2×4 states between calls. All 80 outputs and
states agreed within 4.48 × 10⁻⁸ absolute error. Resetting between windows
would change an output by 0.102. The pinned export exposed no state
ports and its simulator matched 9 of 24 first-window outputs at the same
tolerance. This comparison covers the first window only.

For LiteRT `FLOOR_MOD` the SDK simulator returned +1.5 for +5.5 and −2.
Floor division gives a quotient of −3 and a remainder of −0.5, as in
the LiteRT interpreter and native implementation. The simulator's
truncating remainder is unsuitable as a reference for this operation.

Ten of the twelve exports kept comparable input and output types.
With byte-identical inputs, the native NPU met the independent criteria
for 172 of 172 elements and the SDK simulator for 131. The SDK importer
replaced the requested OneHot values −2 and 3 with 0 and 1 (24 differences).
For TopK with K = 3 on [0, 4, −6, 3, 5] the simulator returned [5, 4, 0],
omitting 3. Across both rows three values and four indices differed.
The remaining differences were in FLOOR_MOD (2), HardSwish (2) and
LogSoftmax (6). These counts describe the pinned tools and inputs only.

The host emulator also matched 2,682,921 raw output bytes across twelve
[LiteRT models](sources.md#image-classifier-references), one input each.
Draw full-range integers in original layout with a fresh NumPy
`default_rng` per model. Use seed 29 for MobileNet V1, V2 and Inception,
300 for DS-CNN and Wav2Letter, and 0 for MicroNet Large and VWW4. Use
the photo vectors for MobileDet, SSD MobileNet V2 and V3, EfficientDet
Lite0 and YOLOX. The application CPU decoded the MobileDet, SSD V2 and
EfficientDet outputs on the host. All 10, 20 and 25 detections matched
the LiteRT reference respectively. Dataset accuracy remains open.

## Streaming and layout

For these [five complete inputs](sources.md#image-classifier-references), compare
the native sequence emulator and pinned SDK simulator against LiteRT 2.14
`BUILTIN_REF`. Use a fresh NumPy `default_rng(29)` per model with full-range
signed bytes or uniform FP32 in [0, 1) for the first three rows.

| Model | Native | Pinned SDK |
| --- | --- | --- |
| Micro Speech | All four bytes exact | All four exact |
| NCHW MobileNet V2 | All 1,000 bytes exact | 993 differed, top class 78 vs 904 |
| Digit LSTM | Max absolute error 1.2e−7 across two calls with state feedback | First call 4.1e−5, same class |
| Person detector | Exact on three inputs after correcting 14 rank-one bias axes in the reference copy only | Import failed on the original |
| Scrambled keyword spotter | Three successive steps exact including all seven INT16 histories | Import failed reading a missing name |

The SDK input readbacks matched. The MobileNet discrepancy remains unexplained.
The native LSTM also matched within 1.2e−7 when the clip was
reduced to 0.125 to exercise saturation.

The 40 distinct nonempty SDK exports include 38 with retained ONNX
or LiteRT sources. The native compiler built all 38 inference graphs.
The operation tables in both sets contain only NPU work. Both compilers
stop at box and score tensors for MobileDet and EfficientDet. The
application decodes detections on the CPU. For the two missing sources,
native mean and resize operations reconstructed from the parameters
matched 1,532 independently calculated bytes.

Compare the ordered input and output formats in the native `plan.json`
with `npucc inspect` on the SDK exports. At `c066473eb`, use default
precision with `--fuse`. Keep interleaved RGB for Inception, MobileNet V1,
the residual graph and MobileDet. Use planar RGB for EfficientDet.
Across the 38 pairs, 21 matched in type, size, quantization and dimensions
padded to six axes. Six differed in axis order. Two LSTMs exposed state
ports in the native plan. For six floating-point
models the SDK used quantized bytes. For three 64-bit models it narrowed
at least one port. The native compiler retained the source types. These
distinctions matter when preparing inputs and comparing timings. This
sample checks placement in the binaries, not every device result.

The loader accepts 36 of these 40 binaries
directly. The other four require [scalar store conversion](../tools/npu/README.md).
All 2,184 simulator output bytes survived conversion. This tests compatibility
with saved binaries. The [binary census](../tools/npu-nbg-census.py)
found 2,278 neural operations, 691 transfers, 284 shaders and 230 stream
operations. The 38 nonzero shader opcodes include three still missing
from host replay in pooling and TopK (0x2c, 0x33 and 0x48).

Host instruction replay of the complete SDK digit LSTM (482 operations)
differed from the simulator by at most 1.70 × 10⁻⁷ on ten output values.
The mixed shader and stream graph with two heads differed by at most
9.18 × 10⁻⁶. Both used the same saved input as the SDK. These comparisons
measure simulator agreement. They do not establish device accuracy.

On 3-3 the SDK batch LSTM with internal stream operations matched 96
simulator bytes in `1798659338555685066-0fa3c9ae`. Its maximum absolute
difference from LiteRT was 2.24e−5. The first grouped shader run
(`1798660593313335901-9b33c395`) raised MMU event bit 30. The SDK TopK
shader wrote scratch through a read-only dynamic row. After moving scratch
to the writable pool, all seven graphs completed in
`1798661029345579653-122c23fa`. MobileNet, the digit LSTM, four FP32
activation outputs and three converted graphs matched 3,272 simulator
bytes. The SDK multiplication graph exposes INT32 ports despite its
UINT64 input model.

The comparison failed on TopK. For rows [1,2,2,0,−3] and [0,4,−6,3,5],
the board returned the three largest values with indices [2,1,0] and
[4,1,3]. The SDK simulator returned [0,1,2] and [4,1,0], omitting 3
in the second row. Native emulation returned [1,2,0] and [4,1,3],
preserving the lower index on ties.

Two RGB pipelines with 1,857 operations matched all 1,998,594 simulator
bytes on 3-3 (`1798661107421202503-8358d06d`). The comparison includes
packed and striped second operands, scratch reuse and nine 2×2
depth-to-space shuffles.

Keeping branches together until their arithmetic joins reduced the native
keyword sequence from 197 jobs and 217 links to 168 jobs and 167 links.
Tensor workspace fell from 12 to 8 KiB. On 3-3 the two submissions took
684 and 658 µs respectively, one sample each. With the previous step's
state supplied, all 10,240 history bytes and eight output bytes matched
again in run `1798658957255630752-bfc198c7`. Packing Q31 rescaling
into one shader and folding private casts reduced this to 140 jobs and
139 links. All 10,248 bytes matched in 597 µs on the same input
(`1798660804587514937-666a583b`, one sample). Keeping the low 32 bits
through private integer products and reductions removed another 14 jobs.
[Run 1798663129164549086-123680ba](evidence/npu.jsonl) matched the same
logits and seven recurrent states with 126 jobs and 125 links in 582 µs.
The scrambled
final biases force tied scores. A separate unequal-logit test checks
INT16 Softmax rounding. These runs establish execution on the tested
inputs. Recognition accuracy and sustained speed remain open.

## Direct image windows

The first direct pooling run on 3-1 (`1798593959154469364-38f6c8da`)
stored the reciprocal of the sample count. The store had overwritten
the multiply that combines the two division factors. The SDK simulator
missed this. The corrected encoder advances past the multiply. Maxima
compare ordered integer keys so subnormal samples survive.

In [run 1798595035227117882-23a3949a](evidence/npu.jsonl) both plans
matched all 736 LiteRT values within 9.54 × 10⁻⁷. Direct windows reduced
63 graphs to 19 across a grouped convolution with bias, a depthwise
convolution with two pools and a live filter. Submission through fence
release took 300, 159, 152 and 269 µs in gathered, direct, direct,
gathered order. The 45% improvement applies to this batch. The largest
direct average difference from emulation was 5.96 × 10⁻⁸.

## Typed graphs

On 3-1, [run 1798640034144815006-72261835](evidence/npu.jsonl)
matched all 24 words after correcting instruction replay for saturating
FP32 casts, unsigned absolute value and guarded oversized shifts.
[Run 1798640473816999301-e8ba2101](evidence/npu.jsonl) matched all
304 NumPy bytes across six conversions between 64-bit integers and
FP32 or FP64. The 57 graphs took 142 µs. The pair 2⁶² + 2³⁸ and
its successor checks that converting to FP32 rounds only once.

[Run 1798626128131255405-fcdc4e21](evidence/npu.jsonl) on 3-1 joined
269 graphs with 443 edges for binary64 add, subtract, multiply and divide.
All 640 bytes for 20 input pairs matched NumPy with arithmetic NaNs
canonicalized to a positive quiet NaN. The job took 841 µs. It exercises
overflow, gradual underflow, signed zero, cancellation and halfway rounding.
The host graph and binary interpreters also matched 1,241 pairs per operation,
comparing NaNs by class. With a fused leading-zero count,
[run 1798626969311541577-84288a6d](evidence/npu.jsonl) matched the same
640 bytes in 635 µs with 181 graphs and 315 edges. [Shorter shader
sequences](evidence/npu.jsonl) in run 1798628640181764524-911595ca
matched those bytes in 631 µs. These single runs cannot resolve a 4 µs gain.

[Run 1798654397463919458-ce4c7d90](evidence/npu.jsonl) on 3-3 reconstructed
images from columns using block sizes supplied at execution. A 2×3 block
used stride two, dilation two and one pixel of padding. A 3×2 block added
overlapping INT64 values. All 344 bytes matched an independent pixel sum
in one 870 µs job.

On 3-1, NonZero selected eight coordinates and Compress selected two
columns. The NPU computed both counts. All 152 valid bytes matched
in [runs 1798628952566407395-731bc743 and
1798629588096008074-cea9f3f0](evidence/npu.jsonl). A single scan
replaced the index permutation, reducing the graph count from 27 to 17
and links from 32 to 16. The two runs took 86 and 69 µs respectively.
These are single observations.

[Run 1798630352523394533-b95d9283](evidence/npu.jsonl) joined ONNX
NonMaxSuppression with LiteRT SegmentSum on FP32 and INT32. Four boxes,
scores 0.5, 0.75, 0.4 and 0.9, an IoU threshold of 0.5 and a live limit
of three yielded indices 3, 1 and 2. The second box suppressed the first.
The sums combined rows 0 and 1 and retained rows 2 and 3. All 216 bytes
matched the ONNX evaluator and exact sums in 294 µs on 3-1. One thermal
sample was clear. The joined job used 153 graphs and 219 links. The
unrolled suppression cost grows with the maximum possible winner count.

The pinned SDK failed to import the ONNX graph with either a fixed or
live limit and a symbolic output count. Both LiteRT models imported,
but the generated C referenced an unavailable `VSI_NN_OP_SEGMENT_SUM`.
Neither failure yielded a device binary for a timing comparison.

[Run 1798653132903074870-a4911757](evidence/npu.jsonl) matched 152 bytes
in 67 µs on 3-1. Four LiteRT unsorted segment reductions handled negative
and repeated IDs and an empty segment. Three selected ONNX rows passed
through a sequence, an optional value and a cast. In host replay,
ONNX suppression followed by an INT32 cast matched the ONNX evaluator
with three selected rows and with none.

[Run 1798625349986988068-dbb033c6](evidence/npu.jsonl) on 3-1 joined 24
graphs for binary64 comparison, sign, classification and selection. All
165 bytes matched NumPy in 64 µs, including signed zeros, subnormals and
a selected NaN payload. Both thermal reads reported the same clear sample.

[Run 1798623200873554125-d423e179](evidence/npu.jsonl) on 3-1 gathered three
rows of two binary64 values and reinterpreted them as UINT64. Both outputs
preserved all six bit patterns in 20 µs, including two distinct NaN payloads.

On 3-1, [run 1798622654398442253-dd66cf1a](evidence/npu.jsonl) decoded
six Q5_1 blocks into a 2×3×32 FP32 tensor and wrote it into a 2×5×32
circular cache at positions 2⁶² + 1 and 4. The 49 linked graphs took
160 µs. All 768 decoded bytes and 1,280 cache bytes matched independent
unpacking and indexing, including positive and negative subnormal scales.

[Run 1798621048277101799-85909ad7](evidence/npu.jsonl) on 3-1 sign-extended
65,537 elements each from INT8, INT16 and INT32 to INT64. A split launch
guards the last row against transfers beyond the port. All 1,572,888
bytes matched in 4,014 µs across six linked graphs. The host instruction
interpreter also checked the three unsigned input widths and booleans.

On 3-1, [run 1798619346029786365-6a1c8afd](evidence/npu.jsonl) matched
all 800 bytes of eight outputs from a single submission of 75 graphs
and 100 links in 190 µs. The 32 binary32 inputs included signed zeros,
subnormals and ties. The paths converted through binary64 to half,
through E4M3FN and E2M1 back to binary32, and through signed INT4
with scale 0.5 and zero point 0. Each output started with the complement
of the expected bytes.

On 3-1, [run 1798617968151949177-26e87b21](evidence/npu.jsonl) matched
all 768 bytes across INT64 negation, absolute value, sign, ReLU, and
signed and unsigned 64-bit right shifts. The six submissions took 73 µs
in total. Inputs included the signed minimum and shifts across the word boundary.

On 3-1, [run 1798613733845384888-5469ebdd](evidence/npu.jsonl) matched
all 840 bytes across three FP32 remainder conventions, wrapped INT64
multiplication and reverse exclusive cumulative products in INT64 and
FP32. The six submissions took 85 µs in total. The remainder inputs
included infinities, NaNs, mixed signs, signed zeros and subnormals.

[Run 1798604590381794520-dc3c7eaf](evidence/npu.jsonl) completed 130
graphs and returned 19 outputs in 1,745 µs on 3-1. The exact-byte check
failed on one of 6,354 bytes. The first FP32 GRU value differed by six
representable steps from emulation and 2.59 × 10⁻⁸ from a separate
binary64 calculation. The final state matched exactly. The other outputs
matched throughout, including live quantized convolution, LiteRT byte
products and comparisons, wide sums, nonfinite bit patterns and FP16
and BF16 Softmax with 512 columns. The failed comparison set the
activity status. Both thermal cause fields were clear. The board
returned to ROM.

The [isolated GRU replay and gate trace](evidence/npu.jsonl)
(`1798614249177974367-b4a6a1cc`, `1798614493464549858-4ec1ce1f`)
both failed exact comparison. Evaluating tanh by series near zero
reduced the first-state error to two FP32 steps from emulation and
7.24 × 10⁻⁹ from binary64. Later states still matched. For the first
step, the candidate tanh(1/16) agreed. The gate used exp(−1/8), which
was one step low. The denominator matched. Device division was two
steps below software division of the same operands. The resulting
sigmoid and candidate reproduced the board state exactly.

[Run 1798602017080604610-9db510a6](evidence/npu.jsonl) returned 14
outputs from 27 linked graphs on 3-1. All 524,968 integer bytes matched,
including a 65,537-element two-word expression, unsigned division, TopK
with ties and two scatter reductions. The largest relative error for
the trigonometric and hyperbolic results was 1.75 × 10⁻⁷. Two STFT
windows had at most 1.20 × 10⁻⁷ absolute error. Ten result bytes
differed from emulation.

In [run 1798600317184854806-c19d4242](evidence/npu.jsonl), the final
18 bytes of a 65,537-row FP16 GatherND differed on 3-1. The first
difference was the untouched fill byte. Emulation had passed. Splitting
a long dispatch axis across two coordinates fixed the same input.
[Run 1798600889982258800-445aaddf](evidence/npu.jsonl) matched all
2,228,578 bytes. It exercised all three axes with a reduction, prefix
sum and batched product, plus embedded INT64 indices, a constant Shape
result, inferred reduction axes and mixed LiteRT byte and FP32 regions.
The test does not identify which hardware field limited the coordinate.

[Run 1798598546286511894-52fa2a27](evidence/npu.jsonl) completed 33
linked graphs in 882 µs. Integer quotients and remainders, prefix sums,
mixed integer products and ties-to-even quantization matched all 1,573
bytes. The 32 FP32 results for combined Log1p, Expm1 and Pow preserved
signed zeros and met 10⁻⁵ relative tolerance. Nine bytes differed from
emulation. The largest absolute error was 5.96 × 10⁻⁸.

In [run 1798596883900347378-e6d84ac7](evidence/npu.jsonl), diagonal
contraction, signed extrema, product and average pooling matched all 796
emulator bytes. Full windows use one constant reciprocal. Clipped windows
use the reciprocal of their actual count. Rounding Log2 toward zero before
converting to the natural logarithm made the simulators agree on 8,193
inputs. Silicon differed from them at 297 bytes. All three results stayed
within two binary32 steps of a double-precision log rounded to FP32.

[Run 1798595367836836367-ee4257fe](evidence/npu.jsonl) matched all 572
bytes for mixed constant and live joins, blocked INT16 quantization and
per-axis INT8 conversion with runtime scales and zero points. Across
4,007 Atan, Asin, Acos and Erf samples the largest device error against
double precision rounded to FP32 was 4.77 × 10⁻⁷. The two emulators
agreed with each other and differed from silicon at 1,813 of 16,028 bytes.

On 3-1 [run 1798593304531409000-dab3aa97](evidence/npu.jsonl) matched
all 593,228 bytes across 34 results. The application first filled each
output with the complement of its expected bytes. Both emulators agreed
with the device on 64-bit arithmetic and extrema indices, BF16 and integer
casts, and dense products with bias. The SDK's own dense export also
matched all 70 results. A linked grouped transposed convolution with live
weights and bias matched an independent scatter calculation.

Two of 192 FP16 causal attention results originally missed ONNX 1.24's
tolerance. Rounding the difference, exponential and sum at the Softmax
operation boundaries fixed both. All four FP16 cases matched in host
emulation. Four BF16 cases still differ. Rounding each addition in
BF16, as the reference does, stops counting equal unit weights at 256.
The compiler accumulates in FP32 and rounds the sum once, so a uniform
512-element row stays normalized.

On 3-1 the integer, indexing and masked Softmax [run](evidence/npu.jsonl)
(`1798592362611864120-d63a8034`) matched all 1,295,533 bytes across 16
results. It covered GatherElements and GatherND with negative and invalid
indices, a 65,537-element signed shift, unsigned arithmetic and nonzero
boolean input bytes. The Softmax rows included a fully masked row and
ties with exactly representable probabilities. The SDK simulator also
matched the emulator on 7,734 probabilities with row widths 1, 7 and 513.

For 320 × 320 RGB normalization the encoder stored two complete copies
of each three-channel vector and repeated that row 51,200 times. This
kept both image dimensions within 16 bits. Graph storage fell from
2,460,232 to 2,632 bytes. All 307,200 output values matched NumPy, both
emulators and the device. Device timing was outside this comparison.

On 3-1 five FP32 matrix products matched all 1,012 bytes from both
emulators (`1798589764385261800-fb312921`). A second [board run](evidence/npu.jsonl)
(`1798590753820655767-a0874b94`) linked 71 stages across five graphs.
All 1,094 floats agreed with the ONNX 1.24 or TFLite 2.14 reference
within 9.54 × 10⁻⁷ absolute error. It covered dense and partially shared
products, attention, grouped and depthwise convolution and two pool types.

The second run **failed byte equality** on 56 attention bytes and nine
average pooling bytes. Replaying the same stages in the SDK simulator
matched the source emulator throughout. Both differed from silicon by
at most 1.20 × 10⁻⁷ on those outputs. The SDK's own FP32 export matched
the board on dense and partially shared products. On the attention graph
(two heads, nine queries, seven keys), its maximum error against ONNX
was 0.002245 versus 4.77 × 10⁻⁷ on our board run. These results apply
to the tested inputs. The subsequent layout optimization has host evidence.

On 3-1 a SunstoneOS application ran two LiteRT graphs and one ONNX graph
as a [single submission](evidence/npu.jsonl) with 29 stages and 30 links
(`1798588736302497089-56fbea64`). The two LiteRT graphs exercised a runtime
Gather followed by split, join, slicing and reduction, plus a comparison
and selection between arithmetic expressions. All three LiteRT outputs
matched the TFLite 2.14 reference interpreter. All four results matched
the source emulator byte for byte. For logits [0, −18, −18] the NPU
returned −3.0459983 × 10⁻⁸ for the leading log probability. Adding the
two small exponentials to one before taking the log would round it to zero.

The SDK simulator accepted a masked integer store that left stale data
on hardware. Using the scalar word transfer from the expression kernel
fixed all twelve casts between binary16, binary32, INT32 and BOOL on 513
values per direction (`1798587922442682567-e772d194`). For Gather the
shader also masks invalid rows before address generation. The linked
binary32 result matched 448 bytes with signed INT64 indices, including
negative indices and the extension that zeros invalid rows
(`1798587976435730804-b0d1faee`).

The A733 flushes subnormal arithmetic operands to signed zero. Exp and Log
use base conversion and can differ in low bits. The emulator accepts
negative infinity in FP32 expressions, min, max and Softmax. Classification,
selection and bit casts handle nonfinite values separately. General FP32
expressions still reject NaN arithmetic and invalid domains. FP32 remainder
implements its own NaN and infinity rules.

## Replay without Docker

Instruction replay of five linked native packs matched all 28,059,076
intermediate and final bytes saved from the SDK simulator. Each run used
one input. Replay supplied only the initial tensor and checked the graph
bytes, every port and all seven final tensors. The simulator ran the same
native binaries. This checks execution, leaving compiler speed and dataset
accuracy separate. The table gives SHA-256 prefixes for each pack and input.

| Pack | Graphs | Links | models.region | Input |
|---|---:|---:|---|---|
| DS-CNN | 9 | 8 | `d9d065073464694c` | `5339cd4ede1dff48` |
| Wav2Letter | 34 | 33 | `aeac3af55dfd7bc7` | `785a84d5d113cd03` |
| YOLOX | 91 | 114 | `b52bfce0807fccbf` | `55c7753ddfe057c1` |
| EfficientDet | 131 | 174 | `fbecf6a1e22e5f9c` | `24832a7c33ef96e5` |
| SSD MobileNet V3 | 129 | 152 | `a3292bc39958ddae` | `a7952307fa48b9db` |

The source decoder also replayed 64 saved SDK inputs through four
planar byte graphs. All 1,704 output bytes matched. The two earlier
MobileNet graphs each retained all 1,001 scores. These host comparisons
exercise the decoder independently of native code generation.

With the [board fixtures](../tools/npu-conformance-references.json) installed,
build the source compiler and run the offline comparison.

```sh
make -C tools/npu
python3 tools/npu-conformance.py replay
```

For each model, `corpus_sha256` pins the SDK inputs and outputs in job order.
Concatenate all input tensors followed by all output tensors for each job,
in declaration order, with no padding. The replay checks graph and input
hashes, generates the same vectors and hashes the emulator's results.
The [pinned SDK](npu-compiler.md) produced the reference bytes independently.

The full SDK run verifies every pinned input file on the host, then starts one isolated Docker container from the compiler image with no network and no device access. Inside the container it compiles and runs [npu-conformance-runner.c](../tools/npu-conformance-runner.c). [The conformance design](designs/npu-conformance.md) explains the vector selection, isolation choices, and resource budgets. The harness never contacts USB devices or the board.

## LeNet

The SDK simulator and host emulator matched all 60 output bytes on the
[published LeNet example](vendor-firmware/README.md#npu-runtime-models-and-compiler).
This separate replay keeps the 84 board jobs unchanged.

```sh
python3 tools/fetch-vendor-firmware.py --only npu-sdk-lenet-model --only npu-sdk-lenet-input
make -C tools/npu
python3 tools/npu-conformance.py replay --host-only
```

The [runner](../tools/npu-conformance-runner.c) used a 28×28 UINT8 input
(scale 1, zero point 0) and ten binary16 probabilities. The sample produced
one at class 0. All-zero input gave ten copies of `0x2e67`. Input byte
`i` set to `71*i mod 256` gave one at class 8. Both one-hot results have
zero in every other position. They give limited evidence about rounding.

The host checks the complete 0x10020 graph digest before interpreting four
convolutions and five Softmax passes. The first two convolutions apply 2×2
max pooling. The normal loader and `npucc inspect` refuse this version.

[Run 1798520593702666661-980e2a9c](evidence/npu.jsonl) used the
[rebuilt filters](../tools/npu/README.md#rebuilding-the-published-lenet-classifier)
on 3-1. A four-layer convolution graph fed its ten UINT8 logits directly
to a second graph for Softmax. All 30 logit bytes matched the simulator
and all 60 probability bytes matched the published model. The original
scale of 20.51116943359375 makes the largest logit dominate. A separate
1/32-scale Softmax on the same codes also matched all 60 bytes, including
the spread of probabilities for the sample and ramp.

## Running the harness

The compiler image pinned in [npu-compiler.lock.json](../tools/npu-compiler.lock.json) must be loaded in Docker, and all pinned files must exist under `~/.cache/sunstoneos` (or `SUNSTONE_CACHE`). Pass a new output directory path to the runner.

```sh
PYTHONDONTWRITEBYTECODE=1 ~/.cache/sunstoneos/venv/bin/python \
    tools/npu-conformance.py run ~/.cache/sunstoneos/build/npu-conformance/RUN
```

The command prints each model status and exits with code 0 only when every model passes. `RUN/report.json` holds the full machine-readable verdict. The host keeps the report and container log after success. On failure,
`RUN/work/` also holds the staged inputs, job files and reference dumps.

The [offline launcher](../tools/npu_container.py) starts the simulator as
the invoking user with six CPUs and a 14 GiB memory limit with swap disabled.
It mounts staged inputs read-only and restricts `RUN` to its owner.

The five graphs and base inputs share the board session fixtures under
`inputs/npu-board`. Keep the compiler reference files under `inputs/npu-conformance`.
[The reference list](../tools/npu-conformance-references.json) pins each file.
Use the [fixture pipelines](npu-compiler.md#deterministic-convolution-and-variant-fixtures)
for the convolution models. The linear fixture uses the generator at `9985d1579`,
the benchmark base model, and `encoder.layers.0.self_attn.linear_q`.
Only the metadata hash changed when regenerating it. The weight codes, scales,
bias, quantization file, graph and input bytes still match their original pins.

## Models and references

The harness tests five models listed in [npu-conformance-references.json](../tools/npu-conformance-references.json), each drawn from [npu-fixtures.json](../tools/npu-fixtures.json). The catalogue entry `conv12` has no reference entry and is excluded.

| Model | Tensor types | Reference | Pinned files |
| --- | --- | --- | --- |
| 8×8 convolution (`conv8`) | UINT8 | Compiler quantized CPU inference | Imported model JSON and data, quantize file, input description |
| Two convolutions (`dual-u8`) | UINT8 | Compiler quantized CPU inference | As above |
| Same graph, INT8 (`dual-i8`) | INT8 | Compiler quantized CPU inference | As above |
| mimus query projection (`linear-i16-per-row`) | INT16 | Exact integer accumulator, int32 bias, one rounding to INT16 | Weight codes (`w.i8`), weight scales (`ws.f32`), bias (`bias.f32`), study metadata (`meta.json`), quantize file |
| Published ShuffleNetV2 (`shufflenet-v2-published`) | UINT8 | None | None |

- **Compiler quantized CPU inference.** For each base vector, the harness converts raw integer codes to floats using the catalogue scale and zero point, runs the compiler's quantized CPU inference, and requires the compiler's quantized input dump to equal the raw vector. The scale, zero point, data type, and shape in the pinned quantize and input-description files must match the catalogue.
- **INT32 bias.** [The dense reference](../tools/npu-conformance.py) uses an integer dot product and bias in accumulator units. For bias, round the scale product and the quotient separately to binary32 before rounding to an integer. For the channel multiplier, round only the final ratio to binary32. Multiply the biased sum by that multiplier and round to nearest with ties to even. The distinction matters at row 3, column 54 of the seeded input. The unrounded ratio predicts −10,306 and the simulator gives −10,307.
- **Published ShuffleNetV2.** The SDK run records outputs from the published binary. The optional staged replay evaluates reconstructed quantized parameters against those same outputs.

For every model's catalogued input vector, the simulator output must also match the output identity stored in [npu-fixtures.json](../tools/npu-fixtures.json). For `linear-i16-per-row`, that vector is the saved input from the linear-layer study.

## Vectors, cache-line coverage, and job order

Each model receives up to five base vectors of raw tensor codes in fixed order.

1. The catalogued reference input.
2. Every code set to the input zero point.
3. Every code set to the tensor type minimum.
4. Every code set to the tensor type maximum.
5. Deterministic seeded bytes.

Duplicate base vectors run once. Because ShuffleNetV2 has an input zero point equal to its minimum code (0), it runs four base vectors.

Seeded bytes come from SHA-256 in counter mode. Block `i` is the digest of the model name, a zero byte, the decimal vector index, a zero byte, and `i` as an 8-byte little-endian integer. The seeded base vector uses index 4. Input-line vectors use index 5, followed by the decimal line index and a zero byte.

Each of the four pinned-compiler models then runs one input-line vector for every 64-byte cache line of every input tensor. Each vector equals the previous job's input except in its target 64-byte line, which receives new seeded bytes starting from the seeded base vector. Because the native NPU runtime aligns allocations to 4 KiB pages, 64-byte lines counted from byte 0 of a tensor match physical AArch64 cache lines. The four models require 55 input-line vectors in total (3 for `conv8`, 4 each for `dual-u8` and `dual-i8`, and 44 for `linear-i16-per-row`).

The final job of each model repeats one base vector and requires the repeated output to match and remain unsaturated, detecting nondeterminism. The four compiler models repeat the seeded vector. ShuffleNetV2 repeats the maximum vector because its seeded output `[255, 0]` sits at the UINT8 clamp limits.

Before every job, [npu-conformance-runner.c](../tools/npu-conformance-runner.c) fills each output tensor with `0x5a` so an unwritten output cannot pass by retaining bytes from the prior job. After each job, the runner reads back every input tensor and verifies that it still equals the submitted vector.

The **board job order** is base vectors, then input-line vectors, then the repeat. Any consecutive pair with equal expected outputs is flagged in `report.json` (none occur in the recorded run). Per-line cache coverage requires two conditions.

- **Input line.** Covered when its input-line job produces an expected output different from the immediately preceding job. If only that cache line were stale on the board, the NPU would read the previous vector and return the previous output.
- **Output line.** Covered when some consecutive pair of jobs produces expected outputs that differ within that 64-byte output line, so a stale cache line would still hold the previous job's bytes.

Any uncovered input or output line in a pinned-compiler model fails the run.

## Host results and operator coverage

The recorded host run used the files pinned at this revision. Every output comparison requires exact byte equality with zero tolerance.

| Model | Jobs | Base vectors | Differing codes | Unsaturated base vectors | Input / output lines covered | First job | Later jobs, mean / maximum | Runner start-up and release |
| --- | ---: | ---: | ---: | ---: | --- | ---: | ---: | ---: |
| `conv8` | 9 | 5 | 0 | 5 | 3 of 3 / 2 of 2 | 2.6 ms | 0.8 ms / 1.0 ms | 2.0 s |
| `dual-u8` | 10 | 5 | 0 | 5 | 4 of 4 / 3 of 3 | 1.0 ms | 0.4 ms / 0.5 ms | 2.8 s |
| `dual-i8` | 10 | 5 | 0 | 5 | 4 of 4 / 3 of 3 | 2.9 ms | 0.7 ms / 1.1 ms | 2.0 s |
| `linear-i16-per-row` | 50 | 5 | 0 | 5 | 44 of 44 / 44 of 44 | 17 ms | 17 ms / 97 ms | 2.3 s |
| ShuffleNetV2 | 5 | 4 | no reference | 1 | not planned | 9.4 s | 8.50 s / 8.56 s | 2.4 s |

The runner's first `RunGraph` call completes graph preparation, so first-job latency is reported separately from later jobs (graph setup and verification before the first call take 5 to 6 ms). Runner start-up and release equals wall time minus all measured in-runner timings.

- **mimus query projection.** The exact int32-bias rule matches all 1,408 INT16 output codes on every base vector, including inputs pinned to the INT16 limits.
- **ShuffleNetV2.** Outputs are `[0, 255]` on the catalogued input, `[255, 0]` on zero and seeded inputs, and `[251, 5]` on the maximum input and its repeat. Only the maximum input gives an unsaturated output.

The pinned SDK inspector `nbinfo` 2.0.0.b7fb7b62 extracts the layer table of all five binaries, including ShuffleNetV2's format `0x1001e`.

| Model | Hardware layers | Operation kinds |
| --- | --- | --- |
| `conv8`, `dual-u8`, `dual-i8` | ConvolutionReluPoolingLayer2 | Init, NN |
| `linear-i16-per-row` | ConvolutionReluPoolingLayer2, TensorTranspose | Init, NN, NT |
| ShuffleNetV2 | ConcatLayer, ConvolutionReluPoolingLayer2, TensorCopy, TensorTranspose | Init, NN |

Independent arithmetic checks cover `ConvolutionReluPoolingLayer2` and
`TensorTranspose` across UINT8, INT8 and INT16 tensors. A separate binary16
test below covers `TensorCopy`. Only ShuffleNetV2 uses `ConcatLayer`.

## Execution cost and failure handling

One Docker container runs per invocation with a pool of at most six worker processes under `nice -n 10`. Each runner process executes all jobs for one model on a single prepared graph using `VSIMULATOR_CONFIG=VIP9000NANODI_PLUS_PID0X1000003B` and `VSIMULATOR_SHADER_CORE_COUNT=1`. Because every runner process consumes about 4.4 GiB from start-up regardless of graph size, the harness runs at most two runners concurrently in two lanes. The slowest expected model (`shufflenet-v2-published`, 45.8 to 46.4 s) takes one lane alone while the four short models (about 10 s combined) run sequentially in the second lane, leaving four slots for the 15 compiler inferences (1.7 to 1.9 s each) and inspector calls.

The baseline in the table below is a single invocation of [npu-conv-pipeline.sh](../tools/npu-conv-pipeline.sh) (13.9 s) or [npu-dual-pipeline.sh](../tools/npu-dual-pipeline.sh) (13.0 s) on six CPUs in the same image.

| Measure | Fixture pipeline, per invocation | Conformance run | Budget |
| --- | --- | --- | --- |
| Simulator jobs | 1 | 84 (24 base, 55 input-line, 5 repeats) | At most 25, 55, and 5 |
| Runner builds | 1 | 5 | One per model |
| Runner invocations | 1 | 5 (at most 2 concurrent) | One per model |
| Compiler commands | 6 | 15 quantized inferences | At most 15 |
| Peak concurrent processes | 1 | 6 | At most 6 |
| Container starts | 1 | 1 | 1 |
| Container memory peak | Not measured | 9.1 GiB (9,277 to 9,297 MiB) | Under 14 GiB limit |
| Wall time | 13.0 to 13.9 s | 46.2 to 46.8 s | Recorded, no budget |

The 14 GiB limit equals 1.5 times the unthrottled measurement peak (9,301 MiB), rounded up to whole GiB. Running all five runners concurrently previously peaked at 20.3 GiB with wall times of 47.1 to 47.7 s. The harness keeps no result cache because cold runs complete well under 60 s, so every run is independent and needs no cache lock.

A run fails on any runner, reference, or inspector error or timeout, a wrong output size, an input read-back mismatch, a missing or modified pinned file, a nondeterministic or saturated repeat, a mismatch against the catalogue output identity, any differing output code, or any uncovered cache line in a pinned-compiler model. Failing comparisons report the differing code count, up to 16 differing positions, and the maximum code difference per output.

Per-step time limits bound every phase.

- **Runner build.** 120 s per model.
- **Compiler inference.** 120 s per vector.
- **Inspector.** 60 s per model.
- **Runner invocation.** One-vector pipeline limit (120 s for convolution graphs, 600 s for `linear-i16-per-row` and ShuffleNetV2) plus four times the later-job mean per additional job (0.01 s for convolution graphs, 0.1 s for `linear-i16-per-row`, 8.5 s for ShuffleNetV2).
- **Container.** Sum of step limits plus 120 s (4,537 s for the current catalogue). On expiry the harness runs `docker kill` and removes the container.

The offline host unit test [checks/npu-conformance.py](../checks/npu-conformance.py) runs without Docker or the cache and verifies the 84-job plan, 55 input-line vectors, seeded-byte generation, line-coverage detection, the int32-bias rule (half-to-even rounding and clamping), failure verdicts, runner bindings and lane scheduling, timeouts, and pinned-file tamper refusal.

## Physical comparison and remaining work

On 3-1, [run 1798500859117426371-704969b1](evidence/npu.jsonl) compiled
`conv8`, `dual-u8`, `dual-i8` and `linear-i16-per-row` inside the
[graph application](../apps/npu-graphs/main.c). It checked each binary
before registration. The physical NPU matched 648, 1,040, 1,040 and
140,800 output bytes respectively. The service closed and the board returned.

To reproduce the job order, supply one file per input and output tensor to
`npu-catalogue.py add --samples N`, with jobs concatenated in each file.
Use a private catalogue via `SUNSTONE_NPU_MODEL_DB`. Enable
`SUNSTONE_NPU_GRAPHS_COMPILE` and use the synchronous loop. The application
compares each result before reusing its 64 KiB buffer. Its receipt gives
aggregate times and the first differing byte across all samples per graph.

[Run 1798501356427894701-e04b860b](evidence/npu.jsonl) on 3-1 registered
the published ShuffleNetV2 binary with compilation disabled. Its five jobs
matched all ten SDK output bytes, including `[251, 5]` on maximum and
its repeat. The service closed and the board returned. For this image use
one slot, one graph, one in-flight job, 966,656 graph bytes and 1,097,728
tensor bytes. These are the page-rounded graph and largest tensor region.

[Run 1798502292575627910-c584cc8c](evidence/npu.jsonl) ran the
[source emulator](../tools/npu/legacy.c) on CPU6 inside a SunstoneOS
application. Maximum and reference matched both the NPU and the simulator.
Both calls together took 4.149 s. The application reused 6,786,908 bytes
including the graph and input/output buffers. The emulator also matched
four additional host cases. All four saturated. Only the maximum input
in this experiment gives evidence away from the clamp limits.

The runs found no stale data with the tested cache maintenance. They cannot
distinguish the two output invalidations or certify one interrupt per job.
[Cache checks](../checks/npu-memory.c) cover the individual operations.
Per-job interrupt tracing and raw capture remain separate from this
numerical comparison.

### Rebuilt ShuffleNetV2

The [rebuild recipe](../tools/npu/README.md#rebuilding-the-published-shufflenetv2-filters)
extracts 60 quantized filter banks, including two requantizations. The
compiler generates commands and SRAM assignments from those parameters.
The first version used CPU channel splits, joins and shuffles with
67 graphs per image (`1798512229845430083-c879af06`). Supporting
1,024 output channels reduced this to 61 and the pack from 1,196,032
to 1,163,264 bytes. One depthwise stage still needs two slices.

On the seeded input the host compared all 7,020,962 intermediate bytes.
On 3-1 (`1798513179330852909-9e083471`), 305 graph calls matched the five
score pairs and all 60 seeded stage checksums.

The current 970,248-byte graph has 66 convolution commands, 14 device
copies and a 1,211,648-byte external pool. Each resident path below ran
the same five inputs twice after warmup. Order reversed for the second
pass. All score pairs matched. The [3-1 records](evidence/npu.jsonl)
include copying the input, submission, completion and reading the scores.

| Schedule | Mean per image | Published graph in same run | Run |
| --- | ---: | ---: | --- |
| 61 linked submissions | 8.703 ms | 2.962 ms | 1798514648463348284-ac2a4556 |
| 26 submissions with joined sequences | 8.066 ms | 2.962 ms | 1798514648463348284-ac2a4556 |
| One graph, external intermediates | 5.638 ms | 2.951 ms | 1798515670664539896-59759839 |
| 17 adjacent pairs in SRAM | 5.133 ms | 2.952 ms | 1798516312063235982-1e1a2d18 |
| SRAM pairs and wider 1×1 tiles | 4.492 ms | 2.952 ms | 1798516754997659941-fa212217 |
| SRAM chains | 4.070 ms | 2.951 ms | 1798520205641148222-486a7620 |
| Chains and wider tiles | 3.985 ms | 2.951 ms | 1798520205641148222-486a7620 |
| Direct interleaved channel writes | 3.442 ms | 2.951 ms | 1798520205641148222-486a7620 |
| Packed pointwise rows | 3.237 ms | 2.951 ms | 1798520917624910704-0aad0a24 |
| Packed rows and batched rings | 3.202 ms | 2.951 ms | 1798520917624910704-0aad0a24 |
| Spatial strips | 2.647 ms | 2.951 ms | 1798521361238468080-5df217dc |

Alternating ends of SRAM allows chains of private images. Writing branches
directly into alternating channels removed 20 copies. Pointwise filters
can treat consecutive pixels as one longer row. A private SRAM producer
and its consumer can share a command ring when their dependency order
is fixed. Two early expansions still exceeded the available SRAM.
Producing 19 + 19 + 18 and 14 + 14 output rows in turn lets the following
3×3 stride-two filter read one strip at a time. Recomputing a shared row
at each seam avoids writing and rereading 727,552 and 363,776 bytes.
The seeded run matched every intermediate, including the repeated rows,
and the SDK simulator matched the final scores.

#### Repeated use

[Run 1798521558724899095-78d8852f](evidence/npu.jsonl) rotated the same
five inputs through eight blocks of 125 frames, reversing the order of
the four cases. One warmup per graph preceded the blocks. All 1,002 score
pairs matched. CPU packing took 30–32 µs and copying and marking the input
dirty took 23–24 µs. Overlap prepared the next image in a private CPU
buffer while a fence was outstanding. Only one NPU job ran at a time.

| Graph | Serial per frame | Overlapped per frame | Overlapped frames/s | Device busy |
| --- | ---: | ---: | ---: | ---: |
| Published | 2,976.29 µs | 2,946.32 µs | 339.41 | 2,906 µs |
| Rebuilt | 2,673.91 µs | 2,644.56 µs | 378.13 | 2,604 µs |

The rebuilt graph cut wall time by about 10% in both modes. Opening
the two-graph queue used 10,522,624 bytes including private reservations.
The measured run took 2.816 s. The highest sampled sensor read 33.79 °C
and the OS reported no throttling. This run lacks energy and NPU frequency
traces and is too short to establish thermal equilibrium. Accuracy beyond
these vectors remains open. Original weights and calibration are unavailable.

The later band planner keeps a complete downsampling result in SRAM when
the next filter can use it. In [run 1798529593961567333-4f5be755](evidence/npu.jsonl),
all 120 timed images passed. Overlapped time rose 0.36% from 2.647 to
2.657 ms against the previous native graph. Fewer transferred bytes alone
do not guarantee a faster schedule.

## MobileNet

Use the [two UINT8 models](sources.md#image-classifier-references) with the
[translator and sequence compiler](../tools/npu/README.md#connected-graphs).
Both take 224×224 RGB. Three synthetic images exercise rounding and layout.
Use constant 128, NumPy `default_rng(29).integers(0, 256, (1,224,224,3), dtype='u1')`
and `(row + 2*column + 32*channel) % 256`. Transpose NHWC to NCHW for
the native graphs. The measured packs at `f79650a06` have SHA-256
`26d4556375e51535123d11d5287fa94d30d4012f24d4ae511ad3492bf1f04f17`
(V1) and `f965310708c179e3a11fec92b70e68bb9ca443c0451e84a6116457a9f8d683a0`
(V2). These images do not measure classifier accuracy.

### Traffic and time

On 3-1 the V1 [baseline](evidence/npu.jsonl) `1798525099833768070-df12d841`
and [planned run](evidence/npu.jsonl) `1798528555035832574-6f8c17f0`
each paired the native compiler with the same SDK graph
(`3f41aa0e9179b428d93396d91724169a03bf63acb9e67705318b04f25bf47340`).
Both used the eight blocks above with 24 frames per block. All 1,001
scores matched for every frame. The SDK serial means were 1.419 and
1.420 ms. The highest sampled temperature was 33.67 °C.

| Native V1 | Whole images | Planned bands |
| --- | ---: | ---: |
| Convolution descriptors | 41 | 57 |
| Multiply-accumulates | 569,250,304 | 588,915,712 |
| External image bytes | 6,135,785 | 501,641 |
| Graph bytes before alignment | 3,142,416 | 3,298,072 |
| Largest tensor allocation | 1,011,712 | 155,648 |
| Device busy | 2.661 ms | 1.417 ms |
| Serial per frame | 2.734 ms | 1.490 ms |
| Overlapped per frame | 2.706 ms | 1.460 ms |

Count the logical inputs and outputs of convolution descriptors that
address external storage, including repeated rows. This excludes filter
reads, Softmax, cache refills and bus alignment. The compiler trades extra
work at band boundaries for fewer intermediate transfers. The
[hardware cost model](vendor-firmware/data/npu-image-schedule.json) ranks
cuts. It cannot predict elapsed time. Serial latency here was 4.9% above
the SDK. Device time accounts for 63.4 of the 70.1 µs difference.
Overlapping band edges add 20,124,160 multiply-accumulates over the SDK,
all in the first twelve filter banks.

Sharing identical filter spans across bands later removed 156,096 bytes
from V1 (28 repeats) and 52,352 from the 17-graph V2 pack (27 repeats).
The host compared every descriptor, command and referenced byte against
the previous packs and replayed each changed graph on the seeded image.
This saves storage. The device still fetches the filters for each band.

[Run 1798541510297089520-82ba9f42](evidence/npu.jsonl) kept two
28×28×256 images in SRAM by streaming the projection filters over two
spatial tiles. That saved 4,652,032 multiply-accumulates and 111,104
external image bytes. But four filters per core instead of sixteen
raised the number of passes over each on-chip input from two to eight.
Device time rose from 1,417 to 1,426 µs while the SDK control stayed
within 1 µs. We dropped that schedule.

With [concurrent GPU work](evidence/npu.jsonl) on 3-1
(`1798548133527486047-d2aa0de3`), the V1 comparison used two ABBA
cycles of 5,250 frames per block. The CPU prepared the next image while
the NPU ran. Every frame matched all 1,001 scores. The GPU completed
469,024 verified vector sums in 60.10 s. The two packs together added
19,087,360 bytes at open. Free memory stayed constant across the blocks.

| Graph | Frames/s | Wall µs/frame | NPU busy µs/frame |
| --- | ---: | ---: | ---: |
| SDK | 714.07 | 1,400.42 | 1,358.47 |
| Native | 684.16 | 1,461.65 | 1,419.44 |

The device accounts for 60.96 µs of the 61.23 µs gap. No cooling
occurred in 482 samples across five sensors. The hottest reading was
46.44 °C. Temperatures were still rising, so this run establishes
coexistence for one minute only. It does not establish thermal equilibrium.

### Bank filters before splitting rows

Two 28×28×256 images leave 24,576 bytes of usable SRAM. The projection
needs 47,872 bytes for all its filters. The eight arrays already consume
16 filters each per input pass. Keeping those 128-channel groups separate
requires 24,064 and 24,320 bytes including read-ahead. Each pass reads
the same complete input and writes its own half of the output. This
preserves both passes and removes one external intermediate. The plan
uses 54 convolution commands, 584,263,680 multiply-accumulates and
390,537 logical external image bytes.

In [run 1798553434874279133-cfe5d640](evidence/npu.jsonl) all 192
frames matched all 1,001 scores. On 3-1, serial device time fell from
1,416.92 to 1,379.23 µs against the earlier band run. The paired SDK
controls were 1,353.54 and 1,353.18 µs. Serial wall time was 1,452.51 µs
versus 1,419.59 µs for the SDK. Concurrent input preparation reduced
those times to 1,423.83 and 1,396.60 µs. The first eight filters still
repeat 15,472,128 multiply-accumulates. Their share of the remaining
26.05 µs device difference is unknown.

### Assembling a whole image from bands

Keeping the 28×28×128 result in the last 100,352 bytes of SRAM leaves
room for five bands of 6, 5, 5, 5 and 7 rows. Each writes its rows
with a 784-byte plane stride. The next group reads the complete image
once. This removes the 101,376-byte external pool. Logical external
image traffic fell from 390,537 to 202,601 bytes. The extra band raised
the command count from 54 to 62, added 5,157,376 multiply-accumulates and
read 25,920 additional filter bytes.

In [run 1798558780157078914-1d6606f8](evidence/npu.jsonl) all 192 frames
matched all 1,001 scores. Serial device time fell to 1,371.96 µs versus
1,353.19 µs for the SDK. Serial wall time was 1,445.37 versus 1,419.79 µs
and with concurrent preparation 1,416.99 versus 1,397.12 µs. The 48%
reduction in logical image bytes saved 0.5% of device time. The count
excludes filters, cache refills and command traffic.

### Dense filter storage

A single zero used to select the zero-run dictionary for an entire
filter bank. Both dictionaries now share one histogram pass. Count each
core's prefix, payload, drain and alignment costs before writing the
smaller bank. Across 144 distinct banks, 88 shrank and none grew.
The MobileNetV1, MobileNetV2 and ShuffleNetV2 artifacts shrank by
36,864, 24,576 and 20,616 bytes respectively. One input per model
gave identical emulator output. With the new encoding, planar V1
[ran on 3-1](evidence/npu.jsonl) in 1,365.61 µs on the NPU and
1,440.17 µs overall (`1798562212720013222-b11d2800`).

### Interleaved RGB

The first filter can read three adjacent codes per pixel. An explicit
NHWC → NCHW input transpose then needs no CPU pass. The row stride counts
pixels. The pitch and the start of each overlapping band count bytes.
All five V1 and four V2 bands fit the original caches. No weights or
downstream graphs changed. The SDK simulator reproduced the first graph
of each sequence, and the source emulator matched the planar result on
three images.

On [3-1](evidence/npu.jsonl) each comparison ran 96 frames per compiler
in alternating blocks with identical RGB preparation. Times in µs/frame
include a serial run and a run preparing the next image concurrently.

| Model and run | Compiler | Serial NPU | Serial wall | Concurrent wall |
| --- | --- | ---: | ---: | ---: |
| V1 `1798562917294352391-62661297` | SDK | 1,353.35 | 1,420.75 | 1,397.95 |
| V1 | Native | 1,303.08 | 1,369.94 | 1,348.03 |
| V2 `1798562987028399648-9b71590a` | SDK | 1,468.57 | 1,536.13 | 1,513.62 |
| V2 | Native | 1,303.14 | 1,370.88 | 1,348.66 |

V1 matched all 1,001 probabilities on every frame. Native read counts
fell from 255,196 to 225,224 per frame compared with planar V1. V2
matched each compiler's own logits. The rounding difference below remains.

[Run 1798617185725277008-cd3e6d73](evidence/npu.jsonl) kept 3-1 busy for
419 seconds with CPU preparation and verification, 3,342,637 checked GPU
jobs and High NPU inference. After six minutes of warmup, two SDK–native–native–SDK
cycles of 5,250 frames per block matched all 1,001 MobileNetV1 codes on
42,000 frames cycling the same three images. Mean wall time was 1.350 ms
native and 1.402 ms SDK, including preparation. Mean device times were
1.307 and 1.359 ms. Free memory matched at all eight block boundaries.
Across the retained samples, no sensor's mean changed by more than 0.16 °C
between halves of the measurement window, below the 0.5 °C criterion.
Peak temperature was 56.048 °C, with no throttling or stale readings.
This measures sustained throughput. The repeated images add no accuracy coverage.

The timed V1 binaries were rebuilt from the [same model](sources.md#image-classifier-references)
on one host in fresh tmpfs directories. Native `--keep-rgb --single-round`
took 0.742 s with a peak child RSS of 114,868 KiB. SDK import, input metadata
and quantized export took 13.874 s and 4,321,588 KiB. Both outputs matched
their respective board inputs byte for byte. Each measurement spans process
startup through the deployable output, excluding container startup, simulator
builds and execution. RSS is the largest individual child, not the sum of
concurrent processes. Each toolchain ran once.

### Rounding and residuals

V1 and the SDK agree with one another but differ from TensorFlow Lite 2.7.3
`BUILTIN_REF` on 36, 10 and 7 probability codes. The A733 uses one rounding
step where the reference can use two. For example, in V2 the first filter
has a centered product of 103.497873 for accumulator 9,176. It becomes 103
directly, or 104 through the reference fixed-point intermediate.

In [run 1798529170749470670-901bf138](evidence/npu.jsonl) V2 ran as a
single sequence of 26 graphs with 35 links. All 1,719,963 bytes checked
across the 78 graph outputs matched the source emulator. The three
submissions took 1.474, 1.451 and 1.451 ms including input publication
and output acquisition. The SDK [packed residual](vendor-firmware/data/npu-image-schedule.json)
stores 24 channels in three groups of nine. Its 75,264 logical bytes
need 84,672 bytes including padding. The last simulated 64-byte read
ends exactly there. The loader checks the producer, each successive
row, filter lifetime and disjoint SRAM windows before admitting the graph.

Keeping nine rounded projections in SRAM removes nine graph boundaries
and 282,240 logical bytes of writes and reads per image. Both schedules
use one submission. The first comparison [timed out](evidence/npu.jsonl)
(`1798536840608559810-90021542`). Host simulation had passed. The SDK
selects [input capacity](vendor-firmware/data/npu-image-schedule.json)
at the start of each linked group. The compiler now sets it on all 27
producers. The loader rejects a change partway through a residual.

In [run 1798537789445105283-87a92ce1](evidence/npu.jsonl) the 17-graph
pack (`3e247fef11f14cd3c84dcafd6036f9f877bfaa515ccbc39d68167b6f8abdab99`)
and 26-graph control each matched all 1,001 logits on 96 timed frames.
Mean device time fell from 1.395 to 1.372 ms. Mean wall time fell from
1.477 to 1.447 ms, weighting serial and overlapped blocks equally.
The two schedules had distinct timeout limits for diagnosis. The first
failure did not identify the stalled operation.

The application reads only the final scores. After the [queue began
deferring CPU cache maintenance](designs/npu-fast-path.md#the-application-kit-publishes-into-a-shared-ring)
for private results, [run 1798546936326238405-744ce42a](evidence/npu.jsonl)
repeated both packs and all 192 frames exactly. Acquisition and release
fell from 16.73 to 0.64 µs on 17 graphs and from 22.14 to 0.70 µs on 26.
Mean wall times fell to 1.432 and 1.456 ms. Device times changed by less
than 0.5 µs.

The remaining 56×56×24 projection spans three bands of 19, 19 and
18 rows. Add consumes each rounded band directly and reads the skip
with the full 3,136-byte channel pitch. This removes another 150,528
logical external bytes per frame. The SDK simulator agreed on the seeded
image. On [3-1](evidence/npu.jsonl) (`1798549190682358443-21eab07c`),
all 192 frames kept all 1,001 scores. The 17- and 16-graph schedules
took 1,368.60 and 1,361.10 µs of device time, respectively. The 15
graphs outside the residual are byte-identical.

The host emulator decoded the SDK V2 graph directly. All 3,003 UINT8
logits matched the SDK simulator. On the random image an independent
reconstruction matched 659,904 intermediate bytes across 70 operations.
V2 returns logits, V1 returns probabilities.

The first native/SDK difference occurs at a residual. The native path
preserves the projection's quantization boundary. Adding before rounding
as the SDK does changed 143,457 of 649,152 residual codes when holding
the branch inputs and offset fixed. Separately, the A733 Add differed from ideal
dequantize/add/requantize by one code at 403 of 649,152 positions.
The native, SDK and TensorFlow Lite classifiers shared at least one
highest scoring class on each input. Native and SDK final scores still
differed by up to six codes.

On [3-1](evidence/npu.jsonl) (`1798556164578268933-0598f4e9`), each
graph matched its own simulation on all 96 timed frames. With serial
preparation, the 16-graph sequence took 1.361 ms on device and 1.436 ms
end to end. The SDK graph took 1.468 and 1.535 ms respectively. With
overlapped preparation the wall times were 1.406 and 1.512 ms. Graph
count alone does not explain the difference. The two compilers also
choose different layouts, tiling and arithmetic.

## Inception

Use the [Inception v1 input](sources.md#image-classifier-references),
the three [MobileNet images](#mobilenet), `--keep-rgb` and `--fuse`.
Nine four-way branches write adjacent channel planes. The native pack
at `4d35f9bce` (`a24241f2fe7025bd8e1957e44e472a2f01aa34c85909ef3b68acd5047e57b1ac`)
has 81 image operations and a linked five-pass Softmax under one submission.
The SDK graph (`1d49a0123eea625af2caa0f0bf5d9c66088eb2852dda60b26c9b02511b0506af`)
has 105 image operations and five Softmax passes. All 58 weight and bias
arrays matched the TFLite input. The SDK rounded 21 bias scales by one
binary32 step.

On [3-1](evidence/npu.jsonl) (`1798570959386451444-9202bbb0`) each compiler
ran 96 frames in four blocks, half with concurrent input preparation.
Both matched all 1,001 SDK probability codes on every frame. Against
TensorFlow Lite 2.7.3 `BUILTIN_REF`, maximum absolute differences were
1, 1 and 8 codes. Both compilers preserved each set of top-scoring classes.
These synthetic images check execution and layout. General accuracy needs real data.

| Per frame | Before | Five strips | Paired SDK |
| --- | ---: | ---: | ---: |
| Wall time, µs | 3,868.23 | 2,860.40 | 2,582.43 |
| Device busy, µs | 3,812.20 | 2,804.15 | 2,526.10 |
| Read counter | 908,237 | 665,276 | 492,496 |
| Write counter | 622,856 | 132,068 | 66,784 |
| External pool, bytes | 1,004,544 | 728,576 | 728,576 |

The next schedule streams single-tile filters and places the final
53 operations in SRAM. Giving each writer an individual ring passed
the simulators but failed at probability 10 during
[warmup](evidence/npu.jsonl) (`1798597080641920073-9ffa6770`). The application
stopped before opening the thermal window. Restoring a common aligned
ring per join kept every writer within the consumer's allocation.
In `1798597369783842818-6f5d968f`, streaming, retiling and the corrected
placement each matched all 1,001 pre-Softmax codes. A separate 8 × 16
convolution matched all 16,384 output bytes.

[Run 1798597453384107058-d14f0b9b](evidence/npu.jsonl) compared the corrected
79-operation image graph and linked Softmax against the same SDK pack.
All 192 frames matched. Native averaged 2,536.78 µs per frame (2,480.48 µs
device busy) against 2,582.62 µs (2,526.35 µs). Native reads and writes
fell to 503,156 and 74,016 events. The external pool used 578,048 bytes.

The counters are raw events. The [earlier run](evidence/npu.jsonl)
(`1798565787864205374-c014bb37`) wrote 802,816 and 602,112 bytes to DRAM
before the first two maxima. The new schedule keeps the first image in
strips, assembles 12 + 12 + 12 + 12 + 8 pooled rows in SRAM and combines
the second convolution with a 3×3 maximum. The 74-operation baseline
was slower even though it launched fewer commands. Both MobileNet
packs stayed byte-identical. The SDK simulator
also warned about `[0x18000,0x18400)` near the final logits. No explicit
input and output rings overlapped in the decoded pairs. The cause of
the warning remains unresolved.

Earlier [runs](evidence/npu.jsonl) timed out. A prefix completed the
first filter and stalled after adding the first pool. The working version
respects the [spatial and reduction tile limits](vendor-firmware/data/npu-image-schedule.json)
and drains the final pool. The run did not isolate which change was necessary.

### Sustained classification

[Run 1798641023184374143-32e0c376](evidence/npu.jsonl) used the eight
[COCO8 photos](sources.md#image-classifier-references) in numeric order,
converted to RGB and resized to 224 × 224 with Pillow 12.1.1 bilinear
interpolation. On the host the default compiler matched all 8,008 LiteRT
2.14 reference codes. With `--keep-rgb --single-round` it matched all
8,008 SDK codes. The two rounding modes differed at 79 positions by at
most eight codes and agreed on every top class. These comparisons measure
agreement between implementations. The inputs have no ImageNet labels.

The independent host emulator replayed the original SDK binary on seven
of these images and MobileNet V1 on one input. All 8,008 codes matched
the SDK. A separate negative check rejected a gap in the input rows and
overlap between live logits and the Softmax scratch buffer.

For the default two-round path, [run 1798643161966654348-fc6a9ec9](evidence/npu.jsonl)
compared two packs with the same 142 graphs. When no unsigned filter
shifts left, the compiler can omit the clamp and left shift. After eight
warmup frames per pack, two cycles of baseline, revised, revised, baseline
ran eight images per block. Submission through release fell from 415.241
to 413.545 ms per frame (0.41%). All 80,080 codes matched LiteRT.

[Run 1798646117576863376-eb63b491](evidence/npu.jsonl) moved 57 of 58
convolutions onto the NN engine and restored their sums from signed
16-bit windows before both rounding steps. The last filter kept the
exact dot shader to avoid three extra copies of the weights. The 140
graphs matched all 8,008 LiteRT codes on 3-1. Submission through release
averaged 61.761 ms per frame in one eight-image pass including startup.
This short run measures the exact path separately from the sustained
single-round comparison below.

[Run 1798647230765975410-0d971a2a](evidence/npu.jsonl) compared four
and eight pixels per shader thread on those same 140 graphs. Sharing
the channel lookup and shift setup reduced mean time from 61.681 to
52.849 ms per frame over two paired cycles. All 80,080 LiteRT codes
matched including warmup. Neither version throttled.

On 3-1, CPU image preparation and 3,219,194 verified GPU jobs overlapped
419 seconds of inference. After six minutes of warmup, two cycles of
SDK, native, native, SDK ran 2,880 frames per block. Every frame matched
all 1,001 SDK codes. Mean wall time was 2.531 ms native and 2.577 ms SDK,
a 1.79% reduction. Device busy times were 2.488 and 2.534 ms. Free memory
was unchanged across block boundaries. Peak temperature was 55.986 °C
with no throttling. The largest change in a sensor's mean between halves
of the measured interval was 0.219 °C, below the 0.5 °C criterion.

Each [fresh host build](#interleaved-rgb) reproduced the timed binaries.
The native single-round build took 0.965 s and 142,376 KiB peak child RSS.
The SDK took 12.210 s and 4,362,572 KiB. Both used the same input model
and fresh tmpfs directories. The measured native pack starts with SHA-256
`fd4457bff1554a03`. The SDK hash appears above.

### Host checks for larger working sets

The native emulator and pinned SDK simulator matched independent
calculations on a 257×257×8 depthwise input (9,984-byte cache), a
64×64×512 pointwise input (393,216-byte cache) and a 64×4×4,096 input
that needs a narrower tile. Splitting a 77×512 by 512×513 projection
into 64 and 13 rows with 257 and 256 outputs also matched. A previous
64-row schedule tried 17 filters per core when only 16 fit.

The simulators agreed on 513×176 LayerNormalization, 103×2,048 Softmax
and 513×514 GLU. GLU reads the two halves directly. These checks cover
new memory layouts on the host. Device timing and traffic remain open.

## Signed image classifier

Translate [VWW4](sources.md#image-classifier-references) with
`import_tflite.py` and use `import_onnx.py --sequence DIR --fuse` on the result.
Fusion reduced 73 jobs to 34 and 560 KiB to 448 KiB
(`d70cc028e3be50dbb4f0f21c67b00ecade1ab41b1b8824c159cfafda6f6057aa`).
The pinned simulator matched all 174,338 intermediate and final bytes on
the random input. The native compiler retained the original filter scales.
The SDK recomputed them as bias scale divided by input scale. This changed
665 of 5,346 by one binary32 step. Weight and bias codes were identical.

| Signed input codes | Native | SDK | TFLite Runtime 2.14 BUILTIN_REF |
| --- | --- | --- | --- |
| NumPy default_rng(0), uniform INT8 | 14, −70 | 13, −69 | 14, −71 |
| Real zero (−70) | −23, −4 | −24, −4 | −29, 4 |
| Horizontal ramp from −128 through 126 in steps of 2 | 3, −50 | 3, −50 | 4, −51 |

On [3-1](evidence/npu.jsonl) (`1798575601285779137-2816f914`), each compiler
matched its own simulated logits across 24 serial frames. After one warmup
each, the application ran four 12-frame blocks in SDK, native, native, SDK
order. Native took 225.51 µs per frame against 162.59 µs. Device time
was 209.63 versus 147.77 µs. Native ran 81 operations across 34 jobs.
The SDK ran 68 operations in one job. Raw read and write counters were
38,164 and 10,900 per native frame versus 22,348 and 4 for the SDK.

[Run 1798596595812719477-4ef0fe6e](evidence/npu.jsonl) repeated that
comparison after sizing pointwise filter blocks by accumulator capacity
and folding private zero borders into projections. The native pack fell
to 22 jobs and 408 KiB. All 120,066 simulator bytes matched on the random
input. Both compilers retained their own logits on every frame. Native
wall time fell to 185.06 µs versus 160.46 µs for the SDK. Device time
was 169.63 versus 145.85 µs. Native read and write counts fell to 34,624
and 7,508 per frame.

[Run 1798598672254094604-3510cfca](evidence/npu.jsonl) shared padded
inputs across residual branches when doing so saved traffic. The pack
fell to 19 jobs and 396 KiB. The SDK simulator reproduced all 88,066
observed native bytes. On 3-1 each compiler matched its own predictions
over the 48-frame comparison. The native and SDK means were 175.12 and
162.40 µs per frame, including 159.89 and 147.69 µs of device time.
The two compilers still differ on the inputs above.

Reducing four filter passes left traffic and latency effectively
unchanged at 175.22 µs, so we removed that change
(`1798602298656225980-23a5b30d`). Keeping five live residuals in SRAM
cut the schedule to 11 jobs and 147.98 µs (`1798602770068077216-1210290e`).
For the remaining branches the compiler can pad channels with exact
identity filters in SRAM. [Run 1798602964431122256-fd0e7756](evidence/npu.jsonl)
then took one job and 130.45 µs per frame versus 162.12 µs for the SDK,
19.5% less wall time. The respective device times were 115.74 and
147.27 µs. Read counts were 24,056 and 22,348. Both write counts were
four. The same three inputs and 48 interleaved frames reproduced each
compiler's own predictions. This establishes a scheduling gain only.

The first filter differed at column 20 on the random input. The
accumulator was 3,180. A single scale and rounding step took 6.499562
to 6. TFLite rounded the intermediate to 1,664, then divided by 256
and rounded 6.5 to 7. The difference can grow across layers. These
inputs establish neither an error bound nor classification accuracy.

## Integer convolution

For an explicit ONNX dequantize, float convolution and quantize sequence,
the compiler checks whether binary32 represents each scaled code, partial
sum and quotient exactly. If it cannot prove this, it preserves the float
operations. For example, dividing 3 by 6 gives exactly 0.5 and rounds to
zero. Multiplying 3 by a pre-rounded binary32 reciprocal in the integer
engine could instead round to one.

The NN command rounds once. The LiteRT importer now uses two rounding
steps for signed and unsigned filters unless given `--single-round`.
For legacy unsigned filters it multiplies the two input scales in
binary32 before dividing in binary64. When the NN engine can preserve
the relevant accumulator range in signed 16-bit windows, a shader adds
the planes and restores the offset. Otherwise a dot shader computes the
sum. Both paths include bias, multiply by a Q31 significand, round
the high product with ties toward positive infinity and round division
by a power of two with ties away from zero before storing the final byte.
The simulator also offered a type 9 convolution output. On hardware it
clipped the sum and left part of the output unwritten
(`1798581658120287845-0209fc05`). The loader now rejects this mode.

For each [speech input](sources.md#image-classifier-references), start
NumPy's `default_rng(300)` afresh and draw `integers(-128,128,shape,dtype='i1')`
in the original TFLite layout. The reference is TFLite Runtime 2.14
with `BUILTIN_REF`. The columns count unequal output codes in emulation.
The single-round column records the earlier comparison.

| Graph | Single round | Integer rounding | Largest remaining difference |
| --- | ---: | ---: | ---: |
| DS-CNN | 1 / 12 | 0 / 12 | 0 |
| Wav2Letter | 577 / 4,292 | 0 / 4,292 | 0 |

All Wav2Letter codes now agree after Softmax on these 148 synthetic frames.
On [3-1](evidence/npu.jsonl) DS-CNN and four dot products including
cancellation beyond 2²⁴ matched all 1,405 bytes (`1798583291493675316-b94b2eaf`).
Three multi-filter projections, a six-axis permutation and a binary16
expression with a one-element tail matched 411,320 bytes
(`1798584459547595754-f106bbbd`). These checks test arithmetic only.

For SSD MobileNetV3, the planar photo input had SHA-256
`a7952307fa48b9dbd0cf1f10d0233db43ac0d9070c867547dfbed94de4e90a60`.
The board matched all 193,230 reference bytes before detection decoding.
Sharing each input load across two or four filters reduced the time for
one joined submission of 260 jobs and 284 links from 147,406 to 134,791 µs
(`1798583669307005951-f0b42174`, `1798584548890230275-0ac6dde0`).
One pair of runs cannot establish sustained performance.

On [3-1](evidence/npu.jsonl) (`1798579569407056605-09fade2e`), one
submission ran both default graphs and YOLOX. All 305,969 output bytes
matched the emulator. The SDK simulator agreed at all 13,336,628 stage
output bytes. A later planner change combined private pooling and filter
jobs. YOLOX went from 91 jobs and 114 links to 83 and 103. Its 301,665
emulated output bytes stayed identical.

## Object detection

Translate [MobileDet](sources.md#image-classifier-references) with
`--keep-rgb --cpu-detection boxes.h` and compile the ONNX with `--sequence DIR --fuse`.
Convert the photo to RGB and resize it to 320×320 with Pillow bilinear
sampling. The NHWC bytes hash to
`43276f7631df5606001ba41ae2b1fd8b56207c8e6b99eec2de81e71ef62202b3`.
Folding 11 private conversions into two joins removed 376,860 bytes of
intermediate reads and writes. Both outputs were unchanged.

The pinned simulator matched all 1,809,976 bytes from 53 native jobs.
On [3-1](evidence/npu.jsonl) (`1798574865145127972-910827cf`), all 8,136 box
and 185,094 score bytes matched the native emulator. The application
decoder matched TFLite's final operator on the host for all ten detections
and all 20 from SSD MobileNet V2 when given the same output tensors.

On the original input, TFLite and native differed at 4,360 box and 13,687
score positions, by up to 10 and 18 codes respectively. Supplying the same
12 feature tensors to both detector tails eliminated the differences.
The SDK also changed the pre-sigmoid scale and zero point from 0.0485784
and 220 to 0.0313735 and 201. All three chose class 16 first, scoring
0.7461 (TFLite), 0.7500 (SDK) and 0.7539 (native). One photo cannot
establish detection accuracy.

For EfficientDet Lite0, [3-1](evidence/npu.jsonl)
(`1798577516770920077-8bf144bb`) ran 131 jobs and the application decoder.
All 76,824 box and 1,728,540 score bytes matched the emulator. The SDK
simulator matched the native graph at all 10,091,192 stage output bytes.
On the same tensors the application and TFLite agreed on all 25 classes
and scores, with corner errors below 0.000001. On the photo, native and
TFLite chose class 16 at 0.73828125. A separate SDK compilation changed
the quantization and scored it at 0.7421875.

With the default two-stage INT8 rounding, [3-1](evidence/npu.jsonl)
(`1798633335744471400-31379fe8`) matched LiteRT `BUILTIN_REF` on all
14,442,912 bytes from tensors 596 and 593 across [COCO8](sources.md#image-classifier-references).
The decoder matched all 200 classes and scores, with corner errors below
0.000001. Resize RGB directly to 320×320 with Pillow bilinear interpolation.
The separately compiled SDK simulator output differed in 371,156 of 614,592
box codes and 149,724 of 13,828,320 score codes on the same inputs.

Using the same LiteRT decoder, take scores ≥ 0.5 in descending order.
Match each box to the unused same-class label with highest intersection
over union, requiring at least 0.5. LiteRT and native each returned 11
matches out of 30 labels. The SDK returned 12, including one more on
image 9. None had false positives at this threshold. Eight training images
cannot establish general accuracy or a performance advantage.

On the same eight inputs, all three native packs met those criteria.
The times below are means from submission through release, excluding the
CPU decoder. The tensor column is the largest page-rounded tensor, not
the memory needed for a whole inference. See [board runs](evidence/npu.jsonl).

| 5×5 depthwise implementation | Graphs | Largest tensor (bytes) | Mean (ms) | Run |
| --- | ---: | ---: | ---: | --- |
| Expand and transpose | 400 | 9,601,024 | 569.953 | `1798633335744471400-31379fe8` |
| Two reads per row per pixel | 382 | 2,461,696 | 652.907 | `1798634006839319002-53d616d1` |
| Share rows across pixels | 391 | 2,461,696 | 500.925 | `1798634691047957222-e9e37e96` |

The compiler now pads the border once. Four adjacent outputs share each
row through DP16 byte selectors. Stride one needs five input reads and
stride two needs ten, down from forty. The pinned simulator and instruction
emulator matched independent integer arithmetic for both strides.

For the first COCO8 input in filename order, [two runs on 3-1](evidence/npu.jsonl)
measured the joined graph and then each of its 391 jobs separately.
In `1798638438648420149-9ad9b5e8`, dot products took 54.65% of separate
cycles and depthwise filters took 36.57%. All 117 transposes took 1.26%.
Preparing signed Q31 rounding once per filter cut joined latency from
502.057 to 472.161 ms (`1798639081164444462-e458512d`). All four passes
matched 1,805,364 reference bytes and 25 detections. Host emulation of
the new pack matched all eight images. The latency pair covers one image.

[Run 1798639912206235729-db7efe24](evidence/npu.jsonl) shared 12 transpose
and nine copy programs. All 391 registrations kept their own bindings.
Storing 370 distinct binaries saved 300 KiB (6,758,400 bytes total).
Both passes on the same image still matched every byte and detection.

[Run 1798648353959313243-e5084382](evidence/npu.jsonl) mapped 61 signed
convolutions to the NN engine. On image 25 the joined time fell from
472.643 to 434.895 ms. The joined read counter fell from 26,874,504 to
18,053,204 and writes rose from 5,389,964 to 8,271,680. The pack grew to
10,084,352 bytes and the maximum tensor reservation from 2,461,696 to
10,371,072 bytes. Both board passes matched 1,805,364 bytes and all 25
detections. Host emulation matched the saved outputs on all eight photos.

[Run 1798655234081755839-65d10288](evidence/npu.jsonl) on 3-3 folded 42
depthwise and six dot-product sign conversions into the final stores.
The pack fell from 453 to 405 jobs and saved 384 KiB. The tensor reservation
stayed the same. Joined reads fell to 17,983,924 and writes to 8,059,676.
Both passes matched all head bytes and 25 detections on image 25. A single
joined time of 434.208 ms does not establish a speedup.

The exact path splits each filter's useful accumulator range across
INT16 planes. [Packing only the planes each filter needs](evidence/npu.jsonl)
(`1798662365059183844-af662185`) cut tensor storage from 10,371,072 to
5,988,352 bytes. Using that depth to compare NN and shader traffic moved
another 33 convolutions to NN (`1798662497866048817-4250ad0e`).

| Plan on 3-3 | Jobs | Pack bytes | Read counter | Write counter | Submit to release, ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Uniform | 405 | 9,691,136 | 17,983,924 | 8,059,676 | 434.208, 434.893 |
| Packed | 405 | 7,913,472 | 16,003,152 | 6,582,464 | 424.896, 426.867 |
| Packed with updated engine choice | 409 | 9,412,608 | 13,553,872 | 7,434,624 | 403.566, 404.706 |
| Packed with SRAM handoff | 320 | 9,113,600 | 13,025,072 | 5,100,844 | 400.372, 401.335 |
| SRAM with shorter input tiles | 316 | 9,134,080 | 13,486,736 | 4,204,044 | 397.855, 399.366 |

The times show joined then separate submission on image 25. Both matched
the two output tensors and 25 detections. Counters refer to the joined run.
Host emulation of the earlier packed path matched all 14,442,912 saved
bytes on eight images.

[Run 1798664880745525414-e2274649](evidence/npu.jsonl) kept 89 of 94
INT16 intermediates in SRAM. Allowing the input cache to shorten spatial
tiles without changing the encoded kernel groups raised this to 93 in
`1798665141447276763-0dd441df`. Of those, 29 used multiple channel tiles.
The remaining pair would reload 8,294,400 input bytes to save 5,632,000
bytes of intermediate writes and reads.

Against the 409-job plan, tensor storage fell from 5,988,352 to 2,818,048
bytes and graph storage grew from 425,984 to 434,176 bytes. The write
counter fell 43.5%. The 5.711 ms difference in joined time does not
establish a sustained speedup.

With the same 316 jobs and input, sharing channel setup across pixels
and widening 3×3 row loads cut joined time from 397.855 to 345.166 ms
in [run 1798668090080752477-ab09e676](evidence/npu.jsonl). Both submissions
matched all 1,805,364 bytes and 25 detections. In separate dispatches the
93 convolution and rescale pairs used 100.2 million cycles, down from
124.9 million, and 3×3 depthwise fell from 104.8 to 84.9 million.
Keep explicit 5×5 padding. Handling the border in each thread saved
5.0 million copy cycles but added 32.5 million compute cycles in
`1798667927195652236-6f5bdeec`. Keep four outputs per thread for 5×5.
Wider row reads and skipping idle dot-product threads preserved the
results but raised joined time to 349.912 ms in `1798669944858222697-c61721a3`.
The 5×5 stages alone rose from 41.49 to 45.43 million cycles.

Tighter coefficient bounds and paired accumulator reads reduced the
same detector's convolution tiles from 177 to 166. [Run
1798673017323840846-2ac46d13](evidence/npu.jsonl) matched all output
bytes and 25 detections in 336.795 and 338.594 ms, compared with 345.166
and 346.756 ms above. The 93 pairs used 93.4 million cycles. The joined
read counter fell from 13,384,352 to 13,070,040.
Removing a redundant input conversion left 315 jobs. [Run
1798673173573732079-97a47920](evidence/npu.jsonl) matched the same outputs
in 337.026 and 338.264 ms. Writes fell from 4,203,100 to 4,169,432 while
reads rose to 13,471,300. Fewer jobs alone did not improve latency.

When the output zero point equals the lower clamp, negative accumulators
can be clamped before Q31 scaling. Folding sign changes through private
byte operations also removed 14 jobs. With both changes, [run
1798675110960765210-b3ac8b83](evidence/npu.jsonl) matched all 1,805,364
bytes and 25 detections in 309.350 and 310.726 ms. A tighter SRAM layout
cut the convolution tile count from 166 to 161, but [run
1798674974945326512-a63acf7d](evidence/npu.jsonl) took 310.774 and
312.042 ms and raised the joined read count from 13,249,332 to 13,562,876.
Keep the original bank sizing.

Charging the dot shader for input preparation and padded weight reads
changed one engine choice. [Run 1798675249235256209-120421af](evidence/npu.jsonl)
matched both heads and 25 detections in 308.318 and 309.792 ms. The pack
shrank by 4 KiB. One extra accumulator spill raised joined reads to
13,365,116 and writes to 4,224,352. The roughly 1 ms difference from the
301-job control is a single observation. The combined changes lowered
latency by 8.5% relative to the 315-job baseline on this input.

On five more [sample images](sources.md), native host emulation matched all
9,026,820 LiteRT reference bytes and all 125 decoded results. The SDK
simulator differed from LiteRT at 232,431 box and 91,903 class bytes.
This compares numerical agreement. The five images have no detection
labels in this test.

For a fresh build on the same host, cut the model at those two tensors
(`heads.tflite` SHA-256 prefix `41354834713a8e8c`). Use one thread per
math library and fresh tmpfs directories. Native `import_tflite.py --sequence`
took 0.742 s and 118,668 KiB peak child RSS. SDK import, input metadata
and quantized export including simulator setup took 73.213 s and 4,511,568 KiB,
excluding container startup. These are single build observations using
Linux `RUSAGE_CHILDREN`, which reports the largest process, not the sum.
The native pack (`0b6157ffd3ec3d4b`) ran on 3-1. The SDK reproduced its
simulator binary (`a479f19f63f92c41`), which initially failed RGB admission.
The [later grouped run](#streaming-and-layout) does not isolate its device time.

## Encoder layout

A 1×1 projection has no spatial dependencies. Viewing a channel of 128
INT16 positions as two rows of 64 removes the 16-position tail after
a 112-wide tile. It preserves the 256-byte channel stride and
[filter grouping](vendor-firmware/data/npu-image-schedule.json). The
depthwise output already has the order the next projection needs. Swish
acts on each code independently, so the two inverse transposes around
it cancel as well. A 128-frame tile across 16 layers drops 96 internal
steps. Graph interfaces and quantization stay unchanged.

[Run 1798533459774252898-4c31b919](evidence/npu.jsonl) compared the first
entry, context, temporal and feed-forward blocks on 3-1. For each layout
the times below sum four mean submit-to-release measurements. Each block
had one warm-up and two passes of eight calls in opposite order. The
same recorded inputs went to each block. All eight outputs (406,528 bytes)
matched the reference simulator. There was no thermal throttling.

| Layout | Four blocks |
| --- | ---: |
| Reference | 1,282.13 µs |
| Retain channel order | 1,158.63 µs |
| Fold tiles | 1,219.14 µs |
| Both | 1,090.28 µs |

For 1,056 layer tiles the stage timings predicted 203 ms saved.
[Full recognition](status/mimus.md) saved 189 ms.

All three attention projections read the same normalized matrix. Transpose
it once and keep it live through the last projection. The matrix engine
already emits K in the order the next graph reads. For Q and V, transpose
each head as it leaves SRAM. Apply the inverse layout change when reading
context. This removes 316,416 bytes of intermediate results per layer tile
without changing external tensor sizes or arithmetic.

[Run 1798539952465124199-e9a6876d](evidence/npu.jsonl) used the same
two-pass comparison. Entry fell from 452.92 to 377.87 µs and context
from 223.59 to 212.26 µs. The six outputs matched the independent
simulator byte for byte. The predicted saving was 91.23 ms across
1,056 layer tiles. Recognition saved 89.75 ms. Both comparisons exclude
model preparation and leave the attention update and subsampling unchanged.

Each attention query needs 128 entries of a 191-column position matrix.
Query `r` starts at column `63-r`, so the next row starts 190 codes
later. Retaining the full 64×191 pitch between heads avoids copying
97,280 bytes to another part of SRAM. The context update and normalization
each need one scalar per query. Give each query its own plane of 44 rows
and use a zero row stride for the scalar in SRAM. These two changes take
the graph from 58 to 43 commands and preserve the intermediate rounding.

[Run 1798541848224367594-fbb108ab](evidence/npu.jsonl) used nonzero prior
state and 41 masked keys. All 23,552 output bytes matched the simulator.
Across 16 calls per layout on 3-1, the original mean was 234.96 µs.
The position view took 226.74 µs and both changes together took 190.89 µs.
Over 5,040 updates that predicted a 222 ms reduction. The full recorded
workload saved 228 ms.

Two differences use the same rounded maximum. Keep its 512 bytes above
the packed weight matrix and the store scratch until both finish. A
single store exports the result. One signed subtraction covers all heads,
replacing four vector loads and four passes. The second difference reads
the same SRAM codes. The graph now takes 37 commands and 34,856 bytes.

With the same history and mask, [run 1798545847347421186-ff301030](evidence/npu.jsonl)
matched all 23,552 simulator bytes on 3-1. The paired means were 190.61
and 184.52 µs, 16 calls each. Across 5,040 updates that predicts 30.69 ms.
The [full application](status/mimus.md) saved 30.29 ms.

### Matching matrix tiles to the accumulator

Each of eight arrays holds 32 accumulator lines. One line covers 16
INT16 positions per kernel. For 64 queries, keep eight kernels on each
array and process 64 positions at once. The key product uses two rows
of 64 positions. The position product covers 191 columns in three
tiles. Both read the right operand in one kernel group. The previous
schedule needed two groups for each product.

[Run 1798560297288093921-86eb7eed](evidence/npu.jsonl) kept the mask,
history and all buffer pitches unchanged. All 23,552 output bytes
agreed with the SDK simulator. Across 16 jobs per schedule on 3-1,
mean submit-to-release time fell from 185.44 to 167.53 µs. That predicts
90.27 ms saved over 5,040 attention updates.

External kernels behave differently. At the same number of tile visits,
eight kernels per array raised reads from 18,488 to 24,632 counts for a
128×128 square product and from 23,268 to 35,272 for two 63×63 by 63×244
products. Both ran slower in [run 1798561946594097122-0c125d35](evidence/npu.jsonl).
Keep the wide external tile. Counted reads cannot be converted directly
to payload bytes. Even the same 61,488-byte result took 3,848 or 6,804
write counts depending on the tile.

The residual adder already halves its second input by interpreting the
same codes with one more fractional bit. Transposing directly into its
input removes a unit-scale pass in each entry and feed-forward block.
The SDK simulator matched all 271,360 bytes of the two saved block
outputs. The [combined run](status/mimus.md) saved 88.71 ms. That
comparison does not isolate the effect of the unit-scale pass.

The host emulator also computes adjacent columns together and skips the
63 unused position scores in each row. A single host comparison of 32
calls on the same graph and input reduced process CPU time from 3.699
to 2.596 ms per update.

## Row broadcasts

The on-chip scalar trick has a memory constraint. A candidate reading
the maximum from an external output timed out on 3-1. A standalone
multiply with two independent external inputs also timed out, even though
both graphs passed the simulator. The watchdog restored FEL both times.
See [runs 1798542319734382917-0dac4890 and 1798543121656826827-5f5f87fd](evidence/npu.jsonl).
Keep external zero-stride NN reads disabled.

For external data, the image shader reads the scalar at (0, row) and
uses its first lane for both halves of each eight-code vector. A 256×44
multiply now needs one dispatch in a 2,912-byte graph instead of 11,264
single-code dispatches. [Run 1798543726973487436-c1f63456](evidence/npu.jsonl)
also covered subtraction with the column on the right (2,015×32) and
left (256×128). All 217,024 output bytes matched independent arithmetic,
the source emulator and the pinned simulator.

## Channel concatenation

For [run 1798501770396677518-63ed5f57](evidence/npu.jsonl), the pinned
compiler lowered ONNX Concat along axis 1 to two `TensorCopy` operations.
The inputs have shape [1, 2, 8, 16] and [1, 3, 8, 16]. For flat index i
in each input, use 1 + i/512 on the left and −(1 + i/512) on the right.
These values have exact binary16 representations. The expected output
contains all left channels followed by all right channels.

The application reproduced all 2,076 graph bytes. The emulator, simulator
and NPU matched all 1,280 output bytes. The second transfer starts at
offset 512 in the output. This separate test does not exercise the
older `ConcatLayer` encoding.

## Finite binary16 inputs

[Run 1798519863231366859-fc6c766e](evidence/npu.jsonl) matched the
independent math reference on 3-1 for **all 63,488 finite inputs each**
to Sin and Exp. The host emulator agreed. Both the CLI and ONNX importer
use these shaders. This check covers the A733 half-precision contract,
including its handling of very small values.

To reproduce the [check digests](../checks/npu-toolkit.py), enumerate
finite binary16 encodings in unsigned order. Treat zeros and subnormals
as +0. Compute `sinq` and `expq` in GCC binary128, saturate at ±65,504,
round to binary16 with ties to even, and replace zero or subnormal
results with +0. Store little-endian. The board used 62 jobs of 16 × 64
values per graph. The result says nothing about nonfinite inputs.

The shaders reduce the **original input** by a multiple of π or ln 2
using split constants. Sin keeps a sticky bit before narrowing. Exp
rounds the residual exponential near 8,192, where binary32 spacing
matches binary16 spacing near one, then rescales by a power of two.
The [shader source](../tools/npu/shader.c) uses 53 instructions and
six temporaries for Sin and 45 and five for Exp. The original shaders
use 25 and five and 21 and four respectively.

**Reference differences.** The SDK simulator's original Sin differs
from the independent reference on 6,822 inputs. Its Exp differs at
`0x1f79` and `0x25cf`. Reproducing that simulator exactly on the device
(`1798519067856807841-84c7a622` for Exp) would retain these errors.
Use `sin-reference` and `exp-reference` to reconstruct the SDK binaries
for comparison only.

A SunstoneOS application previously compiled the original shaders on
3-1 (`1798502928504348510-5b52e53a`). The device and SDK simulator
differed by one half code on 12 Sin and four Exp results. Floor matched.
Capturing the two Sin factors before narrowing led to the separate
`--device-sin` mode, which matched every original Sin result on 3-1
(`1798511305902095089-3de447f9`). For Exp, all 128 input products
matched. Argument truncation alone could not explain the difference
(`1798518764662268256-b526c94a`).

**Long axes.** The SDK can overflow a 16-bit [descriptor field](hardware/npu-command-formats.md)
at 65,536. The loader rejects an oversized field. Native unary graphs
split the work while preserving the tensor shape. Floor and Reciprocal
matched all 131,074 output bytes each on 65,537 elements
(`1798512787314464655-1a2ef839`, `1798513770324708394-41957e69`).
Two rows of 32,768 elements left one value for a second dispatch.

## Larger graphs and connected stages

The second operation in a matrix chain reads the rounded intermediate
at its own scale. On 17×173 matrices the source emulator, SDK simulator
and independent round-to-even, saturating arithmetic agreed on all
8,823 codes. The cases used Q1 × Q3 → Q3 followed by addition with
binary16 in either operand order → Q4, and binary16 addition → Q3
followed by multiplication with Q4 → Q2.

A private ReLU and a binary16 conversion can share the converter's
lower clamp. Scaling by a positive power of two and rounding both
preserve order and zero. A shared input keeps its negative codes for
the other readers. On [3-1](evidence/npu.jsonl)
(`1798549756250659707-7863a19b`), the device, SDK simulator and source
emulator agreed with independent arithmetic for every signed 16-bit
input from Q16 to half and all finite binary16 inputs to Q12. This
removes a graph, one write and one read per element in the
[mixed precision example](../tools/npu/README.md#connected-graphs).

The [3-1 results](evidence/npu.jsonl) distinguish three comparisons. A matching
binary checks the encoding. Simulator output checks the numerical model.
A device run also checks alignment, transfers and synchronization.

* **Vision.** Two stride-two Conv/ReLU stages processed 360 held-out
  scikit-learn digits resized to 28×32. Training used the other 1,437 images.
  The CPU widened the 448 unsigned features per image to signed 16-bit.
  The NPU projected batches of eight onto ten classes with six zero lanes.
  All 161,280 feature bytes and 11,520 score bytes matched the integer
  reference. Host argmax and the floating-point baseline each classified
  345/360 correctly (`1798505498640950206-f8b7e6c8`). The first trial
  failed at byte 56. Alignment in word 19 depends on the channel stride,
  even when the entire tensor ends on a cache line.
* **Joined vision.** Keeping UINT8 features allowed a direct link through
  Flatten to the dense classifier. All 3,600 scores matched the emulator
  (`1798511636361240026-0cd8b92a`). This version classified 344/360
  correctly, one fewer than the widened version. With `--fuse` the same
  ONNX model produced one 8,264-byte graph. A cached two-graph declaration
  caused a refusal before execution (`1798517675565875951-9bc711e6`).
  Scoping the declaration to the application fixed the mismatch. The
  unchanged fused pack reproduced all 3,600 scores on 3-1
  (`1798517821745075197-2d0d433e`). The paged pack shrank from 20 to 16 KiB,
  while the graph and tensor allowances rose from 8 + 4 to 12 + 8 KiB.
* **Held-out letters.** A 24×24 input fed a convolution, a strided
  depthwise filter, a pointwise filter and a dense classifier. Training
  used 312 Noto glyphs, calibration used 52 of those, and testing used
  52 Liberation glyphs. The SDK, native pairs and native SRAM chain
  matched all 1,352 logits on 3-1 (`1798519472254197123-f8cac97f`).
  Each classified 49/52 correctly. The native output scale differed
  from the SDK by one binary32 step. The chain needed no external
  pool. Four half/fixed conversions matched all 204 values.
* **Tiled images and classifier heads.** [Run 1798522509148881966-4d4bf65b](evidence/npu.jsonl)
  exercised all nine taps of a depthwise filter following a 64×88×100
  expansion. The 140,800 result bytes matched NumPy indexing and the SDK
  simulator across strip boundaries. An asymmetric padding case, a
  [1,3,1,1] channel Softmax, the rebuilt LeNet and the 52 held-out letters
  brought the total to 142,259 matching bytes.
* **Connected products.** A fused MatMul/ReLU fed a second MatMul through
  a resident link in one submission. Inputs were [2,8,32], [2,32,16] and
  [2,16,12] at Q13. All 256 intermediate Q10 and 192 final Q9 codes matched
  the SDK with runtime links (`1798506813185435781-e2d0f060`). The generated
  `edges.c` and depth-two declaration also matched with the application
  calling `ss_npu_queue_open` (`1798508473922454686-7bffe766`).
  A separate [2,8,32] × [2,32,16] product with Q21 and Q−3 operands
  and Q2 output matched both the SDK binary and all 256 simulator codes.
  It and an 8×512 by 512×512 projection also matched on 3-1
  (`1798508916416210757-83585ba5`). The projection uses 3 + 3 + 2 input
  rows per load. Its 278,272-byte cache and two 8,192-byte rings fit
  in 416 KiB even though the old worst-case estimate rejected it.
* **Other shapes.** A 265-channel Pad and rectangular products matched
  53,512 bytes. Batched Gather, RGB Resize and binary16 reciprocal matched
  3,260 bytes. A three-head, 64-frame relative shift matched 49,152 bytes.
  The simulator runner must preserve FP32 inputs for this comparison.

### Broadcast matrix offsets

For [2,1,8,32] × [1,3,32,16], the first input repeats across the inner
batch axis. The second repeats across the outer one. Expected byte offsets
are [0,0,0,512,512,512] and [0,1024,2048,0,1024,2048]. The pinned export
used [0,512,1024,512,1024,1536] and [0,1024,2048,3072,4096,5120].
Both exceed the respective input buffers of 1,024 and 3,072 bytes.
The loader rejected that export. Only the source-built binary ran on 3-1.

With signed Q13 operands, accumulate in signed 64-bit, divide by 65,536,
round ties to even and saturate to signed Q10. All 768 codes agreed
between this calculation, the emulator and the device. The SDK simulator
differed on 640. A shared left operand gave two one-code SDK differences.
A shared right operand matched exactly. The three native cases matched
all 1,280 codes (`1798507175050967823-31465c9f`).

### Broadcast arithmetic and higher-rank reductions

Port 3-1 matched all 3,296 SDK output bytes and returned to FEL
(`1798510095788011040-e266dffd`). The emulator matched the same bytes.
Add and Mul combined [2,1,3,16] with [1,4,1,16]. Sub reused [7] across
[2,8,7]. Grouping crossed strides reduced Add and Mul
from 24 launches to two each. Reusing rows in the stream processor cut
Sub from 16 to two. Softmax on [2,3,4,32] took five operations versus ten
in the SDK. These counts exclude initialization.

On 3-1, the revised broadcasts, convolutions, dense layer, asymmetric Pad,
nearest Resize, pooling, three-way Concat and Swish matched 88,356 simulator
output bytes across 16 graphs (`1798511829642146725-00029c72`). A 2,051-output
convolution exercised both channel count bytes on all eight cores
(`1798512898864968351-6915c852`). Two stride-two filters shared a 6,144-byte
kernel cache at 16 hidden and 32 output channels (`1798513260985993882-a0398c65`).

### Paired performance on 3-1

Each row averages two blocks per implementation at each queue depth.
After warm-up the order was SDK, native, native, SDK, with 128 submissions
per block. The 24 MHz timer includes submit, wait and release. CPU copies
and the output comparison after each block are outside the interval.
All blocks matched. Times are microseconds per job.

| Graph | SDK depth 1 | Native depth 1 | SDK depth 8 | Native depth 8 |
| --- | ---: | ---: | ---: | ---: |
| Crossed Add | 11.66 | 11.67 | 9.09 | 9.07 |
| Padded 3×3 convolution, 28×28×16 to 32 | 13.62 | 13.45 | 11.05 | 10.76 |
| Dense 128×176×180, initial | 52.40 | 60.31 | 50.58 | 58.37 |
| Same dense, shared scratch | 52.18 | 50.42 | 50.58 | 46.71 |

The first pair (`1798512023947465385-5924d7a1`) exposed extra load tiles
in the 8 KiB dense window. Reusing the transpose scratch for loads kept
SRAM at 225,280 bytes and reduced the graph from 42,984 to 39,624 bytes
(`1798512366993851515-6ed766b7`). Over 524,288 depth-eight submissions
(`1798513365497583447-7dcee1ef`), the revised graph averaged 46.68 µs
versus 50.57 µs for the SDK. One additional synchronous submission per
block including input and output copies averaged 77.76 versus 79.69 µs.
Temperature rose from 30.4 to 38.1 °C over 25.5 seconds without throttling.
Thermal equilibrium and concurrent accelerator load remain untested here.
