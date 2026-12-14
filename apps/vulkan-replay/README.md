# Replay a recorded Vulkan frame

The application renders one frame that Mesa's PowerVR Vulkan driver recorded on
the host (`tools/gpu-vulkan.py`, docs/designs/gpu-graphics.md, "First
milestone"). It reads the replay package from its input file into memory
the GPU reads, takes 4 MiB that only the GPU writes, opens the GPU with both as
leases and calls `gpu_render_replay` (include/gpu_render.h). The render path
copies the package into the GPU-written memory, maps every recorded buffer at
its recorded GPU address, adds the parameter-manager pages and submits the
geometry, partial-render and fragment commands.

The application builds the render target with the first frame (BUILD),
renders 99 more frames on it (FRAME), each of which only writes and kicks that
frame's commands, and releases the target (RELEASE). The result is an 88-byte
header (the last frame's result, detail, frame number and timelines, the image
size, the firmware's partial-render count, the package size, the number of
frames that returned OK and how many of their images equal the first, the
release's result, time and busy answers, growth requests and pages, and
context-reset notifications with the last one's fields), 100 24-byte frame
records (call time, admission to kick, kick to completion split at the last GPU
interrupt, GPU interrupts and reset notifications during the frame) and the
last frame's 64 x 64 RGBA image. `host.py` checks the image against the exact
model and the llvmpipe reference of `tools/gpu-vulkan.py` and reports the
minimum, median, 90th and 99th percentile and maximum of each frame time over
frames 2 to 100.

Select `SUNSTONE_APPLICATION=vulkan-replay` and
`SUNSTONE_GPU_RENDER=ON`; the target is `sunstone-a733-os-vulkan-replay`. The
application reads the package as `/input/replay.bin` (pass it to the runner as
`--input PATH/replay.bin`); the result is 18,872 bytes. The application declares
the larger result of the FENCE comparison, 18,900 bytes (`ss_result_bytes`).

## Comparing the firmware FENCE word

Give the run a second input, `/input/fence`, containing the eight ASCII bytes
`FENCE212` (`--input fence=PATH`), to run the comparison. Keep the same package
as the 100-frame replay; the result is 18,900 bytes. The application builds the target with one frame
and draws two more frames. Before each of those draws the CPU writes 2 to the
same uncached word. Geometry waits on an ordinary firmware FENCE (opcode 212)
with a required value of 2 for the control and 1 for the test.

If geometry is still pending 50 ms after the test kick, the worker checks which
command the firmware dependency cursor points to. It writes 1 to the word and
rings the firmware scheduler's uncounted GP doorbell so the firmware rechecks
the queues. The queue cursor and wake follow `pvr_rogue_fwif_shared.h:105–130`
and `rgxfwutils.c:3905–3910,3974–3979` at kernel revision `2ac08e8c`.

The version 6 result appends seven 32-bit words. They record the two
kick-to-completion times, the time from test kick to CPU release, the geometry
and fragment timelines before release, the time from release to completion,
and whether the dependency cursor pointed at the test FENCE. Times are in
microseconds. The decoder reports equality, greater-or-equal or an inconclusive
comparison. A completed run renders three frames and records three GPU jobs
in its separate device receipt.
