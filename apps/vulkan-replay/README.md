# Replay a recorded Vulkan frame

The application renders one frame that Mesa's PowerVR Vulkan driver recorded on
the host (`tools/gpu-vulkan.py`, docs/designs/gpu-graphics.md, "First
milestone"). It copies the replay package from its session input into memory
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

Select `SUNSTONE_APPLICATION=vulkan-replay`, `SUNSTONE_A733_OS_GPU=ON` and
`SUNSTONE_GPU_RENDER=ON`; the target is `sunstone-a733-os-vulkan-replay`. The
session's one input is `replay.bin`; the result is 18,872 bytes.
