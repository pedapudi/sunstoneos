# Replay a recorded Vulkan frame

The application renders one frame that Mesa's PowerVR Vulkan driver recorded on
the host (`tools/gpu-vulkan.py`, docs/designs/gpu-graphics.md, "First
milestone"). It copies the replay package from its session input into memory
the GPU reads, takes 4 MiB that only the GPU writes, opens the GPU with both as
leases and calls `gpu_render_replay` (include/gpu_render.h). The render path
copies the package into the GPU-written memory, maps every recorded buffer at
its recorded GPU address, adds the parameter-manager pages and submits the
geometry, partial-render and fragment commands.

The application replays the frame three times. The result is a 56-byte header
(the last call's result and detail, both timelines, the image size, the
firmware's partial-render count, the package size, the number of frames that
returned OK and how many of their images equal the first), three 28-byte frame
records (call time, kick to completion split at the last GPU interrupt, release
time, busy cleanup answers, GPU interrupts during the replay) and the last
frame's 64 x 64 RGBA image. `host.py` checks the image against the exact
model and the llvmpipe reference of `tools/gpu-vulkan.py`.

Select `SUNSTONE_APPLICATION=vulkan-replay`, `SUNSTONE_A733_OS_GPU=ON` and
`SUNSTONE_GPU_RENDER=ON`; the target is `sunstone-a733-os-vulkan-replay`. The
session's one input is `replay.bin`; the result is 16,448 bytes.
