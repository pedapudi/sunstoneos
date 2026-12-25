# FP32 relative-attention shift fixture and retired single-core profile

**Status.** Fixture generator ([tools/npu-relative-shift-fixture.py](../tools/npu-relative-shift-fixture.py)) and catalogue entry (`relative-shift128` in [tools/npu-models.json](../tools/npu-models.json)) remain in the repository. The standalone single-core USB image (`apps/npu-convolution-single-core`) and legacy `nbg_sh_nt.c` assembler documented below have been retired. Current OS shader and transpose execution runs through [drivers/npu/nbg_assembly.c](../drivers/npu/nbg_assembly.c) for 8-bit and 16-bit tensor formats ([designs/npu-loader-admission.md](designs/npu-loader-admission.md)). FP32 tensors (format 0) are currently excluded by `nbg_assembly.c`.

## Compiled fixture and zero-TP hardware corroboration

The `relative-shift128` graph reproduces the `rel_shift` and attention crop from `mimus/train/conformer.py` (revision `46d8e64aa5eb841f19c4205113b030e501b72c7a`). It is weight-free and maps FP32 `[4, 128, 255]` (522,240 bytes) to FP32 `[4, 128, 128]` (262,144 bytes) via `out[h, i, j] = input[h, i, 127 - i + j]` with no rounding or precision conversion.

Run `python3 tools/npu-relative-shift-fixture.py OUTPUT` inside the pinned compiler Python environment to reproduce the ONNX source graph, raw FP32 input and exact reference (it does not compile a new NBG). The pinned compiled artifact is 3,976 bytes, SHA-256 `327b9dbcaa3cf1b387a7f21e9bd4fef132237e55bb7108b6483a42c54462de69`, containing INIT, one shader operation (SH, 512 bytes of instructions, 368 bytes active), three neural-transpose operations (NT, 576 bytes of descriptors), 1,047,808 bytes of external working pool, 524,288 bytes of VIP SRAM and zero coefficients.

Investigating this graph corroborated that target `0x1000003b` (revision `0x9202`) has **eight NN engines, one shader engine and zero tensor-processor (TP) engines**, confirmed independently in the board kernel's `vip_feature_database.h` and the compiler SDK's `gcoVX_GetNNConfig` (`gc_hal_base.h`). Source anchors and query outputs are archived under `~/.cache/sunstoneos/evidence/npu-tp-proposal-20261019/`.

## Retired single-core memory layout

In the retired `apps/npu-convolution-single-core` large-graph build, CPU staging occupied `0x41400000`–`0x41480000` (input) and `0x41480000`–`0x414c0000` (output) outside NPU page tables, while the 4 MiB device pool (`0x41600000`–`0x41a00000`) placed 2,916,352 bytes across NT descriptors (4 KiB), shader instructions (4 KiB), working pool (1,048,576 B), command (512 KiB), input (512 KiB), output (266,240 B), bootstrap (512 KiB) and 20 KiB of page tables with unmapped device guard pages between regions.

## Caller protocol

The retired large-tensor USB profile (`bcdDevice 0x0105`, serial `sunstoneos-a733-npu-large`, frame magic `0x415337334e504c32`, 64-byte request headers and 512-byte chunks) transferred inputs and outputs over USB0 in a strict state sequence (also referenced by [npu-complete-nn.md](npu-complete-nn.md)).

1. **BEGIN.** Fixes a strictly increasing request ID and a deadline of at most 5 s.
2. **UPLOAD.** Transfers input chunks at strictly ascending offsets into CPU staging.
3. **COMMIT.** Verifies the complete input length and digest, clears the working pool, cleans device-read buffers and submits the NPU job.
4. **READ.** Returns up to 512 output bytes per chunk, advancing the cursor only after the USB transmit callback finishes.
5. **FINISH and CLOSE.** FINISH releases the output buffer after all bytes are delivered. CLOSE requires an idle mailbox and a healthy NPU stop receipt. Any stale ID, offset gap, premature completion or timeout retains a fault.

Host simulation and offline linked checks (covering all six assembled allocations, 707 page-table mappings, 13 assembler refusals and two bit-exact FP32 simulator inputs) are archived under `~/.cache/sunstoneos/evidence/npu-relative-shift-20261019/`.
