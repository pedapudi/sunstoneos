# SDK loader trace on ShuffleNetV2 (`0x1001e`)

This document records a **historical host Unicorn reference trace** of the vendor loader `libNBGlinker.so` on the pinned ShuffleNetV2 UINT8 model (`0x1001e`). The trace established the source-resolution rules, allocation padding, and command-buffer layout now implemented in the native C assembler ([nbg-assembly.md](nbg-assembly.md)) and address encoder ([nbg-relocation.md](nbg-relocation.md)).

## Synthetic HAL trace environment

The trace mapped `libNBGlinker.so` (SHA-256 `82f049b0ed0065dd4d443e37eeb1edfcbef24457c9c24e36170d64d5b748ca66`) and the ShuffleNetV2 model (SHA-256 `fc0d50bdc863e4dfc74eef6dad9d34655c560e759a2f426979a01c505fa9b95f`) from the [pinned A733 SDK](https://github.com/ZIFENG278/ai-sdk/tree/fc90006d0f6569da2f6726c2d8395877686f5aca) inside Unicorn. It invoked library initialization, network creation and preparation, tensor-buffer creation and binding, and asynchronous trigger, intercepting the hardware abstraction layer (HAL) submission call before any device operation.

A synthetic HAL supplied bounded allocations from a 32 MiB CPU region (with separate synthetic 32-bit device addresses and no allocation reuse), memory copies, zeroing, single-threaded locks, and feature queries matching the A733 entry in the pinned board kernel (`vip2/inc/vip_drv_share.h`, `vip2/inc/vip_feature_database.h`, and `vip2/vip_drv_context.c` at commit `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`). Those responses specify product `0x1000003b`, revision `0x9202`, 8 neural units, 512 KiB internal SRAM, 128-byte SRAM width, 32-bit device virtual addresses, 1 NPU engine, and 1 logical device. Each public API call was bounded to 5 seconds and 5 million instructions, with unknown imports halted immediately.

## Source resolution rules established by the trace

ShuffleNetV2 contains 125 neural operations with 534 descriptor relocations and 125 command-pointer relocations. The SDK omits the model's initialization operation and its single SRAM relocation from the submitted command body. Input and output addresses stay unpatched after public tensor binding and are written during trigger before submission.

| Patch destination and source | Resolved device address | Encoding |
| --- | --- | --- |
| Command state word, source 0 | Neural-descriptor base plus `operation_index * 192` | `NBG_ADDRESS_FLAGS6` (preserve low 6 bits) |
| Neural descriptor, source 1 | Bound input base plus source offset | `NBG_ADDRESS_WORD` or `NBG_ADDRESS_SHIFT6` |
| Neural descriptor, source 2 | Bound output base plus source offset | `NBG_ADDRESS_WORD` or `NBG_ADDRESS_SHIFT6` |
| Neural descriptor, source 3 | Working-pool base plus source offset | `NBG_ADDRESS_WORD` or `NBG_ADDRESS_SHIFT6` |
| Neural descriptor, source 5 | Coefficient base plus indexed `NBG_COEFF_TABLE` offset plus source offset | `NBG_ADDRESS_WORD` or `NBG_ADDRESS_SHIFT6` |
| Neural descriptor, source 8 | Internal VIP SRAM base (`0x400000`) plus source offset | `NBG_ADDRESS_WORD` or `NBG_ADDRESS_SHIFT6` |

Because a transformed command pointer uses `NBG_ADDRESS_FLAGS6` while a transformed descriptor address uses `NBG_ADDRESS_SHIFT6`, the patch kind and source context determine encoding alongside the serialized transformation flag.

## Captured SDK allocations and controller adaptations

| Allocation | SDK-requested bytes | Captured contents |
| --- | ---: | --- |
| Neural descriptors | 24,000 | 125 descriptors of 192 bytes |
| Coefficients | 892,736 | 892,608 payload bytes plus 128 bytes padding |
| Working pool | 1,092,352 | Model-specified scratch allocation |
| Command buffer | 3,112 | 3,056-byte registered body (48-byte prefix plus states) plus 56-byte footer |
| Input tensor | 150,592 | 150,528 logical bytes plus 64 bytes padding |
| Output tensor | 128 | 2 logical bytes (rounded to 64 plus 64 bytes padding) |

The SDK footer emits completion word `0x44` (processing-engine event 4). The native assembler ([nbg-assembly.md](nbg-assembly.md)) replaces event 4 with event 0 for the SunstoneOS controller ([npu-controller.md](npu-controller.md)) and rounds all allocations to 4 KiB pages.

## Verification and archived artifacts

The host reconstruction matched all 659 active relocations, all 24,000 descriptor bytes, all 3,112 command bytes, and the 892,608-byte coefficient payload at both synthetic device bases `0x30000000` (low addresses) and `0xe0000000` (bit 31 set). During initial setup, disassembly of `libNBGlinker.so` identified the neural-descriptor CPU pointer at network-object offset `0x2f8` (distinct from the coefficient pointer).

The original Python Unicorn driver has been retired from active host checks, while the captured reference buffers and hash manifests remain archived under `~/.cache/sunstoneos/evidence/nbg-loader-20261016/` (`final/low-corrected/` and `final/high/`). Native C assembly comparisons against these captures are recorded in [evidence/nbg-assembly.jsonl](evidence/nbg-assembly.jsonl).
