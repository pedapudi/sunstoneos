# Resident cold-card GPU recognition

Status is **host-tested** (card producer in mimus `sunstoneos/apps/os/card.py` and `prepare.py`, host records `resident-gpu-software` in [`docs/evidence/resident-gpu.jsonl`](../evidence/resident-gpu.jsonl)). Physical cold-card GPU startup, watchdog-reset retirement of GPU firmware/DMA, cross-PLL transitions, and combined thermal operation remain **open**.

This profile pairs the GPU linear service (1,008 MHz at 960 mV) with eight CPU workers, admitted Cortex-A76 cores, and the ShuffleNet NPU service (852 MHz at 800 mV, separate from Mimus recognition), with dynamic performance commands disabled.

## Runtime layout and ownership

The GPU firmware links into the image, is verified by `gpu_configuration`, and copies into private backing via the GPU reservation provider (`a733_gpu_backend_bind` patches its staging clock field to the top operating point). Compile-time assertions in `apps/os/gpu.c` guarantee that GPU client 7 and its two fixed owners cannot alias NPU or CPU resource ownership.

- **GPU arena.** `0x46000000..0x46c00000`
- **GPU output view.** `0x46c00000..0x47000000`
- **NPU pool.** `0x47400000..0x47c00000`

## Failure handling and cold-boot safety

CPU clocks must be ready before GPU `OPEN`, and all `OPEN`, job, and reply calls keep strict deadlines. The thermal owner closes healthy GPU sessions between calls at `THROTTLE`, reopens at `NORMAL`, and halts at `CRITICAL`. An uncertain GPU fault stops watchdog renewal and ends the boot while retaining resources. An unaccepted refusal falls back to CPU (which does not qualify GPU support). Shutdown still requires fresh-idle, drain, and firmware-stop proofs before power-off, with zero added tasks, polling loops, or per-job checks.

Cold-booting after a GPU fault is safe only once hardware qualification proves that a watchdog reset retires GPU firmware and every in-flight bus transaction and that cold entry excludes prior writers. Normal `CLOSE`, reset register defaults, silent windows, or a previous-boot GPU-loss marker (which may skip `OPEN` for one boot) do not establish those facts. Combined GPU/NPU cross-PLL constraints in [os-gpu-npu.md](os-gpu-npu.md) also apply.

## Host figures and open work

Record `resident-gpu-software` covers 34 card/admission checks and 4 linked startup/owner checks, zero stage-2 growth, reused Crypto Engine monitor (32,456 B with 312 B spare), and image growth of +1,664 B code, +208 B read-only data, and +128 B BSS over the supervised GPU/NPU build. Open board work is qualifying watchdog-reset GPU firmware/DMA retirement and combined GPU/NPU cross-PLL thermal operation.
