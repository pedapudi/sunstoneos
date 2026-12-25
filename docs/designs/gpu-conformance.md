# Design: GPU output conformance against a host software renderer

The conformance harness (`tools/gpu-conformance.py`,
`tools/gpu-conformance/reference.c`, and host self-check
`checks/gpu-conformance.py`) is host-tested and has no board captures because
the standalone single-core `gpu-render` and `gpu-program` images it targeted
were retired in December 2026. Active board graphics verification now runs on
the integrated OS Mesa Vulkan applications (`vulkan-replay`, `vulkan-cube`, and
`vulkan-compute-transfer`), which check exact frames against `llvmpipe`
references ([GPU status](../status/gpu.md)). This design document preserves the
mathematical derivation of the harness's tolerances, plan checks, and
self-check architecture.

## Data flow and ownership

1. **Plan.** `tools/gpu-conformance.py` holds a fixed scene list, generates
   canonical device inputs using `apps/gpu-render/draw.py` and `texture.py`,
   records each frame's input SHA-256 and state word, and rejects scenes that
   violate the comparison invariants.
2. **Reference.** One host reference process per launch parses the identical
   device bytes and renders every frame with Mesa `llvmpipe` without caching
   reference images on disk.
3. **Capture.** A capturing host records the input SHA-256, state word, reply
   frame sequence, result code, texture input generation, and (for compute) job
   phase and error alongside captured files.
4. **Comparison.** The comparator validates all plan checks and capture
   provenance first, checks confirmation scenes on profile-4 launches, and then
   compares pixels or compute words in one pass.

Inputs and captures stay read-only. Comparison summaries live under
`~/.cache/sunstoneos/evidence/gpu-conformance-<date>/` and are summarized in
[docs/gpu-conformance.md](../gpu-conformance.md).

## Graphics reference

The host build extracts pinned `mesa-86c7176d2dd0065555521bf8c61f208bf53c75d6.tar.gz`
and builds `llvmpipe` with OpenGL 4.5 and surfaceless EGL (`LP_NUM_THREADS=4`,
`nice -n 10`, `-j 6`). Setting `glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE)`
matches Vulkan's `[0, 1]` depth range and maps Normalized Device Coordinates
(NDC) `y = -1` to framebuffer row 0. State mapping matches the GPU driver
profiles directly.

- Profile-4 `VkCompareOp` `n` maps to `GL_NEVER + n`, while profile-3 depth
  modes `0..3` map to disabled, `GL_LESS`, `GL_LEQUAL`, and `GL_ALWAYS`.
- `VkStencilOp` `0..7` map to `GL_KEEP`, `GL_ZERO`, `GL_REPLACE`, `GL_INCR`,
  `GL_DECR`, `GL_INVERT`, `GL_INCR_WRAP`, and `GL_DECR_WRAP`.
- Blend equations `1..4` configure `glBlendFuncSeparate` for source-over,
  premultiplied source-over, additive, and multiplicative blending, while `0`
  disables blending and color-write disable clears `glColorMask`.
- Because OpenGL measures winding with `y` pointing up while Vulkan
  framebuffer coordinates have `y` pointing down, culling mode 1 uses
  `glFrontFace(GL_CCW)` with `glCullFace(GL_FRONT)` and mode 2 uses `GL_BACK`.
- Texture sampling uses `textureLod(..., 0)` with nearest or linear filtering,
  transparent black border color, `GL_SRGB8_ALPHA8` for sRGB, `noperspective`
  for profiles 2–3, and perspective-correct interpolation for profile 4.
- Profile 3 uses `GL_DEPTH_COMPONENT32F` and profile 4 uses
  `GL_DEPTH32F_STENCIL8` (matching `D32_SFLOAT_S8_UINT`), cleared to depth `1`
  and stencil `0` per frame.

## Compute reference

Each of the seven legacy shaders (`probe`, `vector-add`, `vector-add-dispatch`,
`vector-affine`, `vector-affine-dispatch`, `grid-transpose`, and
`grid-neighbor`) has an exact closed-form Python expression compared word for
word over the valid output extent. A capture reporting `PVR_JOB_RESULT` (code
6) is classified as an out-of-range write caught by the driver's output guard
check before readback.

## Plan checks

Exact rational arithmetic rejects any scene violating these bounds.

- **Vertex lattice.** Every window-space vertex lies on a 1/16-pixel multiple
  reproduced exactly by `fp32` viewport transformation and perspective division
  (matching Vulkan's 4-subpixel-bit minimum), with profile-4 `w` in `{1, 2, 4}`.
- **Texture coordinates.** `|u|` and `|v|` stay at most `4` at every vertex.
- **Nearest samples.** No nearest-filtered sample at a covered pixel center
  lies within `2⁻⁷` texel of a texel boundary.
- **Depth separation.** Distinct surfaces covering the same pixel center differ
  in depth by either `0` (only for identical vertex positions or constant-depth
  planes) or at least `2⁻¹⁶`.
- **Edge ties.** At most 5% of covered pixels lie strictly on a triangle edge.
- **Sentinels.** No reference pixel lies within its tolerance of
  `PVR_RENDER_POISON` (`0x73951a6e`), and no expected compute word equals
  `0xa5a5a5a5`.
- **Timing.** Launches stay within half of every standalone USB time bound.

## Comparison and tolerances

Vulkan allows float-to-UNORM8 conversion to return either neighboring integer
value (error `< 1`), and blending is assumed to execute at destination
precision or better with one final rounding. Every covered pixel passes through
at most one inexact stage so tolerances never compose.

| Pixel or word | Tolerance per UNORM8 channel or word |
| --- | --- |
| Clear, opaque nearest texel without sRGB, or compute word | Exact |
| Interpolated color, one blended layer, or sRGB decode | `±1` |
| Linear filtering | `±(1 + ceil(2D(e_b + e_r) + 1/2))` (9 in profile-4 linear frames, 2 in 1920 × 384) |

Here `D` is the maximum channel delta between any two bilinear neighbor texels
under the frame's address modes. A bilinear sample changes by at most `D` per
unit weight shift along either axis, so a per-axis weight difference `d = e_b + e_r`
shifts channels by at most `2dD`. `e_b` is the weight bound verified by the
confirmation scenes (`just under 2⁻⁸ + 2⁻¹¹ + 2/255`, roughly `3.1 × 2⁻⁸`).
`e_r` (`2⁻⁹ + 2⁻¹¹`) bounds `llvmpipe`'s 8-bit integer filter rounding
(`lp_bld_sample_aos.c`) plus four `fp32` coordinate roundings for `|u| <= 4`
on textures up to 256 texels wide. Adding `< 1` for final UNORM8 conversion
and `1/2` for possible 8-bit rounding of the inner vertical linear
interpolations yields `1 + ceil(2dD + 1/2)` (where `2dD` is roughly `7.48` in
profile-4 linear frames and `0.24` in 1920 × 384).

This linear tolerance rests on two assumptions outside the confirmation scenes.
First, `v`-axis filter weights match `u`-axis accuracy. Second, weight error
does not grow at larger texel coordinates (`±16` in profile 4 and `±192` in
1920 × 384 versus `[0.5, 1.5]` in confirmation).

### Confirmation scenes

The last batch of each nearest and linear profile-4 frame contains confirmation
scenes checked against exact Python rational arithmetic instead of `llvmpipe`.
Linear frames sample between black texel 0 and white texel 1 (with matching
texels 8 and 9 below them) on a perspective ramp (`w = 1..4`) and four
quarter-texel constant-`w` bands whose 256 pixel centers fall midway between
multiples of `2⁻⁸` texel. Band pixels allow `1 + 255 × 2⁻⁸` and ramp pixels
add `2⁻¹¹` texel for perspective division. Nearest frames confirm blending on a
translucent quad to within `±1`. Any failed confirmation pixel marks profile 4
unconfirmed and blocks dependent linear or blended launches (`profile3`,
`profile4-wide`).

An edge-tie pixel (zero exact edge function) passes if it matches the reference
at itself or any of its eight immediate neighbors, following dEQP's
position-deviation rule. Mismatched pixels equal to `PVR_RENDER_POISON` are
flagged as stale output.

## Modeled standalone USB launches

For the retired single-core USB polling loop (1 ms FreeRTOS tick, charging 2
ticks per 512-byte packet, 4 ticks per 64 KiB slot, 1 tick per completion, and
1 tick per service reply), the plan enforces caps at half the board limits,
specifically 15 s per frame stream, 30 s per session (including 15 s `OPEN`
and 1 s `CLOSE`), and 0.5 s per 64 KiB slot or upload. The 1920 × 384 stream models at 11.7 s
(0.26 s per slot), whereas 1920 × 1080 models at 32.9 s and is refused.

## Host self-checks and qualified figures

`checks/gpu-conformance.py` verifies closed-form scenes against `llvmpipe`,
stencil operation and compare-mode separation across all 18 profile-4 frames,
modeled 6-bit versus 7-bit filter confirmation boundaries, ten injected
reference and capture mutations, plan refusal of every invalid scene and of
1920 × 1080 timing, and capture provenance validation. On the host, each
launch uses one reference process performing a color pass and a triangle-ID
pass (`glFinish` + `glReadPixels`, no polling) with four `llvmpipe` threads.

| Metric | Budget | Value | Evidence |
| --- | --- | --- | --- |
| Features with an output comparison | Every coverage row in `docs/gpu-conformance.md` | 32 of 32 | `docs/evidence/gpu-conformance.jsonl`, `gpu-conformance-host-budgets` |
| Mutations detected | All ten | 10 of 10 | Same record |
| Worst-case frame stream | At most 15 s | 11.705 s (1920 × 384) | Same record |
| Worst-case session | At most 30 s | 28.104 s | Same record |
| Slot delivery and request upload | At most 0.5 s each | 0.26 s, 0.258 s | Same record |
| Board launches and readback | 12, at most 8 MiB | 12, 7,143,540 bytes | Same record |
| Comparator time, 1920 × 384 frame | At most 50 ms | 2.06 ms | Same record |
| Host check wall time after Mesa build | At most 60 s | 13.16 s | Same record |
| Edge-tie pixels | 0 in closed-form, at most 5% elsewhere | 0, and 15,250 of 716,250 (2.1%) in 1920 × 384 | Same record |
| Board image changes | 0 | 0 (all 13 images byte-identical) | Same record |

Modeled board launch predictions are recorded in `gpu-conformance-board-launches`.

## Limitations and status

- Pixels passing through two inexact stages, host execution of USC shaders,
  display scanout presentation, mipmaps, multisampling, and GPU timing are
  outside this harness.
- Because the standalone `gpu-render` and `gpu-program` images were retired
  before capture provenance was added to their capture scripts, the twelve
  legacy launches remain unrun. Active on-board conformance uses the Mesa
  Vulkan applications (`docs/designs/gpu-vulkan-on-board.md`).
