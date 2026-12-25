# Stopping the GPU firmware and its first command

This shutdown and health-check sequence is **board-demonstrated** on both port 3-1 and port 3-3, covering firmware start, health check, forced-idle and forced power-off handshakes, the 14-step `RGXStop` register sequence, platform OFF, and repeated open/job/close cycles inside the integrated OS ([GPU status](../status/gpu.md), [owner lifecycle evidence](../evidence/gpu-owner-events.jsonl)).

After [firmware start](gpu-firmware-start.md), the GPU remains powered with firmware executing. This document derives from the vendor host driver and upstream Linux how the host verifies firmware readiness with its first command, requests orderly firmware shutdown, checks hardware idle state, and powers the GPU off cleanly.

Vendor platform sequences come from the Imagination Driver Development Kit (DDK) and `rgx_sunxi/` glue in Orange Pi `linux-orangepi` revision `2ac08e8c` (`~/.cache/sunstoneos/sources/gpu-fw-start-ddk-2ac08e8c/manifest.json`, paths relative to `rogue_km/`). Command opcodes, shared-memory layouts, and power-state numbers come from upstream Linux's `drm/imagination` headers matching the pinned open firmware (`~/.cache/sunstoneos/sources/gpu/board-2ac08e8c…/imagination/`). The firmware binary is never disassembled (`LICENSE.powervr` line 14).

## The vendor's power-off

`PVRSRVSetDevicePowerStateKM` (`services/server/common/power.c:727–790, 894`) powers the GPU off in three stages.

1. **Device pre-power (`RGXPrePowerState`, `services/server/devices/rgxpower.c:358`).**
   1. `RGXSendPowerOffKick` (`205–248`) clears the shared power-sync word, submits one `RGXFWIF_KCCB_CMD_POW` command with `RGXFWIF_POW_OFF_REQ` into the Kernel Command Control Buffer (KCCB), kicks the firmware, and polls the power-sync word for `1`.
   2. The host checks `ePowState` in firmware system data and requires `RGXFWIF_POW_OFF` (`410–428`). Any other value means firmware denied power-off and the GPU stays powered.
   3. `RGXFinalisePowerOff` (`257–344`) marks the OS connection offline, drains interrupts, closes timer correlation, and calls `RGXStop` via `RGXDoStop`.
2. **System pre-power (`sunxiPrePowerState`, `rgx_sunxi/sunxi_platform.c:316`).** Does nothing for OFF.
3. **System post-power (`sunxiPostPowerState`, `rgx_sunxi/sunxi_platform.c:361`).** Releases runtime power (`CORE6` and `TOP5`) and disables GPU clocks, matching SunstoneOS's platform OFF.

Before powering off immediately after initialization, the vendor first issues a forced-idle request via `PVRSRVDeviceIdleRequestKM` (`pvrsrv.c:3085, 3099`) and `RGXForcedIdleRequest` (`rgxpower.c:1519–1610`), sending `RGXFWIF_POW_FORCED_IDLE_REQ` with `RGXFWIF_POWER_FORCE_IDLE` and polling the same power-sync word. Upstream Linux follows the same forced-idle then forced power-off order in `pvr_power_fw_disable` (`pvr_power.c:95–112`).

Every KCCB command is kicked through `__MTSScheduleWrite` (`rgxfwutils.c:215–234`), writing `0` (General Purpose data master) to `RGX_CR_MTS_SCHEDULE` (`0xb00`) and reading it back to post the write through the bus.

### `RGXStop` for a MIPS core

After firmware acknowledges power-off, `RGXStop` (`rgxstartstop.c:992–1241`) executes five hardware checks.

1. Calls `RGXDeviceAckIrq` (`RGXAckIrqMIPS`, `rgxinit.c:420–462, 477–500`), reading MIPS wrapper interrupt status (`0x8a8`) and writing `1` to `0x8b0` if bit 0 is set.
2. Polls `SIDEKICK_IDLE` (`0x3c8`, mask `0x78` == `0x78`, covering every block except GARTEN, the System-on-Chip Interface `SOCIF`, and the Host Interface `HOSTIF`) and system-level cache `SLC_IDLE` (`0x3898`, mask `0xff` == `0xff`).
3. Clears the thread-0 interrupt and background Data Master (DM) associations (`0xb40` and `0xb30`). Thread-1 associations apply only to META cores.
4. Polls Bus Interface `BIF_STATUS_MMU`, `BIFPM_STATUS_MMU`, `BIF_READS_EXT_STATUS` (unless `XT_TOP_INFRASTRUCTURE` is set), `BIFPM_READS_EXT_STATUS`, and `SLC_STATUS1` to `0`, then re-polls `SLC_IDLE`, `SIDEKICK_IDLE`, and MIPS GARTEN idle (`0x3c8` bit 2).
5. Asserts no soft reset because platform OFF immediately removes power.

## The first command and its completion

The smallest firmware command is the health check, an 88-byte KCCB command with only its type set (`RGXFWHealthCheckCmdInt`, `rgxfwutils.c:4958–4978`, upstream `pvr_power.c:175–180`). Because it carries no addresses or payload, firmware touches only its own queues and state. The vendor sends it as the first command on connection (`rgxpower.c:715–723, 739–747`).

Health-check completion appears in KCCB shared state, where firmware advances the KCCB read offset past the command and increments `kccb_cmds_executed` in OS data. The Firmware Command Control Buffer (FCCB) carries separate firmware-initiated requests such as free-list growth or context reset. The return-slot bit `RGXFWIF_KCCB_RTN_SLOT_CMD_EXECUTED` (bit 0) is set only for commands whose callers request a return slot such as `CLEANUP` (`rgx_fwif_km.h:1466–1470`, upstream `pvr_fw.c:1149–1158`, `pvr_ccb.c:404–413`). Neither upstream Linux (`pvr_power.c:149–187`) nor the vendor driver (`rgxfwutils.c:4966–4976`) waits on a return slot for health checks, judging liveness by `kccb_cmds_executed` advancing.

Command opcodes follow the open firmware Application Binary Interface (ABI), namely `115` for `ROGUE_FWIF_KCCB_CMD_HEALTH_CHECK` (`pvr_rogue_fwif.h:1188`, whereas the vendor firmware numbers it `111`) and `107` for power commands (`1` for power-off, `2` for forced-idle). Open firmware power states (`pvr_rogue_fwif.h:105–110`) are `0` (`OFF`), `1` (`ON`), `2` (`FORCED_IDLE`), and `3` (`IDLE`).

## Health-check completion is the executed count

SunstoneOS's [firmware control component](../gpu-control.md) checks health-check completion exactly as upstream Linux does. `pvr_gpu_control_count_executed` reads `kccb_cmds_executed`, and completion requires the count to advance by `1` with the KCCB read offset past the command. `pvr_ccb_settle` then frees the slot (requiring any nonzero return word to be `1`). Because the open firmware leaves the return slot clear for health checks, polling the return word alone never completes. No `KM_SET_OS_CONNECTION` virtualization command is needed (`rgxpower.c:760–800`). After the health check, firmware enters state `3` (`ROGUE_FWIF_POW_IDLE`), from which forced-idle is accepted (`pvr_power.c:137–147`). Reading the compatibility record requires no command.

## What SunstoneOS uses

`drivers/gpu/pvr_gpu_control.c` validates the firmware compatibility record, activates the queues, and completes one health check before entering `READY`. `drivers/gpu/pvr_gpu_stop.c` runs the forced-idle and forced power-off handshakes followed by the 14-step `RGXStop` sequence, while `platform/a733/gpu_backend.c` enforces power-state checks (`2` and `0`) on each acknowledgement and drives platform OFF.

| Item | Vendor DDK | Upstream Linux | SunstoneOS A733 |
| --- | --- | --- | --- |
| Stop registers | `RGXStop` with IRQ ack, early `SLC_IDLE`, thread-0 associations, no reset | No IRQ ack, thread-0 and thread-1 associations, `SOFT_RESET` asserted | Vendor 14-step `RGXStop` in `pvr_gpu_stop.c` (unacknowledged recovery adds `SOFT_RESET` plus fencing readback) |
| Doorbell kick | `MTS_SCHEDULE <- 0` with readback | Write only | Write with `DSB SY` barrier (`gpu_backend.c`) |
| Health-check completion | Not waited on | `kccb_cmds_executed` advancing | Executed count advanced by `1` and KCCB read offset past the command |
| Power state after acknowledgement | `POW_OFF` required before `RGXStop` | Not checked | `FORCED_IDLE` (`2`) after idle ack and `OFF` (`0`) after power-off ack, both required by `gpu_backend.c` |
| Failed register stop after power-off ack | Logged and GPU powered off | Error returned | `pvr_gpu_stop.c` latches failure and retains resources without unverified power-off |

Using upstream's forced power-off request after forced-idle matches the vendor outcome because firmware is already forced idle. Virtualization and statistics steps inside `RGXFinalisePowerOff` do not apply to the open firmware.

## Production service and historical bring-up image

In the integrated OS, `pvr_gpu_service.c`, `pvr_gpu_control.c`, `pvr_gpu_stop.c`, and `platform/a733/gpu_backend.c` execute this complete open, health-check, stop, and platform-OFF sequence on every GPU session, including ten repeated open/job/close cycles in one boot on port 3-3 ([owner lifecycle evidence](../evidence/gpu-owner-events.jsonl)).

The initial standalone board proof below used `apps/gpu-power-id/fw-start.c` compiled with `FWS_STOP` (`--fw-stop`, bundle row 25), since retired after the integrated OS superseded standalone bring-up images. That image ran firmware start (`500 ms` bound), compatibility check at OS-init `+40` (structure versions `3` and Build, Version, Number, Configuration, or BVNC `36.56.104.183`) plus health check (`200 ms` bound), forced-idle and forced power-off plus 14-step `RGXStop` (`300 ms` bound), and default platform OFF, supply end, and provider park inside a `1.5 s` session window.

## Cost, checks and qualified figures

Orderly shutdown adds two KCCB commands, two acknowledgement waits, and 14 register steps, while startup control adds one health-check command.

The standalone `apps/gpu-power-id/check.py --fw-stop` and stop-controller unit suites were retired alongside the standalone image, with results preserved in [gpu-firmware-stop.jsonl](../evidence/gpu-firmware-stop.jsonl) and [gpu-stop.jsonl](../evidence/gpu-stop.jsonl). Active OS checks (`checks/gpu-queue.py`, `checks/event-gpu-nospin.py`, and `checks/os-gpu-quiesce.py`) and board runs (`gpu-owner-events.jsonl`, `gpu.jsonl`) exercise repeated start, health check, stop, and platform OFF on the integrated GPU service.

| Figure | Value | Record |
| --- | --- | --- |
| Start, health check, stop, and OFF on port 3-1 | Health check `1.9 ms` (`executed` 0 to 1), both power requests acknowledged, 14 stop steps in `23 ms` | [gpu-firmware-stop.jsonl](../evidence/gpu-firmware-stop.jsonl) `gpu-firmware-stop-set23` |
| Host checks | 118 stop faults, 81 control faults, 9 image cases | `gpu-firmware-stop-host-checks` |

## Limitations and open work

- Repeated open/job/close cycles are board-demonstrated in the integrated OS (`gpu-owner-events.jsonl`), while the earlier standalone second-start record (`gpu-firmware-stop-step-c`) was never run before the standalone image was retired.
- Recovery from an unresponsive GPU that refuses power handshakes while external DMA is active remains open ([GPU status](../status/gpu.md)).
