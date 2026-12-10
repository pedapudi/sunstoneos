# Replay a recorded Vulkan frame

The application renders one frame that Mesa's PowerVR Vulkan driver recorded on
the host (`tools/gpu-vulkan.py`, docs/designs/gpu-graphics.md, "First
milestone"). It copies the replay package from its session input into memory
the GPU reads, takes 4 MiB that only the GPU writes, opens the GPU with both as
leases and calls `gpu_render_replay` (include/gpu_render.h). The render path
copies the package into the GPU-written memory, maps every recorded buffer at
its recorded GPU address, adds the parameter-manager pages and submits the
geometry, partial-render and fragment commands.

The result is a 68-byte header (call result and detail, both timelines, kick to
completion in microseconds split at the last GPU interrupt, the number of GPU
interrupts during the replay, the firmware's partial-render count, the image
size) and the 64 x 64 RGBA image. `host.py` checks the image against the exact
model and the llvmpipe reference of `tools/gpu-vulkan.py`.

Select `SUNSTONE_APPLICATION=vulkan-replay`, `SUNSTONE_A733_OS_GPU=ON` and
`SUNSTONE_GPU_RENDER=ON`; the target is `sunstone-a733-os-vulkan-replay`. The
session's one input is `replay.bin`; the result is 16,448 bytes.
