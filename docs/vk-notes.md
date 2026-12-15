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

## Status (2026-12-13)
- Mesa r600 (radeon KMS guest) glxgears under cage renders correctly through r600vk; ~580 FPS in the guest after batching.
- Debug env: R600VK_TRACE=1 (per-draw log + shader disassembly), R600VK_VALIDATION=1, R600VK_DUMP_DIR/_MAX (PPM of CB0 after each draw),
  R600VK_CAPTURE_DIR/_MAX/_RANGE=a-b (draw + referenced memory) replayed by `tests/vk/r600vk-replay cap.r6cap [out.ppm] [-nocull -nodepth -n100 -sync]`.
- Hardware facts learned: SET_RESOURCE stride 0x1c; Mesa vertex buffers are FS resources 320+n (VS 160+n are CB views); kcache size regs are
  in 256-byte units; PA_CL_VTE_CNTL.W0_FMT=1 means a normal w; Mesa's rect clears use an identity viewport with window-pixel
  coordinates (needs the guard band: DrawInfo.clip_inv / key.guard_band, viewport scaled by K); RECTLIST fourth vertex = a + b - pivot with
  the pivot opposite the longest side (EXA and Mesa use different vertex orders); R6xx has no VGT_GS_MAX_VERT_OUT; read-back staging
  must be CACHED host memory (write-combined memory made CPU read-back 100x slower).
- Batching: draws are recorded into one open command buffer; submitted at sync/flush/wait_idle/copy/fill/blit/scanout/write-back, when
  the upload arena is half full, or after 1500 draws. Small (<=16 KiB) constant/vertex buffers are snapshotted at draw time; larger VRAM
  buffers are read in place at execution time.
- 2D tiling geometry follows the kernel's R6xx alignment (pitch 8*nbanks, height 8*npipes); the XOR swizzle itself is a guess.
- Textures: 1D/2D/3D/cube/array, mip chains (libdrm layout), 8888 swap variants via byte permutation. Not yet: depth/stencil textures,
  MSAA, rendering into 3D slices / array layers (CB_COLOR_VIEW), compute-based tiling.


## Lion / SL debugging findings (2026-12)

Debug switches (all `R600VK_*` env): `TRACE`, `STATS`, `VALIDATION`, `NOCACHE`, `NOBATCH`, `NOMERGE`, `NO_GPU_TILE`,
`NO_ALIAS_RELOAD`, `NO_CLIPRECT`, `CLIP_WINOFF`, `NO_VBOUND`, `DBG=<mask>` (1 nocull, 2 nodepth, 4 nobias, 8 flip front,
16 depth clamp, 32 nostencil), `BIGLOG` (draw histogram), capture family: `CAPTURE_DIR` + one of `CB=WxH[,skip]`, `SC=WxH`,
`PS=addr`, `TEX=WxH`, `RANGE`, `CLIP=skip`, `FAIL=1`, `MINIDX=n`, `REGION=x0,y0,x1,y1` (+`SKIP`, `MAX`), `TEXADDR=addr`;
`DUMP_PRESENT=dir` (+`DUMP_MAX` ring size) writes the *GPU image* of the target (and texture 0) of every full-screen
1280x800 draw as PPM (capture files are VRAM snapshots and miss GPU-resident data!).

Root causes found (all fixed): Apple cliprect fields carry junk in bit 14 (decode 14 bits); Apple streams vertices and
constants through one dynamic VRAM buffer the CPU rewrites after each draw (snapshot at draw time, vertex ranges bounded by
`draw_vertex_bound` only for fetch-shader VS attributes, never for pixel-shader fetches); texture uploads read VRAM at batch
execution (now snapshotted); QUADSTRIP index expansion overflowed its buffer (3n indices, was sized 1.5n); MSAA resolve is a
prim-type-0 draw with CB special op 7 (done as vkCmdCopyImage CB0->CB1); unbounded CB_COLOR_SIZE targets take their extent
from the draw's vertex bbox (or VS constants C0..C3) when scissor/viewport are unusable.

Open: Lion menu-bar status items (clock etc., x1070-1270,y0-22) render as white/black fragments. Identical with all
optimisations off. No draw has a scissor/cliprect cell in that region; frames are built by ~40 sampled 256x256/256x36 window
tiles into a 1280x800 compose buffer, then a full-screen premultiplied-alpha layer (blend 0x25010501), then the cliprect
(0xaaaa) present copy. The 256x36 tiles are window chrome (grey 0xec + black bottom line), not the menu bar, so that suspicion
was wrong. Use `R600VK_DUMP_PRESENT` (+`DUMP_TEX36` for 256x36 textures) to look at GPU-resident images; still to find: which
sampled surface carries the menu-bar items. Menu bar absence after `killall SystemUIServer` is a separate (unexplained) effect.


## Recipe: OpenArena 0.8.8 on SL/Lion (what the numbers in the logs were measured with)

Binary: official `openarena-0.8.8.zip` (SourceForge `downloads.sourceforge.net/project/oarena/openarena-0.8.8.zip`), universal
`OpenArena.app/Contents/MacOS/openarena.ub` + `baseoa/*.pk3` packed into `guest/work/apps/oa.tar.gz` (tar paths `oa/OpenArena.app/...`,
MacOS/* mode 755; build script: see git history of this section - a 20-line python zipfile->tarfile loop).

    cmd='chmod +x ~/oa/OpenArena.app/Contents/MacOS/*; open ~/oa/OpenArena.app --args +set r_fullscreen 0 +set r_mode -1
         +set r_customwidth 1024 +set r_customheight 640 +set s_initsound 0 +set com_introPlayed 1 +set cg_drawfps 1
         +devmap oa_dm1 +addbot sarge 3 +addbot grunt 3 +addbot major 3; sleep 70'
    PUSH_TAR=guest/work/apps/oa.tar.gz EXTRA_CMDS="$cmd" SETTLE=40 R600VK_STATS=1 guest/mac/collect.sh sl 1
    (under: systemd-run --user --scope -p MemoryMax=8G -p MemorySwapMax=0 --unit=vulkan-x ...)

FPS = the `cg_drawfps` counter in the top-right of `screen.png` (final screenshot, ~70 s after launch; bots keep playing, no
timedemo). Draw/writeback statistics: `R600VK_STATS=1` -> `STATS ...` lines in qemu.log. `R600_DEVPROPS=,fence_wb=off` appends
device properties to `-device r600` (guest/mac/run.sh). Lion: same with `collect.sh lion 1`.


## Xonotic (DarkPlaces GLSL) on SL: findings, tools, perf (2026-12-15)

Recipe: `guest/mac/collect.sh sl 1` with `PUSH_TAR=guest/work/apps/xon.tar.gz` and
`EXTRA_CMDS='open ~/Xonotic/Xonotic.app --args -basedir /Users/kiloscale/Xonotic +vid_fullscreen 0 +vid_width 1024 +vid_height 640 +vid_desktopfullscreen 0 +snd_initialize 0 +cl_showfps 1 +cl_allow_uidtracking 0 +cl_allow_uid2name 0 +skill 3 +bot_number 3 +map afterslime; sleep 100'`.

### What was fixed in the renderer
* S3TC/RGTC (hw fmt 49..53) textures: native `VK_FORMAT_BC1..BC5` upload (blocks de-tiled per level/face into a packed
  buffer, `bc_native_upload`, key flag `RV_SURF_BCNATIVE`); CPU RGBA8 decode kept as fallback (`R600VK_BC_CPU=1`).
  The key carries a sampled content fingerprint (`tag`) and the compressed extent (`src_bytes`).
* `RV_MAX_SURFS` 1024 (hundreds of live textures), upload arena 128 MiB.
* Position invariance: `gl_Position` Invariant + NoContraction on VS/GS FMul/FAdd/FSub (translator `fop2`);
  depth EQUAL is no longer approximated (`R600VK_EQUAL_AS_LEQUAL` / `_AS_ALWAYS` are experiments only).
* Vertex snapshots only cover `[min,max]` of the vertex ids the draw uses (the stream address is biased by `min*stride`);
  `R600VK_NO_VMIN=1` disables.  Shader cache validation reads each program once (merged chunks).
* Perf (steady state in game): 400 us/draw -> ~55 us/draw (vertex snapshot of whole streams was ~215 us/draw).

### The remaining Xonotic artefact (noise slabs / thin slivers / black shapes) is NOT a renderer bug
* Deterministic per camera view; same on Lion.  Offline repro: `guest/work/xon-noise-cap/cap133.r6cap`
  (`r600vk-replay cap133.r6cap out.ppm -pipes=4`).
* The VS/PS pair is fine (shader agent evaluated them on a CPU model); the VBO the draw reads (6 streams, 80 B/vertex x
  190280 vertices at VRAM 0x2f68000..0x3dec000) contains foreign data in arrays 1..5.  R600_WATCH shows one CPU/BAR0 write
  of the region at startup, no CP_DMA/DMA-ring/stream-out writers, HDP windows elsewhere; investigation continues in the device.
* Ruled out by A/B: batching, surface cache, mips, BC native vs CPU decode, aniso, depth EQUAL, index decoding, arena exhaustion.

### Debug switches added
`R600VK_DEVICE=<idx|name>` (device pick, printed), `R600VK_TEXKILL=<mask>` (replace sampled textures by a transparent dummy),
`R600VK_NOMIP`, `R600VK_IMMLOG`, `R600VK_SOLOG`, `R600VK_WBLOG` (every surface writeback with key/draw), `R600VK_GEOLOG`
(first vertex/index data of draws with >= 300 indices), `R600VK_VTXFMTLOG`, `R600VK_DUMP_BC=dir` (+`_CUBE`), `R600VK_BCLOG`,
`R600VK_DUMPCB=dir` (+`_SKIP`; window RT after each draw, log lines carry pshash/vshash), `R600VK_CAPTURE_WITH_DUMP=<min idx>`
with `_AT/_LEN/_PSHASH` (capture draws found through DUMPCB), `R600VK_CAPTURE_CB=WxH` (H=0: any height), `R600VK_STATS`
now also prints `PROF us/draw` per draw_inner phase (cumulative averages; subtract successive lines for steady state).
`r600vk-replay`: `-tex=addr:w:h:pitch:mode:out.ppm` dumps a texture from the captured VRAM; `-fillrt` is bounded by the RT blob.
`R600_SHADER_DUMP=dir` writes `.r6sd`; the hash is exported per draw (`rv->cur_vs_hash/cur_ps_hash`).


### Xonotic VBO corruption: root cause and fix (2026-12-15)
Apple uploads buffers as a RECTLIST copy draw: pixel shader `SAMPLE t0` from a GART staging texture (declared 8192x8192 RGBA32F,
linear, `normalized` coordinates) into a linear RGBA32F render target of pitch 8192 px whose CB_COLOR_SIZE is "unbounded"
(0x3fffffff); the VBO is the RT (8192x116 = 15.2 MB).  `get_texture_real` bounded such gigantic linear textures to the RT's
rows (116), which silently changes the meaning of normalized t -> every row of the copy sampled row ~0.  Fix: DrawInfo v7
`tex_vscale_m1[stage][tex]` (declared height / created height - 1) and the translator multiplies normalized 2D t by it.
Second bug: `vtx_bbox()` read the draw's vertex resource positions even when the draw has no fetch shader (VS takes its corners
from constants indexed by vertex id) -> run-to-run RT height 1 vs 116; now constants are used when `SQ_PGM_START_FS == 0`.
Debug aids used: `R600VK_COPYCHECK=<N>` (log staging source values / RT extent registers of linear copy draws), `R600VK_VBOLOG`
(first VRAM values of big vertex streams at use), `R600VK_WBLOG`, `REPLAY_RTDUMP=file REPLAY_RTLEN=bytes` (replay: dump VRAM at the
RT base after the draw), capture of GART textures (first 64 MiB, bpp from the format), `R600VK_CAPTURE_BLEND=<CB_BLEND0_CONTROL>`,
`R600VK_DUMPCB_DIM=WxH`, `R600VK_DUMPCB_CROP=x,y,w,h` (only dump a window of the target, only when it changed).

### Lion menu-bar status items (still open)
The menu bar only exists while an application is frontmost (plain desktop run: no bar).  With Chess: the compose target's bar
region is built by the last draws of a frame (ps blend 0x25010501 premultiplied layers); status items come out as white boxes with
black glyph fragments.  `DUMPCB_CROP` shows the target flipping between black/white/grey tile fills before the final bar.

Update (menu bar): `R600VK_CAPTURE_RECT=x0,y0,x1,y1` (+`_TEXMAXW`, `_TEXFMT`; blend filter `R600VK_CAPTURE_BLEND`) captures the
RECTLIST draws whose VS-constant corner box touches a screen window.  The bar item draw samples a small RGBA8 texture
(e.g. 46x22, 2D_TILED_THIN1, pitch 64, VRAM, written ONCE by the CPU through BAR0 - R600_WATCH shows a single 4-page write, no
renderer writeback).  Decoding that VRAM blob with the GB_TILING_CONFIG tiler gives a coherent gradient+glyph image with white
boxes: the composite on screen shows exactly what the texture holds, so the garbling is in the texture bytes the guest wrote
(CPU->tiled-texture path: HDP aperture / CPU-side tiling / missed later partial writes) and not in sampling or blending.
The A8 window-shadow atlases (55x63 FMT_8 tiled, dst_sel 000X) decode cleanly with the same tiler.  `r600vk-replay -texb=`
dumps any bpp via the tiler, `-tex=` 4-byte textures.


### Core Image / Quartz Composer on SL (2026-12-15) - status
* QC compositions (Arabesque, Shell, Spectrum, RSS Visualizer, Word of the Day) render correctly offscreen (QCRenderer via PyObjC) and as
  screen savers when the prefs use `moduleDict ... type 1` (type 0 = .saver bundle -> "can't load bundle .qtz"); not a GPU rejection.
* CIFilter chains rendered through a CGL CIContext match the software renderer (mean abs diff 0.05-0.5, 34 filters).
* OPEN: fullscreen NSOpenGLView + CIContext drawing (guest/work/ci/ci2.py, run_ci.sh) shows banded garbage.  Chain: one CI draw X
  (prim19, VS = plain 4x4 matrix multiply, constants KC0=(640,400,..), KC1..4 = identity, vertices in window coords 0..1280 x 0..800,
  PA_CL_VTE_CNTL=0x43f, VPORT 640/640/-400/400) is the only draw into a 1280x800 FBO; it covers only NDC[0,1]^2 (top-right quadrant) in our
  renderer, the rest of the FBO keeps stale VRAM bytes (an older 16F CI intermediate, already written back), and the FBO is copied 1:1 to the screen.
  Verified NOT the cause: PS translation (shader agent, CPU model), device state (R600_DRAWCSV/REGWATCH/GARTWATCH: no lost LOAD_CONTEXT_REG, no
  late constant writes), tiling of the sampled 16F textures, writeback/alias ordering (R600VK_ALIASLOG), kcache CF decode (CB15 mode LOCK_1 addr 0).
  Tools: R600VK_CAPTURE_KC15=<KC0.x> (+ follow-up draws reading that target), R600VK_CAPTURE_PSMIN, R600VK_ALIASLOG, `CAPTURE ... device_draw=N` log lines
  (r600_draw.draw_serial, device sets it) to join with the device's R600_DRAWCSV.
