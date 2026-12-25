# Restart the NPU twenty times under full CPU load

This board diagnostic runs 20 cycles of Neural Processing Unit (NPU) startup,
inference, `CLOSE`, and local stop inside a single OS boot
([lifecycle design](../../docs/designs/npu-lifecycle.md)). Each cycle executes
two graphs, ShuffleNetV2 (`shufflenet-v2-published`) and an eight-channel
convolution (`conv8`), and compares every output byte against the Vivante SDK
simulator reference. The single synchronous NPU slot keeps its last loaded
graph across each local stop. Because cycles alternate graph order, every
restart executes the retained graph first and the second call of each cycle
loads the other graph. `ss_npu_close` returns `1` once local stop finishes, and
the next `ss_npu_run` restarts the NPU.

The main task runs on core 6 (`MAIN_CORE`), while seven worker tasks at
priority 2 pin one worker to each of the other seven cores. Every worker runs
checked 32-bit floating-point (`float32`) 16×16 matrix products
(`apps/cpu-npu-concurrency/gemm.h`) from start to finish, and the main task
computes the same products while polling `ss_npu_run`, `ss_npu_close`, and
performance commands so all eight cores stay loaded throughout. Core 1 also
services the NPU interrupt (INTID 97) and the NPU OS tasks.

No graph is linked into the OS core. The application embeds both Network Binary
Graphs (NBGs) along with their inputs and references (verified against the
catalogue digests at configure time by `apps/npu-graphs/vectors.py`) and
registers them at run time with `ss_npu_register_graph`. At open (`ss_npu_open`),
the application passes the `npu.json` declaration sized from ShuffleNetV2 by
`tools/npu_graph_layout.py` (`graph_bytes` 966,656 for the 964,224-byte model
rounded to pages, `tensor_bytes` 1,097,728 for the working pool plus output).
It also declares `ss_npu_graph_command_bytes = 520 KiB` and passes a 1.5 s
hardware timeout (`RUN_TIMEOUT_US`) to `ss_npu_run`, exercising admission above
one hardware fetch and caller deadlines above one second.

The 1,024-byte binary receipt (`receipt.h`) records, for each of the 20 cycles,
each graph's run ticks (the first run includes restart), `CLOSE` and local-stop
ticks, wrong output byte counts, and main-task matrix product counts. It also
records per-core product counts and digests, CPU clock points before and after
the run, and thermal throttle state. `host.py` decodes the receipt and flags
any wrong output byte, missing run, stalled or mismatched CPU worker, idle main
task, or unexpected CPU clock change. The OS registration record (`npu_register`)
independently reports NPU starts and stops, which must both equal 20.

## Run the high control and the clock comparison

Build once from the repository root with the
[cross toolchain](../../docs/build.md). Set `BUILD` to the build directory and
`ARTIFACTS` to the authenticated model map.

```sh
python3 -B tools/configure.py . "$BUILD" -DSUNSTONE_A733_OS=ON \
    -DSUNSTONE_APPLICATION=npu-lifecycle -DSUNSTONE_APPLICATION_npu-lifecycle_ROOT="$PWD/apps/npu-lifecycle" \
    -DSUNSTONE_NPU_LIFECYCLE_ARTIFACTS="$ARTIFACTS"
cmake --build "$BUILD" --target sunstone-a733-os
```

Submit the image through the [board runner](../../docs/board-runner.md) with
`--kind cpu-return`, `--decoder apps/npu-lifecycle/host.py`, and
`--input rates=FILE`. Pass a single ASCII `H` byte in `FILE` for the 852 MHz
control run, or a single ASCII `L` byte to switch to 492 MHz after cycle 6 and
back to 852 MHz after cycle 14. Omit `--input rates=FILE` to run the restart
test without performance-mode commands (version 1 receipt).

For version 2 receipts, verify `middle_mode` against the input file. The
[five performance readbacks](../../docs/designs/npu-lifecycle.md#compare-npu-clocks-between-local-stops)
occupy the final 80 bytes (`receipt.rates[5]`). Confirm a complete thermal
report, normal retirement, 20 starts, and 20 stops. Compare each graph's
restart and load medians separately across cycles 7–14 and verify recovery in
cycles 15–20. Command timings exclude inference jobs and `CLOSE`.

A performance-rate failure reports stage `0x617` (`STAGE_RATE`). The failure
word packs the 1-based command number in bits 31–24, the detail code in bits
23–16, and the observed MHz (when available) in bits 15–0. Detail `1` means the
completed record disagreed with the expected sequence. Details `2` through `6`
indicate admission, posting, timeout, identity, and readback failures. Details
of `16` or higher equal `16` plus the performance owner's reason code.
