# Caller-selected GPU compute programs (retired)

**Retired on 2026-12-16.** The standalone fixed compute service, its binary
package format (`include/pvr_compute_package.h`), its supervised USB compute
application (`SUNSTONE_GPU_PROGRAM_APPLICATION`), and its fixed numerical job
were deleted. Active compute workloads run through the OS
[GPU compute queue](designs/gpu-compute-queue.md) (`include/gpu_queue.h`) using
programs compiled by [tools/gpu-program-compile.py](../tools/gpu-program-compile.py).
This document is retained as a historical record of the retired package service
and the host compiler conventions that the compute queue inherited.

## Historical package profiles and ABI

The retired `pvr_compute_package.h` format bundled one common-profile Mesa
Unified Shading Cluster (USC) shader (at most 4,032 instruction bytes in
profiles 1–2, or 4,000 bytes in profile 3) and up to 4,096 bytes of input data
into an 8,288-byte package wrapped in an 8,944-byte sealed session envelope,
producing up to 3,968 bytes of output flanked by 64-byte guard patterns.

| Version and profile | Unified input registers | Dispatch geometry |
| --- | --- | --- |
| Profile 1 | Two 64-bit pointers in registers 0–3 | One 32-lane workgroup |
| Profile 2 | Two pointers plus `first_index` and `tile_count` in registers 0–5 | 1 to 31 direct dispatches of 32 lanes (at most 992 elements) |
| Profile 3 | Two pointers in registers 0–3, local index in register 4, workgroup IDs in coefficients 0–2, and workgroup counts in coefficients 4–6 | One direct 1D or 2D grid of at most 31 workgroups (at most 992 elements in the retired package service) |

Programs in all three profiles were forbidden to use OpenCL shared memory,
barriers, atomics, textures, scratch storage, register spills, or external USC
library calls. (The active compute queue later lifted the 992-element limit and
added profile 4 for local memory and uniform task barriers in
[gpu-compute-local-memory.md](designs/gpu-compute-local-memory.md).)

Two hardware conventions established during this work carried directly into the
current OS compute queue.

- **Programmable Data Sequencer (PDS) 64-bit constant word order.** Hardware
  `DOUTW` instructions write data word 0 to the even unified register and word
  1 to the odd register, while compiled shaders read the low 32 bits of a
  pointer from the even register. Port 3-1 proved this in
  [gpu-first-job.md](designs/gpu-first-job.md), so native PDS constant tables
  always store 64-bit pointers low word first.
- **Per-job device cache ordering.** In the pinned PowerVR driver
  (`linux-orangepi` commit `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`,
  [include/pvr_drm.h](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/gpu/imagination/include/pvr_drm.h#L515-L527)
  and [pvr_queue.c](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/gpu/imagination/pvr_queue.c#L698-L705)),
  firmware flushes device caches before advancing the job's timeline `UPDATE`
  command, so normal submissions need no per-job `SLCFLUSHINVAL` command and
  issue `MMUCACHE` only when page tables change.

## Active host compiler tool

The offline host compiler [tools/gpu-program-compile.py](../tools/gpu-program-compile.py)
remains active for compiling OpenCL C kernels against pinned Mesa revision
`86c7176d2dd0065555521bf8c61f208bf53c75d6` (`mesa_clc` and an instrumented
`pco_clc` that exports `pco_data` and lowered NIR register-use metadata while
leaving compiler passes unchanged). No runtime compiler runs for raw compute
queue programs.

### Programs linked into the image

Current OS applications pass `--profile 3` (or `--profile 4` for local memory,
or `--profile 3 --inline-arguments` for inline register arguments) to
`tools/gpu-program-compile.py compile` to generate C program descriptors
(`struct gpu_queue_program`) linked directly into the application binary. A
program compiled with `--profile 3 --session` may omit reading workgroup
counts, producing three coefficients instead of seven while PDS still emits
all seven slots. The profile-3 PDS, fence, Compute Data Master (CDM), and
96-byte firmware command encoders remain in `drivers/gpu/pvr_compute_job.c`.

<a id="a-real-workgroup-grid"></a>
<a id="runtime-input-in-one-session"></a>

## Archived historical evidence

Archived host model evidence for the retired package service, multi-dispatch
geometry (264-byte affine and 320-byte vector-add USC binaries), runtime copied
input replacement (`READ`/`SUBMIT`/`CLOSE` USB mailbox protocol), and 2D grid
transpose and neighbor kernels is retained under
`~/.cache/sunstoneos/evidence/gpu-dispatch-geometry-20261019/`,
`~/.cache/sunstoneos/evidence/gpu-runtime-input-20261019/`, and
`~/.cache/sunstoneos/evidence/gpu-workgroup-grid-20261019/`. The source cache
ordering audits are retained in `gpu-runtime-input-20261019/root-cache-review.json`
and `gpu-cache-visibility-20261020/assessment.json`.
