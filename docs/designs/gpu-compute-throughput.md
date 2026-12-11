# PowerVR compute throughput

## Comparing compiler output on the board

The `gpu-throughput` test application loads four immutable programs into raw GPU contexts. It compiles each of two kernel sources twice with Mesa `86c7176d`: once with the pinned compiler and once with the SunstoneOS PCO overlay. It uses the same linked image, data, grid, submission path and GPU operating point for both versions. It warms each program twice, measures sixteen jobs from kick to interrupt completion, and compares every output word with CPU arithmetic. The returning receipt includes all 72 jobs.

The FP32 kernel runs two independent fused multiply-add chains per lane. Each of 2,048 workgroups has 32 lanes, and each lane executes 512 multiply-adds. The initial values and every intermediate result are exactly representable in FP32. The BXM-4-64 has sixteen pipelines with two FP32 multiply-add phases. At 1008 MHz its peak is 32.256 billion multiply-accumulates per second. Mesa's `src/imagination/pco/pco_map.py:896–925` describes the source and output paths for both phases. The overlay uses those paths when two adjacent instructions have compatible group execution and disjoint register dependencies. The hardware still issues control flow and memory instructions in other groups.

The exact integer kernel is the linear-layer shader from mimus revision `f0f39344788c656ed0e5c20818e00b1bd054db84`, `sunstoneos/shaders/pvr_mimus_linear.cl`. Its 128 rows and 128 channels form complete tiles. Each output is a signed 64-bit sum of 1,024 int16-by-int8 products. The inputs include results beyond signed 32-bit range, and the test also checks each lane's completion tag. Mesa's `src/imagination/pco/pco_map.py:1272–1311,2339–2358` maps `IMADD32` to phase 0. The overlay removes the width-zero select when a bitfield extract has a statically nonzero width, using Mesa's existing bitwise phases. The FP32 peak supplies the common denominator for both kernels.

The raw queue writes one CDM command and one timeline UPDATE per job. The same firmware interface supports a single KICK for several pairs. See [GPU fast path](gpu-fast-path.md#firmware-contract) for the queue publication and interrupt contract.
