# The first GPU job on the A733

This historical milestone record covers the first board-verified GPU compute
job on port 3-1, executed between the firmware health check and firmware stop.
The standalone returning probe (`apps/gpu-power-id/fw-start.c` built with
`FWS_STOP` and `FWS_JOB`) was deleted on 2026-12-13, and the fixed numerical
compute service was deleted on 2026-12-16 in favor of the OS
[compute queue](gpu-compute-queue.md). The board record and hardware lessons
below remain valid references.

The job followed the upstream Linux PowerVR open-firmware driver
(`linux-orangepi` revision `2ac08e8c`) and the vendor DDK platform sequence
without disassembling the firmware binary. The surrounding firmware stop
sequence is in [gpu-firmware-stop.md](gpu-firmware-stop.md).

## The job

The fixed numerical compute job ran one 32-lane workgroup executing a
Mesa-compiled Unified Shading Cluster (USC) shader that read `seed` and
`factor` and wrote 32 words into 128 bytes flanked by 64-byte guard patterns.

```text
output[i] = (seed + (i + 1) * factor) XOR (0x9e3779b9 + (i << 16)),  i = 0..31
```

## What upstream does for one compute job

1. **Memory and translations.** Programs, control stream, input, and output are
   mapped into a GPU virtual address space referenced by the firmware memory
   context. After page-table changes, the host submits
   `ROGUE_FWIF_KCCB_CMD_MMUCACHE` (command 102) and waits for completion
   (`pvr_mmu.c:140–185`).
2. **Context.** A firmware compute context and its Client Command Control
   Buffer (CCCB) live in uncached firmware memory.
3. **Submission.** The host writes a Compute Data Master (CDM) command (205)
   and a timeline fence update (`ROGUE_FWIF_CCB_CMD_TYPE_UPDATE`, 213,
   `pvr_rogue_fwif.h:1532`) into the CCCB, then sends
   `ROGUE_FWIF_KCCB_CMD_KICK` (101) through the Kernel Command Control Buffer
   (KCCB) without waiting on a return slot (`pvr_cccb.c:225–238`).
4. **Completion.** Firmware executes the CDM stream, writes the fence value to
   the uncached timeline word, and raises its interrupt. Completion is observed
   via the timeline word instead of a Firmware Command Control Buffer (FWCCB)
   message.
5. **Destruction.** `ROGUE_FWIF_KCCB_CMD_CLEANUP` (106) cleans up the firmware
   context and retries when bit 1 (`CLEANUP_BUSY`) is returned
   (`pvr_fw.c:1127–1158`).

## Key hardware lessons established by this run

- **KICK settlement.** The open A733 firmware executes a KICK without writing a
  KCCB return word when no caller waits on it. The client ring settles the KICK
  via `pvr_ccb_settle` once the firmware KCCB read offset passes that slot,
  while job completion uses the timeline word and `CLEANUP` keeps its return
  word.
- **Startup MMU cache invalidation.** Sending `MMUCACHE` (102) with flags
  `0x400001f` (page table, page directory, page catalogue, TLB, and interrupt)
  before the first KICK matches upstream (`pvr_job.c:806`, `pvr_mmu.c:71–75,124–158`)
  and is tracked through the firmware's executed-command count.
- **System-Level Cache (SLC) bypass on output.** The probe mapped every page
  without read-only or cache-coherent flags (`pvr_mmu.c:2601–2603`) and set
  `DRM_PVR_BO_BYPASS_DEVICE_CACHE` on the output page so GPU writes reached
  DRAM directly for CPU readback after invalidation. (Later coherence runs in
  [gpu-slc-coherence.md](gpu-slc-coherence.md) verified ordinary cached
  mappings for production queues.)
- **Programmable Data Sequencer (PDS) 64-bit constant word order.** Hardware
  `DOUTW` instructions write word 0 of a 64-bit constant to the even unified
  register and word 1 to the odd register, and compiled shaders read the low
  32 bits of a pointer from the even register. Storing the high word first
  (as Mesa's save/restore helper does) caused the earlier failed run
  (`gpu-first-job-set27`) to read GPU address `0x80`. SunstoneOS therefore
  stores all 64-bit PDS pointer constants low word first in `pvr_compute_job.c`
  and `pvr_compute_programs.c`.

## The probe sequence

1. Before powering the GPU, the probe placed the six firmware objects in six
   Normal Non-Cacheable pages mapped at `0xc0800000 + n·0x10000` and placed
   context programs, shader code, control stream, input, output, and border
   table in 88 write-back pages mapped into the workload VM.
2. After the firmware health check, it cleaned workload pages, published page
   tables, completed `MMUCACHE`, formatted the CCCB, poisoned output guards,
   wrote the CDM command plus timeline `UPDATE` to `1`, and kicked the GPU.
3. Within a 150 ms wait budget, it verified all 32 output words and both
   `0x6d35a7c1` guard patterns once the timeline reached `1`, then ran
   `CLEANUP` (106) and the firmware stop and power-off sequence.

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| Job output on port 3-1 | All 32 words exact (`output[0] = 0x2e5ca990`, `output[31] = 0x4775f521`), guards `0x6d35a7c1`, timeline 0 to 1, context cleaned up, firmware stopped, GPU off | [gpu-first-job.jsonl](../evidence/gpu-first-job.jsonl) `gpu-first-job-set29` |
| Probe entry to return | 62.42 ms total (firmware start 0.67 ms, health check 1.92 ms, stop 22.99 ms) | Same record |
| Host checks | 13 job cases, 10 stop cases, 122 retained stop faults | `gpu-first-job-host-checks` |

The earlier attempt with swapped PDS pointer halves is preserved as
`gpu-first-job-set27`.

## Recorded limitations of the probe

- Individual KICK-to-timeline latency was not logged separately and was bounded
  only by the 25.75 ms outside start, health check, and stop.
- The probe did not read the `0xf308` / `0xf300` core-count registers (later
  added via [pvr_compute_mode](../gpu-compute-mode.md) in the OS backend).
- The MMU-status field decode for fault records (catalogue base 1) remained
  open in that probe.
