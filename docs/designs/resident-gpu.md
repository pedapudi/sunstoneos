# Resident cold-card GPU recognition

Status: **host-tested**. The resident recorded OS profile with the GPU linear service is implemented in the OS link checks and in the mimus checkout's card producer (`sunstoneos/apps/os/card.py`, `sunstoneos/apps/os/prepare.py`). Cold GPU startup, watchdog-reset retirement, cross-PLL behavior and combined thermal operation are **open** and physically unqualified.

The resident recorded OS accepts the GPU linear service alongside eight CPU workers, admitted A76 cores and the selected ShuffleNet NPU application. Performance commands are disabled. The GPU runs at the vendor 1,008 MHz and 960 mV point and the NPU at 852 MHz and 800 mV. The NPU catalogue application is separate from Mimus recognition.

## Runtime

The GPU firmware is linked into the runtime image, authenticated by `gpu_configuration` and copied into private firmware backing by the GPU reservation provider; `a733_gpu_backend_bind` replaces its staging clock field with the GPU top-point clock before firmware publication.

GPU and NPU share the board's resource and domain managers through distinct clients. GPU client 7 and its two fixed owners cannot alias NPU or CPU ownership, and compile-time assertions in `apps/os/gpu.c` enforce this. The GPU arena is `0x46000000..0x46c00000`, its output view `0x46c00000..0x47000000` and the NPU pool `0x47400000..0x47c00000`.

## Cold boot after a GPU loss

A cold boot after a GPU failure is safe only if a watchdog reset retires GPU firmware and all memory transactions, the next cold entry excludes prior writers, and uncertain failures retain resources until that reset. Normal GPU CLOSE, reset register defaults, a silent interval and the previous boot's GPU-loss marker do not establish these facts, and no board run has established them. With the NPU, the cross-PLL cases of [os-gpu-npu.md](os-gpu-npu.md) also apply.

## Failures and startup order

The GPU service keeps its OPEN, job and reply deadlines, and CPU clocks must be ready before GPU OPEN. The thermal owner closes healthy GPU work between calls at THROTTLE, reopens at NORMAL and terminates at CRITICAL. An accepted uncertain GPU failure ends the boot and stops watchdog renewal. An unaccepted GPU refusal keeps the CPU fallback, which is not GPU qualification. NPU completion and late-IRQ checks keep their stopped-resource contract. The previous GPU-loss marker may suppress OPEN for a boot but does not replace cold retirement evidence, and shutdown still requires the fresh-idle, drain and firmware-stop proofs before OFF. The integration adds no reset, OFF shortcut, polling loop, task or per-job authority check.

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| Focused card and admission cases; linked startup and owner cases | 34; 4 | `resident-gpu-software` |
| Stage2 growth; accepted CE monitor | 0; 32,456 B with 312 B spare | `resident-gpu-software` |
| Resident image against the supervised GPU/NPU image | code +1,664 B, read-only +208 B, BSS +128 B | `resident-gpu-software` |

Records: [resident-gpu.jsonl](../evidence/resident-gpu.jsonl). No source or model result establishes the physical facts the records require.

## Open work

1. Qualify on a board that a watchdog reset retires GPU firmware and bus transactions.
2. Qualify the combined GPU and NPU cross-PLL behavior and thermal operation.
