# Retired: Native offscreen rendering

This page formerly described a standalone native rendering image and its board procedure, which were removed on 2026-12-13 after SunstoneOS adopted Vulkan through Mesa's PowerVR driver. The underlying shared render-context and target sizing helpers (`drivers/gpu/pvr_render_context.c`, `drivers/gpu/pvr_render_target.c`) remain in the repository.

The historical evidence records in [gpu-render.jsonl](evidence/gpu-render.jsonl) cite this path, and the original document can be inspected at `git show 856eb964c~1:docs/gpu-render.md`. For current graphics rendering, see [GPU graphics design](designs/gpu-graphics.md), [Vulkan on the board](designs/gpu-vulkan-on-board.md), and the replay interface in [include/gpu_render.h](../include/gpu_render.h).
