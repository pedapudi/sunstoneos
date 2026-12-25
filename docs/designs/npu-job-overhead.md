# Removing the fixed CPU cost of an NPU job and setting the default operating point

**Status.** Implemented in the Neural Processing Unit (NPU) memory, native
adapter, controller, and startup drivers (`a733_npu_memory.c`, `npu_native.c`,
`a733_npu_controller.c`, and `a733_npu_startup.c`), host-tested, and running in
the integrated OS image on both boards at 852 MHz and 800 mV
([NPU status](../status/npu.md)). The board timings for individual phases
come from a retired diagnostic on port 3-3.

Earlier ShuffleNetV2 measurements ([full-model design](npu-full-model.md),
[npu-job-overhead.jsonl](../evidence/npu-job-overhead.jsonl) record
`npu-job-baseline-852`) showed 56 ms of CPU preparation before each
job's doorbell, 13–14 µs between counter start and doorbell, and about 17 µs
between interrupt and recorded completion. Four changes cut that per-job CPU
overhead while establishing the chip's speed-bin operating point as the
default.

## Mechanism

1. **Prepare immutable data once at open.** Following the vendor runner
   (`examples/vpm_run/vpm_run.c`, `vip_lite.h`), `a733_npu_memory.c` cleans
   page tables, command streams, and `A733_NPU_BUFFER_CONSTANT` buffers once
   during the bootstrap publication. Per job, only `READ` and `WRITE` buffers
   are translated and cache-maintained. The `A733_NPU_BUFFER_SCRATCH` role
   marks device-private working pools that are cleaned and invalidated once at
   bootstrap and skipped on subsequent jobs.
2. **One-time register mapping check with ordered MMIO.** `npu_native.c` checks
   the 4 KiB register page translation once at initialization. Each register read uses `DMB OSHLD` afterward, and each write
   uses `DMB OSHST` before and `DSB SY` afterward (`include/a733_mmio.h`),
   matching Linux `readl` and `writel` ordering while ensuring writes complete
   before controller timing steps.
3. **Two-write hardware trigger.** `a733_npu_controller.c` starts each job with
   `+0x654` (command address), a memory barrier, and `+0x3a4` (fetch word).
   Register configuration (`+0x3b4`, `+0x388`, `+0x14`) and clear-event checks
   run at open and close.
4. **Single event read per completion.** Matching the vendor interrupt handler,
   completion reads destructive event register `+0x010` once and idle register
   `+0x004` once (`0x7fffffff`). Any event raised afterward remains pending in
   `+0x010`, where the interrupt path detects it between jobs and `CLOSE`
   refuses it.

## Default operating point

SunstoneOS runs each hardware block by default at the highest operating point
that the vendor table supports for the chip's Security ID (SID) speed bin at
the board's verified voltage. The vendor Linux driver caps the NPU at 1,008 MHz
(`npu-vfgear 0`) and picks the highest row present in the chip's speed-bin
column. Both boards (port 3-3 reading SID `0x0300624c` = `0x496` and port 3-1
reading `0x495`) encode speed-bin code 4 (`vf0400`), whose column has no
1,008 MHz entry and tops out at 852 MHz at 800 mV. The complete bin table lives
in [npu-job-overhead.jsonl](../evidence/npu-job-overhead.jsonl) under
`npu-job-overhead-speed-bin`.

By default, the register pass in [`a733_npu_startup.c`](../../drivers/npu/a733_npu_startup.c)
selects 852 MHz at 800 mV for codes `0x12` (`vf0201`), `0x04` (`vf0400`), and
`0x05` (`vf0500`), leaving the shared AXP8191 DCDC2 supply unchanged. Every
other bin is refused before any local NPU or PLL write because its top point
needs a different DCDC2 voltage or has no row. Before task binding,
`a733_npu_startup_rate` selects the optional 492 MHz mode or requires 852 MHz
explicitly, and after local stop `a733_npu_startup_retune_until` switches
between 852 MHz and 492 MHz ([clock comparison](npu-lifecycle.md#compare-npu-clocks-between-local-stops)).

## Figures

Unicorn counted instructions for one ShuffleNetV2 job. QEMU timed the
second job of a separate convolution test. See `npu-job-overhead-cost-breakdown`
and `npu-job-overhead-model-after` in the [records](../evidence/npu-job-overhead.jsonl).

| Quantity | Host model before | Host model after |
| --- | --- | --- |
| `SUBMIT` send instructions | 368,016 | 94,578 |
| Job publication instructions | 49,620,091 | 105,809 |
| Bytes hashed per job | 920,616 | 0 |
| Cache lines maintained (publish + finish) | 19,520 + 17,152 | 2,432 + 64 |
| Client `SUBMIT` to `DONE` (QEMU model) | 522–534 µs | 182–221 µs |

The [finite ShuffleNetV2 diagnostic](../evidence/npu-job-overhead.jsonl)
measured 231–239 µs from publication to counter start across four jobs.
At 852 MHz both jobs exceeded the predicted upper bounds for the trigger
and completion phases. Doorbell to interrupt took about 2.91 ms at 852 MHz
and 3.69 ms at 492 MHz. The [resident queue](npu-fast-path.md) measured
0.943 µs mean submit-to-doorbell on a separate workload.

## Limits and open work

- Speed bins requiring a DCDC2 voltage above 800 mV remain unsupported because
  DCDC2 is shared with SoC, DRAM, and display rails. Both current boards are
  `vf0400`.
- The finite diagnostic does not establish phase costs for current OS builds.
- Attributing the clock-independent 1.85 ms portion of a ShuffleNetV2 job
  using memory bandwidth counters, 64 KiB or 1 MiB NPU MMU pages, and Memory
  Bus (MBUS) clock comparisons (`npu-job-overhead-clock-independent-term`)
  remains open.
