# KiloScale status (2026-12-14)

## Works (verified)
- **Snow Leopard 10.6.3** and **Lion 10.7.5** boot through OpenCore 1.0.8 + OVMF with `-device r600` as the only GPU.
  The UEFI GOP in our option ROM shows the boot picker and the boot console. The native Apple kexts (ATISupport,
  ATI2600Controller, ATIFramebuffer, ATIRadeonX2000) attach. The desktops are composited on the emulated GPU
  (Quartz Extreme) and render correctly. Screenshots: `guest/work/mac-results/20261214-052329-sl-r6001`,
  `20261214-054827-lion-r6001`.
- **Mac OpenGL**: Chess.app's 3D board renders on SL and Lion through the ATIRadeonX2000 GL driver. The path is
  R600 ISA → SPIR-V → Vulkan on the host GPU. Screenshots: `20261214-063132-sl-r6001`, `20261214-063446-lion-r6001`.
- **Linux debug guest**: radeon KMS works, with modeset, fbcon, page flips and passing ring/IB/DMA tests. Mesa r600
  glxgears renders correctly.
- Device features: migration/savevm (vmstate), soft reset, clean shutdown.

## How to run
- `nix develop`, then `scripts/qemu-dev.sh` (incremental build) and `scripts/ci.sh` (the full gate: unit tests,
  atombios checks, device qtests).
- ROM: `firmware/gop/build.sh` → `.build/r600-full.rom` (AtomBIOS + GOP), or `nix build .#r600-rom`.
- Mac: `R600=1 guest/mac/run-sl.sh` / `run-lion.sh`; for automated runs use `guest/mac/collect.sh sl|lion 1`
  (see `guest/mac/README.md`).
- Linux: `TEST=tests/device/guest-gl.sh R600=1 guest/linux/run.sh`.
- Run every VM under `systemd-run --user --scope -p MemoryMax=8G`. The guest scripts already do this.

## Since 2026-12-14
- Chess piece cutoffs are fixed (QUADSTRIP index overflow). The Lion menu-bar extras are fixed by modelling the
  real RV630 topology (2 tile pipes, 1 RB); Apple's software tiling reads GB_TILING_CONFIG.
- **OpenArena 0.8.8** runs at about 90 fps and **Xonotic 0.8.2** (DarkPlaces GLSL) runs on SL and Lion. Fixes along
  the way: BC1-5 textures uploaded natively, VBO uploads done as blit draws, CP_DMA register fills, and position
  invariance in translated shaders.
- **Video**: UVD 1.0 is high-level emulated, with H.264 decoded through Vulkan Video on the host. Linux VA-API
  (ffmpeg/mpv) output is bit-exact with software decode. On Mac OS X, VDA is limited to NVIDIA GPUs by Apple, so UVD
  is never used there.
- Perf: Xonotic draws went from about 400 µs to about 50 µs each.

## 2026-12-16: 2560x1440, Quartz Composer, Core Image
- 2560x1440@60 works on SL and Lion (`RES=2560x1440`). OpenArena runs at 75 fps (SL) and 57 fps (Lion) at that resolution.
- Quartz Composer screen savers (Arabesque, Shell, Spectrum, RSS Visualizer, Word of the Day) render correctly on SL.
- Core Image offscreen output matches the software renderer to within 0.26 levels mean abs diff across a 34-filter set.
  The on-screen full-screen 5-filter chain renders correctly at 6–9 fps (was 0.3 fps; the writeback of 16F tiled
  render targets was the bottleneck).
- Apple clears 32bpp colour buffers through the depth path (a D32F alias); this is now emulated bit-exactly. That fixed
  glReadPixels returning stale data.

## Known gaps / next
- MSAA is emulated as 1x: resolves become copies.
- piglit on Linux is still low. The last full run passed 11 of the 60-test sanity list; several fixes landed after
  it, so it should be re-run. The remaining failures are the GS transform-feedback query group, depth/stencil
  formats and fbo-3d.
- Lion menu bar extras (right side) show small glitches. A 'disk not readable' dialog comes from the ESP or installer
  disk attached to the guest (a guest config issue).
- Performance: about 50–80 µs per draw in the renderer. The display refresh runs on a worker thread. Not yet done:
  direct scanout from the Vulkan image, and an async completion thread for fences.
- Only RV630 has been exercised. RV670/RV770 IDs and DCE3 are partially plumbed but untested.
- Docs: ARCHITECTURE.md, device-notes, vk-notes, isa-notes, atombios-notes, mac-driver-notes, guest-*-notes.
