# Operation placement and cost on the A733 NPU

**Status.** Board-measured on ports 3-1 and 3-3 at 852 MHz and 800 mV (submitting Cortex-A55 core at 1,794 MHz).

This guide explains which hardware unit inside the A733 NPU executes each neural-network operator, how much each placement costs in microseconds, and why exceeding on-chip memory causes superlinear slowdowns. Measurements use attention-step subgraphs (4 heads of 44 channels, 128 key rows, 65,536-element score tensors) and generalize to any graph of comparable shape.

## Measurement method

Each graph runs as 100 sequential single jobs through the resident NPU queue (`apps/npu-graphs` built with `NPU_GRAPHS_QUEUE_LAT=100`). Every timing below is the median counter duration decoded by `latency_of` in [apps/npu-graphs/host.py](../../apps/npu-graphs/host.py), including about 5.0 µs of fixed per-job overhead (measured on a single addition). For jobs longer than 200 µs, p99 stays within 15% of the median.

Compiler cycle estimates omit shader operations and diverge from silicon timing (119 µs estimated versus 55 µs measured on matrix multiplication, and 362 µs versus 483 µs on a graph ending in shader `Exp`). Individual operator costs below come from subtracting medians of graph pairs differing by one operator.

## Hardware unit assignment

The loader identifies each compiled operation's hardware unit by its operation kind ([npu-command-formats.md](npu-command-formats.md)).

| Hardware unit (kind) | Operators placed here | Notes |
| --- | --- | --- |
| Neural-network core (2) | `MatMul`, `BatchGemm`, same-shape `Add` and `Mul` | Fastest fixed-point engine (55 µs for $4 \times 128 \times 44$ by $4 \times 44 \times 128$) |
| Stream processor (6) | `Sub`, broadcast `Add` and `Mul`, `ReduceMax`, `Softmax` | `Softmax` lowers to 40 operations (82 µs over its input at 65,536 elements) |
| Transpose unit (8) | `Slice` (`StrideSlice`), `Transpose`, `Concat` | Two slices aligning 65,536 position scores cost 81 µs combined |
| Activation unit (7) | `Relu`, `Sigmoid`, `Softplus`, `Elu` | `Elu` on 65,536 elements runs as one hardware operation |
| Shader core (1) | `Exp`, `Div`, `Gather`, `Tile` | Highest latency per element and excluded from compiler cycle estimates |

One fusion exception exists. When `Exp` consumes stream-processor `Mul`/`Add` output directly on at most 64 columns, it fuses at zero extra cost (291.6 µs with or without `Exp` on 8 or 64 columns, yielding half precision). After a broadcast `Sub` and slice, `Exp` fails to fuse and two 64-column halves cost 457 µs versus 269 µs for a single full-width shader `Sub` and `Exp`.

## Measured operator costs at 65,536 elements

| Operation | Hardware unit | Measured cost (µs) |
| --- | --- | --- |
| `Exp` | Shader | 192 |
| `Gather` aligning position scores | Shader | 260 |
| Two `Slice` ops aligning the same scores | Transpose unit | 81 |
| Broadcast `Sub` | Stream processor | 77 |
| `Tile` (`[4, 128, 1]` to `[4, 128, 128]`) | Shader | 495.8 total in probe graph where `Tile` is the sole shader op |
| Three `Tile` ops in 64-row step (`[4, 64, 1]` to 128 and twice to 44) | Shader | ~170 combined (~57 each, raising step from 229.4 µs to ~304 µs, `1794491788400711310-b14ea0fe`) |
| Native `Softmax` | Stream processor | 82 |
| `ReduceMax` along last axis | Stream processor | 5 |
| `Elu` replacing shader `Exp` | Activation unit | Saved 88 µs on a 391 µs 64-row job (compiler estimate 113 µs) |
| Product $(4, 128, 44) \times (4, 44, 128)$ | Neural-network core | 55 |
| Product $(4, 128, 44) \times (4, 44, 255)$ | Neural-network core | 137 |

Because $\text{Elu}(x) + 1 = e^x$ for all $x \le 0$ (which holds for every softmax numerator after subtracting the row maximum), replacing shader `Exp` with `Elu + 1` dropped the 64-row attention step from 391.2 µs to 303.3 µs and the 128-row step from 906.6 µs to 731.0 µs.

## On-chip VIP SRAM spills cause superlinear slowdowns

The NPU contains 512 KiB of on-chip VIP SRAM. When live intermediate tensors fit inside 512 KiB, operations run at on-chip bandwidth. Once live intermediates exceed 512 KiB, the compiler spills tensors to external DRAM and upstream operator latencies jump by 1.9× to 11×.

| Graph | Heads or query rows | Median time (µs) |
| --- | --- | --- |
| 128-row attention scores | 1, 2, 4, 8 heads | 58.3, 112.7, 291.6, 729.2 |
| Online-softmax step (native `Softmax`) | 128, 64, 32 rows | 871.4, 303.3, 161.8 |
| Online-softmax step (`Elu` form) | 128, 64 rows | 731.0, 303.3 |

Consuming native `Softmax` output with `ReduceMax` adds 420 µs at 128 rows (793.5 µs over 373.3 µs for `Softmax` alone). Splitting into 64-row jobs drops the step to 303.3 µs per job (606.6 µs for two jobs), beating both one 128-row job (871.4 µs) and four 32-row jobs (647.2 µs total), where per-job overhead begins to matter.

## Compiler shape limits and graph-design rules

- **Inner-dimension-1 `MatMul` refused.** Using `MatMul` to broadcast a `[H, N, 1]` tensor fails at export with `Fatal model generation error: 64768`.
- **Avoid `Tile` and shader `Exp`.** `Tile` lowers to an expensive shader op, and standalone `Exp` lowers to the shader for every tested shape (`[4, 128, 128]` through `[4, 64, 1]`).
- **Preferred reformulations.** Use `Elu(x) + 1` for non-positive exponentials, replace shader `Div` over large tensors by appending a column of ones to values (obtaining the row sum from the matrix product) and multiplying by the reciprocal of the small sum, and split query tiles to 64 rows to stay inside VIP SRAM. Because sibling 64-row jobs share key, value and position inputs, eliminating per-job copies requires the proposed rebinding API in [npu-tiled-execution.md](../designs/npu-tiled-execution.md#5-implemented-execution-and-proposed-tensor-rebinding).

## Evidence

Board-queue single-job latency entries (100 ticks per receipt in [npu.jsonl](../evidence/npu.jsonl)) cover scores of 1, 2, 4 and 8 heads (`1793655194828963698-91b8b70e`, `1793655224596920795-6c872c06`, `1793652973276364590-45a688ca`, `1793655876932723276-43ebed66`), matrix product (`1793651961578323231-c47283de`), position product (`1793652601052226254-0335ff5d`), gather vs slice alignment (`1793652681733470371-7f0517a7`, `1793652942776575668-83acfd56`), row maximum (`1793653152953376465-60145f85`), native softmax (`1793653617346409812-fdcdc369`), shader and fused exponentials (`1793653649220474759-9453e28a`, `1793657636102823244-2e4617a4`), softmax with consumer (`1793654641792039586-cfd92d72`), tile and half-width exponential probes (`1793664173227863386-90f70e13`, `1793663674220336593-99dbc180`) and 64/128-row steps (`1793666062767994561-6a9d8cc7`, `1793666001596247189-bae5598b`, `1793666171093864199-12181392`, `1793666202399765909-18a4fce7`, `1793665620604466101-a312e346`, `1793665824405367432-7def0e13`).
