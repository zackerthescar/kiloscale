# R600/R700 shader ISA notes (src/isa)

Owner: shader agent.  Library: `src/isa/` (decoder, disassembler, SPIR-V translator), tests: `tests/isa/`.

## Encodings (verified against Mesa `r600_sq.h`/`r600_asm.c` and real xf86-video-ati shaders)

* Program = array of 64-bit CF words. **CF/JUMP/CALL/LOOP addresses are CF indices (qwords)**; ALU/fetch clause
  addresses are qwords from the program base too. Fetch shader (called by `CF_CALL_FS`) is a separate program.
* CF word1: `POP_COUNT[2:0] CF_CONST[7:3] COND[9:8] COUNT[12:10] CALL_COUNT[18:13] COUNT_3[19] EOP[21] VPM[22]
  INST[29:23] WQM[30] BARRIER[31]`. ALU CF: inst field is 4 bits at [29:26] (8..15) -> detect by `inst7 >= 0x40`.
  ALU CF word0: `ADDR[21:0] KCACHE_BANK0[25:22] KCACHE_BANK1[29:26] KCACHE_MODE0[31:30]`,
  word1: `MODE1[1:0] ADDR0[9:2] ADDR1[17:10] COUNT-1[24:18]`. Fetch CF count = field+1 (4 bits incl. bit 19).
* ALU: `word0: SRC0_SEL[8:0] REL[9] CHAN[11:10] NEG[12] SRC1_SEL[21:13] REL[22] CHAN[24:23] NEG[25] INDEX_MODE[28:26]
  PRED_SEL[30:29] LAST[31]`; `word1 (OP2): SRC0_ABS SRC1_ABS UPDATE_EXEC UPDATE_PRED WRITE_MASK FOG_MERGE OMOD[7:6]
  INST[17:8]`, `(OP3): SRC2_SEL[8:0] REL CHAN[11:10] NEG INST[17:13]`; common `BANK_SWIZZLE[20:18] DST_GPR[27:21] DST_REL[28]
  DST_CHAN[30:29] CLAMP[31]`. OP3 iff word1[17:15] != 0.
* Source selects on R6xx/R7xx: 0..123 GPR, 124..127 clause temps T0..T3, 128..159 kcache set 0, 160..191 set 1,
  **256..511 constant file** (Evergreen moved it to 512+), 248..255 inline constants (0,1,1i,-1i,0.5,literal,PV,PS).
  kcache const index = `kc.addr*16 + (sel & 31)`, bank = `kc.bank`.
* Literals follow the group (padded to qword), channel = SRC.chan.
* Slot assignment inside a group: slot = dst_chan, except trans-only ops and a last instruction whose slot is taken -> t.
* `INDEX_MODE`: 0..3 AR.x/y/z/w, 4 = loop index AL.

## Control flow model (translator)

The CF program is walked linearly at translation time. State: `act` (exec mask), `pred`, stack depth is static
(structured CF). `ALU_PUSH_BEFORE/PUSH` save `act` on a (static-depth) stack, `POP/ALU_POP*_AFTER` restore, `ELSE` =
`act = stack_top && !act`, `JUMP` (cond ACTIVE) is a no-op (the wave-level shortcut has no per-invocation meaning).
JUMP/CALL with BOOL/NOT_BOOL conditions read `bool_const` from DrawInfo and become real (uniform) SPIR-V branches.
Loops become SPIR-V loops: `act` is forced true at the top of each iteration, `LOOP_BREAK/CONTINUE` are conditional
branches on `act`; counted loops (`LOOP_START`, `_NO_AL`) use `loop_const[cf_const] = {count, init, inc}`, DX10
loops are unbounded (capped at 65536 iterations). Writes are done with `select(exec, new, old)` so that texture
fetches (implicit derivatives) execute for helper/inactive invocations like on hardware. KILL ops -> `OpDemoteToHelperInvocation`.

## Translator contract summary

* Push constant `{uint64 draw_info}`; everything else via `PhysicalStorageBuffer` loads (`OpConvertUToPtr`), guarded:
  unbound/out-of-range reads yield 0 (no fault). Needs `Int64`, `PhysicalStorageBufferAddresses`, `ImageQuery`, `Sampled1D`,
  `DemoteToHelperInvocation` (SPIR-V 1.6).
* VS: R0.x = `VertexIndex`, R0.w = `InstanceIndex`. `CALL_FS` inlines the fetch shader; VTX buffer_id 160+n -> `DrawInfo.stage[VS].vtx[n]`,
  index = GPR[src].x, address = base + idx*stride + offset; formats: 8/16/32 (+float, norm/int/scaled, signed), 10_10_10_2.
  Not yet: 2_10_10_10, 5_6_5, 24_8, packed floats, endian swap, `USE_CONST_FIELDS` (assumed 4xfloat32, warning).
* VS exports: POS 60 -> `gl_Position` (z converted `(z+w)/2` when `PA_CL_CLIP_CNTL.DX_CLIP_SPACE_DEF==0`, GL clip space),
  61 -> PointSize (if `PA_CL_VS_OUT_CNTL.USE_VTX_POINT_SIZE`), 62/63 -> ClipDistance[0..7]; PARAM n -> `Location n`.
  **Renderer note:** with GL clip-space the Vulkan viewport depth range must be `[zo - zs, zo + zs]`; with DX clip space `[zo, zo + zs]`.
* PS inputs: `SPI_PS_IN_CONTROL_0.NUM_INTERP` GPRs 0..n-1 get varying `Location = loc(SPI_PS_INPUT_CNTL_i.SEMANTIC)` (flat/centroid/linear decorations
  from the cntl word; `vs_loc_identity` or `vs_param_loc[]` maps semantic -> VS param); `POSITION_ENA/ADDR` = FragCoord (x,y,z,1/w);
  `FRONT_FACE_*` = +-1.0 (or ~0/0 with ALL_BITS) in the given GPR channel. Param-gen/fog/pixel-index not implemented.
* PS exports: PIXEL 0..7 -> `Location n` vec4 (float/sint/uint by `color_export_type`), PIXEL 61 -> FragDepth (x channel).
* Textures: set 0, bindings assigned in order of first use (texture then sampler), reported in `out->bindings[]`. Coordinates:
  `coord_type` 0 (unnormalized) is divided by `textureSize(0)`; cube = `(s',t',face)` produced by the `CUBE` ALU op convention
  (`sc/(2|ma|)+1.5`), inverted back to a direction vector; shadow compare value in coordinate .w.

## Key fields added after review with the vulkan agent
* `pa_cl_vte_cntl` (VTX_XY/Z/W0_FMT) + `DrawInfo.viewport_xform`: pre-divided (window-coordinate) VS outputs are converted to Vulkan clip space.
  **W0_FMT=1 means the incoming w is a normal clip w** (Mesa GL: vte=0x43f, position left unchanged); W0_FMT=0 means w is already 1/w (EXA window-space). Regression: `VS clip-space position ... 0x43f`.
* `first_binding` / `descriptor_set`: disjoint descriptor numbering for VS and PS.
* `sx_alpha_test_control`: fixed-function alpha test implemented in the PS (`DrawInfo.alpha_ref`, demote).
* `use_spi_vs_out_id` + `spi_vs_out_id[10]`: PS input semantic -> VS param mapping straight from the SPI registers; unmatched inputs use `DEFAULT_VAL`;
  `PT_SPRITE_TEX` inputs read `PointCoord`.
* Shaders use `ExecutionMode SignedZeroInfNanPreserve 32` (device must report `shaderSignedZeroInfNanPreserveFloat32`).
* VS texture fetches have no derivatives: implicit-lod samples are emitted as `Lod 0` (bias folded into lod).

## Capture / replay / cache
* `r600isa_cache_hash()` (canonical key words + program dwords), `r600isa_program_extent()` (dwords referenced by the reachable CF graph),
  `r600isa_dump_to_dir()` writes `<dir>/<ps|vs>_<hash>.r6sd` (device calls it when `R600_SHADER_DUMP=dir`).
  Format: magic `R6SD`, `R600ISA_KEY_VERSION`, packed key words, main program dwords, fetch-shader dwords.
* R700 coverage: `isa-exec-gpu` runs every case for R600, RV630 and RV770 keys (slot tables differ: shifts/MUL_LIT-class ops legal in vector slots on R700 -> `test_r700_slots`).
* `tests/isa/r600isa_replay.c` (`r600isa-replay [-d] [-v spirv-val] [-o dir] *.r6sd`); dumps copied to `tests/isa/dumps/` run as the `isa-replay-dumps` meson test.

## Other translator notes
* Vertex fetches with `USE_CONST_FIELDS` take their format from `key->vtx_fmt[buffer_id-160]` (shader structure depends on it).
* Sampler bindings carry `compare` (SAMPLE_C*): VkSampler needs compareEnable + the DEPTH_COMPARE_FUNCTION op.
* `MEM_STREAMn` (R6xx transform feedback) = guarded PSB stores from the VS into `DrawInfo.so_buf[n]` (R600_DRAWINFO_VERSION >= 3):
  dword at `addr + (VertexIndex - base_vertex) * stride + (array_base + comp) * 4`. Needs `vertexPipelineStoresAndAtomics`.
* `MUL_LIT` follows the D3D LIT helper contract (src0 * clamp(src1,-128,128), -FLT_MAX when src2 <= 0).
* GPR reads are cached per basic block (SSA), writes still go to the Function-scope array.
* **Geometry shaders** (R6xx ring model, implemented): `R600ISA_STAGE_ES` = vertex-type program whose `MEM_RING` writes (array_base/4 = ring slot)
  become Vulkan VS outputs `Location = slot`. `R600ISA_STAGE_GS` = the GS program (+ the *copy shader*, read as `R600ISA_PROG_COPY`):
  ring `VFETCH` (fetch_type NO_INDEX_OFFSET, buffer 17) become `Input[slot][vertex]` array reads (R0.x,R0.y,R0.w,R1.x,R1.y,R1.z are preloaded with the input-vertex
  indices 0..5, R0.z = PrimitiveID), `MEM_RING` writes go to a staging array, `EMIT_VERTEX` copies the staging array to the outputs described by the
  copy shader (its fetches map ring slots to GPRs, its POS/PARAM/clip exports define output locations -> `out->vs_param_mask`) and emits; `CUT_VERTEX` = EndPrimitive.
  Only vertex stream 0. DrawInfo stage for ES = VS, for GS = GS. key.gs_in_prim/gs_out_prim/gs_max_vertices come from VGT registers.
* **Resource ids** are stage-relative; Mesa puts constant buffers at 0..17 (0..14 user, 15 info, 16 LDS info, 17 GS ring) and textures at 18+;
  key->tex[] is indexed by that id (R600ISA_MAX_TEX = 64). Indirect constant-buffer reads (`VFETCH` NO_INDEX_OFFSET, buffer_id < 15) are served from DrawInfo kcache[bank].
* **Buffer textures** (Mesa R6xx): `VFETCH`, `fetch_type NO_INDEX_OFFSET`, `buffer_id = 18 + unit`, `USE_CONST_FIELDS`; the element format comes from
  `key->tex[id].buf_fmt` (dim must be `R600ISA_DIM_BUFFER`), data from `DrawInfo.stage[s].vtx[(R600_NUM_VTX_RES >= 32 ? 16 : 0) + unit]`. Texture-buffer sizes/format masks are
  read by the shader itself from driver constant buffer 15 (ordinary kcache reads). `GET_BUFFER_RESINFO` and `SET_TEXTURE_OFFSETS` are Evergreen-only (not in Mesa's R6xx/R7xx tables) and are not implemented.
* **SEMANTIC fetch**: resolves through `key->vtx_semantic[n]` (SQ_VTX_SEMANTIC_n, low byte = semantic id); resource n, destination GPR n (hardware pairing approximated; warning emitted).
* `GET_COMP_TEX_LOD` (`GET_LOD`, op 6) = `OpImageQueryLod` -> (clamped lod, unclamped lod, 0, 0).
* Precision/edge semantics: legacy `MAX/MIN` = `a > b ? a : b` (NaN in either operand -> b), `*_DX10` = IEEE (NaN operand ignored); `FLT_TO_INT/UINT` truncate and saturate, NaN -> 0;
  `RECIPSQRT_CLAMPED/FF` use |x|, `RECIPSQRT_IEEE`/`SQRT_IEEE` of negatives = NaN; `RECIP_CLAMPED/LOG_CLAMPED` clamp to +-FLT_MAX; `SET*_DX10`/INT/UINT produce all-ones;
  `SIN/COS` take radians on R600/RV6xx and *revolutions* on R7xx (Mesa tgsi_setup_trig); `key->flush_denorms` adds `DenormFlushToZero` (device needs shaderDenormFlushToZeroFloat32).
  All covered by `test_edge_semantics` on the GPU.
* **Scratch** (register spills / indirect temp arrays): R6xx `MEM_SCRATCH` CF with type WRITE/WRITE_IND/READ/READ_IND, R7xx `MEM_SCRATCH` writes + `READ_SCRATCH`
  (MEM_RD fetch, mem_inst 2). Implemented as a per-invocation Function array (`key->scratch_dwords`, default 1024 dwords), vec4 granularity, indexed access clamped to the array size.
  No DrawInfo involvement (the hardware scratch ring is per-thread, so a private array is semantically identical).
* **Async translation:** `r600isa_translate_start/job_done/job_finish` snapshot the programs on the caller thread (reader never runs on the worker), translate on a thread.
* **Performance:** translation is a few microseconds for real shaders (kmscube VS, 134 dw: 0.035 ms) and 0.55 ms for a synthetic 2000-group (16k dw) shader, 2.1 ms for 8000 groups
  (`tests/isa/bench_translate.c`); the SPIR-V constant/type cache is a hash table. The Vulkan driver's SPIR-V compile dominates, not the translator.
* Not implemented: `MEM_EXPORT` (R7xx memory export: no known graphics user and no DrawInfo export-buffer definition), GS vertex streams > 0 (MEM_RING1..3 / stream
  select are Evergreen-only; R6xx has one GS stream), 64-bit float ALU (RV770 DP ops).

## Semantic decisions needing hardware confirmation (flagged)
* `CUBE` returns `(t, s, 2*major, face)` (GL face table: +X -X +Y -Y +Z -Z = 0..5, sc/tc per GL spec); cube fetches read `(s', t', face)` from
  coordinate channels 0/1/2 (Mesa routes CUBE results through src_sel (y, x, w, z)); the translator inverts `s' = sc/(2|ma|) + 1.5` back to a direction vector.
* `PRED_SET*` result value (0.0 when predicate true) and `PRED_SET_{POP,CLR,RESTORE}` are approximations.
* `MOVA` rounds to nearest even then clamps to [-256, 255].
* Face/fragcoord GPR layout of PS inputs follows `SPI_PS_IN_CONTROL_*` ADDR fields; interpolants occupy GPR 0..NUM_INTERP-1.
* Texture LOD bias field, offsets in half-texel units (`offset/2` applied).

## Test inputs
`tests/isa/xf86_shaders.inc` was generated by compiling xf86-video-ati `r600_shader.c` (hand-written EXA shaders) and dumping the dwords.
`tests/isa/test_exec.c` assembles small shaders (tests/isa/r600asm.h) and runs them on the host GPU through `tests/isa/vkrun.c`.
