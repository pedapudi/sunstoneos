# Host NPU compiler and numerical fixtures

The [source-built toolkit](../tools/npu/README.md) compiles and emulates
individual operations, connected graphs and the Mimus encoder. A SunstoneOS
application can call the C library on the board. The host handles ONNX import,
model calibration and package construction. Application builds use the native compiler by default, including
[vision and control](../apps/vision-control/README.md). The pinned x86-64
tools are an explicit comparison path. Unsupported inputs fail at build time.

The board runs the [native loader and driver](status/npu.md) under FreeRTOS.
The loader [decodes](nbg-model.md), [checks](nbg-checksum.md) and
[assembles](nbg-assembly.md) each graph.

## Plan for compiler parity

[Compiler parity](https://github.com/pedapudi/sunstoneos/issues/12) means
covering the inference graphs that ACUITY 6.30.22 and IDE 5.11.0 map to
the A733. Match the input contract, numerical semantics and accelerator
placement under equivalent settings. Check suspected SDK errors against
the model specification. Track SDK binary compatibility, instruction
replay and performance separately. Explore other hardware modes only
when they solve a demonstrated problem.

1. **Identify missing behavior.** Compare SDK import conditions with the
   instructions it emits and the graphs the native compiler rejects.
   Check types, shapes, layout, precision and execution device. A matching
   rule name alone cannot establish accelerator support. Report CPU work
   separately.
2. **Make operations compose.** Keep placement decisions in the shared
   hardware encoder. The importer supplies shapes, precision and live
   consumers. Try a fused plan first when the intermediate is private.
   Build the separate stages only if needed. Keep observable output
   lengths distinct from buffer capacity, including for empty results.
3. **Verify the emitted program.** Extend the [binary interpreter](https://github.com/pedapudi/sunstoneos/issues/41)
   for new instructions. Compositions of known instructions can reuse it.
   Keep the numerical oracle independent of the emitter. Check the result
   through a downstream consumer against ONNX or LiteRT. When a compiler
   refactor reproduces the tested package byte for byte, reuse its device
   results if the runtime and operating conditions are unchanged.
4. **Optimize across operations.** Compare legal plans at the same
   precision on complete graphs. Time a single operator only when it
   resolves a specific bottleneck. Account for conversions, transfers, launches and peak live
   storage before tuning a kernel. The [rounding example](npu-conformance.md#integer-convolution)
   shows why a faster command can change the result.

Once the graph works, move to the next gap unless a correctness risk,
resource regression, application requirement or shared bottleneck warrants
deeper work. Confirm placement and numerical behavior on the A733.
Host test counts alone cannot establish either.

## Graph boundaries and memory

The two host importers share a [typed lowering pass](../tools/npu/tensor_ops.py).
LiteRT contributes its tensor order, constants and operator options. ONNX
provides schemas, shape inference and function bodies at the requested
opset. The compiler evaluates constant subgraphs, then turns live operations
into transfers, expressions, reductions and specialized kernels. An input
can determine a shape or a type without becoming a device buffer.

The compiler chooses byte kernels one region at a time. A private
dequantize, operation and quantize chain can use a fused byte kernel
when its layout, scales and rounding match. Surrounding operations
still use their own types. A constant result has one output and no
input buffer. The loader checks that embedded copies cover the output
in order and that each source offset matches its destination offset.

For a reduction over consecutive axes, the product of the following
dimensions is the stride between samples. FP32 reductions and scans use
that stride directly. Disjoint axes still need a permutation, which
multiple reductions can share. A comparison consumed within an
expression stays in registers. If an application also asks for its mask,
the compiler stores the mask as bytes and converts it for later arithmetic.
The [device comparison](npu-conformance.md#typed-graphs) covers both paths.

FP32 Softmax uses one shader. Each thread finds the row maximum, adds
the shifted exponentials with compensation, then rereads the scores to
write the normalized result. This trades reads for fewer launches and no
full-size scratch tensor. A negative infinity masks a score. Starting the
maximum at the lowest finite value avoids subtracting two infinities.
The sum is at least one whenever a finite maximum exists. Using one as
the divisor for an entirely masked row leaves all probabilities zero.

LiteRT byte Softmax has a different rounding contract. The compiler
derives 256 fixed-point exponentials from the input scale. The shader
uses the distance from the row maximum to look up each value, adds them
in Q12.19 and divides with a fixed-point reciprocal. The signed sum
can hold at most 4,095 maximum terms. Use the floating implementation
only when the application permits a different rounding policy.

The unit of compilation is an operation on typed tensors. The importer
determines shapes and scale factors. The C encoder lowers a legal operation
to device commands. A command can cover one row group or output bank.
Independent groups can share one encoding of the weights. Splitting a
dot product across its reduction axis would need an exact accumulator
between passes, so the projection planner splits only rows and outputs.

When an application links the generated `edges.c`, the OS knows the
input sources before it reserves memory for a sealed pack. If every
input to a slot comes from an earlier slot, assembly can use the
producer buffers directly. The OS checks the tensor format, padded
size and addresses before admitting the queue. Slots with external,
backward or runtime-selected inputs keep their read buffers.

The image planner verifies the links before trying to merge jobs.
A private producer may write directly into a slice of a channel join.
A caller requesting that producer's value still receives a separate
output. Placement can change transfer cost. It must preserve the declared
rounding points, tensor extents and lifetimes. A fork or join ends a
private chain. Within each chain the same planner follows each output
strip back through the filters and pooling windows to the exact input
rows. A partial strip sees padding only at the original image boundary.

The planner counts reads of each value, including repeated operands.
It places the largest images first and reuses a span after its last
read. A requested output stays live. A large channel join can be
split into smaller joins, in order, to fit the device's operand fields.
For a rectangular or dilated filter the importer can gather the sampled
positions into planes and apply a pointwise projection. This preserves
the integer sum across channels and kernel positions before rounding.

When a broadcast reads a row, column or scalar, the expression shader
can select the source coordinate without allocating the expanded tensor.
Operands must agree on the row boundary. Other patterns still use
explicit copies. Reverse slices compute each source address from its
start, signed step and output coordinate. The compiler proves that
both endpoints lie inside the axis before emitting device addresses.

The source operation also sets the rounding boundary. The fast path
rounds a convolution once. For [TFLite integer rounding](npu-conformance.md#integer-convolution),
a shader accumulates blocks of 16 signed products and the bias in
32-bit registers. Two or four filters can share an input load. The shader
rounds each channel's high product and the following division before
storing the output byte. This can cost extra layout conversions but
keeps the full sum on the device without writing an intermediate tensor.

The [target configuration](vendor-firmware/data/npu-image-schedule.json)
leaves 416 KiB of the NPU's on-chip SRAM for explicit use after a 96 KiB
image-stream reservation. Board DRAM holds complete tensors. For a
convolution that reads DRAM, two tiles including their filter halos can
replace a full image cache. A consumer reading a private ring needs the
full live result, even when its own input cache would be smaller. A
producer can assemble that result one strip at a time. After the last
read, another filter can reuse the space.

When every live image in the final branches fits, the planner allocates
images downward from the top of SRAM. It leaves room below for filters and
refills. A join occupies one 256-byte-aligned ring from the first write
to the last read. Each writer starts at its own channel offset and uses
the same ring bounds as the reader. Smaller per-slice rings passed both
simulators but failed on [physical Inception](npu-conformance.md#inception).

## Matrix products and windows

The A733 shader multiplies binary32 matrices with either two runtime
operands or an embedded right matrix. It traverses the inner dimension in
order, rounding each product and sum separately. A shared matrix uses a
zero batch stride. For partial broadcasts the compiler groups the axes
unique to each input into rows and columns. For example, multiplying
[2, 1, 5, 7] by [3, 7, 11] takes a 10 × 7 by 7 × 33 product and a reorder
to [2, 3, 5, 11]. Neither input is replicated six times.

ONNX MatMul, Gemm and Einsum share this operation with LiteRT BatchMatMul
and FullyConnected. With `--fuse` a private product can read a constant
column bias as one extra row of its shared right matrix. Adding it after
the last product preserves the order of rounding. Einsum groups repeated
indices within an input and reads their diagonal with one strided slice.
A binary16 matrix product widens the
operands and rounds once at the result. Explicit quantization and calibration
retain their existing paths.

ReduceProd multiplies in FP32 and rounds a half result once on output.
The same row shader compares integer codes up to 16 bits exactly after
widening to FP32. A length-zero axes vector needs no runtime data.
For a nonempty axes input, use `--bind` only if the caller fixes its value.

For FP32 Conv and pooling, [the window planner](../tools/npu/windows.py)
reads 2D NCHW windows directly in one shader when the geometry and
output plane count fit 16 bits. A filter can arrive at runtime or live
in the graph with its bias. A runtime bias stays a broadcast. This
avoids storing the expanded windows in DRAM.

For a stride-one 1×1 projection with matching spatial extents, four
adjacent pixels share a weight. Pairs of output filters in a group also
share the four input values. Combining whole rows can fill a vector
without crossing a channel boundary. A partial plane keeps the scalar
loop. Both paths accumulate in input order and add bias last.

With fusion enabled, the planner partitions large projections by output
channel. At High, 111 million multiply-adds took 368 ms. The target of
120 million per part leaves room under the one-second job deadline, but
does not guarantee it. Private pointwise activations and depthwise filters
can consume each part before the join. See the [complete detector run](npu-conformance.md#document-layout).

For other ranks, larger shapes and Pad, the planner builds an index vector
for each spatial axis. A convolution group becomes a matrix batch. Pooling reduces one
spatial axis at a time. MaxPool repeats a valid sample over padding so
that a negative maximum stays negative. For indexed MaxPool the planner
tracks the first winning sample through each reduction and translates its
tap back to an input index in the requested storage order.
Large windows can still require substantial intermediate storage.
ConvTranspose inverts each tap's stride and dilation, masking locations
that do not map to an input. [Resize and Upsample](../tools/npu/resample.py) use
precomputed coordinates and filter weights for fixed scales and crop
regions. With fixed output extents, the NPU can also read a different
FP32 scale on each submission. Each scale must produce the declared
length. Nearest sampling uses integer division to preserve ties.
Linear and cubic interpolation support live FP32 crop bounds.
GridSample and 2-D DeformConv share a channel-vector sampler. The latter
adds the offsets before bilinear sampling, then applies any mask and
grouped weights. AffineGrid constructs a ramp per spatial axis. A runtime
size must agree with the compiled grid dimensions.
Bind the crop region for nearest sampling and the requested sizes
when the aspect ratio is ambiguous.

## Pinned host compiler image

The [compiler lock](../tools/npu-compiler.lock.json) pins ACUITY 6.30.22,
Vivante IDE 5.11.0, their license paths, the archive digests and the Docker
image ID. Use target `VIP9000NANODI_PLUS_PID0X1000003B` and
`VSIMULATOR_SHADER_CORE_COUNT=1` for the A733. The exporter produces
[directory-format graphs](nbg-directory.md) (`0x20000`) despite the
version file advertising `0x10020`.

The OpenVX target query returns customer ID `0x1000003b` and EVIS2.
The ONNX rule generator exposes 294 patterns over 130 source aliases.
The runtime library has 109 type tables and 158 registered kernel names.
These sets overlap, include fused patterns and CPU paths, and omit some
compiled importers. Use [target graph comparisons](npu-conformance.md)
to judge coverage. A registered operator alone says little about which
shapes, formats or execution engines the compiler selects.

## Loading and running the compiler container

Keep the original ZIP from the [published setup guide](https://docs.radxa.com/en/cubie/a7s/app-dev/npu-dev/cubie-acuity-env)
under `~/.cache/sunstoneos/sources/npu/acuity-download/`. The
[firmware manifest](vendor-firmware/sources.json) gives the download steps.
Keep component hashes and notices in `~/.cache/sunstoneos/evidence/npu-compiler-20261016/`.

Run this from the repository root if Docker lacks the locked image.
Python verifies the download and streams its nested ZIP and tar archive
without keeping another 10.04 GiB on disk.

```bash
set -o pipefail
python3 - <<'PY' | docker load
import hashlib, json, os, pathlib, shutil, sys, zipfile

lock = json.loads(pathlib.Path("tools/npu-compiler.lock.json").read_text())
cache = pathlib.Path(os.getenv("SUNSTONE_CACHE", "~/.cache/sunstoneos")).expanduser()
archive = cache / "sources/npu/acuity-download" / lock["archive"]["name"]
with archive.open("rb") as source:
    if hashlib.file_digest(source, "sha256").hexdigest() != lock["archive"]["sha256"]:
        sys.exit("Compiler archive digest mismatch")
    with zipfile.ZipFile(source) as package:
        member = "docker_images_v2.0.x/" + lock["inner_archive"]["path"]
        with package.open(member) as stream, zipfile.ZipFile(stream) as image:
            with image.open(lock["image_archive"]["path"]) as tar:
                shutil.copyfileobj(tar, sys.stdout.buffer, 1 << 20)
PY
```

The host uses Docker for the pinned compiler and its simulator. QEMU runs
the OS on a virtual Arm machine. The simulator supplies reference tensors
for NPU checks. Only the physical board can demonstrate device execution.

Run `python3 tools/npu-graph-build.py add` as your normal user to prepare
one graph. A cache hit needs only the local files. On a miss,
[the launcher](../tools/npu_container.py) allows traversal of the SDK's
parent directory inside the disposable container and switches to the
caller's UID and GID before starting the tool. The container has no network.
Use a user-owned work directory. Do not run the builder with sudo.

## Deterministic convolution and variant fixtures

All built-in fixtures use dyadic fractions (integer multiples of negative powers of two) so that integer arithmetic produces an exact float32 reference independent of any ML framework. Host simulator timings do not predict board latency.

| Fixture | Generator and pipeline | Shapes and quantization | Emitted NBG bytes and SHA-256 | Simulator vs quantized CPU |
| --- | --- | --- | --- | --- |
| `conv8` | [npu-conv-fixture.py](../tools/npu-conv-fixture.py), [npu-conv-pipeline.sh](../tools/npu-conv-pipeline.sh) | `1×3×8×8` to `1×2×6×6`, 3×3 stride-1 no-pad, UINT8 asymmetric affine | 1,928 B, `db42d815100417f4b8913896462ed031beafae35fb4ee1c28569ac950a9e8fca` | All 72 bytes equal (max float error `0.01513`, RMS `0.00656`) |
| `conv10`, `conv12` | `npu-conv-pipeline.sh OUT 10 2` and `12 4` | `1×3×10×10` to `1×2×8×8`, `1×3×12×12` to `1×4×10×10`, UINT8 | 1,928 B and 2,056 B (identities in [tools/npu-models.json](../tools/npu-models.json)) | All 128 and 400 bytes equal |
| `subsample2` | [npu-two-stage-fixture.py](../tools/npu-two-stage-fixture.py), `npu-conv-pipeline.sh OUT --two-stage` | Two padded stride-2 Conv2D+ReLU stages, `1×1×8×8` to `1×2×2×2`, UINT8 | 2,720 B, `6110a0d5a6146cd31473c217060ec2ae875025f25a39fa993476c5912d6a8544` ([npu-two-stage.md](npu-two-stage.md)) | All 8 bytes equal |
| `dual-u8` | [npu-dual-fixture.py](../tools/npu-dual-fixture.py), [npu-dual-pipeline.sh](../tools/npu-dual-pipeline.sh) | Two independent 3×3 convs (`1×3×8×8` and `1×1×6×6`), UINT8 asymmetric | 2,912 B, `f1a1aa4b6973a72093c5a2c6a1fcdb7408a54d308898ed9c38b7c9a21ab360c8` | Exact match (max float errors `0.0151`, `0.0094`) |
| `dual-i8` | `npu-dual-pipeline.sh OUT --perchannel-int8` | Same two convs, INT8 tensors with per-channel symmetric weights | 2,912 B, `19f3aa1c36189be6ce10426d44ea4dfb253d5dd65bddd4e1eac3abf7891a09a5` | Exact match (max float errors `0.0240`, `0.0102`) |
| Operator test suite (`graph-*`) | [tools/npu-graph-build.py](../tools/npu-graph-build.py) | 28 single-op, chain and shader graphs in [tools/npu-fixtures.json](../tools/npu-fixtures.json) | Rebuilt idempotently under `~/.cache/sunstoneos/build/npu-graph-variants` | Verified against pinned SHA-256 digests in `tools/npu-fixtures.json` |

For `dual-i8`, the container header records one scale and zero point per input and output tensor, while per-channel weight scales live inside the compiled coefficient payload.

## Related records

- **Output conformance.** [npu-conformance.md](npu-conformance.md) runs multi-vector simulator checks against independent references for `conv8`, `dual-u8`, `dual-i8` and the mimus linear layer.
- **Container format and native loading.** [nbg-directory.md](nbg-directory.md) documents the `0x20000` wire layout, and [nbg-conv-loader.md](nbg-conv-loader.md) records the SDK's preparation buffers for `conv8`. The Python inspector (`tools/inspect-nbg.py`) remains limited to `0x1001e` and refuses `0x20000`.
- **Linear-layer precision study.** [npu-mimus-linear.md](npu-mimus-linear.md) evaluates INT16 and base-16 digit linear layers compiled in the same image.
- **Source-built compiler.** The [native toolkit](../tools/npu/README.md) documents supported operations, calibration and the embedded compiler API. [Issue 12](https://github.com/pedapudi/sunstoneos/issues/12) tracks model coverage, hardware checks and retirement of the external tools.
