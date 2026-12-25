# SDK loader capture on the `0x20000` convolution (`conv8`)

This document records a **historical host Unicorn capture** of `libNBGlinker.so` preparing the compiled 8×8 numerical convolution (`conv8`, format `0x20000`, [npu-compiler.md](npu-compiler.md)). The capture verified how the vendor loader handles an empty working pool and `0x20000` state values, supplying reference buffers matched by the native C assembler ([nbg-assembly.md](nbg-assembly.md)).

## Trace setup and five-buffer allocation layout

The trace reused the bounded Unicorn environment and synthetic A733 HAL from [nbg-loader-trace.md](nbg-loader-trace.md) (5 seconds and 5 million instructions per public API call), binding `libNBGlinker.so` (SHA-256 `82f049b0ed0065dd4d443e37eeb1edfcbef24457c9c24e36170d64d5b748ca66`) and `conv8` (SHA-256 `db42d815100417f4b8913896462ed031beafae35fb4ee1c28569ac950a9e8fca`) using the `0x20000` quantization union and stopping at the intercepted HAL submission call.

Because `conv8` requires zero working-pool bytes, the SDK leaves the working-pool pointer null and allocates five device buffers (unrounded by the 4 KiB page allocator used natively).

| Buffer | Payload bytes | SDK allocation bytes | SDK alignment |
| --- | ---: | ---: | ---: |
| Neural descriptor | 192 | 192 | 64 |
| Coefficients | 256 | 384 | 256 |
| Command image | 136 | 136 | 64 |
| Input | 192 | 256 | 64 |
| Output | 72 | 192 | 64 |

Input and output sizes follow the same formula seen in ShuffleNetV2 (round logical bytes up to 64, then add 64), and coefficients add 128 bytes. The captured 192-byte output allocation exceeds the 128-byte size printed by `nbinfo`.

## Format-specific command differences

The 136-byte command image consists of the same 48-byte prefix, one 32-byte neural operation state (80-byte registered body), and the same 56-byte footer using SDK completion event 4 (adapted natively to event 0). Two wire fields differ from `0x1001e`.

- **Operation state word 1.** Uses `0x0493e040` in `conv8` compared with `0x0491e040` in ShuffleNetV2 (bit 17 differs, hardware meaning unresolved).
- **Initialization layer ID.** Uses `0xffffffff` in `conv8` compared with `0xffff` in ShuffleNetV2, while the initialization command bytes match.

The SDK patches only the descriptor's coefficient, input, and output pointers plus the command's descriptor pointer, leaving all other descriptor bytes identical to the compiled payload.

## Archived artifacts

Stage snapshots (`trace.json`, allocation dumps, and hash manifests) remain archived under `~/.cache/sunstoneos/evidence/nbg-directory-checksum-20261016/sdk/`. Native C assembly comparisons against these captured buffers are recorded in [nbg-assembly.md](nbg-assembly.md) and [evidence/nbg-assembly.jsonl](evidence/nbg-assembly.jsonl).
