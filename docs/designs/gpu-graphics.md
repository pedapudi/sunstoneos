# Design: GPU graphics

Status: **accepted**; the first milestone is implemented, and the board renders the recorded Vulkan triangle with every pixel inside the exact model. No display output is qualified. The native renderer that the service once carried is removed (the last section).

Readers are assumed to know Vulkan, the PowerVR Rogue job model (geometry and fragment phases, the parameter buffer and its free list) and the SunstoneOS GPU driver described in [gpu.md](../gpu.md). Mesa paths below are relative to `src/imagination/` at the pinned Mesa revision `86c7176d` (cached under `~/.cache/sunstoneos/build/gpu-conformance/mesa-src/`).

## Vulkan through Mesa's PowerVR driver is the recommended API

- **The driver supports this GPU.** Mesa lists BVNC 36.56.104.183 as a BXM-4-64 (`common/device_info/bxm-4-64.h`; `common/pvr_device_info.c:62, 96`), at the pinned revision and on Mesa main of 2026-12-10 (`06afc9ca`). Its feature, enhancement and quirk tables are identical to those of 36.52.104.182, which Mesa reports as Vulkan-conformant. Mesa does not mark 36.56.104.183 as conformant (`vulkan/pvr_physical_device.c:1134-1146`), so the driver refuses the device unless the environment variable `PVR_I_WANT_A_BROKEN_VULKAN_DRIVER` is set (`:1232-1244`). The device reports Vulkan 1.2 (`:595`).
- **The driver targets our firmware interface.** Mesa's `powervr` winsys (the layer between the Vulkan driver and the kernel) drives the upstream Linux driver, drm/imagination, and its firmware. `drivers/gpu/` adapts the same host interface and runs the same firmware image. Mesa's geometry, fragment, compute and transfer command streams, HWRT datasets (the firmware's render-target records) and free lists are therefore formats that our firmware accepts.
- **A general-purpose OS needs a standard API.** The native renderer encodes fixed state for five scenes: 8 pipelines, 2 texture formats and 16 batches. Each new feature repeats work that Mesa already does, such as state encoding, PDS programs, hardware render passes, clears and resolves.
- **Shaders come from the same compiler.** The native renderer already compiles its programs on the host with Mesa's PCO compiler.

Two smaller paths remain:

- **The native renderer** (profiles 2 to 5) needed the least new code; `drivers/gpu/pvr_render_*.c` was 1,746 lines. It covered only the declared scenes. It has since been removed (the last section).
- **OpenGL ES** is the API most UI toolkits use. In Mesa it runs as the Zink Gallium driver on top of Vulkan, so it follows the Vulkan port.

Mesa's PowerVR maintainers decline LLM-generated contributions (`README.md`). The SunstoneOS winsys and any changes to the Mesa driver therefore stay in this repository.

## Pieces present and missing

| Piece | State | Work for the Vulkan path | Size estimate and its basis |
| --- | --- | --- | --- |
| Firmware boot, lifecycle and recovery | qualified on the board | none | none |
| Compute kick and completion interrupt | qualified on the board | none | none |
| Render jobs and firmware objects | The board renders the recorded triangle on a dynamically allocated context, waits for an exact FENCE value and signals a binary fence with UPDATE. Host checks cover concurrent contexts, free-list growth, C translation for all three engines and asynchronous sync joins. | Bind Mesa's job, context and sync operations to the service and create the transfer queue. | See [the operation map](gpu-vulkan-on-board.md#mesa-splits-the-driver-at-struct-pvr_winsys_ops). |
| GPU page tables per context | Compute uses a GPU address space on the board. The service's range map and unmap have host checks in `checks/gpu-vm-space.py`. | Connect the winsys's VMA operations to the service. | Covered by the winsys below. |
| SunstoneOS winsys for Mesa | missing | implement the 27 operations of `struct pvr_winsys_ops` (`vulkan/winsys/pvr_winsys.h`) over the GPU service | about 2,500 lines; Mesa's Linux winsys is 2,476 lines (`vulkan/winsys/powervr/*.c`) |
| Mesa's runtime on FreeRTOS and newlib | missing | C11 synchronization on FreeRTOS tasks, per-task TLS, clocks and logging for the static Meson cross-build | 1,000 to 2,000 lines of shim. The build is the largest uncertainty, because Mesa assumes Linux and a POSIX C library |
| Shader compiler | the pinned Mesa PCO compiler builds and runs on the host | link NIR, the SPIR-V front end and PCO into the application and time pipeline compilation on an A76. The host pipeline cache is an optional later stage | no new code. Unoptimized x86 object text in the host build: NIR 9.0 MB, Mesa util 3.9 MB, PCO 0.4 MB, SPIR-V 0.4 MB |
| Presentation and display handoff | display-engine register queue, TV0 and HDMI are host-tested (`drivers/display/a733_display_engine.c`, `platform/a733/hdmi_native.c`). Scanout slots and PRESENT and RELEASE tickets are designed below. Neither board has produced display output, and no attached monitor is recorded | a presentation call that binds a `VkImage` to a scanout slot and hands the slot to the display owner. Mesa's own window-system code targets X11, Wayland and Linux KMS, so none of it applies | about 800 lines, plus the display bring-up in [display-g2d.md](../status/display-g2d.md) open work 1 |
| Memory model | The ledger supports uncached buffers and tracks their GPU mappings through translation invalidation. | Mesa exposes one memory type: device-local, host-visible and host-coherent (`vulkan/pvr_physical_device.c:1252-1256`). No measurement shows CPU-GPU coherence, so the CPU maps that type Normal non-cacheable, a cache policy the ledger supports per buffer. CPU readback, as in camera processing, needs a second memory type that is cached and non-coherent, with flush and invalidate calls | about 50 lines in Mesa, plus ledger calls in the winsys |

On this path Mesa writes command streams and shaders at EL0. The GPU page tables of each context contain them, as the NPU's page tables contain its compiled graphs, and firmware objects stay outside the application's GPU address space, as in drm/imagination. Those page tables replace the program-trust checks in the appendix of this file. Mesa reports the colour-attachment feature for render-target formats with either tiling (`vulkan/pvr_formats.c:304-311`) and refuses only 3D linear attachments (`:672`), so it admits a linear 2D `B8G8R8A8_UNORM` colour attachment. A scanout slot can therefore be a Vulkan colour attachment that the display engine reads unchanged.

## First milestone: one Vulkan triangle rendered on the board

This milestone shows that Mesa's command streams run on our driver and firmware before any Mesa code is ported to the board. The board checks the rendered pixels; HDMI output waits for the second milestone.

### The host stage records the frame and renders the reference

Status: **implemented**. `tools/gpu-vulkan.py all` builds the pinned Mesa from its archive (the PowerVR Vulkan driver, Mesa's DRM shim and llvmpipe; 69 s at eight jobs, with a largest process of 2.7 GB), records the frame, writes the replay package and checks the llvmpipe reference. The programs it builds are in `tools/gpu-vulkan/`:

- **The scene** (`scene.h`) is one triangle with a red, a green and a blue vertex on a 64 by 64 `R8G8B8A8_UNORM` image cleared to RGBA bytes 32, 128, 192, 255. The vertices lie on a 1/16-pixel grid, which every Vulkan rasterizer represents exactly.
- **The Vulkan program** (`triangle.c`) loads Mesa's driver without the Vulkan loader, draws the scene in one render pass with a linear colour attachment and waits for the fence. Before the submission it writes `0x5a000000 | i` into word *i* of the image. The marks identify the image's buffer in the recording, and a mark that survives a replay shows a word the render pass never wrote.
- **The recorder** (`record.c`) is preloaded before the shim. It logs every drm/imagination call with its arguments, the static render-context state, and each job's command stream and sync operations. Before the submission it saves the contents of every buffer through the shim's own mapping. The shim returns handle 0 for every context, free list and HWRT dataset, so the recorder assigns distinct handles, as the kernel does; Mesa passes them back, and the recording names the context and dataset of each job.
- **The reference** (`reference.c`) draws the same scene with llvmpipe through OpenGL 4.5 on surfaceless EGL, with `glClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE)` for Vulkan's clip conventions.

The recording holds 41 mapped buffers (1.16 MiB, at the shim's heap addresses `0x80_0000_0000`, `0xda_0000_0000`, `0xdb_f000_0000` and `0xe0_0000_0000`), one render context, two free lists (global: 512 initial pages, at most 65,536, growing by 256; local: 32 pages), one 64 by 64 HWRT dataset, and one submission of three jobs: geometry (first and last kick), the partial-render fragment job, and the fragment job. The shim runs with address randomization off, because Mesa leaves host addresses in unused bytes of its PDS buffers; with it off, two recordings produce the same package byte for byte.

The version 2 package carries the original Mesa job flags and register streams, followed by the buffer table and page-aligned buffer contents. The board decodes the 40-byte geometry stream and the two 384-byte fragment streams in C. It supplies the selected HWRT data address and geometry timeline when it kicks a frame. The service also accepts version 1 packages with decoded commands. The host check compares all three translated commands byte for byte against the earlier package of the same recording. [Job stream layout](gpu-vulkan-streams.md)

`compare` checks an image against an exact model of the scene. For each pixel centre it computes the three edge functions as rational numbers. A pixel with all three positive must be within one step per channel of the interpolated colour, which allows one rounding of the FP32 interpolation; a pixel with any negative must equal the clear colour; a pixel centre on an edge may be either. The llvmpipe reference meets the model at all 4,096 pixels: 1,312 interior pixels, no pixel centre on an edge, and the clear colour everywhere else.

### The board stage needs a render path in the OS image

Status: **implemented**; two board runs rendered the triangle. The native renderer's objects could not replay the frame as they stood:

- The board runner admits only images that carry the application result record (`tools/board_images.py:374`). The applications that drive the native render path (`apps/gpu-render`) do not, so no runner path reaches them.
- OPEN installs the firmware boot regions and the compute queue's fixed mappings. The service adds each render target's mappings when the application creates the target.
- The native HWRT builder places every region on its own page (`pvr_render_target_build`). Mesa places the second render target's region headers 128 bytes after the first, in one page.

The OS GPU service therefore has a render path beside the compute queue (`platform/a733/gpu_render.c`, built with `SUNSTONE_GPU_RENDER=ON`). It runs on the device that the compute queue's context opens and follows drm/imagination's object model, so the SunstoneOS winsys of the third milestone can use the same path:

1. **Firmware objects.** The service allocates uncached memory from the ledger for each render context, HWRT dataset and pair of free lists. The context contains geometry and fragment state, two 2 KiB client rings and controls, timelines and the memory-context record. The dataset contains a shared 88-byte HWRT record and two 384-byte data records. The service publishes new MIPS page-table entries and waits for a full MMU flush before use.
2. **Render target** (`gpu_render_replay`, `include/gpu_render.h`). A BUILD request names two leases of its context: the package, which it wrote, and memory that only the GPU writes and the application reads. The worker copies the package into that memory in 64 KiB steps and parses the copy, so the application cannot change what was checked (`drivers/gpu/pvr_replay.c`). It maps each recorded buffer at its recorded address in a second GPU address space, the compute VM being unusable because the recorded shader heap overlaps the queue's context-switch program. Every buffer bypasses the GPU's system-level cache, as every native mapping the CPU writes or reads does, because no source establishes that the firmware cleans that cache after a fragment job. The target that BUILD creates (the copy, the address space, the firmware objects and the free lists) stays until a RELEASE request or the next BUILD, as drm/imagination keeps a render context and a framebuffer's HWRT dataset and free lists across frames (`pvr_context.c`, `pvr_hwrt.c`, `pvr_free_list.c`).
3. **Free lists.** The triangle starts with 512 global parameter-manager pages, including 64 ready pages, and 32 local pages. A `FREELIST_GROW` request names its owning list by firmware ID. The worker answers between frames or during another target's frame. It uses free space in the target's work range first, then requests pages from the ledger, up to the list's declared maximum. The worker publishes the page numbers before sending `FREELIST_GROW_UPDATE`. A failed allocation yields a zero-page growth reply.
4. **HWRT and context.** `pvr_replay_hwrt` builds the HWRT records from the recorded arguments. On the triangle's size its common record equals `pvr_render_target_build`'s in every field both set (`checks/gpu-render-replay.py`). `pvr_render_context_build` takes the recorded callstack address and static state.
5. **Submission.** BUILD cleans the copy to memory and flushes the GPU MMU caches, as drm/imagination does before a job whose mappings changed, then renders the first frame. Each FRAME request then writes only that frame's commands, with the frame number k on the timelines (geometry k, partial render 2k - 1, fragment 2k), and kicks them. Frame k uses HWRT data (k - 1) mod 2, as Mesa moves to the dataset's other data after each fragment job (`rt_data_idx`) and the native renderer does: a frame rendered on the data that the previous frame had just used ended in a firmware hardware recovery. The rings carry the native pair's command sequence (`drivers/gpu/pvr_render_service.c`): geometry, then the partial-render fragment fenced on geometry, then the fragment command. As in drm/imagination (`pvr_cccb_send_kccb_kick`, `pvr_cccb_send_kccb_combined_kick`), the kicks carry no return slot and the worker does not wait for their acceptance: one worker step writes both rings and sends the combined geometry and partial-render kick and the fragment kick. The worker then sleeps until a firmware interrupt or the replay's deadline; it waits only after a step reports that an interrupting command is outstanding (the submitted MMU flush, which carries the interrupt flag, or the kicked render). While a replay runs, the GPU interrupt takes the worker's event path instead of the compute fast path and stamps its arrival, and the worker reads both timelines. A step that finds the interrupt raised again while it drained the firmware's events steps again at once, as drm/imagination's interrupt thread loops while `pvr_fw_irq_pending()`.
6. **Release.** A RELEASE request, or the next BUILD, releases the target's firmware objects as drm/imagination destroys them: a CLEANUP command for the fragment and geometry contexts (`pvr_queue_cleanup_fw_context`), the HWRT data last to first (`pvr_hwrt_dataset_release`) and the local and global free lists (`pvr_free_list_release`), each waited on through its return and interrupt. A busy answer means the firmware still holds a command on the object; the worker asks again, as `pvr_free_list_release` does, within the request's deadline. It then clears the target's firmware PTEs, cleans the modified table lines and waits for a full MMU flush. Only then does it return the pages, growth blocks and metadata to the ledger.
7. **Application.** `apps/vulkan-replay` copies the package from its session input into GPU-readable memory, builds the target with frame 1, renders frames 2 to 100 with FRAME requests and releases the target. It returns per-frame timings, the number of frames whose image equals the first frame's, the release time, growth and reset counts, and the last frame's 16,384 image bytes with both timelines and the firmware's partial-render count. The image stays in memory between frames, so an equal image alone does not show that a frame rendered; the per-frame GPU time from kick to interrupt and the GPU return receipt, which counts each completed frame, do. The decoder runs the exact pixel model of `tools/gpu-vulkan.py` on the last image.

A frame on a built target costs its command writes, two kicks, the GPU's work and one worker wake: 0.59 ms from call to return at the median. Building the target costs about 8 ms, most of it the copy and cleaning of the 1.2 MB package, and releasing it about 0.5 ms. The free lists grow on request; the triangle never needs it, so growth is checked on the host only (`checks/gpu-render-replay.py`).

The board run predicted all 4,096 pixels inside the model, no surviving marks, both timelines at their submitted values and no partial render. Run `1796901910365771027-e2ca1bad` (image at `5ab1d2a86`) returned normally with exactly that: geometry timeline 1, fragment timeline 2, zero partial renders, no pixel outside the model, no surviving mark, and the image byte-identical to the llvmpipe reference. That run waited 1 ms between polls for the firmware's acceptance of the flush and of each kick, and took 15.4 ms from the call to its return and 7.1 ms from the first kick to the worker reading both timelines. The run before it, `1796901776968837771-a4fe9397`, returned the same payload; the runner classified it failed because the GPU receipt then counted compute jobs only. It is the first render job on this GPU through our firmware interface.

With the event-driven kicks the board run predicted a read within 60 µs of the last interrupt, at least three interrupts (flush, geometry, fragment) and the same image. Run `1796904998815328189-58e3f4d5` (image at `5bdface98`) returned the identical image with 3 interrupts: 380 µs from the first kick to the last interrupt, which is the job's own time, and 68 µs from that interrupt to the worker's read, 449 µs in all against 7.1 ms; the call took 8.8 ms, most of it the copy and cleaning of the 1.2 MB package. Two runs before it found the defects that the description above already excludes. In `1796904384828555301-ba51c405` the worker slept after the step that only published the MMU flush, so no interrupt came and the replay hung at its 200 ms deadline. In `1796904677113401010-2f802f63` the worker slept with the interrupt masked when the firmware raised it again during a step, so it read the timelines on the 1 ms masked retry, 1,137 µs after the last interrupt it took.

Repeated replays were predicted to return three identical frames, each with the first frame's timings, and 0.3 to 0.9 ms of release with no busy answer. Run `1796907267928993395-90f7262c` (image at `aae0cbd76`) returned three frames, all three images identical and the last one identical to llvmpipe, and a GPU receipt of 3 jobs. Each frame took 9.8 ms from call to return and 440 to 454 µs from kick to completion read. The release took 1.17 to 1.20 ms per frame, about 200 µs for each of the six cleanup commands, above the prediction; no cleanup answered busy.

A persistent target was predicted to render 100 identical frames with 0.40 to 0.48 ms from kick to completion read and 0.48 to 0.56 ms per call. Run `1796911060711483413-4dde1253` (image at `19dce2e1e`) returned 100 frames, all images identical and the last identical to llvmpipe, a GPU receipt of 100 jobs, no reset notification, no growth request and no partial render. Frame 1, which builds the target, took 8.7 ms. Over frames 2 to 100, the time from kick to completion read was 344 µs at the minimum, 400 µs at the median, 429 µs at the 90th percentile and 495 µs at the maximum; the GPU's part, from kick to the last interrupt, stayed between 322 and 340 µs. The call took 405, 592, 623 and 692 µs at the same points, above the predicted median, and submission from admission to kick took 80 µs at the median against 10 to 40 µs predicted. The release took 0.46 ms with no busy answer. Earlier images of the same change used one HWRT data for every frame. In those runs the firmware sent a context-reset notification for the render context during frame 2 (reason none, no page fault), then asked to reconstruct both free lists, which is its request after a hardware recovery (runs `1796910527560105890-42d5185a` and `1796910865180674899-07b5485b`).

The second milestone shows the same frame on HDMI. It is the first board run of the display engine, TV0 and HDMI. Display-engine status and the source-address readback confirm the scanout; visible pixels need a monitor and an observer, or a capture device. The [Mesa port](gpu-vulkan-on-board.md) can proceed independently of display qualification. Its first application links the compiler and renders a rotating cube off screen.

## Decision

The owner adopted Vulkan through Mesa's PowerVR driver as the API for graphics and for FP16 and FP32 compute such as camera image processing. The native renderer is not extended beyond the objects that the first milestone reuses. No monitor is attached to either board.

## The native renderer is removed

The service once carried a renderer of its own: the DRAW and TEXTURE operations, the
service-owned free lists and render targets, the host-signed program sets of profiles 2 to
5 and the fixed 64 x 64 clear. The owner decided to take graphics through Mesa instead
(Decision, above), and no image used the renderer after the first milestone, so the renderer,
its graphics-memory owner, its free-list manager and the checks of their frame paths were
deleted (`pvr_render_service.c`, `pvr_render_texture.c`, `pvr_render_draw.c`,
`pvr_render_programs.c`, `pvr_render_job.c`, `pvr_free_list.c`, `gpu_graphics_memory.c`).
What stays is what the replay path (`platform/a733/gpu_render.c`, `gpu_vulkan*.c`) builds on:
`pvr_render_context.c` (the render context records), `pvr_render_target.c` (the sizing of a render
target's buffers), `pvr_replay.c`, `pvr_job_*.c` and `pvr_cccb.c`. The design of the removed
renderer, its figures and its board plan are in [the render record](../history/gpu-render-20261213.md)
and [the display record](../history/gpu-display-20261213.md).

## Open work

Owners other than this design:

1. **Display** (`a733_display_engine.c`): a replay that ends at RCQ finish and
   readback, with a separate frame-end step; ring and tables built after GPU
   OPEN; binding of the TCON TV vertical-blank interrupt, which removes the
   remaining tick poll.
2. **IOMMU:** qualification of SPI 170 and 171, which removes the per-present
   scan. Table building needs no change.
3. **Primary agent:** route SPI 95 to core 6 and admit cores 6 and 7 for the
   graphics images, and qualify the cross-cluster task-notification wake between
   the A76 and A55 cores, whose latency counts in the interrupt-to-RCQ budget.
