# Mimus recognition on two or eight FreeRTOS cores

One frozen eight-worker CPU image now passes physical recognition and exact
stable parity for a 57,440-sample recording, followed by eight-core cleanup,
normal ROM return and CPU rail restoration. See the
[recorded return evidence](../apps/os/NORMAL-RETURN.md). This qualifies one
recording and its exact image; other profiles, sustained load, thermal
transitions and GPU recognition remain unqualified.

Mimus uses the [SMP C/C++ runtime](smp-runtime.md) with two inference workers by
default. `SUNSTONE_MIMUS_WORKERS=8` selects eight workers for independent row
stages and aligned packed matrix products. Stateful producers, frontend
FFT/log-mel scratch and unaligned matrix boundary repair retain two contexts;
the asynchronous pipeline remains available only with two workers. The
[eight-worker design](designs/mimus-eight-workers.md) records the exact engine
pin, arithmetic parity and memory bounds.

The integrated OS supports eight workers for recorded recognition. Its A76 owner and first worker use cores 6 and 7 at priority 3;
six A55 workers use cores 0 through 5 at priority 2, below the OS services.
Linked worker metadata and the reviewed host entry must agree. Selected resident
and GPU-linear configurations also have eight-worker software evidence. Their
physical recognition remains unqualified. Capture, radio and headset profiles
retain their selected worker limits.
[OS placement and admission](designs/mimus-os-eight-workers.md) describes that
boundary and its focused software checks.

Whole-recording recognition matches the host reference with two and eight
workers. Paced replay evidence remains scoped to two workers. These are
software results; physical service latency, heterogeneous throughput and
recovery are not established by emulator parity.

## Two-worker configuration and its recorded evidence

In the two-worker emulator configuration, recognition runs on core 0 at priority 3. A worker runs on core 1 at
the same priority, with a statically allocated 64 KiB stack. Paced capture runs
on core 1 at priority 4, so it can preempt inference. The application deadline
task runs at priority 5 and can run on either core.

The [parallel adapter](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/apps/mimus/parallel_runtime.cc) installs the existing
mimus `ParallelFor` interface. In two-worker mode, for at least two items, it sends the upper half
to the worker and computes the lower half on the recognition task. Smaller
ranges execute locally. Worker indices remain 0 and 1, matching the engine's
per-worker scratch layout.

One queue publishes each callback, context, bounds, and sequence number.
Another acknowledges completion. Recognition retains the context and output
buffers until the matching acknowledgement arrives. Queue synchronization
publishes CPU stores through the shared cacheable mapping. This mechanism
requires coherent CPU memory; it does not synchronize noncoherent DMA.

Only the bound recognition task may submit work, and calls cannot nest.
In this emulator configuration, assertions verify the caller on core 0 and
the worker on core 1. A final
`WORKERS` record reports completed jobs; the acceptance tool requires a
nonzero count. Execution on all eight physical cores remains outstanding.

Two-worker mode also installs the engine's asynchronous interface. The engine uses
it to run one item on the worker while recognition continues: the attention
softmax and context steps, and the hand-off of the next layer's input. The same
queues carry these items, under the same owner, core and lifetime assertions.
While an item is pending, the engine runs every `ParallelFor` on core 0, so the
worker never holds a range and an item at once. A second record,
`WORKERS async=N`, reports the item count; the `jobs` count includes them. Defining `SUNSTONE_MIMUS_NO_ASYNC`
restores the previous range-only behavior.

The engine's own estimate bounds the gain to the softmax and scalar attention
work, about 3 to 5 percent of the 19.5-second physical bench. Emulator timing
does not measure it. The two-core emulator run matches the host reference for
the bench recording with 2,631 worker jobs, 2,428 of them asynchronous items:
features, log probabilities, frame count, words, punctuation, capitals and
formatted text. That recorded engine revision capped workers at two; the
current optional eight-worker port preserves this two-worker behavior.

## Packed matrix products share rows between workers

The AArch64 engine also splits eligible packed int16 matrix products across
the selected workers. Expanded weights and quantized inputs remain read-only until the
join. Integer sums are local to each worker. Residual accumulation uses a
private float buffer of at most 256 outputs per worker.

The split requires at least 16 activation rows, complete packed groups, an
output stride of at least 64 bytes, and no shared staging or active input
handoff. Blocks with split-K accumulation, narrow activations, or larger residual
scratch requirements retain their existing path. Each output keeps its serial
arithmetic order.

If the row boundary can share a cache line, one row separates the workers'
writes. The caller computes that row after the join. The original focused matrix check
covered 12 shapes in both plain and residual modes, comparing all output bytes
with serial execution. It checks the 16-row admission threshold, unaligned
bases and strides, padding, partial packed groups, and the private-scratch bound.
It also covers multiple weight blocks, grouped weights, and narrow activations.
Input checksums and output guards pass. One bounded session completed 45 worker
jobs. The portable host kernel preprocesses to the same tokens as the previous
revision, so its arithmetic evidence remains applicable.

```sh
cache="$HOME/.cache/sunstoneos"
cmake --build "$cache/build/qemu-virt" --target smp-mimus-linear-model -j 8
python3 tools/check-smp.py "$cache/build/qemu-virt/smp-mimus-linear-model.elf" \
  --case linear --qemu "$cache/host/usr/bin/qemu-system-aarch64" \
  --evidence "$cache/evidence/mimus-smp-linear.json"
```

## The application uses the rebuilt C library

The build recompiles the pinned recognition sources against dynamic-reentrancy
newlib headers. It retains the AArch64 NEON backend and disables floating-point
contraction. The model, punctuation overlay, and inference arithmetic are
unchanged. The source pin remains [apps/mimus/source.json](../apps/mimus/source.json).

A project termination handler replaces the prebuilt C++ handler that reads
newlib's global task pointer. It stops through the platform panic path without
allocation or stdio. Linking still rejects every `_impure_ptr` reference.
Normal recognition exercises the resulting linked library; the termination
failure path has not received a separate execution check.

The emulator clock adapter reads the architectural counter and its reported
frequency. The application retains its 180-second recognition deadline. QEMU
also has a separate 180-second host timeout. The emulator has no A733 secure
monitor or independent hardware-watchdog recovery.

The image uses the SMP runtime's code, data, stacks, and 4 MiB heap layout.
Inputs load at `0x43000000`, and inference uses the existing 16 MiB arena at
`0x46000000`. QEMU UART output replaces the physical bounded result log for
these targets. Physical USB and result-buffer behavior use their existing
implementation.

## Build and compare recorded inputs

Configure the [SMP runtime dependencies](smp-runtime.md#build-and-focused-evidence)
and set `SUNSTONE_EXTERNAL_APPLICATIONS` to the pinned mimus checkout.
Prepare inputs with
[the application tools](mimus.md) and retain a host reference for that bundle.

```sh
cache="$HOME/.cache/sunstoneos"
cmake --build "$cache/build/qemu-virt" \
  --target smp-mimus-model smp-mimus-replay-model -j 8
python3 tools/check-mimus-smp.py \
  --image "$cache/build/qemu-virt/smp-mimus-model.elf" \
  --bundle "$cache/inputs/mimus-bench/inputs.bin" \
  --reference "$cache/evidence/mimus-host.json" \
  --evidence "$cache/evidence/mimus-smp-batch" \
  --qemu "$cache/host/usr/bin/qemu-system-aarch64"
```

For paced replay, select `smp-mimus-replay-model.elf`, add `--paced`, and supply
the matching [paced bundle and reference](mimus-replay.md). Use a separate
evidence directory. The runner verifies the input hash and reference mode
before execution. It records the image, emulator, loaded host libraries,
command, runner, and comparison identities. A matching successful record is
reused. Each new case runs once and stops on failure.

## Functional evidence and resource use

On 2026-10-16, one whole-recording session passed the 141,920-sample bench
fixture with 1,115 completed worker jobs. Feature and log-probability CRCs,
frames, words, punctuation, capitalization, and formatted text match the host.
The inference arena peak was 1,761,840 bytes; the allocator reservation peak
was 106,944 bytes.

One paced session passed a 347,957-sample fixture with four utterances and
3,427 completed worker jobs. Segment boundaries, both CRCs, frame counts, words,
marks, capitals, formatted fragments, and the final punctuation flush match.
Capture completed without queue overflow. The inference arena peak was
1,594,864 bytes; the allocator reservation peak was 106,112 bytes.

The initial runtime integration passed these cases with sequential inference
and then with a worker. The matrix-row extension passed each case once on its
final candidate. On 2026-10-22, the whole-recording case and the matrix check
passed again with the port that reads the core index and current task from
`TPIDRRO_EL0` ([port costs](smp.md#measured-cost)). Emulator timings are
retained in the raw output and do not establish board throughput or latency.

| Image | Code/read-only bytes | Initialized data bytes | Reserved RAM bytes | ELF SHA-256 |
| --- | ---: | ---: | ---: | --- |
| Whole-recording recognition | 350,004 | 3,072 | 4,591,136 | `1792f4483b2554a4b716034be0d8bcc3504bfdeb1dbe6452234c07e0c0488b29` |
| Paced recognition | 358,196 | 3,072 | 4,624,720 | `bf7559104a6150a840008b6b487db3862f1fd68d085964b3e9da579712472ffd` |

Reserved RAM includes the heap and static stacks; inputs and the inference
arena occupy separate address ranges. Raw evidence is under
`~/.cache/sunstoneos/evidence/mimus-smp-matrix-20261016/`. The `batch` and `paced`
directories contain final images, `model.json`, and `parity.json`.
`linear.json` records the matrix check; `portable-source.json` records the host
preprocessing comparison. `manifest.json` records compiled source, header,
library, and tool identities. The initial runtime and worker integration remains
under `~/.cache/sunstoneos/evidence/mimus-smp-20261016/`.

The existing runtime-check image remains byte-identical, so its evidence is
reused. The affected physical USB application also compiles; it has not been
executed on the reconnected board. Broader recording coverage, sustained
concurrent workloads, cancellation during inference, stack-use measurement,
physical worker execution, and the performance target remain outstanding.


## Native eight-core recognition and supervised capture

The `sunstone-a733-mimus-native` image combines cached eight-core FreeRTOS
startup with the existing recorded and paced recognition paths. Recognition
defaults to two inference workers; the optional eight-worker build requires
admitted A76 placement. The model, arithmetic, punctuation, formatting and prerecorded inputs
remain unchanged. Recorded and paced emulator parity evidence remains scoped
to the fixtures described above; native recognition is not physically qualified.

The image uses the existing native counter, lock, PMIC, clock, rail, pin and USB
providers. It initializes no MMC controller and receives no storage authority.
Its runtime supplies SMP newlib, C++ constructors and a 4 MiB heap. Authenticated
assets begin at `0x43000000`; the exclusive 16 MiB inference arena begins at
`0x46000000`. Shared startup publishes the complete asset span before cached
application execution. The application checks its SHA-256, individual extents
and existing payload CRCs before recognition.

The default image retains its watchdog session, startup, protocol and renewal
requirements. Completed inference ranges earn renewal; paced samples earn
renewal only while recognition awaits input. Scheduler, PMIC and USB activity
cannot renew a stalled or terminal session. Default physical admission still
requires independently qualified watchdog recovery.

`SUNSTONE_MIMUS_SUPERVISED=ON` selects a distinct immutable session and launch
ABI for RAM-only operation. Uploaded watchdog fields and deadlines are zero.
The maintained supervised SRAM launcher derives a 180-second absolute deadline
from the live counter. The host capture window is 179 seconds. Neither bound
claims a board throughput guarantee: saved emulator output reports 3,604,010
microseconds of recorded computation and 23,344,837 microseconds for the paced
fixture, including its 21.75 seconds of audio pacing. No performance test is
part of this integration.

Supervised terminal states retain every task, provider, asset, inference buffer
and allocation until manual whole-board power removal. USB faults revoke the
application state and shared counter through metadata only. Existing range,
yield, replay and output boundaries refuse further work after revocation or
deadline. A callback already in progress may finish. A task parks in place,
keeping its borrowed context alive. A parked task does not unwind that context,
manufacture completion, release memory or establish device drain.

`apps/mimus/prepare.py` validates the actual native ELF, linked build identity,
704-byte scalar session ABI, exact recorded/paced assets and successful host
reference. The supervised session adds the linked build digest at bytes
656–687; default reserved bytes remain zero. Preparation freezes the image,
assets, session, launcher and referenced entry evidence. The admission digest
covers all session fields except its own repeated digest at bytes 80–111;
the complete session hash covers that digest too. Physical entry records must
establish exclusive image/assets/arena DDR ownership, cached multicore
coherence, provider ownership, sink power and manual whole-board power removal.
Creating records does not establish these conditions.

`tools/check-a733-mimus-supervised.py` uses the shared coordinator claim,
exclusive board lock, frozen approval binding, SRAM backup and one-attempt
transport. It requires USB identity `1f3a:efe8`, product `sunstoneos native mimus`
and serial `sunstoneos-a733-mimus`. The existing eight-byte request and durable
acknowledgement protocol remain. Supervised responses add epoch, generation
and the full session digest to their 64-byte header; the default header stays
16 bytes. Every copied log fragment is persisted before acknowledgement. The
terminal acknowledgement must complete, and the existing parity checker must
match the frozen host reference, before success is published. Any transport,
identity, deadline, journal or parity failure retains ownership and requires
manual recovery. It issues no reset or retry.

Set `SUNSTONE_EXTERNAL_APPLICATIONS` to the pinned mimus checkout and
configure the root project with `NEWLIB_ROOT`, `NEWLIB_SMP_ROOT`, `FREERTOS_DIR`
and `TINYUSB_DIR`. Select supervised mode when
required, then build `sunstone-a733-mimus-native`. Earlier native watchdog
lifecycle and packaging evidence remains under
`~/.cache/sunstoneos/evidence/mimus-native-20261017-lifecycle/`. Recorded input
support does not qualify microphones, Bluetooth SCO, a live resampler or live
utterance capture. Physical execution remains the board coordinator's task.
