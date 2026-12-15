/*
 * KiloScale R600/R700 shader ISA: decoder, disassembler and SPIR-V translator.
 *
 * QEMU independent (no QEMU headers).  Owner: shader agent.
 *
 * Copyright (c) 2026 KiloScale contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Programs are addressed like the hardware does: a CF (control flow) program is an array of
 * 64-bit words ("CF index" = qword index from the start of the program); clause addresses in CF
 * words are qword indices relative to the same program base.  Programs are fetched through a
 * resolver callback because their length is not known in advance.
 */
#ifndef R600ISA_H
#define R600ISA_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include "r600_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------------------------
 * Encodings
 * ------------------------------------------------------------------------------------------- */

typedef enum r600isa_prog_id {
    R600ISA_PROG_MAIN = 0,      /* shader at SQ_PGM_START_{PS,VS,GS,ES} */
    R600ISA_PROG_FETCH = 1,     /* fetch shader at SQ_PGM_START_FS (called by CF_CALL_FS) */
    R600ISA_PROG_COPY = 2,      /* GS only: the GS copy shader (a VS-type program at SQ_PGM_START_VS while a GS is active) */
} r600isa_prog_id;

/* CF opcode values.  Generic CF ops use the hardware value (R600/R700); ALU CF ops are
 * 0x100 | hw_alu_inst (they share encoding space with the generic ones). */
typedef enum r600isa_cf_op {
    R600ISA_CF_NOP = 0x00, R600ISA_CF_TEX = 0x01, R600ISA_CF_VTX = 0x02, R600ISA_CF_VTX_TC = 0x03,
    R600ISA_CF_LOOP_START = 0x04, R600ISA_CF_LOOP_END = 0x05, R600ISA_CF_LOOP_START_DX10 = 0x06,
    R600ISA_CF_LOOP_START_NO_AL = 0x07, R600ISA_CF_LOOP_CONTINUE = 0x08, R600ISA_CF_LOOP_BREAK = 0x09,
    R600ISA_CF_JUMP = 0x0a, R600ISA_CF_PUSH = 0x0b, R600ISA_CF_PUSH_ELSE = 0x0c, R600ISA_CF_ELSE = 0x0d,
    R600ISA_CF_POP = 0x0e, R600ISA_CF_POP_JUMP = 0x0f, R600ISA_CF_POP_PUSH = 0x10,
    R600ISA_CF_POP_PUSH_ELSE = 0x11, R600ISA_CF_CALL = 0x12, R600ISA_CF_CALL_FS = 0x13,
    R600ISA_CF_RET = 0x14, R600ISA_CF_EMIT_VERTEX = 0x15, R600ISA_CF_EMIT_CUT_VERTEX = 0x16,
    R600ISA_CF_CUT_VERTEX = 0x17, R600ISA_CF_KILL = 0x18, R600ISA_CF_END_PROGRAM = 0x19,
    R600ISA_CF_WAIT_ACK = 0x1a, R600ISA_CF_TEX_ACK = 0x1b, R600ISA_CF_VTX_ACK = 0x1c,
    R600ISA_CF_VTX_TC_ACK = 0x1d,
    R600ISA_CF_MEM_STREAM0 = 0x20, R600ISA_CF_MEM_STREAM1 = 0x21, R600ISA_CF_MEM_STREAM2 = 0x22,
    R600ISA_CF_MEM_STREAM3 = 0x23, R600ISA_CF_MEM_SCRATCH = 0x24, R600ISA_CF_MEM_REDUCT = 0x25,
    R600ISA_CF_MEM_RING = 0x26, R600ISA_CF_EXPORT = 0x27, R600ISA_CF_EXPORT_DONE = 0x28,
    R600ISA_CF_MEM_EXPORT = 0x3a,
    R600ISA_CF_ALU = 0x108, R600ISA_CF_ALU_PUSH_BEFORE = 0x109, R600ISA_CF_ALU_POP_AFTER = 0x10a,
    R600ISA_CF_ALU_POP2_AFTER = 0x10b, R600ISA_CF_ALU_CONTINUE = 0x10d, R600ISA_CF_ALU_BREAK = 0x10e,
    R600ISA_CF_ALU_ELSE_AFTER = 0x10f,
    R600ISA_CF_UNKNOWN = 0x1ff,
} r600isa_cf_op;

typedef enum r600isa_cf_class {
    R600ISA_CFC_MISC, R600ISA_CFC_ALU, R600ISA_CFC_FETCH, R600ISA_CFC_EXPORT, R600ISA_CFC_MEM,
    R600ISA_CFC_FLOW, R600ISA_CFC_LOOP, R600ISA_CFC_CALL,
} r600isa_cf_class;

typedef enum r600isa_export_type { R600ISA_EXP_PIXEL = 0, R600ISA_EXP_POS = 1, R600ISA_EXP_PARAM = 2 } r600isa_export_type;

typedef enum r600isa_cond { R600ISA_COND_ACTIVE = 0, R600ISA_COND_FALSE = 1, R600ISA_COND_BOOL = 2, R600ISA_COND_NOT_BOOL = 3 } r600isa_cond;

typedef struct r600isa_kcache {
    uint8_t mode;   /* 0 = not used, 1 = LOCK_1 (one 16-const line), 2 = LOCK_2, 3 = LOCK_LOOP */
    uint8_t bank;   /* constant buffer index 0..15 */
    uint16_t addr;  /* start line (16 consts = 256 bytes per line... in units of 16 vec4) */
} r600isa_kcache;

typedef struct r600isa_cf {
    uint32_t index;         /* CF index (qword) of this instruction */
    uint32_t w0, w1;        /* raw words */
    uint16_t op;            /* r600isa_cf_op */
    uint8_t cls;            /* r600isa_cf_class */
    /* generic / flow */
    uint32_t addr;          /* CF index target (flow/loop/call) or clause qword address (alu/fetch) */
    uint8_t pop_count;
    uint8_t cf_const;       /* loop-const / bool-const index */
    uint8_t cond;           /* r600isa_cond */
    uint8_t call_count;
    uint16_t count;         /* ALU: number of qwords in clause; fetch: number of fetch instructions */
    bool eop, vpm, wqm, barrier;
    /* ALU clause */
    r600isa_kcache kcache[2];
    bool uses_waterfall;
    /* export / mem write */
    uint8_t exp_type;       /* r600isa_export_type (EXPORT*), or MEM type */
    uint16_t array_base;
    uint8_t rw_gpr; bool rw_rel; uint8_t index_gpr; uint8_t elem_size; uint8_t burst_count;  /* burst_count = number of exports (1..16) */
    uint8_t sel[4];         /* export swizzle: 0-3 xyzw, 4 = 0.0, 5 = 1.0, 7 = masked */
    uint16_t array_size; uint8_t comp_mask;     /* MEM_* */
} r600isa_cf;

/* ALU source selects */
#define R600ISA_SRC_GPR_BASE    0
#define R600ISA_SRC_GPR_END     128     /* 124..127: clause temporaries T0..T3 */
#define R600ISA_SRC_TEMP_BASE   124
#define R600ISA_SRC_KC0_BASE    128     /* kcache set 0: 128..159 */
#define R600ISA_SRC_KC1_BASE    160
#define R600ISA_SRC_CFILE_BASE  256     /* R600/R700: constant file 256..511 (Evergreen moved it to 512) */
#define R600ISA_SRC_0           248
#define R600ISA_SRC_1           249
#define R600ISA_SRC_1_INT       250
#define R600ISA_SRC_M_1_INT     251
#define R600ISA_SRC_0_5         252
#define R600ISA_SRC_LITERAL     253
#define R600ISA_SRC_PV          254
#define R600ISA_SRC_PS          255

typedef struct r600isa_alu_info {
    const char *name;
    uint8_t nsrc;
    uint8_t opcode;
    uint8_t slots_r600;     /* R600ISA_SLOT_* mask */
    uint8_t slots_r700;
    uint32_t flags;         /* R600ISA_AF_* */
    uint8_t cc;             /* condition code: 0 E, 1 GT, 2 GE, 3 NE, 4 LT, 5 LE */
} r600isa_alu_info;

#define R600ISA_SLOT_V      1   /* vector slots x,y,z,w */
#define R600ISA_SLOT_T      2   /* transcendental slot */
#define R600ISA_SLOT_4      4   /* occupies all 4 vector slots (DOT4, CUBE, MAX4) */

#define R600ISA_AF_KILL       (1u << 0)
#define R600ISA_AF_PRED       (1u << 1)
#define R600ISA_AF_PRED_PUSH  (1u << 2)
#define R600ISA_AF_SET        (1u << 3)
#define R600ISA_AF_MOVA       (1u << 4)
#define R600ISA_AF_IEEE       (1u << 5)
#define R600ISA_AF_DX10       (1u << 6)
#define R600ISA_AF_F64        (1u << 7)
#define R600ISA_AF_CVT        (1u << 8)
#define R600ISA_AF_CMOV       (1u << 9)
#define R600ISA_AF_REPL       (1u << 10)
#define R600ISA_AF_INT_DST    (1u << 11)
#define R600ISA_AF_UINT_DST   (1u << 12)
#define R600ISA_AF_INT_CMP    (1u << 13)
#define R600ISA_AF_UINT_CMP   (1u << 14)

typedef struct r600isa_alu_src {
    uint16_t sel;
    uint8_t chan;
    bool rel, neg, abs;
    uint32_t literal;       /* value if sel == LITERAL */
} r600isa_alu_src;

typedef struct r600isa_alu {
    const r600isa_alu_info *info;   /* NULL if the opcode is unknown */
    bool is_op3;
    uint8_t opcode;         /* raw hw opcode */
    uint8_t slot;           /* 0..3 = x,y,z,w ; 4 = trans */
    r600isa_alu_src src[3];
    uint8_t dst_gpr, dst_chan;
    bool dst_rel, clamp, write_mask;
    uint8_t omod;           /* 0 off, 1 *2, 2 *4, 3 /2 */
    bool update_exec, update_pred;
    uint8_t pred_sel;       /* 0 = off, 2 = execute if pred false, 3 = execute if pred true */
    uint8_t index_mode, bank_swizzle;
    bool last, fog_merge;
} r600isa_alu;

typedef struct r600isa_alu_group {
    uint8_t n;
    r600isa_alu alu[5];
    uint32_t literal[4];
    uint8_t nlit;
    uint32_t ndw;           /* dwords consumed incl. literals */
} r600isa_alu_group;

typedef struct r600isa_tex {
    const char *name;       /* e.g. "SAMPLE" */
    uint8_t op;             /* hardware TEX inst */
    uint8_t inst_mod;
    uint8_t resource_id, sampler_id;
    uint8_t src_gpr; bool src_rel;
    uint8_t dst_gpr; bool dst_rel;
    uint8_t dst_sel[4];     /* 0-3 xyzw, 4 = 0, 5 = 1, 7 = mask */
    uint8_t src_sel[4];     /* 0-3 xyzw, 4 = 0, 5 = 1 */
    uint8_t coord_type[4];  /* 1 = normalized, 0 = unnormalized */
    int8_t offset[3];       /* signed 5 bit, units of half texel */
    int8_t lod_bias;        /* signed 7 bit */
    bool alt_const, whole_quad, bc_frac_mode;
    bool valid;
} r600isa_tex;

typedef struct r600isa_vtx {
    const char *name;
    uint8_t op;             /* 0 = VFETCH, 1 = SEMFETCH */
    uint8_t fetch_type;     /* 0 vertex data, 1 instance data, 2 no index offset */
    uint8_t buffer_id;
    uint8_t src_gpr; bool src_rel;
    uint8_t src_sel_x;
    uint8_t mega_fetch_count;
    uint8_t dst_gpr; bool dst_rel;
    uint8_t dst_sel[4];
    bool use_const_fields;
    uint8_t data_format, num_format, format_comp, srf_mode;
    uint16_t offset;
    uint8_t endian_swap;
    bool mega_fetch, alt_const, const_buf_no_stride, whole_quad;
    uint8_t semantic_id;    /* SEMFETCH */
} r600isa_vtx;

/* ---------------------------------------------------------------------------------------------
 * Program reader & decoder
 * ------------------------------------------------------------------------------------------- */

/* Return a pointer to `ndw` dwords of program `prog` starting at dword offset `dword_off`
 * (valid until the translate/disassemble call returns), or NULL if unreadable. */
typedef const uint32_t *(*r600isa_read_fn)(void *user, r600isa_prog_id prog, uint32_t dword_off, uint32_t ndw);

typedef struct r600isa_reader {
    r600isa_read_fn read;
    void *user;
} r600isa_reader;

/* Convenience reader over in-memory arrays (main / fetch program). fetch may be NULL. */
typedef struct r600isa_mem_reader {
    r600isa_reader base;
    const uint32_t *dw[3]; uint32_t ndw[3];
} r600isa_mem_reader;
void r600isa_mem_reader_init(r600isa_mem_reader *r, const uint32_t *main_dw, uint32_t main_ndw,
                             const uint32_t *fs_dw, uint32_t fs_ndw);
void r600isa_mem_reader_set_copy(r600isa_mem_reader *r, const uint32_t *dw, uint32_t ndw);

/* Decode one CF instruction (2 dwords at CF index `cf_index`). 0 on success. */
int r600isa_decode_cf(r600_chip chip, const uint32_t w[2], uint32_t cf_index, r600isa_cf *out);
/* Decode one VLIW group starting at dword `dw[0]`; returns dwords consumed (>0) or <0. */
int r600isa_decode_alu_group(r600_chip chip, const uint32_t *dw, uint32_t avail, r600isa_alu_group *out);
void r600isa_decode_tex(r600_chip chip, const uint32_t w[4], r600isa_tex *out);
void r600isa_decode_vtx(r600_chip chip, const uint32_t w[4], r600isa_vtx *out);

const char *r600isa_cf_op_name(unsigned op);
bool r600isa_chip_is_r700(r600_chip chip);
const r600isa_alu_info *r600isa_alu_lookup(r600_chip chip, bool is_op3, unsigned opcode);

/* Disassembler (Mesa-like syntax). Walks the CF program from CF index 0 until END_PROGRAM/EOP;
 * clauses are read through `rd`.  Output goes to FILE (r600isa_disasm_file) or a malloc'd string. */
void r600isa_disasm_file(r600_chip chip, const r600isa_reader *rd, r600isa_prog_id prog, FILE *f);
char *r600isa_disasm(r600_chip chip, const r600isa_reader *rd, r600isa_prog_id prog);   /* free() */

/* ---------------------------------------------------------------------------------------------
 * Translation
 * ------------------------------------------------------------------------------------------- */

typedef enum r600isa_stage {
    R600ISA_STAGE_PS = 0, R600ISA_STAGE_VS = 1, R600ISA_STAGE_GS = 2,   /* matches R600_STAGE_* in r600_drawinfo.h */
    R600ISA_STAGE_ES = 3,       /* vertex-type program feeding a GS (SQ_PGM_START_ES); uses DrawInfo stage VS constants */
} r600isa_stage;

typedef enum r600isa_tex_dim {
    R600ISA_DIM_NONE = 0, R600ISA_DIM_1D, R600ISA_DIM_2D, R600ISA_DIM_3D, R600ISA_DIM_CUBE,
    R600ISA_DIM_1D_ARRAY, R600ISA_DIM_2D_ARRAY, R600ISA_DIM_2D_MSAA, R600ISA_DIM_BUFFER,
} r600isa_tex_dim;

typedef enum r600isa_tex_type { R600ISA_TEXT_FLOAT = 0, R600ISA_TEXT_SINT, R600ISA_TEXT_UINT } r600isa_tex_type;

typedef struct r600isa_tex_key {
    uint8_t dim;            /* r600isa_tex_dim; DIM_NONE = resource unused / not bound (samples 0,0,0,1) */
    uint8_t type;           /* r600isa_tex_type */
    bool depth;             /* depth/shadow format: sample with depth compare allowed */
    uint16_t buf_fmt;       /* DIM_BUFFER: element format as for vtx_fmt ([5:0] data_format [7:6] num_format [8] comp signed
                             * [9] srf_mode [11:10] endian) - used by VFETCH(USE_CONST_FIELDS) of the buffer texture */
} r600isa_tex_key;

#define R600ISA_MAX_TEX      64     /* stage-relative resource ids 0..63 (Mesa: constant buffers 0..17, textures 18+) */
#define R600ISA_MAX_PS_IN    32
#define R600ISA_MAX_VS_OUT   32

/* All state the translation depends on. Raw register values use the hardware layouts. */
typedef struct r600isa_key {
    r600_chip chip;
    r600isa_stage stage;
    /* VS */
    uint32_t pa_cl_vs_out_cntl;     /* PA_CL_VS_OUT_CNTL */
    uint32_t pa_cl_clip_cntl;       /* PA_CL_CLIP_CNTL (DX_CLIP_SPACE_DEF bit 19, ZCLIP_NEAR_DISABLE bit 26 ...) */
    /* PS input semantic -> VS PARAM (Location) mapping, in priority order:
     *  1. use_spi_vs_out_id: semantic s maps to the first VS param n whose byte in SPI_VS_OUT_ID_{n/4} == s;
     *     no match -> the input is constant (SPI_PS_INPUT_CNTL.DEFAULT_VAL)
     *  2. vs_loc_identity: Location = semantic
     *  3. vs_param_loc[semantic] (0xff = identity) */
    bool use_spi_vs_out_id;
    uint32_t spi_vs_out_id[10];     /* SPI_VS_OUT_ID_0..9 */
    uint8_t vs_param_loc[R600ISA_MAX_VS_OUT];
    bool vs_loc_identity;
    /* PS */
    uint32_t spi_ps_in_control_0;   /* SPI_PS_IN_CONTROL_0 */
    uint32_t spi_ps_in_control_1;   /* SPI_PS_IN_CONTROL_1 */
    uint32_t spi_ps_input_cntl[R600ISA_MAX_PS_IN];  /* SPI_PS_INPUT_CNTL_n : OFFSET[5:0] -> VS param, FLAT_SHADE[10] ... */
    uint32_t sx_alpha_test_control; /* SX_ALPHA_TEST_CONTROL: FUNC[2:0] ENABLE[3] BYPASS[8]; reference = DrawInfo.alpha_ref */
    uint32_t cb_shader_mask;        /* CB_SHADER_MASK: which MRT components are written (4 bits per target) */
    uint32_t color_export_type[8];  /* 0 = float (default), 1 = sint, 2 = uint output attachment type */
    bool dual_source;               /* unused */
    bool guard_band;                /* VS/GS position export: G.xy *= DrawInfo.clip_inv (R600_DRAWINFO_VERSION >= 5), see vulkan agent's guard-band scheme */
    bool flush_denorms;             /* R600 ALUs flush fp32 denormals: emit DenormFlushToZero (needs shaderDenormFlushToZeroFloat32) */
    /* Viewport transform (VS only): PA_CL_VTE_CNTL. VTX_XY_FMT[8] / VTX_Z_FMT[9] / VTX_W0_FMT[10] make the VS
     * position export already-divided; it is converted to Vulkan clip space using DrawInfo.viewport_xform
     * = {xscale, xoff, yscale, yoff, zscale, zoff}:
     *   W0_FMT=1: incoming w is a normal clip w (Mesa GL: vte = 0x43f, XY/Z_FMT clear -> G = P); W0_FMT=0: incoming w is already 1/w
     *   w = W0_FMT ? P.w : 1/P.w;  if XY_FMT: G.xy = ((P.xy - off)/scale) * w;  if Z_FMT: G.z = ((P.z - zoff)/zscale) * w;  G.w = w */
    uint32_t pa_cl_vte_cntl;
    /* Descriptor numbering: bindings are assigned sequentially from first_binding in set `descriptor_set`,
     * so VS and PS translations can use disjoint numbers (e.g. VS 0.., PS 32..). */
    uint16_t first_binding;
    uint8_t descriptor_set;
    /* Vertex-fetch resource formats for fetches with USE_CONST_FIELDS (texture buffers, Apple-style fetch shaders), per
     * vertex resource slot (buffer_id - 160): [5:0] data_format [7:6] num_format [8] comp signed [9] srf_mode [11:10] endian.
     * 0 = unknown (fallback: 4 x float32). The shader depends on it, so it is part of the cache key. */
    uint32_t vtx_fmt[16];
    /* SQ_VTX_SEMANTIC_0..31 ([7:0] semantic id): resolves SEMANTIC fetches; table index n = vertex resource n */
    uint32_t vtx_semantic[32];
    /* GS: primitive types and limits (VGT_GS_*): in 0 points, 1 lines, 2 lines_adj, 3 triangles, 4 triangles_adj;
     * out 0 points, 1 line strip, 2 triangle strip */
    uint8_t gs_in_prim, gs_out_prim;
    uint16_t gs_max_vertices;
    /* per-invocation scratch (MEM_SCRATCH / READ_SCRATCH spills) size in dwords; 0 = 1024 (4 KiB) */
    uint16_t scratch_dwords;
    /* Resources */
    r600isa_tex_key tex[R600ISA_MAX_TEX];
    /* Misc */
    bool ps_depth_export_allowed;   /* DB allows Z export */
    bool robust_buffers;            /* bounds check vertex/kcache loads (always done; kept for ABI) */
    uint32_t reserved[8];
} r600isa_key;

typedef enum r600isa_bind_kind { R600ISA_BIND_TEXTURE = 0, R600ISA_BIND_SAMPLER = 1 } r600isa_bind_kind;

typedef struct r600isa_binding {
    uint8_t set;            /* always 0 */
    uint8_t kind;           /* r600isa_bind_kind */
    uint16_t binding;
    uint16_t hw_slot;       /* hardware resource id (TEXTURE) or sampler id (SAMPLER) */
    uint8_t dim;            /* r600isa_tex_dim (TEXTURE) */
    uint8_t type;           /* r600isa_tex_type (TEXTURE) */
    bool depth;             /* (TEXTURE) declared with Depth=1 */
    bool compare;           /* (SAMPLER) used by a SAMPLE_C* instruction: create the VkSampler with compareEnable and
                             * compareOp from SQ_TEX_SAMPLER_WORD0.DEPTH_COMPARE_FUNCTION */
} r600isa_binding;

#define R600ISA_MAX_BINDINGS 64

typedef struct r600isa_output {
    uint32_t *words;                /* SPIR-V module (malloc'd; r600isa_output_free) */
    size_t nwords;
    r600isa_binding bindings[R600ISA_MAX_BINDINGS];
    uint32_t nbindings;
    /* interface info */
    uint32_t vs_param_mask;         /* VS: bitmask of locations written */
    uint32_t vs_param_loc_used;     /* same as vs_param_mask (Location bits) */
    uint32_t ps_input_mask;         /* PS: bitmask of Locations read (varyings) */
    uint32_t ps_color_mask;         /* PS: bitmask of color attachments written */
    uint32_t ps_color_comp_mask[8]; /* components written per color target */
    bool writes_position;
    bool writes_point_size;
    bool writes_clip_dist;
    bool writes_depth;              /* PS depth export */
    bool uses_kill;
    bool uses_stream_out;           /* VS writes transform-feedback buffers (DrawInfo.so_buf[]; needs vertexPipelineStoresAndAtomics) */
    bool uses_frag_coord;
    bool uses_front_face;
    bool uses_vertex_id;
    bool uses_instance_id;
    uint32_t ngpr;                  /* GPRs the translated program uses */
    uint32_t gs_input_slots;        /* GS: ESGS ring slots (ES output Locations) read by the GS */
    uint32_t vs_input_mask;         /* VS: vertex buffer resources (buffer_id-160) read by fetch shader */
    uint64_t tex_used_mask;         /* resource ids sampled */
    char log[512];                  /* warnings / error text */
} r600isa_output;

/* Returns 0 on success; <0 on failure (out->log explains). `out` must be zero-initialised or
 * previously freed with r600isa_output_free. */
int r600isa_translate(const r600isa_key *key, const r600isa_reader *rd, r600isa_output *out);
void r600isa_output_free(r600isa_output *out);

/* ---------------------------------------------------------------------------------------------
 * Shader cache keys and capture/replay ("shader dump", *.r6sd)
 * ------------------------------------------------------------------------------------------- */

/* Canonical serialization of a key: stage-irrelevant fields are zeroed, so equal translations have equal words.
 * `w` must hold R600ISA_KEY_WORDS words. */
#define R600ISA_HAS_GUARD_BAND 1     /* key.guard_band exists (needs R600_DRAWINFO_VERSION >= 5 in the translator) */
#define R600ISA_KEY_WORDS 192
#define R600ISA_KEY_VERSION 4
size_t r600isa_key_pack(const r600isa_key *key, uint32_t *w);
int r600isa_key_unpack(r600isa_key *key, const uint32_t *w, size_t nwords);

/* Shader-cache hash over (key, program dwords). `main_dw`/`fs_dw` may be NULL. */
uint64_t r600isa_cache_hash(const r600isa_key *key, const uint32_t *main_dw, uint32_t main_ndw,
                            const uint32_t *fs_dw, uint32_t fs_ndw);

/* Same for a GS: key + GS program + GS copy shader. */
uint64_t r600isa_cache_hash_gs(const r600isa_key *key, const uint32_t *gs_dw, uint32_t gs_ndw,
                               const uint32_t *copy_dw, uint32_t copy_ndw);

/* Number of dwords of program `prog` referenced by the reachable CF graph (CF words, clauses, subroutines);
 * 0 if unreadable. */
uint32_t r600isa_program_extent(r600_chip chip, const r600isa_reader *rd, r600isa_prog_id prog);

/* Dump file = magic, version, key words, main program, fetch program. */
uint8_t *r600isa_dump_serialize(const r600isa_key *key, const uint32_t *main_dw, uint32_t main_ndw,
                                const uint32_t *fs_dw, uint32_t fs_ndw, size_t *size_out);   /* free() */
uint8_t *r600isa_dump_serialize3(const r600isa_key *key, const uint32_t *main_dw, uint32_t main_ndw,
                                 const uint32_t *fs_dw, uint32_t fs_ndw, const uint32_t *copy_dw, uint32_t copy_ndw,
                                 size_t *size_out);
typedef struct r600isa_dump {
    r600isa_key key;
    const uint32_t *main_dw, *fs_dw, *copy_dw;    /* point into the buffer passed to r600isa_dump_parse */
    uint32_t main_ndw, fs_ndw, copy_ndw;
} r600isa_dump;
int r600isa_dump_parse(const uint8_t *buf, size_t size, r600isa_dump *out);
/* Reader over a parsed dump (valid while `d` and its buffer are alive). */
void r600isa_dump_reader(const r600isa_dump *d, r600isa_mem_reader *rd);
/* Capture helper for the device: measures the program extents through `rd` and writes
 * "<dir>/<ps|vs|gs>_<hash>.r6sd" unless that file already exists. Returns 0 on success/exists, <0 on error. */
extern uint64_t r600isa_last_dump_hash;   /* hash (file name) of the most recent r600isa_dump_to_dir */
int r600isa_dump_to_dir(const char *dir, const r600isa_key *key, const r600isa_reader *rd);

/* ---------------------------------------------------------------------------------------------
 * Asynchronous translation
 * ------------------------------------------------------------------------------------------- */

/* The program dwords are snapshotted synchronously on the calling thread (so the reader callback never runs on a worker
 * thread and guest memory is not touched later); the translation itself runs on a worker thread.
 *   job = r600isa_translate_start(key, rd);     // NULL: out of memory / program unreadable
 *   while (!r600isa_job_done(job)) ...          // non-blocking poll ("not ready": skip or stall the draw)
 *   rc = r600isa_job_finish(job, &out);         // waits if needed; frees the job; same results as r600isa_translate() */
typedef struct r600isa_job r600isa_job;
r600isa_job *r600isa_translate_start(const r600isa_key *key, const r600isa_reader *rd);
bool r600isa_job_done(r600isa_job *job);
int r600isa_job_finish(r600isa_job *job, r600isa_output *out);

/* Debug: dump key-independent stats / disassembly flag */
extern int r600isa_debug;

#ifdef __cplusplus
}
#endif
#endif
