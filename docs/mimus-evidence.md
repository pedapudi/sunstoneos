# Historical recognition evidence

This historical record archives the pre-application-kit Mimus bring-up images, single-core Cortex-A55 profiling, Arm NEON kernel measurements, and bounded FEL recovery from October 2026. The legacy standalone targets (`a733-mimus`, `a733-mimus-model`), scripts (`tools/prepare-mimus.py`, `checks/mimus-warm.py`, `checks/mimus-parity.py`), and `apps/mimus/recorded.cc` no longer live in the SunstoneOS repository. Mimus now builds as an [external application](mimus.md) on the unified [OS image](os-image.md), where eight-worker CPU and NPU builds meet the 0.05× warm performance target on recorded speech ([application acceptance](status/mimus.md), [CPU qualification](status/mimus-cpu.md)). All physical numbers below apply strictly to their recorded historical images and inputs.

# Local mimus transcription on A733

In the initial October 2026 bring-up, a single-core FreeRTOS application transcribed a recorded 16 kHz mono Waveform Audio File Format (WAV) clip on the boot Cortex-A55 CPU at its 494 MHz boot clock. The companion [native USB image](mimus-usb.md) matched the host reference across 32 development recordings for feature and log-probability cyclic redundancy checks (CRCs), frame counts, words, punctuation, capitalization, and formatted text. A separate [two-core emulator target](mimus-smp.md) passed whole-recording and paced-reference parity. A subsequent pre-split eight-worker CPU image passed physical recognition on a 57,440-sample recording (90 matching frames, `There was silence.`, 330,752 µs compute) before the returning-session lifetime was retired in December 2026 (see [CPU clock failure breadcrumbs](../apps/os/NORMAL-RETURN.md) for the retained breadcrumb format and [status/mimus.md](status/mimus.md) for current eight-worker and NPU board evidence).

## Engine and model

In the current repository, [apps/mimus/source.json](../apps/mimus/source.json) pins the external Mimus checkout (replacing the legacy `MIMUS_DIR` configuration used by the standalone builds below). The engine uses external monotonic-clock and task-identity hooks backed by the AArch64 architectural counter (`CNTPCT_EL0`) and FreeRTOS task handles. The AArch64 backend accelerates integer dot products and packed matrix products with Arm NEON vector instructions while keeping reference accumulation ordering and disabling floating-point contraction (`-ffp-contract=off`). Profiling counters report nanoseconds.

The reference model is the P4 all-int8 speech model plus its punctuation overlay. Preparation resolved that model from Mimus's model table, verified its identity, and wrote a copy declaring Orange Pi target bit 8 while keeping all tensor weight bytes identical. Only target metadata, content hashes, and the overlay's base reference changed.

- **Prepared base model.** 7,501,968 bytes, content hash prefix `6b3dd2749b3db288`.
- **Prepared punctuation overlay.** 6,560,592 bytes, content hash prefix `3d7c25e823ff98a0`.

`Model::Load` checked Orange Pi target compatibility and per-tensor CRCs, and the loader checked each input's transfer CRC before parsing. Pre-split board and Bluetooth recognition tasks that authenticated the full model bytes with SHA-256 first skipped the redundant per-tensor CRC pass (`kMimusVerified`).

The historical engine libraries `mimus_asr` and `mimus_asr_smp` appended `-march=armv8.2-a+nolse -mtune=cortex-a55 -mno-strict-align` and (for C++) `-fbuiltin` after the shared kernel flags. Because every A733 core implements ARMv8.2-A and the memory management unit (MMU) maps engine code, heap, models, and arena as Normal memory with alignment checking off, unaligned loads and stores were valid and compiler builtins inlined fixed-size copies of 16 bytes or less without calling `memcpy`. The partitioned OS image itself compiles with `-march=armv8.1-a+lse`. Boot, monitor, driver, and application sources kept the shared kernel flags.

## Runtime and memory

The legacy one-shot image ran recognition sequentially on the boot Cortex-A55 core while a higher-priority recovery task renewed the EL3 secure timer every 20 ticks and enforced a 180-second deadline. If the scheduler stopped, the secure timer returned the board to boot ROM. If recognition exceeded 180 seconds, the recovery task returned to ROM. The one-shot image wrote its result to retained RAM at `0x42000000`, whereas the multi-request [native USB image](mimus-usb.md#ram-and-input-integrity) used separate per-asset RAM slots.

| Region | Purpose in the one-shot image |
| --- | --- |
| `0x41000000` | Monitor, FreeRTOS, application, static storage, stacks, and 4 MiB heap |
| `0x42000000` | 16 KiB retained result and log buffer |
| `0x43000000` | Input bundle, limited to 32 MiB |
| `0x46000000` | 16 MiB recognition arena |

The one-shot input bundle started with a 128-byte little-endian header containing magic `SUNMIM01`, three 64-bit byte lengths, and three 32-bit CRCs, followed by 64-byte-aligned base model, overlay, and WAV bytes (14,346,688 bytes total for the bench bundle). The application reserved a 97,280-byte internal arena to match the host portable configuration.

The physical NEON one-shot binary was 395,952 bytes. Its Executable and Linkable Format (ELF) sections held 392,272 bytes of text and read-only data, 3,664 bytes of initialized data, and 4,489,728 bytes of reserved RAM including the 4 MiB heap (excluding the input, result, and recognition-arena regions). Peak recognition-arena use on the bench recording was 1,761,840 bytes, matching the host. The C allocator obtained at most 105,984 bytes through `_sbrk`, which includes free allocator blocks and allocator metadata in addition to live object sizes.

## Retained engine and timing records

In the pre-split recorded engine (`apps/mimus/recorded.cc`, now owned by the external Mimus repository), one-shot callers destroyed the loaded model and recognizer after each request. Repeated callers passed `kMimusWarm` to retain both objects in static storage while the model buffers remained unchanged. Failed requests or pending model-buffer writes marked the retained objects stale so the next request reloaded them. Callers that authenticated model bytes with SHA-256 also passed `kMimusVerified` to skip per-tensor CRC checks, and the retained engine tracked that flag so a later unverified caller reloaded with CRCs enabled.

- **`LOAD load_us=<time> verify_crc=<0|1>`.** Emitted whenever a request loaded the model.
- **`TIMING total_us=<time> compute_us=<time>`.** Added to whole-recording results. `total_us` spans WAV parsing through final formatting flush without model load, and `compute_us` covers recognition compute alone. Paced replay reported per-utterance completion in [`SEGMENT` records](mimus-replay.md#protocol-and-measurements).
- **`MEMORY ... yields=<count>`.** The engine called its yield hook once per matrix row, running the supervision checkpoint on every call and yielding the CPU at most once per millisecond. Two emulator bench runs recorded 2,256 yields in 2.95 s (0.76 yields/ms) and 2,183 yields in 2.67 s (0.82 yields/ms).

The historical host check `checks/mimus-warm.py` exercised warm reuse, staleness on model change or failure, cold reload, `kMimusVerified` downgrade reload, and the 1-yield/ms cap against the pinned portable host library.

## Historical build and execute commands

The commands below document how the retired October 2026 standalone `a733-mimus` image was built and run before application-kit separation. For current OS builds, use [os-image.md](os-image.md#build-an-os-image) and [mimus.md](mimus.md).

```sh
set -e
cache="$HOME/.cache/sunstoneos"
mimus="$HOME/git/mimus-worktrees/sunstoneos"
"$HOME/git/mimus/.venv/bin/python" tools/prepare-mimus.py \
  --mimus "$mimus" --output "$cache/inputs/mimus-bench"
cmake -S . -B "$cache/build/qemu-virt" -DMIMUS_DIR="$mimus"
cmake --build "$cache/build/qemu-virt" --target a733-mimus -j 16
llvm-objcopy -O binary "$cache/build/qemu-virt/a733-mimus.elf" \
  "$cache/build/qemu-virt/a733-mimus.bin"
```

```sh
python3 tools/check-a733-kernel.py \
  --fel "$cache/build/sunxi-a733/sunxi-fel" \
  --image "$cache/build/qemu-virt/a733-mimus.bin" \
  --ram-input "$cache/inputs/mimus-bench/inputs.bin" \
  --expect 'PASS mimus:' --return-timeout 200
```

Passing `--ram-input-present` verified a bundle already resident in RAM without re-uploading it, and both paths read back the full bundle before execution. `MIMUS_AARCH64_NEON` defaulted to `ON` (`OFF` built the portable comparison image). The companion `a733-mimus-model` target ran under secure QEMU with the bundle loaded at `0x43000000`, and `checks/mimus-parity.py` verified input identity and full output parity against the host reference.

## Physical result and limits

The bench fixture contained 141,920 samples (8.87 seconds of 16 kHz mono audio). One physical run on 2026-10-16 with the initial portable image produced 222 frames, feature CRC `5ebc7d18`, log-probability CRC `2798af5c`, and the formatted transcript below.

> Hand it to me, said the chief, and when it came into his hands he began to turn over the leaves hurriedly.

The portable raw binary had SHA-256 `01e0e97a19e02fa06c5fbee40e93055ec23e621ae154cec7a3059cf552ed62d2` (ELF hash prefix `d1deb6dbc3a0d919`). Single-core portable compute time was 39.086 seconds (4.41× audio duration), which missed the 0.05× warm target. The board returned to ROM with stage 5, status 0, and automatic USB access. Raw artifacts live under `~/.cache/sunstoneos/evidence/` (`mimus-host.json`, `mimus-model.json`, `mimus-physical-bounded-read-20261016/`, `mimus-emulator-parity.json`, and `mimus-physical-parity.json`).

## Recognition bottlenecks and configured CPU clock

A companion profiling run on the same portable engine and 8.87-second bench recording took 39.086250 seconds with identical checksums and formatted text, returning normally to ROM. Because engine stage timers nest, their durations and multiply-accumulate counts are not mutually exclusive and cannot be summed.

| Stage | Time | Interpretation |
| --- | --- | --- |
| Linear matrix products and output scaling | 32.430 s | 83.0% of recognition time, covering 4,167,910,560 useful multiply-accumulates |
| Attention matrix products | 3.709 s | 9.5% of recognition time |
| Linear input quantization | 1.603 s | Includes work nested inside recognition stages |
| Linear weight expansion | 0.111 s | Small share relative to matrix products |
| Audio frontend | 0.168 s | Small share relative to matrix products |

Reading the oscillator selection, little-core phase-locked loop (PLL) control, and CPU clock selection registers without modifying them returned `0x983fb0f7`, `0xf8802600`, and `0x03010000`. According to the [pinned kernel clock driver](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/clk/sunxi-ng/ccu-sun60iw2-cpupll.c) and its real-time clock (RTC) driver, those words decode to a 26 MHz reference, multiplier 38, and divisor 2, giving `26 MHz × 38 ÷ 2 = 494 MHz`. The architectural generic timer used the board device tree's 24 MHz frequency independently of the PLL oscillator selection.

The profiling binary had SHA-256 `4bf68ba1c04cf26d7fd0fe1be3044d63b9de37bb44949e9e8989ea7255804bc8` (ELF SHA-256 `d9c2e7aae44a913f2c1b3843d27e91466117f685943ef2bcf7d3fada5096c55c`), with raw logs in `~/.cache/sunstoneos/evidence/mimus-profile-20261016/` and comparison in `mimus-profile-parity.json`.

## NEON matrix products halve the bench compute time

Adding baseline Armv8-A NEON kernels for int16 dot products and packed matrix products widened products before accumulating into int64 lanes, processing eight output channels together while preserving exact scaling, bias, residual addition, and row-level yields with no extra scratch.

On the same 8.87-second recording at the configured 494 MHz clock, one NEON run took 19.475858 seconds versus 39.086250 seconds for the portable profiling image (a 2.01× single-run speedup) with identical CRCs, frames, and formatted output.

| Measurement | Portable | NEON |
| --- | --- | --- |
| Recognition compute | 39.086 s | 19.476 s |
| Linear matrix products and output scaling | 32.430 s | 14.894 s |
| Attention matrix products | 3.709 s | 1.634 s |
| Recognition arena peak | 1,761,840 bytes | 1,761,840 bytes |
| Allocator reservation peak | 105,984 bytes | 105,984 bytes |

That single-core 494 MHz NEON run stood at 2.20× audio duration. Implementing only the contiguous-dot kernel had produced 39.085063 seconds (`~/.cache/sunstoneos/evidence/mimus-neon-20261016/`) because the model relies predominantly on the packed matrix path.

To verify arithmetic before running on hardware, `tools/aarch64_kernel_check.py` (in the companion Mimus repository) executed 796 dot-family calls and 536 packed-kernel calls under the Unicorn CPU emulator against independent integer sums and float outputs across accumulator extremes, row tails, padded strides, signed zero, residual addition, and raw accumulator packing, verifying operand bounds, output guards, and callee-saved registers (`aarch64-dot.json` and `aarch64-gemm.json` in the evidence cache).

The physical NEON binary had SHA-256 `29d3f24683c92719c77094770a8622356b633b6088d107006e14def32cd97e5c` (ELF SHA-256 `76c9a8bfb6d222d365067040794fa8f9f583f1e8424f46ec687ba36cf198eae7`), with raw evidence in `~/.cache/sunstoneos/evidence/mimus-neon-packed-20261016/` and comparison in `mimus-neon-packed-parity.json`.

## Performance plan for the 0.05 target

This historical breakdown shows how the project planned the path from the 19.476-second single-core 494 MHz baseline to the 0.05× warm target (0.4435 seconds for the 8.87-second clip, a 44× reduction). Current eight-worker CPU and NPU builds have since met 0.05× on recorded speech ([status/mimus.md](status/mimus.md)).

| Stage on the single-core 494 MHz NEON image | Time | Share |
| --- | --- | --- |
| Linear matrix products and output scaling | 14.894 s | 76% |
| Attention matrix products | 1.634 s | 8% |
| Remaining recognition time (quantization and frontend) | 2.948 s | 15% |

Sustaining 4,167,910,560 linear multiply-accumulates within 0.4435 seconds required roughly 9.4 billion MAC/s, compared with 0.28 billion MAC/s on one Cortex-A55 at 494 MHz. The projected CPU levers multiplied as follows.

- **Higher CPU clocks.** Raising from 494 MHz up to 1,794 MHz (Cortex-A55) and 2,002 MHz (Cortex-A76), up to ~4×.
- **Eight CPU workers.** Distributing independent rows across all eight cores (six Cortex-A55 and two Cortex-A76), up to ~4× on parallel stages, bounded by serial stages.
- **Cortex-A76 placement.** Running the owner and serial stages on the higher-IPC Cortex-A76 cores.
- **Dot-product int8 kernels.** Splitting int16 activations into two int8 halves to use Armv8.2-A `SDOT` instructions while keeping exact integer sums, estimated at ~2× on the linear stage.
- **Serial stage and warm-engine overhead.** Keeping models warm across requests and reducing quantization, attention, and formatting time.

At the time of this October 2026 baseline, the [two-stage NPU prototype](npu-two-stage.md) handled only small UINT8 subgraphs and the GPU compute queue was not yet integrated with Mimus. Later NPU tiled execution and eight-worker CPU optimization closed this gap ([status/mimus.md](status/mimus.md), [status/npu.md](status/npu.md)).

## Bounded FEL reads and recovery

Allwinner's FEL USB recovery tool originally submitted each memory read as one bulk transfer with a 10-second timeout. At USB full speed, reading back the 14 MB bench bundle exceeded 10 seconds, stopping the loader before launch while the boot ROM still held unread response bytes.

`patches/sunxi-fel-bounded-read.patch` (applied after `sunxi-fel-status.patch`) splits each receive into 512 KiB chunks while preserving short-packet termination and AWUS transport status boundaries. Host compiled-function checks verified both large reads and short error status responses without consuming subsequent packets, and the patched tool (SHA-256 `4a54cdc179baafbdecac47eb85714c3745d6d9952e05b482c7016afd4b22bf3e`) completed the full physical bundle readback.

The single interrupted read from 2026-10-16 was recovered without a reset using `tools/finish-fel-read.py`, which uniquely matched pending ROM bytes to offset 5,758,528 of the known bundle, verified every remaining byte, and drained the transport and FEL status (`mimus-physical-20261016/finish-read.json`). That recovery helper applies strictly to a diagnosed oversized read on the same USB instance with a known bundle, refuses a second attempt, and stops at the first mismatch or transport error.
