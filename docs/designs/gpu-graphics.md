# Design: GPU graphics

Status: **accepted**; the first milestone is implemented, and the board renders the recorded Vulkan triangle with every pixel inside the exact model. No display output is qualified. The native renderer design at the end of this file, profile 5, stays as written and is not extended.

Readers are assumed to know Vulkan, the PowerVR Rogue job model (geometry and fragment phases, the parameter buffer and its free list) and the SunstoneOS GPU driver described in [gpu.md](../gpu.md). Mesa paths below are relative to `src/imagination/` at the pinned Mesa revision `86c7176d` (cached under `~/.cache/sunstoneos/build/gpu-conformance/mesa-src/`).

## Vulkan through Mesa's PowerVR driver is the recommended API

- **The driver supports this GPU.** Mesa lists BVNC 36.56.104.183 as a BXM-4-64 (`common/device_info/bxm-4-64.h`; `common/pvr_device_info.c:62, 96`), at the pinned revision and on Mesa main of 2026-12-10 (`06afc9ca`). Its feature, enhancement and quirk tables are identical to those of 36.52.104.182, which Mesa reports as Vulkan-conformant. Mesa does not mark 36.56.104.183 as conformant (`vulkan/pvr_physical_device.c:1134-1146`), so the driver refuses the device unless the environment variable `PVR_I_WANT_A_BROKEN_VULKAN_DRIVER` is set (`:1232-1244`). The device reports Vulkan 1.2 (`:595`).
- **The driver targets our firmware interface.** Mesa's `powervr` winsys (the layer between the Vulkan driver and the kernel) drives the upstream Linux driver, drm/imagination, and its firmware. `drivers/gpu/` adapts the same host interface and runs the same firmware image. Mesa's geometry, fragment, compute and transfer command streams, HWRT datasets (the firmware's render-target records) and free lists are therefore formats that our firmware accepts.
- **A general-purpose OS needs a standard API.** The native renderer encodes fixed state for five scenes: 8 pipelines, 2 texture formats and 16 batches. Each new feature repeats work that Mesa already does, such as state encoding, PDS programs, hardware render passes, clears and resolves.
- **Shaders come from the same compiler.** The native renderer already compiles its programs on the host with Mesa's PCO compiler.

Two smaller paths remain:

- **The native renderer** (profiles 2 to 5, below) needs the least new code; `drivers/gpu/pvr_render_*.c` is 1,746 lines. It covers only the declared scenes.
- **OpenGL ES** is the API most UI toolkits use. In Mesa it runs as the Zink Gallium driver on top of Vulkan, so it follows the Vulkan port.

Mesa's PowerVR maintainers decline LLM-generated contributions (`README.md`). The SunstoneOS winsys and any changes to the Mesa driver therefore stay in this repository.

## Pieces present and missing

| Piece | State | Work for the Vulkan path | Size estimate and its basis |
| --- | --- | --- | --- |
| Firmware boot, lifecycle and recovery | qualified on the board | none | none |
| Compute kick and completion interrupt | qualified on the board | none | none |
| Render kick (geometry then fragment), render context, HWRT dataset, free list | the OS image's render path (`platform/a733/gpu_render.c`, `SUNSTONE_GPU_RENDER`) replays one recorded frame on the board; the native renderer's objects (`drivers/gpu/pvr_render_*.c`, `pvr_free_list.c`) stay host-tested | accept command streams and parameters built by the caller, as drm/imagination does; add the transfer queue and null jobs | 1,500 to 2,500 lines. The reference job, context, queue, HWRT, free-list and sync files of drm/imagination total 4,332 lines, and parts are already ported |
| GPU page tables per context | `drivers/gpu/pvr_gpu_vm.c`, run on the board for compute | map ledger buffers when the winsys asks | part of the unified-memory migration ([unified-memory.md](unified-memory.md)), not built |
| SunstoneOS winsys for Mesa | missing | implement the 27 operations of `struct pvr_winsys_ops` (`vulkan/winsys/pvr_winsys.h`) over the GPU service | about 2,500 lines; Mesa's Linux winsys is 2,476 lines (`vulkan/winsys/powervr/*.c`) |
| Mesa's runtime on FreeRTOS and newlib | missing | C11 threads and condition variables on FreeRTOS tasks, futexes, clocks, environment and file stubs; a cross build of Mesa's meson project with the bare-metal toolchain | 1,000 to 2,000 lines of shim. The build is the largest uncertainty, because Mesa assumes Linux and a POSIX C library |
| Shader compiler | the pinned Mesa PCO compiler builds and runs on the host | first, pipelines compiled on the host and loaded through a pipeline cache; later, NIR, the SPIR-V front end and PCO linked into the application | no new code. Unoptimized x86 object text in the host build: NIR 9.0 MB, Mesa util 3.9 MB, PCO 0.4 MB, SPIR-V 0.4 MB |
| Presentation and display handoff | display-engine register queue, TV0 and HDMI are host-tested (`drivers/display/a733_display_engine.c`, `platform/a733/hdmi_native.c`). Scanout slots and PRESENT and RELEASE tickets are designed below. Neither board has produced display output, and no attached monitor is recorded | a presentation call that binds a `VkImage` to a scanout slot and hands the slot to the display owner. Mesa's own window-system code targets X11, Wayland and Linux KMS, so none of it applies | about 800 lines, plus the display bring-up in [display-g2d.md](../status/display-g2d.md) open work 1 |
| Memory model | ledger core implemented; GPU mappings not built | Mesa exposes one memory type: device-local, host-visible and host-coherent (`vulkan/pvr_physical_device.c:1252-1256`). No measurement shows CPU-GPU coherence, so the CPU maps that type Normal non-cacheable, a cache policy the ledger supports per buffer. CPU readback, as in camera processing, needs a second memory type that is cached and non-coherent, with flush and invalidate calls | about 50 lines in Mesa, plus ledger calls in the winsys |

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

`package` converts each job's command stream into the firmware command that the kernel's stream parser (`pvr_stream.c`, `pvr_stream_defs.c`) builds. The field lists are the ones this core's features select, and each stream must fill them with no bytes left over: 40 bytes for geometry and 384 for each fragment job, with no extension header, because this core has neither quirk 47217 nor 49927. Job flags convert as `pvr_job.c` converts them. The decoded fields agree with the native renderer's fixed commands where both set them: `ppp_ctrl` `0x202`, `te_psg` `0x20000`, background depth 1.0, and the border-colour table address shifted right by two. The package (`replay.bin`, 1.2 MB) holds a header with the context, free-list, HWRT and command records, a table of buffers with their GPU addresses, and each buffer's contents on its own 4 KiB page. The board fills in what the kernel fills in: the HWRT data address and the partial-render fence.

`compare` checks an image against an exact model of the scene. For each pixel centre it computes the three edge functions as rational numbers. A pixel with all three positive must be within one step per channel of the interpolated colour, which allows one rounding of the FP32 interpolation; a pixel with any negative must equal the clear colour; a pixel centre on an edge may be either. The llvmpipe reference meets the model at all 4,096 pixels: 1,312 interior pixels, no pixel centre on an edge, and the clear colour everywhere else.

### The board stage needs a render path in the OS image

Status: **implemented**; two board runs rendered the triangle. The native renderer's objects could not replay the frame as they stood:

- The board runner admits only images that carry the application result record (`tools/board_images.py:374`). The applications that drive the native render path (`apps/gpu-render`) do not, so no runner path reaches them.
- The OS image's GPU service accepted the compute queue only without graphics and free lists (`drivers/gpu/pvr_gpu_service.c`, `validate`), and maps firmware objects into the firmware's address space once, at OPEN (`prepare`).
- The native HWRT builder places every region on its own page (`pvr_render_target_build`). Mesa places the second render target's region headers 128 bytes after the first, in one page.

The OS GPU service therefore has a render path beside the compute queue (`platform/a733/gpu_render.c`, built with `SUNSTONE_GPU_RENDER=ON`). It runs on the device that the compute queue's context opens and follows drm/imagination's object model, so the SunstoneOS winsys of the third milestone can use the same path:

1. **Firmware objects.** Two non-cacheable pages at firmware address `0xc0c00000`, mapped at OPEN with the compute queue's objects, hold the render context (680 bytes) with its geometry and fragment state (160 and 32 bytes), two 2 KiB client rings with their 32-byte controls, the HWRT common record (88 bytes) and two data records (384 bytes each), two free-list records, the two completion timelines and the 32-byte memory-context record of a second GPU address space.
2. **Render target** (`gpu_render_replay`, `include/gpu_render.h`). A BUILD request names two leases of its context: the package, which it wrote, and memory that only the GPU writes and the application reads. The worker copies the package into that memory in 64 KiB steps and parses the copy, so the application cannot change what was checked (`drivers/gpu/pvr_replay.c`). It maps each recorded buffer at its recorded address in a second GPU address space, the compute VM being unusable because the recorded shader heap overlaps the queue's context-switch program. Every buffer bypasses the GPU's system-level cache, as every native mapping the CPU writes or reads does, because no source establishes that the firmware cleans that cache after a fragment job. The target that BUILD creates (the copy, the address space, the firmware objects and the free lists) stays until a RELEASE request or the next BUILD, as drm/imagination keeps a render context and a framebuffer's HWRT dataset and free lists across frames (`pvr_context.c`, `pvr_hwrt.c`, `pvr_free_list.c`).
3. **Free lists.** The 544 parameter-manager pages follow the package copy in the same memory. The worker writes their page numbers into the end of each recorded free-list buffer and holds back the ready pages, as `pvr_free_list.c` does: 448 current and 64 ready pages of the global list's 512, all 32 of the local list. The firmware asks for growth with FREELIST_GROW. As `pvr_free_list_process_grow_req` does, the worker then takes the list's grow pages from the rest of the memory lease while they fit under its maximum, writes their numbers below the pages in use, holds the ready share back again and answers with FREELIST_GROW_UPDATE (`pvr_replay_grow`); with too little memory left it answers with no pages. The render path takes growth requests and the firmware's context-reset notifications for its target whenever the target exists, before the compute queue sees them; drm/imagination ignores the reset notification, and the render path only counts it.
4. **HWRT and context.** `pvr_replay_hwrt` builds the HWRT records from the recorded arguments. On the triangle's size its common record equals `pvr_render_target_build`'s in every field both set (`checks/gpu-render-replay.py`). `pvr_render_context_build` takes the recorded callstack address and static state.
5. **Submission.** BUILD cleans the copy to memory and flushes the GPU MMU caches, as drm/imagination does before a job whose mappings changed, then renders the first frame. Each FRAME request then writes only that frame's commands, with the frame number k on the timelines (geometry k, partial render 2k - 1, fragment 2k), and kicks them. Frame k uses HWRT data (k - 1) mod 2, as Mesa moves to the dataset's other data after each fragment job (`rt_data_idx`) and the native renderer does: a frame rendered on the data that the previous frame had just used ended in a firmware hardware recovery. The rings carry the native pair's command sequence (`drivers/gpu/pvr_render_service.c`): geometry, then the partial-render fragment fenced on geometry, then the fragment command. As in drm/imagination (`pvr_cccb_send_kccb_kick`, `pvr_cccb_send_kccb_combined_kick`), the kicks carry no return slot and the worker does not wait for their acceptance: one worker step writes both rings and sends the combined geometry and partial-render kick and the fragment kick. The worker then sleeps until a firmware interrupt or the replay's deadline; it waits only after a step reports that an interrupting command is outstanding (the submitted MMU flush, which carries the interrupt flag, or the kicked render). While a replay runs, the GPU interrupt takes the worker's event path instead of the compute fast path and stamps its arrival, and the worker reads both timelines. A step that finds the interrupt raised again while it drained the firmware's events steps again at once, as drm/imagination's interrupt thread loops while `pvr_fw_irq_pending()`.
6. **Release.** A RELEASE request, or the next BUILD, releases the target's firmware objects as drm/imagination destroys them: a CLEANUP command for the fragment and geometry contexts (`pvr_queue_cleanup_fw_context`), the HWRT data last to first (`pvr_hwrt_dataset_release`) and the local and global free lists (`pvr_free_list_release`), each waited on through its return and interrupt. A busy answer means the firmware still holds a command on the object; the worker asks again, as `pvr_free_list_release` does, within the request's deadline. It then clears the memory-context record of the second address space and returns the page tables and the mapping list to their pool; the next BUILD's MMU flush drops what the GPU's MMU still caches.
7. **Application.** `apps/vulkan-replay` copies the package from its session input into GPU-readable memory, builds the target with frame 1, renders frames 2 to 100 with FRAME requests and releases the target. It returns per-frame timings, the number of frames whose image equals the first frame's, the release time, growth and reset counts, and the last frame's 16,384 image bytes with both timelines and the firmware's partial-render count. The image stays in memory between frames, so an equal image alone does not show that a frame rendered; the per-frame GPU time from kick to interrupt and the GPU return receipt, which counts each completed frame, do. The decoder runs the exact pixel model of `tools/gpu-vulkan.py` on the last image.

A frame on a built target costs its command writes, two kicks, the GPU's work and one worker wake: 0.59 ms from call to return at the median. Building the target costs about 8 ms, most of it the copy and cleaning of the 1.2 MB package, and releasing it about 0.5 ms. The free lists grow on request; the triangle never needs it, so growth is checked on the host only (`checks/gpu-render-replay.py`).

The board run predicted all 4,096 pixels inside the model, no surviving marks, both timelines at their submitted values and no partial render. Run `1796901910365771027-e2ca1bad` (image at `5ab1d2a86`) returned normally with exactly that: geometry timeline 1, fragment timeline 2, zero partial renders, no pixel outside the model, no surviving mark, and the image byte-identical to the llvmpipe reference. That run waited 1 ms between polls for the firmware's acceptance of the flush and of each kick, and took 15.4 ms from the call to its return and 7.1 ms from the first kick to the worker reading both timelines. The run before it, `1796901776968837771-a4fe9397`, returned the same payload; the runner classified it failed because the GPU receipt then counted compute jobs only. It is the first render job on this GPU through our firmware interface.

With the event-driven kicks the board run predicted a read within 60 µs of the last interrupt, at least three interrupts (flush, geometry, fragment) and the same image. Run `1796904998815328189-58e3f4d5` (image at `5bdface98`) returned the identical image with 3 interrupts: 380 µs from the first kick to the last interrupt, which is the job's own time, and 68 µs from that interrupt to the worker's read, 449 µs in all against 7.1 ms; the call took 8.8 ms, most of it the copy and cleaning of the 1.2 MB package. Two runs before it found the defects that the description above already excludes. In `1796904384828555301-ba51c405` the worker slept after the step that only published the MMU flush, so no interrupt came and the replay hung at its 200 ms deadline. In `1796904677113401010-2f802f63` the worker slept with the interrupt masked when the firmware raised it again during a step, so it read the timelines on the 1 ms masked retry, 1,137 µs after the last interrupt it took.

Repeated replays were predicted to return three identical frames, each with the first frame's timings, and 0.3 to 0.9 ms of release with no busy answer. Run `1796907267928993395-90f7262c` (image at `aae0cbd76`) returned three frames, all three images identical and the last one identical to llvmpipe, and a GPU receipt of 3 jobs. Each frame took 9.8 ms from call to return and 440 to 454 µs from kick to completion read. The release took 1.17 to 1.20 ms per frame, about 200 µs for each of the six cleanup commands, above the prediction; no cleanup answered busy.

A persistent target was predicted to render 100 identical frames with 0.40 to 0.48 ms from kick to completion read and 0.48 to 0.56 ms per call. Run `1796911060711483413-4dde1253` (image at `19dce2e1e`) returned 100 frames, all images identical and the last identical to llvmpipe, a GPU receipt of 100 jobs, no reset notification, no growth request and no partial render. Frame 1, which builds the target, took 8.7 ms. Over frames 2 to 100, the time from kick to completion read was 344 µs at the minimum, 400 µs at the median, 429 µs at the 90th percentile and 495 µs at the maximum; the GPU's part, from kick to the last interrupt, stayed between 322 and 340 µs. The call took 405, 592, 623 and 692 µs at the same points, above the predicted median, and submission from admission to kick took 80 µs at the median against 10 to 40 µs predicted. The release took 0.46 ms with no busy answer. Earlier images of the same change used one HWRT data for every frame. In those runs the firmware sent a context-reset notification for the render context during frame 2 (reason none, no page fault), then asked to reconstruct both free lists, which is its request after a hardware recovery (runs `1796910527560105890-42d5185a` and `1796910865180674899-07b5485b`).

The second milestone shows the same frame on HDMI. It is the first board run of the display engine, TV0 and HDMI. Display-engine status and the source-address readback confirm the scanout; visible pixels need a monitor and an observer, or a capture device. The third milestone links Mesa's Vulkan driver into an application on the board, with pipelines compiled on the host, and then adds the compiler on the board.

## Decision

The owner adopted Vulkan through Mesa's PowerVR driver as the API for graphics and for FP16 and FP32 compute such as camera image processing. The native renderer is not extended beyond the objects that the first milestone reuses. No monitor is attached to either board.

## Native renderer profile 5

Status: **host-tested** for the frame path of profiles 2 to 4 (items 1 to 6
below); **open** for profile 5, scanout slots, freshness markers, the fixed
free list, interrupt-driven waits and the remaining items. No item has board
evidence beyond the pinned qualification images.

Implemented frame-path items, measured on the host in
`docs/evidence/gpu-graphics.jsonl`:

1. WRITE moves each upload byte once into the area the GPU reads.
2. PRESENT and READ use the output frame in place.
3. Completion compares only the output guards.
4. The payload's write-back mapping is translated once per lease
   (`drivers/gpu/pvr_render_service.c`).
5. Depth and stencil stay in tile memory with no load or store: the background
   object clears them and the fragment commands clear `zloaden` and `zstoreen`
   (`drivers/gpu/pvr_render_texture.c`). The ZLS base still points at the mapped
   depth extent, because the graphics owner still reserves and maps it.
6. The worker's CPU work on a frame fits in one burst of steps.

Graphics profile 5 extends the retained renderer of
[gpu-render.md](../gpu-render.md). It adds trusted shader programs compiled on
the host by the pinned Mesa compiler, general blend factors and equations,
hardware clipping, mipmaps, the B5G6R5 texture format and 4x multisampling
resolved on chip. The display engine (DE) scans the rendered frame in place,
with one ownership hand-off and no copy. Draw modes 0 to 4 become profile 5
program sets, and the change that lands profile 5 deletes their per-frame code
from `pvr_render_service.c`. The images used for the physical GPU
qualification stay pinned by the commit and SHA-256 recorded in gpu-render.md
and [gpu-display.md](../gpu-display.md).

## Consumer scenes set every limit

Five scenes define the limits; every limit below is the largest value a scene
uses. The emulation checks drive them and
[gpu-conformance.md](gpu-conformance.md) compares them with host Mesa software
rendering. The scene definition file (`checks/gpu-render-scenes.py`) is not yet
written.

| Scene | Output | Samples, clipping | Pipelines | Textures | Indices | Batches |
| --- | --- | --- | --- | --- | --- | --- |
| Display demo (`apps/gpu-display`) | 1280 x 720 B5G6R5 scanout | 1x, off | 1 | 1 RGBA8 | 6 | 1 |
| Profile 2-4 evidence frames (`apps/gpu-render`) | 1920 x 1080 RGBA8 read-back | 1x, off | 6: five blend equations and colour writes off | 1 RGBA8 or sRGB, up to 1920 x 1080 | 65,535 | 16 |
| Blend factors | 1920 x 1080 RGBA8 read-back | 1x, off | 8 | 1 RGBA8 | 96 | 16 |
| Clipping and 4x | 1280 x 720 scanout and read-back | 4x, on | 2 | 1 RGBA8 | 3,000: 1,000 triangles crossing the near and side planes | 16 |
| Mipmaps and formats | 1280 x 720 RGBA8 read-back | 1x, off | 2 | RGBA8 1024^2 with 11 levels; B5G6R5 512^2 with 10 levels | 12 | 2 |

Limits: 8 pipelines per program set, 2 textures per session, formats R8G8B8A8
UNORM (with sRGB decode) and B5G6R5 UNORM, 65,536 vertices of at most 32
bytes, 16 batches, and 4x only up to 1280 x 720.

## Data flow and ownership

The graphics owner's write-back lease is fixed at OPEN and 2 MiB aligned:

- **Small region**, 2 MiB: unified shader core (USC) programs up to 32 KiB,
  programmable data sequencer (PDS) programs up to 8 KiB, one end-of-tile
  program per output slot, command pages, the 128 KiB index area and the batch
  table.
- **Vertex area**, 2 MiB. **Texture area**, 8 MiB, which holds the 1920 x 1080
  RGBA8 texture.
- **Output slots**: two read-back slots, or four scanout slots. Scanout slots
  are physically contiguous with the existing padded frame stride, so the DE
  ring code (`replay_shape`, `replay_words`) applies unchanged.

Depth and stencil live only in on-chip tile memory. The pixel back end (PBE)
resolves 4x colour on chip (`down_scale`). Mesa accumulates both output formats
as U8 (`pvr_arch_formats.c:199, 211`), so one fragment program serves both.

**Program sets.** The authenticated envelope carries one program set. Each
pipeline is a vertex and fragment program pair with its attribute layout, up to
128 uniform bytes, texture slots, register counts and clip mode; blends are
compiled into fragment variants. At OPEN the worker validates the metadata,
copies the programs into the small region, builds the end-of-tile programs and
cleans the region once. The appendix gives the trust argument.

**Input lending.** The index, batch, vertex and texture areas are lent to the
producer while CPU-owned; it writes each byte once, in place, and SUBMIT returns
them. The worker copies each batch record into its own memory, validates and
encodes from the copy, checks texture extents including the mip chain, and
cleans the written ranges. Indices need no per-index check: they are 16-bit,
there is no base-vertex field and the stride bounds every attribute, so every
index addresses the 2 MiB vertex area, which an unmapped GPU gap follows.

**Parameter-buffer bound.** The free list is fixed at 16,384 pages (64 MiB),
with initial pages equal to maximum pages and no growth, because its backing is
reserved at OPEN. Admission keeps every frame inside it. Let T be the tile
count (16 x 16 pixels, each axis doubled at 4x), E the primitives per triangle
(7 with clipping against six planes, 1 without) and N <= 16 the batch count. A
block holds 128 primitives (`ipf.xml:241`), so a frame of P triangles uses at
most B = ceil(E*P/128) + N blocks. The design requires
B*T*24 + N*T*8 <= 48 MiB. The 24-byte tile entry and 8-byte first-block term
come from no pinned source. The other 16 MiB covers transformed vertex data (at
most about 15 KiB per block) and error in those two figures. At OPEN the worker
turns the program set's sample count, clip mode and output size into an index
limit. SUBMIT refuses a frame whose batch index counts sum past that limit,
before device access:

- 1x without clipping, at 720p or 1080p: 65,535, the index area's capacity.
- 720p 4x with clipping: 6,801 (2,267 triangles), above the 3,000 the scene uses.
- 1080p 1x with clipping: 12,891.

As a backstop the worker reads the geometry context's out-of-memory and
partial-render statistics after each frame (`pvr_rogue_fwif.h:693, 695`). Either
counter nonzero, or a GROW event, is unknown device state.

**Output slots.** Only the worker writes slot state: FREE, then RENDERING, then
COMPLETE once both timelines reached the frame and both freshness markers were
overwritten, then LENT under one PRESENT or READ ticket. Returning the ticket
makes the slot FREE.

**Present and retire.** The display task holds a PRESENT request open; the
worker answers it with a task notification when a frame reaches COMPLETE. The
display task runs the TV0 register command queue (RCQ) replay for that slot. It
returns the previous slot only after RCQ finish, a source-address readback
showing the new slot in the same burst as the frame-end clear, and two later
frame-ends (appendix). A read-back consumer receives the completed slot in one
reply after one invalidation.

**RCQ pages.** The four RCQ command pages stay in the noncacheable display
bank, which shrinks to the 32 KiB IOMMU tables, a 4 KiB guard and these pages.
The display owner writes and validates them once at admission
(`a733_de_ring_build`, `a733_de_ring_valid`). The master-8 IOVA places them
directly after the slots, as `replay_words` requires. No GPU mapping covers the
display bank, and the VM check asserts this.

**Master-8 tables.** The display owner builds the tables once, after GPU OPEN
reports the scanout extents and before IOMMU admission. They hold two read-only
spans, one for the slots and one for the command pages, inside two 4 MiB
windows. The display IOMMU profile admits no table change or release
(`a733_iommu.h`, `a733_iommu_init_display`), so the tables, the scanout extents
and the display bank stay owned until PMIC park.

**Shutdown.** The display task stops issuing replays, stops TV0 and the DE and
observes the stop. It then returns every LENT slot, and no engine reads them
after that. The worker closes the GPU; CLOSE is refused while a slot is LENT.
The PMIC parks last. Any unobserved step retains the display bank and the GPU
lease.

**Failure classes** (performance architecture, section 1.8):

- Known state, no retention: an invalid program set, batch, texture, extent or
  state word; a frame over the index limit; a full slot ring at the request
  deadline. Each is refused before device access, and the input returns to its
  producer.
- Unknown device state: an uncertain kick, a timeline missing at its deadline,
  a surviving freshness marker, a nonzero statistics counter, a GROW event or a
  GPU MMU fault. The worker retains rings, slots, input, programs and lease.
- A display replay past its deadline, or an IOMMU fault: unretired slots stay
  LENT, the display refuses further replays and MMIO, and the display bank,
  scanout extents and GPU lease are retained. The GPU may still render into
  FREE slots for read-back.

## Interrupts and polling

**GPU kicks** follow the pinned Linux sequence (`pvr_job.c:697-741`,
`pvr_queue.c:744-760`): one combined geometry and partial-render-fragment kick,
then the final-fragment kick, back to back. Ring space comes from the firmware
read offset, with no KCCB return-slot wait, so a rejected kick shows up only at
the timeline deadline and is retained.

**Worker waits.** Until GPU interrupt delivery is qualified, the worker waits at
most one tick on its queue while a frame renders. Afterwards it blocks until the
frame deadline.

**Display task.** No display interrupt is bound. After each frame-end the task
blocks with `vTaskDelayUntil` until 1 ms before the next predicted boundary,
then reads `RTMX_GLB_STS` (DE + `0x8144`; bit 0 frame-end, bit 2 RCQ finish)
once per tick until it sees the event. The frame-end clear writes 1 to bit 0
only, as `a733_display_engine.c:196` does. In each frame-end burst, before any
slot return, the task runs the existing 22-read fault scan (`a733_iommu_scan`)
to completion. A fault stops replays and MMIO. A replay issued before detection
is safe because master 8 is read-only.

## Memory placement and cache policy

| Region | GPU page size; PTEs at 4 KiB | CPU writes | Cache maintenance per frame |
| --- | --- | --- | --- |
| Small region | 4 KiB, read-only; 48 | Programs at OPEN; commands, indices, batches | Clean bytes written |
| Vertex area | 4 KiB until the large-page item passes; 512 | Producer | Clean ranges written |
| Texture area | 4 KiB until the large-page item passes; 2,048 | Producer, per upload | Clean ranges written |
| Output slots | 4 KiB, read-write, frame pages only; 450 (720p), 2,025 (1080p) | Two marker lines | Clean markers before the kick, invalidate after; invalidate a read-back frame once |
| Parameter buffer | 4 KiB until the large-page item passes; 16,412 | None | None |
| Depth and stencil | None | None | None |
| Firmware records, rings, timelines | Existing non-cacheable pool | Existing | None |
| RCQ pages | Not GPU-mapped; display bank | Once at admission | None (non-cacheable) |

Every region and slot has at least 2 MiB of unmapped GPU address space on each
side, so any GPU write outside it faults; all mappings in one 2 MiB GPU region
share a page size (`pvr_gpu_vm.c:43`). Pinned Linux uses the host page size for
device pages (`pvr_mmu.c:25-30`), and the board has exercised only 4 KiB, so
4 KiB is the baseline. A board item qualifies 64 KiB and later 2 MiB pages for
the vertex, texture and parameter-buffer regions. Slots keep 4 KiB because
neither frame size is a multiple of a larger page, and a larger page would
expose a neighbouring slot to GPU writes. Master 8 reads slots through 4 KiB
IOMMU pages, the only size it has: 450 walks per 720p frame.

**Freshness markers.** Before each kick the worker writes a 64-byte marker with
the frame sequence number into the first and last lines of the frame and cleans
them; after completion it invalidates them and requires both overwritten.
Read-back sessions keep the poison fill (`texture_prepare` in
`pvr_render_service.c`) until the tile-coverage board item passes; scanout skips
it.

**Barriers.** The existing `DSB SY` forms stay until `include/a733_mmio.h` gains
`DMB OSHST`. The targets are plain stores for CCCB words, one `DMB OSHST` before
the ring write offsets and one before the KCCB doorbell, the Linux `writel`
ordering. The kick board item qualifies the change.

## Synchronization across cores

The worker alone writes render state, slot state, batch copies and command
pages. Producers and consumers reach it through the service request queue,
whose critical sections order a producer's stores before the worker's receive.
Cache maintenance by address is broadcast in the shareable domain, so the worker
can clean bytes that another core wrote. The worker reads timelines and
statistics with acquire loads. The interrupt handler only posts a wake.

**Placement.** Once the A76 cores are admitted, the worker runs on core 6 with
GPU SPI 95 routed there, and the display image's application task, the
producer, runs on core 7. The display task does register replay and polling, so
it runs on A55 core 1. The USB task stays on core 0 and remains the producer in
the read-back image, because its rate is set by the transport. Until the A76
cores are admitted, the worker, application and display tasks run on core 1. A
presented frame costs at most four inter-processor interrupts (IPIs): SUBMIT
from core 7, the input-return reply to core 7, the PRESENT notification to core
1 and the RELEASE to core 6.

## Reused mechanisms

Paired rings and timelines, the second render-target record, PRESENT and
RELEASE tickets, the Mesa producer scripts, the TV0 RCQ replay and ring builder,
the 22-read IOMMU scan, the authenticated envelope, the graphics lease,
free-list reconstruction and the read-back poison fill. The profile 5 design
removes the draft, snapshot, 64 KiB upload and download copies; free-list growth
and its shutdown drain; zero-fill and copy of the texture and geometry areas;
the DRAM depth attachment and its CPU initialization; per-page `AT`
translations after OPEN; the per-word frame guard loop; the scanout poison; the
per-vertex position and per-index checks; RGBA8-to-RGB565 conversion and frame
copies in `apps/gpu-display`, with the display bank's two frames; KCCB
return-slot waits and per-word store-release; per-tick display polling between
boundaries; and ETC2 and EAC formats.

## Targets and qualified figures

The harness is the frame-path emulation `checks/gpu-texture-frame.py`, which
runs the render service under Unicorn without modeling scheduler pacing. No
host check covers the display replay or the VM plans. Targets are maxima, except the largest render time,
which is a minimum. The value column is the frame-path emulation for a
1920 x 1080 profile 4 read-back frame and a 1280 x 720 profile 2 read-back
frame (steady-state second frame); "met" marks a target already reached. The
baselines and the full base-versus-current table are in the evidence record
`gpu-graphics-frame-path` in `docs/evidence/gpu-graphics.jsonl`.

| Metric | Target | Value (1080p; 720p) | Closed by |
| --- | --- | --- | --- |
| CPU bytes stored by the worker per frame | Scanout 17 KiB plus 128 marker bytes; read-back adds 8.3 MB poison at 1080p until coverage passes | 16.7 MB; 7.4 MB (input copy 8.4 MB; 3.7 MB, poison fill 8.3 MB; 3.7 MB) | Input lending; scanout slots and the coverage board item |
| CPU cache maintenance per frame | Bytes written plus 256 marker bytes; a read-back frame once | 25.0 MB; 11.1 MB | The same items |
| Stores into the DRAM depth extent | 0 | 0; met | Met |
| `AT` translations per frame | 0 | 0 steady; 25,564 and 6,926 on the first frame of a lease | Payload check moved into OPEN |
| Output check iterations per frame | Two marker comparisons, two statistics words | 1,024 guard words; no depth guards | Freshness markers with scanout slots |
| Copies per input, displayed and read-back byte | 1 per upload; 0; 1 | 2; 1; 1 (read-back met) | Input lending; zero-copy scanout |
| Queue round trips per read-back frame | 2 | 254; 114 | One-reply READ with the 64 KiB output accessor removed |
| Worker instructions, upload to COMPLETE | 100,000 for a 16-batch frame; completion to input return 5,000, no tick wait, 2 context switches | 9.5 million; 3.3 million | Input lending; scanout slots and the coverage item |
| Worker tick waits between CPU-only steps | 0 | 0; 0; met | Met |
| Worker waits for the GPU | 2 wake-ups each beyond interrupts | Two per frame, each repeated once per tick of rendering | GPU interrupt delivery |
| KCCB kicks and return-slot waits | 2 and 0 | 2 and 2 | GPU runtime |
| `DSB SY` and `DMB` per frame | 2 `DMB OSHST` per kick | `DSB SY` 304; 144 (two per maintenance call), `DMB` 0 | Input lending; a multi-range maintenance call; `DMB OSHST` |
| IPIs per presented frame | 4 | Not measured | Primary agent, display |
| GPU interrupt to RCQ submit | No tick wait, 2 context switches, 1 IPI | Not measured | Primary agent, display |
| Display wakes per second; register accesses per present | 180; 14 replay, 22-read scan, 2 status reads per boundary | About 1,000; 14 replay, 1 status read per tick, 22-read scan per replay | Display |
| Frame-end to slot return; largest render time at 60 Hz, four slots | 1.2 ms; 15 ms | Not modeled | Display |
| GPU leaf PTEs per session, excluding the parameter buffer | 6,660 at 1080p read-back, 4,410 at 720p scanout; 4,260 and 2,010 with 64 KiB pages; 4,100 and 1,850 with 2 MiB pages | VM plan unchanged (about 9,000 at 1080p profile 2) | GPU runtime |
| Parameter buffer | 16,412 PTEs, 67.2 MB at OPEN, no growth | (maximum + 28) x 4 KiB, grown inside it | GPU runtime |
| Indices admitted per frame | The bound above; every scene fits | 65,535 at every configuration | GPU runtime and profile 5 |
| Lease bytes excluding the parameter buffer; display bank | 29.2 MB at 1080p read-back, 20.0 MB at 720p scanout; 52 KiB | 52.4 MB; 14.2 MB after the render payload, including 32 MiB of unused depth extent at profile 4; 4 MiB bank | Depth region removed from the lease and VM plan |
| Shutdown, stop request to PMIC park | Inside the 2-second HDMI stop reserve | GPU closed before TV0 stops | Display |

`sunstone-a733-gpu-render` text is 462,640 bytes and bss 823,153,872 bytes;
the 256 bss bytes beyond the base are `texture_batches`, 16 batch records of 16
bytes, which the worker copies before validating so that the producer cannot
change a record after validation.

## Limitations

- **One frame on the GPU at a time.** Overlap costs a second input region of
  about 4 MiB and splits the one free list between two frames, which halves the
  index limits. A board item measures geometry and fragment time per scene to
  show what serializing them costs.
- **No partial-render support.** Mesa's path needs 14.7 MB of unresolved 4x
  colour at 720p, DRAM depth and load programs. The admission bound makes it
  unnecessary for the scenes.
- **Unsupported:** compressed formats, sRGB render targets, 4x above 720p, 8x,
  other topologies, instancing, primitive restart, storage resources, on-board
  mip generation and on-board shader compilation. No scene uses them.
- **Single-buffered input.** Resident textures leave a few kilobytes per frame.
- **No mailbox presentation, framebuffer compression, scanout hashing or IOMMU
  table removal at shutdown.** The DE cannot read compressed frames, hashing
  stays in the evidence image, and the image ends at PMIC park.

## Open work

Owners other than this design:

1. **GPU runtime** (`pvr_gpu_service.c`, `pvr_cccb.c`, `pvr_free_list.c`,
   `platform/a733/gpu_graphics_memory.c`, `gpu_disposal.c`, `checks/pvr-*`):
   PRESENT and READ replies by task notification and the two worker waits; ring
   space from the firmware read offset and plain CCCB stores; deletion of the
   TEXTURE WRITE copy and the 64 KiB output accessor; the 2 MiB-aligned lease
   with the VM plans above, no depth region and DISPOSE refused while an extent
   is imported; a fixed free list with growth removed and GROW as unknown state;
   the whole-payload translation in the DATA step of OPEN instead of the first
   BEGIN; the two statistics reads.
2. **Display** (`a733_display_engine.c`): a replay that ends at RCQ finish and
   readback, with a separate frame-end step; ring and tables built after GPU
   OPEN; binding of the TCON TV vertical-blank interrupt, which removes the
   remaining tick poll.
3. **IOMMU:** qualification of SPI 170 and 171, which removes the per-present
   scan. Table building needs no change.
4. **gpu-conformance:** comparison of the five scenes.
5. **Build** (`cmake/gpu.cmake`): draw-mode selection becomes program-set
   selection.
6. **Primary agent:** route SPI 95 to core 6 and admit cores 6 and 7 for the
   graphics images. Qualify the cross-cluster task-notification wake between the
   A76 and A55 cores, whose latency counts in the interrupt-to-RCQ budget. Add `DMB OSHST` to `a733_mmio.h`. Add a multi-range cache-maintenance call with one
   trailing `DSB SY`, needed because the emulation counts more than 16 `DSB SY`
   from `aarch64_device_cache` per frame (144 for the 720p display frame). Add a `memcpy` in `runtime/memory.c` that copies with shifted 8-byte words when
   source and destination differ in 8-byte alignment, as `-mstrict-align`
   requires, so that the worker's private copy loop can go.

Board runs that confirm the design (none performed; predictions in
`gpu-graphics-board-items`):

7. HDMI capture at 60 Hz of alternating high-contrast frames, rendered while the
   DE scans, shows no torn or stale lines, and DE underflow status stays clear.
8. Retirement isolation: the GPU writes a frame-unique marker into a returned
   slot's first and last rows, and the capture never shows it in an earlier
   frame. A second run tests a one-frame-end rule, which would allow three
   slots.
9. Large pages, one size per run, 64 KiB first: a pattern at a known physical
   offset renders correctly, and canaries just outside each page stay unchanged.
10. Parameter buffer: the free-list allocated page count
    (`pvr_rogue_fwif.h:2060`), read at geometry completion for each scene's
    largest admitted frame, stays inside the bound, and both statistics stay
    zero. A larger count shrinks the index limits.
11. Geometry and fragment time per scene frame, from counter samples at the two
    timeline interrupts.
12. Kick ordering: a long run of kicks with `DMB OSHST` before the doorbell
    overwrites every marker and records no firmware command fault.
13. Full tile coverage: no read-back frame contains poison, which removes the
    read-back poison fill.
14. Every completion arrives by interrupt, no marker survives, no GPU MMU fault
    occurs, shutdown fits the HDMI stop reserve, and the scenes match the host
    renderer within the conformance tolerances. Frame times follow
    [validation.md](../validation.md).

## Appendix: reasons for selected decisions

**Program trust.** The board does not verify shader behavior, so the envelope
admits only host-signed program sets. Before signing, the host decodes every
USC and PDS instruction with the pinned Mesa disassembler and refuses store,
atomic, scratch and DMA-write instructions. At OPEN the worker refuses metadata
that declares scratch, spills, barriers, atomics or storage writes, or an
attribute past the stride, and a PDS data-segment template with a nonzero
address field. The worker writes every PDS address from validated fields. A
program that wrote memory anyway could reach the fence and static data
(`0x8000000000`), render-target state (`0x8004000000` onward), the
context-switch state and border table (`0x8008000000`) and the output slots.

**Retire rule.** The pinned display driver polls for RCQ finish before it
signals vertical blank (`sunxi_de.c:715-775`, `de_top.c:1077-1082`). Neither
source establishes when the DE stops fetching the old address, or whether the
source-address readback returns the pending or the active register. Two
frame-ends after the readback cover both cases. With one present per 16.667 ms,
a slot loaded at boundary k returns at boundary k + 3 plus the observation delay
and is presented again at k + 4. The render window is the period minus that
delay and the replay burst, which gives the 15 ms budget.
