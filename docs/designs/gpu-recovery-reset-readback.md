# GPU recovery completes the reset write before power-off

This recovery reset sequence is **board-demonstrated** for injected-timeout recovery and the qualified speech recognition workload on port 3-1. Recovery from an arbitrary stuck GPU with active external memory traffic remains open.

During unacknowledged recovery (`pvr_gpu_stop_init_unacknowledged` in `drivers/gpu/pvr_gpu_stop.c`), the service halts kernel command traffic, polls the Sidekick, Bus Interface (BIF), and System-Level Cache (SLC) idle registers, writes the full 64-bit `SOFT_RESET` mask (`0xffeffffffffffc3d` at offset `0x100`), completes one 64-bit read of `SOFT_RESET`, and then powers off the GPU. Because the A733 `SOFT_RESET` register does not read back the exact mask written to it, readback equality is omitted as a completion check. Completing the read serves solely to fence the reset write through the System-on-Chip Interface (SOCIF) pipeline.

## Reference

Both pinned Linux sources at board revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` avoid comparing `SOFT_RESET` readback values (`sources.lock.json` and `~/.cache/sunstoneos/sources/gpu-fw-start-ddk-2ac08e8c/manifest.json`).

- Upstream `drm/imagination` writes the full feature-selected mask at the end of `pvr_fw_stop` (`pvr_fw_startstop.c:315–320`) without checking the readback.
- The vendor Driver Development Kit (DDK) `RGXResetSequence` (`services/server/devices/rogue/rgxstartstop.c:795–802`) writes the mask and performs one register read to flush the write through SOCIF, discarding the returned value.

## Behavior

- Recovery preserves the exact reset write, ordered 32-bit memory-mapped I/O (MMIO) transactions, `DSB SY` barriers, all 14 `RGXStop` idle polls, and absolute deadlines.
- The native backend (`platform/a733/gpu_backend.c`) authorizes the `SOFT_RESET` fencing read only inside `PVR_GPU_SERVICE_RECOVERING` after the exact `0xffeffffffffffc3d` write has succeeded. A completed read sets `b->recovery_reset = 1` and records the `SUNSTONE_CRUMB_GPU_RECOVERY_RESET` breadcrumb while keeping the returned value as diagnostic data.
- Any failed access or expired deadline retains all device ownership and blocks platform power-off.
- The compute queue publishes the failed job's `HANG` record and the peer's `RESET` record only after platform OFF, firmware-memory reclamation, and `a733_gpu_backend_stopped` succeed. Restarting the GPU requires a fresh firmware health check and memory management unit (MMU) cache flush. Queued peer jobs stay retained throughout recovery.
- Stop is bounded by `300 ms` (`PVR_GPU_SERVICE_RECOVERY_STOP_US`) and full restart to `READY` by `1 s` (`PVR_GPU_SERVICE_RECOVERY_READY_US`). The fencing read executes as two ordered 32-bit reads (`+4` then `+0`) with no added delay.

## Verification

Host fixtures (`checks/gpu-queue.py`, cases 41 through 48 and 83 through 85) model the recovery sequence with the board's observed partial reset word (`0xe8000020`) after the exact write, require one completed fencing read before platform OFF, and verify that failed reset reads, failed idle polls, failed isolation, and failed restart retain callers and backing memory.

| Result | Figure | Record |
| --- | --- | --- |
| Injected-timeout recovery returns normally | One recovered `HANG` fault, followed by completed peer and owner jobs | [gpu.jsonl](../evidence/gpu.jsonl) `1793560094069288734-8923c447` |
| Qualified recognition with completed-read recovery | `186` completed GPU jobs, exact reference cyclic redundancy checks (CRCs), complete thermal capture | [gpu.jsonl](../evidence/gpu.jsonl) `1793560622000131271-53954059` |
| Earlier equality-poll diagnostic | Reset write low word `0xfffffc3d`, last read `0xe8000020`, timed out at stop phase `8` step `15` | [gpu.jsonl](../evidence/gpu.jsonl) `1793559451655627386-914e388f` |

## Limitations

These finite tests do not qualify recovery from an arbitrary hung GPU with active external Direct Memory Access (DMA) in flight. The hardware meaning of individual bits cleared in the `SOFT_RESET` readback (`0xe8000020`) is undocumented.
