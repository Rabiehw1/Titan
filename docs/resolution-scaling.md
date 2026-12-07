# GPU renderer resolution scaling — design

Branch: `resolution-scaling`. Applies to the Direct3D 12 renderer first, then the Vulkan port (same shaders,
same CPU code; port by applying the D3D12 diff to `vdp_renderer_hw_vulkan.cpp`).

## Goal

An internal resolution scale S = 1..5 (Settings → Video → Enhancements, GPU renderers only). S = 1 must stay
identical to the software renderer in `titan-rcompare`.

## What is drawn at S×

| Part | How |
|---|---|
| VDP1 polygons/sprites | Drawn a second time into a hi-res framebuffer (`hiFbram`, same layout as FBRAM, every size ×S²). |
| Native FBRAM | Still drawn as today; the CPU (games) reads and writes it. |
| VDP2 sprite layer | Sprite shader runs at S× over the hi-res display framebuffer. |
| VDP2 NBG layers | Rendered at S× (same slices as the native layer output); zoom and fractional scroll step per hi-res pixel, line effects and mosaic stay on the native grid. |
| VDP2 RBG layers | Rendered at S× with sub-pixel rotation parameters (`g_hiRBGIn`, t9 in compose). |
| Compose | Runs at S×; per-line parameters come from native line Y/S. |
| Output | Composite texture is (W·S)×(H·S); the frontend display textures grow to match. |

## VDP1 hi-res spans (no changes to the command code)

The CPU already produces native spans (one VDP1 line each). Before a native submission is dispatched the same
list is expanded into hi-res spans:

- Filled shapes (antialiased spans of one command, consecutive): for span i and the next span i+1 of the same
  command, emit S lines at t = k/S, k = 0..S-1, between the scaled endpoints
  `P·S + (S-1)/2`. Texture row `texV` and gouraud colours are interpolated with t (texV only when end codes are
  disabled or both rows agree, since end-code indices are per native row). The last span of a command repeats
  its own line S times, stepped by the previous span's delta.
- Lines and polylines (non-antialiased spans): the scaled line, thickened to S lines along the minor axis.
- Clipping: system/user clip rectangles are scaled to cover whole S×S blocks.
- Mesh: the checkerboard test uses native coordinates (coord / S).
- Sequence numbers (InterlockedMax / OIT ordering) follow the expanded order, which keeps native order.
- Lists are chunked so span count and fragment count limits hold.

Scale reaches the VDP1 shaders through `CommonRenderParams.enhancements` bits 4..7 (0 means 1).
`kVDP1FBSize`/`kVDP1FBRAMSize` become macros over that scale; `fbSize` is multiplied by it.

Hi-res is skipped (scale treated as 1 for the frame) in double-density interlace. 8-bit and 16-bit pixels are both
supported (high-resolution Saturn modes use 8-bit VDP1 pixels). VDP2 composes at the scale only for progressive
frames with an unrotated sprite layer.

## Keeping hi-res in step with native

- Erase/swap: same erase shader on `hiFbram` with scaled coordinates.
- CPU FBRAM writes: each native write is replicated into its S×S block of `hiFbram`.
- Save states: `hiFbram` is not saved; after a load it is rebuilt by upscaling native FBRAM.

## Status

| Stage | Vulkan | Direct3D 12 |
|---|---|---|
| 1. VDP1 hi-res framebuffer | done | done (untested on hardware) |
| 2. Sprite layer + compose, frontend, settings | done | done (untested on hardware) |
| 3. RBG layers at S× | done | done (untested on hardware) |

`titan-rcompare --scale N --hires DIR` checks a scaled renderer (comparison at block centres) and saves full-size
frames.

## Stages

1. VDP1 hi-res framebuffer (shaders + span expansion + erase/write/swap).
2. VDP2 sprite layer and compose at S×, larger composite texture, frontend texture sizes, settings combo.
3. RBG layers at S×.
4. Port to Vulkan.
