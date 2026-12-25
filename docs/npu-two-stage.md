# Two Conv2D and ReLU stages in a compiled NPU fixture

Catalogue entry `subsample2` in [`tools/npu-models.json`](../tools/npu-models.json)
provides a small, exact-reference two-stage 2D convolution (`Conv2D`) plus
Rectified Linear Unit (`ReLU`) Network Binary Graph (NBG) compiled for the
A733 Neural Processing Unit (NPU). It mirrors the convolutional subsampling
pattern (`Conv2D -> ReLU -> Conv2D -> ReLU`) at scaled-down dimensions so the
native decoder, checksum verifier, and assembler can be verified against an
exact integer reference and the pinned Vivante SDK loader trace. Full speech
subsampling and encoder graphs are covered separately in
[NPU status](status/npu.md).

## Emitted graph geometry and resource layout

Both convolutions use a 3×3 kernel, stride 2, and 1-cell padding on every edge.
In `NCHW` (batch, channels, height, width) layout, the tensors are `1×1×8×8`
input, `1×2×4×4` intermediate, and `1×2×2×2` output. Each convolution includes
bias and fuses its `ReLU` activation, so the compiler emits one `INIT`
operation followed by two neural-network (`NN`) operations, with no tensor
processor (`TP`) operation and no external working pool.

The fixture is compiled with the pinned ACUITY 6.30.22 and Vivante IDE 5.11.0
host package ([npu-compiler.lock.json](../tools/npu-compiler.lock.json)). The
compiled artifact is NBG version `0x20000`, target `0x1000003b`, length 2,720
bytes, SHA-256
`6110a0d5a6146cd31473c217060ec2ae875025f25a39fa993476c5912d6a8544`.

| Resource | Emitted or SDK-prepared size | Native page-rounded allocation |
| --- | ---: | ---: |
| Two NN descriptors | 384 bytes | 4,096 bytes |
| Coefficients | 512 bytes + 128-byte SDK tail | 4,096 bytes |
| Command stream | 104-byte body + 56-byte footer | 4,096+ bytes (slot-sized) |
| Input tensor | 64 logical bytes (128 SDK min) | 4,096 bytes |
| Output tensor | 8 logical bytes (128 SDK min) | 4,096 bytes |
| External working pool | 0 bytes | 0 bytes |
| Internal SRAM | 101,376 bytes | Exclusive NPU SRAM routing |

The intermediate tensor resides in internal Static RAM (SRAM) at offsets
`98,304`–`98,560` with a 256-byte circular ring extent. Eight descriptor
relocations and two command-state relocations bind both stages to their
assigned addresses. The native assembler emits one synchronization, completion
event, and `END` footer after both operations so the whole graph executes as
one NPU job.

## Alignment padding is excluded from the model CRC

In this `0x20000` NBG file, the coefficient payload starts at byte `2,112`,
leaving 28 zero alignment bytes after the command-state range table ends at
byte `2,084`. Computing the 32-bit Cyclic Redundancy Check (CRC-32) over only
the concatenated declared payloads yields `0xe864f719`, matching the stored
header checksum. Including the 28-byte gap yields `0xa44bd11c`, which does not
match.

[Native checksum admission](nbg-checksum.md) therefore computes the file CRC
over declared payloads in ascending offset order, verifies every independent
section CRC, enforces section bounds and non-overlap, requires every alignment
gap to be all zero, and rejects trailing bytes after the last section.

## Exact numerical reference and host verification

[`tools/npu-two-stage-fixture.py`](../tools/npu-two-stage-fixture.py) computes
both stages with exact integer cross-correlation and `ReLU` using dyadic scales
(`1/8` for inputs and weights, `1/64` for the first bias and intermediate
numerator, and `1/512` for the final numerator). Both stages contain positive
and negative pre-activation values. Floating-point CPU, quantized CPU, and SDK
simulator outputs match on all eight bytes.

[`tools/npu-conv-input.py`](../tools/npu-conv-input.py) runs the host SDK
simulator with a `.qnt.tensor` input file and verifies that the simulator's
consumed-input dump matches the requested `UINT8` bytes before accepting
outputs.

- **First input.** Produces `[0, 255, 57, 0, 35, 0, 0, 96]`.
- **Second input (every input code increased by 24 with saturation).** Produces
  `[0, 254, 57, 0, 38, 0, 0, 73]`.

Host comparison records (numerical reference, SDK loader trace, native-to-SDK
relocated buffer comparison, and 15 AddressSanitizer/UndefinedBehaviorSanitizer
checksum-padding cases) are archived under
`~/.cache/sunstoneos/evidence/npu-two-stage-20261019/`. Physical board runs
covering compiled NN graphs and speech subsampling are tracked in
[NPU status](status/npu.md).
