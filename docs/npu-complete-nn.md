# Complete weight-bearing NN graph

The published ShuffleNetV2 Network Binary Graph (NBG) provides a full-graph
benchmark and verification fixture for the native Neural Processing Unit (NPU)
runtime. It contains 87 layers, 125 sequential neural-network (NN) operations,
learned weights, and an external working pool for intermediate tensors. Both
boards run this model through the integrated OS image using runtime graph
registration (`ss_npu_register_graph`) and match every reference output byte
([NPU status](status/npu.md)).

## Published ShuffleNetV2 artifact

The model is the pinned Vivante SDK's
`examples/vpm_run/operator/v3/network_binary.nb` (964,224 bytes, SHA-256
`fc0d50bdc863e4dfc74eef6dad9d34655c560e759a2f426979a01c505fa9b95f`). Its target
ID is `0x1000003b`, its container format is `0x1001e`, and its embedded name is
`ShuffleNetV2_uint8_NCHW`. The input is an unsigned 8-bit (`UINT8`) tensor of
shape `[224, 224, 3, 1]` (150,528 logical bytes) and the output is a `UINT8`
tensor of shape `[2, 1]` (2 logical bytes). Class semantics for the two output
values are undocumented in the SDK.

The [model catalogue](../tools/npu-models.json) authenticates the model, input,
and reference output digests under entry `shufflenet-v2-published` (formerly
`nn-pool`). In the OS image, applications load and register the graph at run
time with `ss_npu_register_graph` after declaring bounds in `ss_npu_open`
([npu-lifecycle](../apps/npu-lifecycle/README.md)).

The native generic NN assembler ([`nbg_assembly.c`](../drivers/npu/nbg_assembly.c))
prepares all 125 NN descriptors, 534 descriptor relocations, and 125
state-pointer relocations, matching the pinned SDK loader trace
([nbg-assembly.md](nbg-assembly.md), [nbg-loader-trace.md](nbg-loader-trace.md)).
The assembled command stream consists of a 3,056-byte command body followed by
a 56-byte completion footer that raises one completion event after all 125
operations. Primary format references come from TIM-VX
`include/tim/utils/nbg_parser/gc_vip_nbg_format.h` and SDK `vip_lite.h`.

## Memory layout and buffer sizing

ShuffleNetV2 exercises every buffer role of the native NPU memory layer,
including a 1,092,352-byte external working pool for intermediate activations
and 892,608 bytes of weights.

| Buffer | Logical or SDK-prepared size | Native page-rounded reservation |
| --- | ---: | ---: |
| NN descriptors (125 × 192 bytes) | 24,000 bytes | 24,576 bytes |
| Coefficients | 892,608 bytes (+ 128-byte SDK tail) | 892,928 bytes |
| External working pool | 1,092,352 bytes | 1,093,632 bytes |
| Input tensor | 150,528 logical (150,592 SDK min) | 151,552 bytes |
| Output tensor | 2 logical (128 SDK min) | 4,096 bytes |
| Internal SRAM | 518,144 bytes | Exclusive NPU SRAM routing |

The OS runtime derives slot and pool sizing from the application's
`struct ss_npu_config` declaration (or from the graph pack) using
[`tools/npu_graph_layout.py`](../tools/npu_graph_layout.py). For
ShuffleNetV2, `graph_bytes` rounds to 966,656 bytes and `tensor_bytes` (the
working pool plus output pages) is 1,097,728 bytes
([apps/npu-lifecycle/README.md](../apps/npu-lifecycle/README.md)). Descriptors,
coefficients, and command streams are mapped read-only to the NPU, while the
working pool and output tensor are mapped read/write. Guard pages separate
every mapped allocation.

## Numerical reference and board execution

Running the original NBG in the pinned host SDK simulator on the published
input (consumed input SHA-256
`d38c22c2007db314572c9ddfeb513a9f3d11ec99e8deec0f65bc91481502f1b9`) produces
raw output `[0, 255]` (SHA-256
`06eb7d6a69ee19e5fbdf749018d3d2abfa04bcbd1365db312eb86dc7169389b8`, affine
values approximately `[-0.2080624551, 0.2064369671]`). Running the simulator on
a bitwise-complement input after poisoning the output tensor also produces
`[0, 255]`, confirming input consumption and output overwrite. Because both
inputs saturate to the same bytes, this fixture verifies graph execution
fidelity without measuring classification accuracy.

On the Orange Pi Zero 3W boards, ShuffleNetV2 runs directly inside the
integrated OS image.

- **Single-job latency.** At 852 MHz and 800 mV, doorbell to IRQ 97 takes
  2.91 ms ([NPU status](status/npu.md)).
- **Repeated local stop and restart.** Under full eight-core CPU load in
  [`apps/npu-lifecycle`](../apps/npu-lifecycle/README.md), 20 stop-and-restart
  cycles alternating ShuffleNetV2 and `conv8` produce 40 exact outputs across
  both 852 MHz and 492 MHz (`1797969411794069859-7a1f7c57`).

Historical standalone assembly and single-core verification artifacts are
archived under `~/.cache/sunstoneos/evidence/npu-complete-nn-20261019/` and
`~/.cache/sunstoneos/evidence/npu-complete-graph-proposal-20261019/`.
