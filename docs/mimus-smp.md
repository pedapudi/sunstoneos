# Mimus recognition on two or eight FreeRTOS cores

Mimus runs on the [symmetric multiprocessing (SMP) C/C++ runtime](smp-runtime.md) across two or eight FreeRTOS cores. Native board builds through the [external Mimus application](mimus.md) default to eight workers and have passed physical recognition on 32 warm recordings, 512-frame clips, and 1,024-frame clips ([CPU qualification](status/mimus-cpu.md), [application acceptance](status/mimus.md)). The sections below describe the worker adapter, packed matrix row-splitting rules, rebuilt C library, and the original two-core QEMU functional evidence.

Configuring with `-DSUNSTONE_MIMUS_WORKERS=8` enables eight workers for independent row stages and aligned packed matrix products. Stateful producers, front-end fast Fourier transform (FFT) and log-mel scratch, and unaligned matrix boundary repair retain two contexts, and the asynchronous pipeline is available only in two-worker mode. See the [eight-worker design](designs/mimus-eight-workers.md) for memory bounds and parity checks.

In the integrated OS image, eight-worker placement runs the recognition owner on Cortex-A76 core 6 and worker 1 on Cortex-A76 core 7 at priority 3, while six Cortex-A55 workers run on cores 0 through 5 at priority 2 below OS services. See [OS placement and admission](designs/mimus-os-eight-workers.md).

Whole-recording recognition matches the host reference with both two and eight workers in QEMU and with eight workers on hardware. Two-core QEMU paced replay verifies functional concurrency in emulation without establishing physical throughput or service latency.

## Two-worker configuration and its recorded evidence

In the two-core QEMU configuration, recognition runs on core 0 at priority 3 and one worker runs on core 1 at priority 3 with a statically allocated 64 KiB stack. Paced capture runs on core 1 at priority 4 so it can preempt inference, and the deadline monitor runs at priority 5 on either core.

The [parallel adapter](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/apps/mimus/parallel_runtime.cc) installs Mimus's `ParallelFor` interface. In two-worker mode, any range of at least two items dispatches the upper half to worker 1 while worker 0 computes the lower half locally. Single-item ranges execute locally. Worker indices stay 0 and 1 to match the engine's two-slot scratch layout.

One FreeRTOS queue sends each callback pointer, context, bounds, and sequence number, and a second queue returns the completion acknowledgement. The owner keeps callback contexts and output buffers live until the matching sequence returns. Queue operations synchronize CPU stores across cache-coherent cores and do not replace cache maintenance for noncoherent direct memory access (DMA). Only the bound recognition task may submit work, calls cannot nest, and assertions enforce core affinity. A final `WORKERS` line prints the completed job count, which acceptance checks require to be nonzero.

Two-worker mode also installs the engine's asynchronous hook to run one independent item on worker 1 (attention softmax, attention context steps, or next-layer input handoff) while worker 0 continues. While an asynchronous item is pending, every `ParallelFor` runs locally on core 0 so worker 1 never holds two items simultaneously. A `WORKERS async=N` record reports the asynchronous item count (included in total `jobs`). Defining `SUNSTONE_MIMUS_NO_ASYNC` disables asynchronous dispatch.

Engine estimates bound the asynchronous gain to 3–5% of the legacy 19.5-second single-core bench time. In two-core QEMU, the bench recording matched the host reference across all outputs (features, log probabilities, frame count, words, punctuation, capitals, and formatted text) with 2,631 worker jobs, including 2,428 asynchronous items.

## Packed matrix products share rows between workers

The AArch64 backend splits eligible packed int16 matrix products across the active workers. Expanded weights and quantized inputs remain read-only until all workers join, integer accumulators stay local to each worker, and residual accumulation uses a private float buffer of at most 256 outputs per worker.

A call splits only when it has at least 16 activation rows, complete packed groups, an output stride of at least 64 bytes, and no shared staging buffer or active input handoff. Calls with split-K accumulation, narrow activations, or larger residual scratch fall back to serial execution. Every output preserves its exact serial arithmetic order.

When a split boundary could share a 64-byte cache line between two workers in two-worker mode, one boundary row is held out and computed by the owner after the join. The original matrix fixture tested 12 shapes in both plain and residual modes against serial byte outputs, exercising the 16-row threshold, unaligned bases and strides, padding, partial packed groups, private-scratch bounds, multiple weight blocks, grouped weights, and narrow activations, completing 45 worker jobs with passing input checksums and output guards.

```sh
cache="$HOME/.cache/sunstoneos"
cmake --build "$cache/build/qemu-virt" --target smp-mimus-linear-model -j 8
python3 tools/check-smp.py "$cache/build/qemu-virt/smp-mimus-linear-model.elf" \
  --case linear --qemu "$cache/host/usr/bin/qemu-system-aarch64" \
  --evidence "$cache/evidence/mimus-smp-linear.json"
```

## The application uses the rebuilt C library

The SMP runtime compiles the pinned recognition sources against dynamic-reentrancy newlib headers while keeping Arm NEON kernels and `-ffp-contract=off`. [apps/mimus/source.json](../apps/mimus/source.json) pins the external Mimus repository.

A custom termination handler replaces libstdc++'s prebuilt handler (which references newlib's global `_impure_ptr`) and halts through the platform panic path without allocation or stdio. Linker wrapping rejects any `_impure_ptr` reference.

The emulator clock reads the architectural counter (`CNTPCT_EL0`) and `CNTFRQ_EL0`. Both the application and the QEMU host harness enforce 180-second timeouts, and QEMU has neither the A733 secure monitor nor a hardware watchdog. Emulator images use the SMP runtime's code, data, stack, and 4 MiB heap layout, load inputs at `0x43000000`, place the 16 MiB inference arena at `0x46000000`, and print records over QEMU UART.

## Build and compare recorded inputs

Configure the [SMP runtime dependencies](smp-runtime.md#build-and-focused-evidence) and set `SUNSTONE_EXTERNAL_APPLICATIONS` to the pinned Mimus checkout (which defines `smp-mimus-model`, `smp-mimus-replay-model`, and `smp-mimus-linear-model` in `sunstoneos/cmake/targets.cmake`). Prepare inputs and a host reference using [Mimus's tools](mimus.md).

```sh
cache="$HOME/.cache/sunstoneos"
cmake --build "$cache/build/qemu-virt" \
  --target smp-mimus-model smp-mimus-replay-model -j 8
mimus="$(python3 -c 'import json; print(json.load(open("apps/mimus/source.json"))["local_worktree"])')"
python3 "$mimus/sunstoneos/tools/check-mimus-smp.py" \
  --image "$cache/build/qemu-virt/smp-mimus-model.elf" \
  --bundle "$cache/inputs/mimus-bench/inputs.bin" \
  --reference "$cache/evidence/mimus-host.json" \
  --evidence "$cache/evidence/mimus-smp-batch" \
  --qemu "$cache/host/usr/bin/qemu-system-aarch64"
```

For paced replay, pass `smp-mimus-replay-model.elf`, `--paced`, the matching [paced bundle and reference](mimus-replay.md), and a separate evidence directory. The runner verifies input hashes and reference mode before launch, records complete provenance, reuses matching passing records, and stops on failure.

## Functional evidence and resource use

The October 2026 two-core QEMU baseline passed both whole-recording and paced recognition with exact host parity.

- **Whole-recording bench (2026-10-16).** The 141,920-sample fixture matched feature and log-probability cyclic redundancy checks (CRCs), frames, words, punctuation, capitalization, and formatted text across 1,115 worker jobs, peaking at 1,761,840 bytes in the inference arena and 106,944 bytes of heap reservations.
- **Paced replay (2026-10-16).** The 347,957-sample four-utterance fixture matched all segment boundaries, CRCs, frame counts, words, marks, capitals, formatted fragments, and final flush across 3,427 worker jobs with zero queue overflow, peaking at 1,594,864 bytes in the inference arena and 106,112 bytes of heap reservations.
- **`TPIDRRO_EL0` port re-verification (2026-10-22).** Both the whole-recording case and the matrix check passed again after switching core-index and current-task reads to `TPIDRRO_EL0` ([port costs](smp.md#measured-cost)).

| Image | Code and read-only bytes | Initialized data bytes | Reserved RAM bytes | ELF SHA-256 |
| --- | ---: | ---: | ---: | --- |
| Whole-recording recognition | 350,004 | 3,072 | 4,591,136 | `1792f4483b2554a4b716034be0d8bcc3504bfdeb1dbe6452234c07e0c0488b29` |
| Paced recognition | 358,196 | 3,072 | 4,624,720 | `bf7559104a6150a840008b6b487db3862f1fd68d085964b3e9da579712472ffd` |

Reserved RAM includes static stacks and the 4 MiB heap while excluding separate input and inference-arena regions. Raw archives live under `~/.cache/sunstoneos/evidence/mimus-smp-matrix-20261016/` (`batch/`, `paced/`, `linear.json`, `portable-source.json`, and `manifest.json`) and `~/.cache/sunstoneos/evidence/mimus-smp-20261016/`.

## Native eight-core recognition and supervised capture

Current eight-core board builds use the [external Mimus application](mimus.md) and the [OS image workflow](os-image.md). The former standalone native capture image and supervised capture tool have been retired. Their historical protocol and build record remain available at [commit `d3241d913`](https://github.com/pedapudi/sunstoneos/blob/d3241d913f227591b3bfbe0d609dcc382ec0aa03/docs/mimus-smp.md#native-eight-core-recognition-and-supervised-capture), with archives under `~/.cache/sunstoneos/evidence/mimus-native-20261017-lifecycle/`. Recorded audio does not qualify live Inter-IC Sound (I2S) microphone or Bluetooth Synchronous Connection-Oriented (SCO) headset capture.
