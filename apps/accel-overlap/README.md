# Run the GPU, the NPU and CPU streaming together

This returning application runs GPU vector-add jobs, NPU relu jobs and five CPU streaming workers at the same time, and
records the completion latency and job rate of each accelerator. The design, the placement and the predictions are in
[concurrent-accel.md](../../docs/designs/concurrent-accel.md).

Build the returning image from the repository root in a dedicated build directory.
Set the last option to `OFF` for the serial and pipelined latency test.

```sh
python3 -B tools/configure.py "$PWD" "$B" -DSUNSTONE_A733_OS=ON \
    -DSUNSTONE_APPLICATION=accel-overlap \
    "-DSUNSTONE_APPLICATION_accel-overlap_ROOT=$PWD/apps/accel-overlap" \
    -DSUNSTONE_GPU_FAST_TIMING=ON -DSUNSTONE_NPU_WAKE_TIMING=ON \
    -DSUNSTONE_ACCEL_PLL_WATCH=ON -DSUNSTONE_ACCEL_OVERLAP_SWEEP=ON
cmake --build "$B" --target sunstone-a733-os
```

The small sweep normally saves floating-point state on every interrupt.
For a comparison without that extra save, configure with
`-DSUNSTONE_IRQ_FP_UNSAVED=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON` as well.
This also compiles the integer workload with `-mgeneral-regs-only`, since
the audit considers address-taken worker entries possible indirect calls.
Keep the guarded task context save in both builds. Run the following check
on the **exact linked build** before using the second configuration. If the
walk fails, keep the default. Changes to the image require a new walk.
[Interrupt requirements](../../docs/driver-validation.md)

```sh
python3 -B checks/irq-general-regs.py --walk "$B" --output "$AUDIT"
```

Both variants consume two input files.

- `/input/models`: the compiled relu graphs as a graph pack, an index and then the graphs
  (`tools/npu-external-pack.py --artifacts $B/graphs/artifacts.json --models $B/graphs/list.json ... --output $B/data`
  writes it as `models.region`; the addresses it takes name only its maps). The NPU task opens the NPU with this pack
  (`ss_npu_open`): one slot per graph and eight jobs in flight.
- `/input/vectors`: each graph's input tensor and reference output
  (`python3 -B apps/accel-overlap/pack.py --graphs $B/graphs --output $B/data/vectors.region`).

```
# $B/graphs: artifacts.json with the graph-relu entry of the compiled graph variants, and list.json {"npu_models": ["graph-relu"]}
tools/board.py submit ... --kind npu \
    --input models=$B/data/models.region --input vectors=$B/data/vectors.region --decoder apps/accel-overlap/host.py
```

The runner's pre-launch rail helper restores the CPU rails whatever an earlier run left. Each build declares its result size (`ss_result_bytes`). [host.py](host.py) decodes the default 1,200-byte result, including per phase, the wake and round-trip
distributions of both devices, their pipelined job rates, the NPU completions seen while a GPU job was in flight, the
streaming sweeps, and the PLL_NPU watch. It also lists each predicted range and whether the value fell inside it.

The small streaming sweep above runs both accelerators with zero, one, three,
five and one CPU streams, in order. The five-stream phase lasts about a minute.
The four controls last one second each. A dependent-load chase on core 0
measures memory latency. Allow 120 seconds of runner time for setup, work
and shutdown. Version 12 records 60,000 scheduled GPADC0 reads on core 7.
The decoder also reads versions 2, 7, 9, 10 and 11.

To measure the cost of streaming on the reader’s core, pass a one-byte
file as a third input to the same image. Create it with
`printf 1 > "$B/data/reg7"` and add `--input reg7="$B/data/reg7"` to
the submission. Only the presence of the file matters after the size check.

During the minute, the same lower-priority task on core 7 runs batches of
524,288 register increments and checks each sum. It still streams during
the one-second core 7 control. Version 13 reports `control.competitor`
as `registers` and checks `cpu7_register_batches` each second. The stream
mask and bandwidth cover cores 2–5 only. Omit the file for version 12
with all five streams. Compare both runs’ chase latency and device rates
alongside wake timing because removing a stream also changes shared memory
traffic. The decoder omits the five-stream predictions, `in_range` and `decision`
for versions 13 and 14. It still checks device outputs, clocks and progress.

To time a 1 kHz proportional–integral (PI) controller with the same
register workload, replace the `reg7` argument with
`--input pi7="$B/data/reg7"`. Supplying both markers fails admission
in the application. Version 14 records 60,000 four-byte slots after
the 3,792-byte sweep record. Each slot holds the ADC code plus one and
the signed command. A skipped release leaves both fields zero.

The onboard divider is fixed. To exercise both directions, the target
alternates every 250 releases between 64 counts above and below the
first reading. Each command adds twice the current error to the accumulated
error divided by 128, rounding toward zero. The integral term contributes
at most 1,024 counts in either direction. The controller limits the command
to the signed 12-bit range and holds its state across skipped releases.
These gains define a test workload.

For this mode, `control.response` measures time from release through
ADC validation, computation and completion of the command store in RAM.
The other modes stop at ADC return. The decoder replays the samples and
reports the matched count and command range in `control.pi`. Check
`control.pi.matched` for 60,000 and `control.deadlines_met` for true.
The PI loop requests a fresh conversion after release. The release-to-store
interval bounds the time since conversion completion at the store. It does
not timestamp analog acquisition or include any actuator response. The
test drives no pins.

The small sweep times each wake with the 24 MHz physical counter.
`control.segments` reports means and maxima for paired releases.
It preserves the seven slowest wakes together with their release numbers.
With 60,000 wakes the seventh slowest sets the p99.99 bucket.

- `to_vector` runs from the release to the counter read in
  [the IRQ entry wrapper](wake-vector.S). It includes any interrupt
  masking, delivery, exception entry, the vector branch, saving X0 and
  X1 on the interrupt stack and an instruction synchronization barrier.
  The measurement cannot separate these costs.
- `prologue` runs from that read to the local timer dispatch stamp. It
  includes the rest of the wrapper, the port's register saves, GIC
  acknowledgment, initial IRQ accounting and the timer wrapper's CPU check.
  Together these first two intervals cover version 11's dispatch interval.
- Service ends when the scheduler requests a switch on interrupt exit.
  It includes timer handling, interrupt completion and deadline expiry.
- Save ends when the port has saved the outgoing task and calls
  `vTaskSwitchContext`. Selection ends when that call returns.
- Restore includes restoring the reader and returning from its kernel
  notification wait. Together, service, save, selection and restore cover
  the rescheduling interval in version 10.
- Cleanup ends at the first counter read after `ss_sleep_until` returns.
  The worker sleeps to its release without subscribing to device events.

The IRQ wrapper reads the counter on every core and stores the latest
entry only on core 7. IRQs stay masked through the local timer stamp.
The timer wrapper copies the entry when the expired compare matches the
release. A vector stamp outside the release-to-dispatch interval leaves
the wake unpaired.

A pair also requires that the timer interrupted the core 7 worker,
the scheduler requested a switch on that interrupt exit and a single
selection resumed the reader. These intervals include cache stalls and
any nested interrupts. They cannot identify time spent waiting on a lock.

An unmatched wake contributes to the wake distribution and the tail but
has no segment times. Check the unpaired count and compare throughput
with an uninstrumented run. The timestamps add work to the wake path.
The entry stamp and the two task pointers occupy separate cache lines
from the other timestamps, so the diagnostic can change cache traffic.

Check `control.deadlines_met` separately. Skipped slots or late
responses are valid observations. Malformed results fail decoding.
Check phase outputs, the thermal report and device retirement separately.
The separate `in_range` field compares rates with
[historical predictions](../../docs/designs/concurrent-accel.md#stage-1b-the-loss-follows-the-number-of-cpu-streams).
See the [measurement limits](../../docs/designs/concurrent-accel.md#sustained-progress).

For the [passive cooling trial](../../docs/designs/concurrent-accel.md#passive-cooling-with-live-queues),
add `-DSUNSTONE_ACCEL_OVERLAP_THERMAL=ON` to the small sweep build. Use this
option only on the returning bench image. It lowers the sampled CPU passive
trip to 44 °C for this diagnostic. The test starts below 42 °C with both
queues open. It checks the CPU clock and voltage step, GPU refusal and drain,
continued NPU completions, recovery to top and a short replay. Version 8
reports these events in 1,496 bytes. Check `thermal.ok`, the runner's thermal
history and retirement. Turn the option off to rebuild the ordinary sweep.

Adding `-DSUNSTONE_ACCEL_OVERLAP_LARGE=ON` builds the larger-job sweep:
262,144-element GPU adds in four 1 MiB output slots and a 1024x176 relu (the graphs directory names the `relu-large`
fixture), in nine phases that add device-alone controls and three interleaved streams on one core. Each GPU phase ends
with two serial jobs per slot, one with a one-line sync range and one with the whole slot, which time the output cache
maintenance. Its result is 2,944 bytes (version 3).

`-DSUNSTONE_ACCEL_OVERLAP_WIDTH=ON` builds the GPU-width run: the larger-job build with
the add of [add4/vector_add4.cl](add4/vector_add4.cl), in which each lane adds four consecutive elements, and only the
GPU-alone phase. A job runs 2,048 workgroups. [add4/program.h](add4/program.h) holds the compiled program and
[add4/sources.json](add4/sources.json) its compiler record; `tools/gpu-program-compile.py compile --profile 3
--queue-program --inline-arguments` reproduces it. Like the one-element add, it receives its arguments in unified
registers once per task. The result keeps the 2,944-byte layout with version 4 and the later phases zero.

`-DSUNSTONE_ACCEL_OVERLAP_COUNTERS=ON`, with the OS option `SUNSTONE_ACCEL_NSI_COUNTERS=ON`, builds the NSI counter run. Its graphs directory names four relu graphs of 1,024 rows, in
this order: `relu-large` (176 values per row), `relu-w128`, `relu-w144-s320` and `relu-w256`; pack.py then writes a version-2
vectors file with one input and one reference per graph. `relu-w144-s320` is the compiled `relu-w144` with its output
rows at a 320-byte stride: `tools/npu-row-stride.py graph --source GRAPHS/relu-w144 --out GRAPHS --stride 320` writes it
and adds it to `GRAPHS/artifacts.json`. The application prefills that graph's output with `0xa5`, the padding its
reference holds. The GPU runs the dual-mode add of
[add4inline/vector_add4_inline.cl](add4inline/vector_add4_inline.cl), compiled with `compile.py compile --profile 3
--queue-program --inline-arguments` into [add4inline/program.h](add4inline/program.h), which receives its arguments in
unified registers. The build runs eight phases: idle, the GPU add with its arguments loaded by every lane, the same
add with the arguments loaded once per task, the four relu widths, and the core-2 stream. Each phase starts its
devices, waits 20 ms, then counts NSI ports 6 and 18 over five 100 ms periods and samples both banks 3 ms before and
2 ms after every period end. The result is the larger-job layout with version 6 and eight phases, followed by the counter
record, 9,496 bytes in all (result.h, struct accel_overlap_counter_result). A counter call that fails ends the phases
after the one it happened in, and the record keeps its status. host.py decodes the counts of each period, the jobs per
period and the predictions of [the design](../../docs/designs/concurrent-accel.md#arguments-once-per-task).

A failure ends the application with `ss_fail_value`: the low 12 bits name the check in [main.c](main.c), bits 16 to 19 the
phase (5 after the last phase), and the value the measured operand.
