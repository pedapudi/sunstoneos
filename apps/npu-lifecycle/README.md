# Restart the NPU twenty times under full CPU load

This diagnostic runs twenty cycles of NPU start, inference, CLOSE and local stop in one lifetime
([design](../../docs/designs/npu-lifecycle.md)). Each cycle runs two graphs, ShuffleNetV2 (`shufflenet-v2-published`) and
an eight-channel convolution (`conv8`), and compares every output byte with the SDK simulator's reference. The slot holds one
graph and keeps it across the stop; the cycles alternate the order, so every restart runs the kept graph first and the
second run of each cycle loads the other graph. `ss_npu_close` returns once the NPU has stopped locally, and the next
`ss_npu_run` starts it again.

The main task runs on core 6. Seven workers, one on each other core at priority 2, run checked float32 16-by-16 matrix
products (`apps/cpu-npu-concurrency/gemm.h`) from the first cycle to the last, and the main task runs them while it waits
for the NPU, so all eight cores are busy throughout. Core 1 also holds the NPU's interrupt and its OS tasks.

The image links no graph. The application carries both graphs and their inputs and references, which
`apps/npu-graphs/vectors.py` checks against the catalogue's digests at configuration, and registers the graphs at run time.
The application opens the NPU with the declaration of `npu.json` (`ss_npu_open`), whose bounds come from the OS layout of the larger graph (`tools/npu_graph_layout.py`): ShuffleNetV2 is
964,224 bytes (`graph_bytes` 966,656, whole pages) and its write region of memory pool and output is 1,097,728 bytes
(`tensor_bytes`). The application declares a 520 KiB command stream budget and gives each synchronous hardware submit
1.5 s. These values exercise admission above one fetch and a caller deadline above one second.

The 1,024-byte receipt (`receipt.h`) holds, for each cycle, the time of each run (the first includes the restart), the
time of the CLOSE and stop, the wrong output bytes of each graph, and the products the main task ran. It also holds each
core's product count and digest, the CPU clock points before and after, and the throttle state. `host.py` decodes it and
lists what fails: a wrong byte, a missing run, a core that stopped or computed a wrong digest, the main task idle in a cycle,
or a clock change. The OS record `npu_register` gives the NPU's starts and stops, which must both be 20.

## Run the high control and the clock comparison

Build once from the repository root with the [cross toolchain](../../docs/build.md).
Set `BUILD` to the build directory and `ARTIFACTS` to the authenticated model map.

```sh
python3 -B tools/configure.py . "$BUILD" -DSUNSTONE_A733_OS=ON \
    -DSUNSTONE_APPLICATION=npu-lifecycle -DSUNSTONE_APPLICATION_npu-lifecycle_ROOT="$PWD/apps/npu-lifecycle" \
    -DSUNSTONE_NPU_LIFECYCLE_ARTIFACTS="$ARTIFACTS"
cmake --build "$BUILD" --target sunstone-a733-os
```

Use the [runner](../../docs/board-runner.md) with `--kind cpu-return`,
`--decoder apps/npu-lifecycle/host.py` and `--input rates=FILE`. Give the
control a single ASCII `H` byte and the comparison a single `L` byte.
Omit the file for the original restart test without performance commands.

Check `middle_mode` against the input. The [five readbacks](../../docs/designs/npu-lifecycle.md#compare-npu-clocks-between-local-stops)
occupy the final 80 bytes of the version 2 receipt. Require a complete
thermal report, normal retirement, 20 starts and 20 stops. Compare each
graph's restart and load times separately across cycles 7–14 and check
recovery in cycles 15–20. The command times exclude the job and CLOSE.

A rate failure uses stage `0x617`. A command failure records the command
number in bits 31–24, detail in 23–16 and the observed MHz when available
in 15–0. Details 2 through 6 mean admission, posting, timeout, identity
and readback failures. Detail 1 means the completed record disagrees with
the sequence. Details starting at 16 add the owner's reason code to 16.
