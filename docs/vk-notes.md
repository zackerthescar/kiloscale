# vk notes
- RTX 4090 (NV 620.73): VK_EXT_external_memory_host works; a 256 MiB anonymous mmap (page aligned) imports as a
  VkBuffer with SHADER_DEVICE_ADDRESS usage; device address obtained. Test: tests/vk/test_init.c
  (`meson setup .build/vk-tests; ninja -C .build/vk-tests test`).
- Requirement: vram pointer and size must be multiples of minImportedHostPointerAlignment (4096 typical) else mirror path.
- API draft: src/vk/r600vk.h (r600_draw = full register snapshot, host iface callbacks gpu_to_vram/read_gpu_mem).

## Tiling (src/vk/r600_tiling.c)
- CPU reference: r600_surface_offset/size/tile/untile for LINEAR, 1D_TILED_THIN1, 2D_TILED_THIN1, from addrlib
  (Mesa src/amd/addrlib egbaddrlib.cpp / addrlib1.cpp: micro-tile pixel order, macro-tile pipe/bank interleave).
  R600's own addrlib (r600addrlib.cpp) is not public in Mesa; 2-pipe pipe select (x3^y3) and bank formulas follow
  addrlib; 4/8-pipe XOR patterns are a best guess (unverified) -> verify against the Linux guest (radeon blit vs CPU).
- Surface pitch must be aligned so macro-tile rows fill whole pipe-interleave groups (pitch_px >= 8*npipes*max(1,group/(64*bpp))), height to 8*nbanks.
- Colour uses displayable micro-tile pixel order; depth uses R600VK_SURF_DEPTH (x0,y0,x1,y1,x2,y2).
- Test: tests/vk/test_tiling.c checks bijection + round trip for 1/2/4/8 pipes, 4/8 banks, bpp 1..16.

## Renderer (r600vk_draw)
- Surfaces: VkImage per (VRAM off, fmt, dims, tiling, swizzle), images in GENERAL layout; filled from VRAM by CPU de-tiling via a
  staging buffer, written back (CPU tiling) on r600vk_sync/flush/scanout/copy/blit/dirty-overlap. Device must call r600vk_dirty()
  after CPU/DMA writes to VRAM and r600vk_sync() before reading rendered VRAM.
- RECTLIST via a pass-through geometry shader (src/vk/shaders/gen.py -> r600vk_rect_gs.h; v3 = v1+v2-v0, 16 varyings max).
  QUADLIST/QUADSTRIP/LINELOOP via index rewriting; adjacency primitives unsupported.
- Window-space VS output (PA_CL_VTE_CNTL xy/z fmt) handled in the translator using DrawInfo.viewport_xform.
- VS bindings 0.., PS bindings 32.. (key.first_binding).
- Not yet: mipmaps, cube/3D/array textures, MSAA, DB clears (DB_RENDER_CONTROL), stream-out, GS, tiling 4/8-pipe verification,
  GPU-side (compute) tiling (currently CPU), batching (one submit per draw), endian swaps, REV color swaps.
- tests/vk/test_draw.c: xf86 EXA solid fill + copy (RECTLIST, window coords, texture sampling) into linear and 2D-tiled surfaces: pass.
