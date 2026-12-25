# GPU output conformance against a host software renderer

The host conformance harness (`tools/gpu-conformance.py`,
`tools/gpu-conformance/reference.c`, and self-check `checks/gpu-conformance.py`)
is implemented and host-tested. It renders scenes with the pinned Mesa
`llvmpipe` software renderer and compares captured frames against that
reference within derived per-pixel tolerances.

This harness targets the retired standalone `gpu-render` and `gpu-program`
single-core capture images, so no board captures were ever run through it.
Current on-board graphics verification uses the integrated OS Mesa Vulkan
applications (`vulkan-replay`, `vulkan-cube`, and `vulkan-compute-transfer`),
which compare rendered frames byte-for-byte against `llvmpipe` references as
recorded in [GPU status](status/gpu.md) and
[gpu-vulkan-on-board.md](designs/gpu-vulkan-on-board.md). The
[design](designs/gpu-conformance.md) gives the mathematical derivation behind
each tolerance and plan check.

## Components

- `tools/gpu-conformance.py` defines the scene list, exact-rational plan
  checks, USB time model, closed-form compute references, and capture
  comparator. Each graphics scene builds its canonical device input using
  `vertices()` in `apps/gpu-render/draw.py` or `input_bytes()` in
  `apps/gpu-render/texture.py` (retained from the retired standalone render
  image) and records the SHA-256 of those bytes plus the frame's state word.
- `tools/gpu-conformance/reference.c` is the OpenGL 4.5 / surfaceless EGL
  reference renderer. It parses the same device input, renders both the color
  pass and a triangle-ID pass (under identical depth, stencil, culling, and
  color-mask state) to classify each pixel's tolerance, and compares a capture
  in one pass.
- `checks/gpu-conformance.py` runs the host self-check suite.

Running `gpu-conformance.py build` extracts
`mesa-86c7176d2dd0065555521bf8c61f208bf53c75d6.tar.gz` (SHA-256
`ca5e3ac4b61b8dc659cc489c7eb3c7bcc750f6820fbf39f0b831ac87fb00da58`) and builds
`llvmpipe` with OpenGL and EGL only using Clang 21 and LLVM 21.1.8
(`nice -n 10`, six jobs). A stamp file skips unchanged rebuilds (a clean build
takes 44 s). At startup the reference binary verifies that the active driver is
`llvmpipe` from Mesa `27.0.0-devel` and that every loaded EGL and driver
library comes from the pinned install directory.

## Scenes and tolerances

All vertices lie on a 1/16-pixel window-space lattice that an IEEE 754 `fp32`
viewport transform reproduces exactly, matching Vulkan's 4-subpixel-bit minimum
so rasterizers place edges identically. Each pixel receives one tolerance class
selected by the last triangle that wrote it.

| Pixel source | Tolerance per UNORM8 channel |
| --- | --- |
| Clear or opaque nearest texel without sRGB | Exact |
| Interpolated color, one blended layer, or sRGB decode | ±1 |
| Linear filtering | `±(1 + ceil(2Δ(e_b + e_r) + 1/2))` (9 in profile-4 linear frames, 2 in 1920 × 384) |

Here `Δ` is the largest channel difference between any two bilinear neighbor
texels under the frame's address modes (including border color), `e_b` (just
under `2⁻⁸ + 2⁻¹¹ + 2/255`) is the per-axis filter weight error admitted by
confirmation scenes, and `e_r` (`2⁻⁹ + 2⁻¹¹`) bounds `llvmpipe`'s own weight
error. The `1/2` term allows 8-bit inner linear interpolation rounding. A pixel
center lying strictly on a triangle edge (an edge tie) passes when it matches
the reference at itself or any of its eight immediate neighbors. Any mismatched
pixel equal to `PVR_RENDER_POISON` (`0x73951a6e`) is reported as stale output.

The plan refuses any scene that breaks these invariants.

- A vertex lies off the 1/16-pixel lattice, or a profile-4 vertex has `w`
  outside `{1, 2, 4}`.
- A profile-4 texture coordinate exceeds magnitude `4`.
- A nearest-filtered sample at a covered pixel center falls within `2⁻⁷` texel
  of a texel boundary in exact rational arithmetic.
- Two surfaces at one pixel center differ in depth by less than `2⁻¹⁶` without
  being equal constant-depth planes, the clear value, or the same triangle
  drawn twice.
- Edge ties exceed 5% of covered pixels.
- A pixel passes through two inexact stages (such as linear filtering of sRGB
  texels or blending onto a non-exact color).
- A reference pixel lies within its tolerance of `PVR_RENDER_POISON`, or an
  expected compute word equals the output poison `0xa5a5a5a5`.
- A launch exceeds half of any board time limit in the USB time model.

### Hardware assumptions and their confirmation scenes

Two tolerances depend on hardware precision checked by confirmation scenes in
the final batch of each nearest and linear profile-4 frame (sRGB frames have
none) and verified against exact rational values computed in Python.

- **Filter weights.** Texels 0 and 1 (and 8 and 9 below them) of the 8 × 8
  texture are black and white, so a linear sample between them exposes its
  filter weight directly (error `e` shifts each channel by `255e`). Each linear
  frame draws a 64 × 32 perspective ramp (`w` from 1 to 4) plus four 64 × 8
  constant-`w` bands whose 256 pixel centers sit midway between consecutive
  multiples of `2⁻⁸` texel. Band pixels allow `1 + 255 × 2⁻⁸` and ramp pixels
  add `2⁻¹¹` texel for perspective division.
- **Blending.** Each nearest frame draws a blended 32 × 32 quad checked to
  within `±1` of the exact blended channel value.

If any confirmation pixel fails or is uncaptured, the profile-4 launch is
marked unconfirmed and no dependent linear or blended launch (`profile3`,
`profile4-wide`) can pass without a matching passed profile-4 `comparison.json`
whose plan digest matches the current plan. The linear tolerance also assumes
`v`-axis filter weights match `u`-axis accuracy and that weight error does not
grow with coordinate magnitude beyond the `[0.5, 1.5]` confirmation range.

In the host self-check, modeled filter weights truncated to `2⁻⁶` fail
confirmation in every linear frame, while 7-bit rounded and 7-bit truncated
weights pass confirmation and remain within 1 and 2 levels of `llvmpipe`.

### Closed-form scenes

Closed-form scenes use axis-aligned rectangles split into triangles whose edges
cross no pixel center (zero edge ties), with attributes varying along one axis
each so Python can compute exact rational expected images and compare `llvmpipe`
against them on the host.

## Board launches

These twelve launches were planned for the retired standalone single-core
`gpu-render` and `gpu-program` images.

| Launch | Retired image and envelope | Frames | Readback | Modeled time | Session |
| --- | --- | --- | --- | --- | --- |
| `triangle` | `sunstone-a733-gpu-draw-single-core`, 64 × 64 | Background, three flat triangles sharing edges, 126-vertex fan, degenerate triangle | 64 KiB | 1.3 s | 17.3 s |
| `profile2` | Texture image v1, 255 × 129 | Copy, mirrored copy, 15 × 3, 51 × 43, and 85 × 129 scales, eight triangles on 1/8 NDC lattice | 0.79 MB | 5.1 s | 21.1 s |
| `profile3` | Texture image v2, 256 × 256 | Six depth frames (`LESS`, `LEQUAL`, `ALWAYS`, with and without writes) and two source-over frames | 2.1 MB | 8.5 s | 24.5 s |
| `profile4` | Texture image v3, 128 × 128 | 18 frame states (nearest, nearest sRGB, linear × six address-mode pairs), 16 batches each | 1.2 MB | 5.3 s | 21.3 s |
| `profile4-wide` | Texture image v3, 1920 × 384 | 1,000 non-overlapping linear-filtered triangles | 2.9 MB | 12.1 s | 28.1 s |
| `compute-<kernel>` | Retired compute program app with runtime input | Package input plus two runtime replacements for each of seven kernels | at most 12 KB | at most 0.52 s | at most 16.5 s |

Total planned readback is 7.1 MB, and the longest modeled session (28.1 s,
including 15 s `OPEN` and 1 s `CLOSE` budgets) stays under the 30 s plan limit
(half of the 60 s session deadline). Across the 18 profile-4 frames, every
depth compare op, blend equation, culling mode, address mode, stencil compare
op, stencil op on all three paths (stencil-fail, depth-fail, pass), compare
mask (`0xa5`), and write mask (`0x0f`) is exercised on separating start values
(`0`, `0x5a`, `0xff` against reference `0x5a`). `compare --launch fixed-clear`
checks a 64 × 64 capture against `0xffc08020` directly.

## USB time model

The standalone render USB task ran one TinyUSB poll and exchange per 1 ms tick,
charging 2 ticks per 512-byte packet, 4 ticks per 64 KiB slot, 1 tick per
completion, and 1 tick per service reply. The plan enforces limits of 15 s per
frame stream, 0.5 s per slot or upload, and 30 s per session. The 1920 × 384
stream models at 11.7 s (0.26 s per slot), while a 1920 × 1080 stream models at
32.9 s and is refused by the timing check.

## Host self-check

Run the host self-check suite against the pinned Mesa `llvmpipe` build.

```sh
PYTHONDONTWRITEBYTECODE=1 ~/.cache/sunstoneos/venv/bin/python checks/gpu-conformance.py --output DIR
```

The CLI commands for generating inputs and comparing a capture directory are
`gpu-conformance.py inputs --launch NAME --output DIR` and
`gpu-conformance.py compare --launch NAME --capture DIR --output DIR` (adding
`--confirmation FILE` for profile-3 and 1920 × 384 launches).

The host self-check runs five reference processes and checks seven properties.

- All closed-form scenes match `llvmpipe` with zero edge ties and no pixel near
  `PVR_RENDER_POISON`.
- Confirmation bounds pass for exact and 7-bit filters and fail for `2⁻⁶`
  truncation.
- Stencil traces separate every stencil operation and compare mode.
- Ten injected mutations (five in reference parameters and five in captures)
  all fail at least one scene.
- Plan checks refuse every violating scene and refuse 1920 × 1080 on timing.
- Capture provenance validation rejects mismatched hashes, states, sequences,
  or missing confirmation files.
- Comparison of the 1920 × 384 frame finishes within 50 ms and all post-build
  checks finish within 60 s.

## Coverage

Each row names one comparison in [the harness](../tools/gpu-conformance.py).
The [self-check](../checks/gpu-conformance.py) matches these names exactly.
Closed-form cases have an independent expected result on the host.
Reference-only cases compare the board capture with the software renderer.

| Feature | Comparison |
| --- | --- |
| Fixed clear | Capture against `0xffc08020` |
| Background clear | Closed form |
| Interpolated colour | Closed form on the host; the 126-vertex fan on the board |
| Triangle coverage, shared edges and fans | Reference-only |
| Degenerate triangles | Reference-only |
| Nearest sampling with clamp to edge | Closed form |
| Texture scaling and mirrored coordinates | Closed form |
| Row stride crop | Closed form, 255 × 129 with stride 256 |
| Textured triangles off the pixel grid | Reference-only |
| Depth test, profile 3 | Closed form |
| Source-over blending, profile 3 | Closed form |
| Depth compare operations | Closed form |
| Depth writes | Closed form |
| Stencil compare operations | Closed form |
| Stencil operations on stencil fail, depth fail and pass | Closed form |
| Stencil compare and write masks | Closed form |
| Blend equations | Closed form |
| Culling | Closed form |
| Colour-write disable | Closed form |
| Address modes on U and V | Closed form |
| Linear filtering | Closed form |
| sRGB decoding | Closed form |
| Perspective-correct texture coordinates | Closed form |
| Sixteen index-range batches | Closed form |
| Maximum-width frame | Reference-only |
| Compute: probe | Closed-form expression |
| Compute: vector-add | Closed-form expression |
| Compute: vector-add-dispatch | Closed-form expression |
| Compute: vector-affine | Closed-form expression |
| Compute: vector-affine-dispatch | Closed-form expression |
| Compute: grid-transpose | Closed-form expression |
| Compute: grid-neighbour | Closed-form expression |

## Evidence

Archived host self-check results live under
`~/.cache/sunstoneos/evidence/gpu-conformance-20261022/` (`baseline.json` and
`host-check/result.json`).

| Metric | Before | Budget | Result |
| --- | --- | --- | --- |
| Features with an independent output comparison | 0 | Every coverage row | 32 of 32 rows |
| Mutations detected | None | All ten | Ten |
| Board launches | No plan | 12 | 12 planned (1920 × 1080 refused) |
| Planned readback | No plan | At most 8 MiB | 7.1 MB |
| Worst-case frame stream | None | At most 15 s | 11.7 s |
| Worst-case session | None | At most 30 s | 28.1 s |
| Worst-case slot delivery and request upload | None | At most 0.5 s each | 0.26 s each |
| Edge-tie pixels | None | At most 5% of covered pixels (0 in closed-form) | 2.1% in 1920 × 384 (0 elsewhere) |
| Reference processes per self-check | None | At most 5 | 5 |
| Comparator time, 1920 × 384 frame | None | At most 50 ms | 2.0 ms |
| Host check wall time after Mesa build | None | At most 60 s | 12.6 s |
| Mesa rebuilds with unchanged stamp | None | 0 | 0 |
| Texture image SHA-256 | `fc39d18f…` | Unchanged | `fc39d18f…` |

## Remaining work

Because the standalone `gpu-render` and `gpu-program` images were retired in
December 2026 without adding capture provenance to `apps/gpu-render/draw.py` or
`texture.py`, board conformance through this legacy harness remains unrun.
Active board graphics testing now exercises the Mesa Vulkan service
(`vulkan-replay`, `vulkan-cube`, and `vulkan-compute-transfer`) directly
against `llvmpipe` reference images. See [GPU status](status/gpu.md).
