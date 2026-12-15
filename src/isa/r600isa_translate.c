/*
 * R600/R700 shader -> SPIR-V translator.
 *
 * Execution model: all architectural state (GPR file, address registers, predicate, exec mask and
 * its stack) lives in Function-scope variables; the CF program is walked linearly at translation
 * time.  JUMP/ELSE/POP/PUSH are modelled with a per-invocation active mask (stack depth is static
 * because R600 control flow is structured), loops become SPIR-V loops, CALL/CALL_FS are inlined.
 *
 * Copyright (c) 2026 KiloScale contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include <math.h>
#include <stddef.h>
#include "r600isa.h"
#include "r600isa_internal.h"
#include "r600isa_spvb.h"
#include "r600_drawinfo.h"

#define R600ISA_GS_RING_BUFFER 17   /* R600_GS_RING_CONST_BUFFER: constant buffers 0..14, 15 info, 16 LDS info, 17 GS ring */
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define MAX_DEPTH   40
#define MAX_LOOPS   8
#define MAX_CALL    8
#define MAX_IFACE   96

/* ALU OP2 opcodes */
enum {
    OP2_ADD = 0x00, OP2_MUL = 0x01, OP2_MUL_IEEE = 0x02, OP2_MAX = 0x03, OP2_MIN = 0x04, OP2_MAX_DX10 = 0x05,
    OP2_MIN_DX10 = 0x06, OP2_SETE = 0x08, OP2_SETGT = 0x09, OP2_SETGE = 0x0a, OP2_SETNE = 0x0b,
    OP2_SETE_DX10 = 0x0c, OP2_SETGT_DX10 = 0x0d, OP2_SETGE_DX10 = 0x0e, OP2_SETNE_DX10 = 0x0f,
    OP2_FRACT = 0x10, OP2_TRUNC = 0x11, OP2_CEIL = 0x12, OP2_RNDNE = 0x13, OP2_FLOOR = 0x14,
    OP2_MOVA = 0x15, OP2_MOVA_FLOOR = 0x16, OP2_MOVA_INT = 0x18, OP2_MOV = 0x19, OP2_NOP = 0x1a,
    OP2_PRED_SETGT_UINT = 0x1e, OP2_PRED_SETGE_UINT = 0x1f, OP2_PRED_SETE = 0x20, OP2_PRED_SETGT = 0x21,
    OP2_PRED_SETGE = 0x22, OP2_PRED_SETNE = 0x23, OP2_PRED_SET_INV = 0x24, OP2_PRED_SET_POP = 0x25,
    OP2_PRED_SET_CLR = 0x26, OP2_PRED_SET_RESTORE = 0x27, OP2_PRED_SETE_PUSH = 0x28,
    OP2_PRED_SETGT_PUSH = 0x29, OP2_PRED_SETGE_PUSH = 0x2a, OP2_PRED_SETNE_PUSH = 0x2b,
    OP2_KILLE = 0x2c, OP2_KILLGT = 0x2d, OP2_KILLGE = 0x2e, OP2_KILLNE = 0x2f,
    OP2_AND_INT = 0x30, OP2_OR_INT = 0x31, OP2_XOR_INT = 0x32, OP2_NOT_INT = 0x33, OP2_ADD_INT = 0x34,
    OP2_SUB_INT = 0x35, OP2_MAX_INT = 0x36, OP2_MIN_INT = 0x37, OP2_MAX_UINT = 0x38, OP2_MIN_UINT = 0x39,
    OP2_SETE_INT = 0x3a, OP2_SETGT_INT = 0x3b, OP2_SETGE_INT = 0x3c, OP2_SETNE_INT = 0x3d,
    OP2_SETGT_UINT = 0x3e, OP2_SETGE_UINT = 0x3f, OP2_KILLGT_UINT = 0x40, OP2_KILLGE_UINT = 0x41,
    OP2_PRED_SETE_INT = 0x42, OP2_PRED_SETGT_INT = 0x43, OP2_PRED_SETGE_INT = 0x44, OP2_PRED_SETNE_INT = 0x45,
    OP2_KILLE_INT = 0x46, OP2_KILLGT_INT = 0x47, OP2_KILLGE_INT = 0x48, OP2_KILLNE_INT = 0x49,
    OP2_PRED_SETE_PUSH_INT = 0x4a, OP2_PRED_SETGT_PUSH_INT = 0x4b, OP2_PRED_SETGE_PUSH_INT = 0x4c,
    OP2_PRED_SETNE_PUSH_INT = 0x4d, OP2_PRED_SETLT_PUSH_INT = 0x4e, OP2_PRED_SETLE_PUSH_INT = 0x4f,
    OP2_DOT4 = 0x50, OP2_DOT4_IEEE = 0x51, OP2_CUBE = 0x52, OP2_MAX4 = 0x53,
    OP2_MOVA_GPR_INT = 0x60, OP2_EXP_IEEE = 0x61, OP2_LOG_CLAMPED = 0x62, OP2_LOG_IEEE = 0x63,
    OP2_RECIP_CLAMPED = 0x64, OP2_RECIP_FF = 0x65, OP2_RECIP_IEEE = 0x66, OP2_RECIPSQRT_CLAMPED = 0x67,
    OP2_RECIPSQRT_FF = 0x68, OP2_RECIPSQRT_IEEE = 0x69, OP2_SQRT_IEEE = 0x6a, OP2_FLT_TO_INT = 0x6b,
    OP2_INT_TO_FLT = 0x6c, OP2_UINT_TO_FLT = 0x6d, OP2_SIN = 0x6e, OP2_COS = 0x6f,
    OP2_ASHR_INT = 0x70, OP2_LSHR_INT = 0x71, OP2_LSHL_INT = 0x72, OP2_MULLO_INT = 0x73,
    OP2_MULHI_INT = 0x74, OP2_MULLO_UINT = 0x75, OP2_MULHI_UINT = 0x76, OP2_RECIP_INT = 0x77,
    OP2_RECIP_UINT = 0x78, OP2_FLT_TO_UINT = 0x79,
};
/* ALU OP3 opcodes */
enum {
    OP3_MUL_LIT = 0x0c, OP3_MUL_LIT_M2 = 0x0d, OP3_MUL_LIT_M4 = 0x0e, OP3_MUL_LIT_D2 = 0x0f,
    OP3_MULADD = 0x10, OP3_MULADD_M2 = 0x11, OP3_MULADD_M4 = 0x12, OP3_MULADD_D2 = 0x13,
    OP3_MULADD_IEEE = 0x14, OP3_MULADD_IEEE_M2 = 0x15, OP3_MULADD_IEEE_M4 = 0x16, OP3_MULADD_IEEE_D2 = 0x17,
    OP3_CNDE = 0x18, OP3_CNDGT = 0x19, OP3_CNDGE = 0x1a, OP3_CNDE_INT = 0x1c, OP3_CNDGT_INT = 0x1d,
    OP3_CNDGE_INT = 0x1e,
};

typedef struct loop_ctx {
    uint32_t merge, cont;
    uint32_t v_iter;
} loop_ctx;

typedef struct tctx {
    spvb b;
    const r600isa_key *key;
    const r600isa_reader *rd;
    r600isa_output *out;
    r600_chip chip;
    bool is_vs, is_ps, is_es, is_gs;
    bool failed;
    char err[256];
    /* types */
    uint32_t t_void, t_bool, t_u32, t_i32, t_f32, t_u64, t_v2f, t_v3f, t_v4f, t_v2u, t_v3u, t_v4u, t_v2i, t_v3i, t_v4i;
    uint32_t t_fn_void, ext_glsl;
    uint32_t c_true, c_false, c_u32_0, c_u32_1, c_f32_0, c_f32_1;
    uint32_t main_id;
    uint32_t iface[MAX_IFACE];
    int niface;
    /* block tracking */
    bool block_open;
    uint32_t cur_label;
    /* globals */
    uint32_t v_pc;                  /* push constant: uint64 draw_info */
    uint32_t t_psb_u32;             /* PhysicalStorageBuffer pointer to u32 */
    uint32_t di_base;               /* u64 draw_info address (loaded once) */
    /* function state */
    uint32_t v_R;                   /* uint[ngpr*4 + 16] */
    uint32_t v_scratch;             /* uint[scratch_n]: per-invocation scratch ring (MEM_SCRATCH / READ_SCRATCH) */
    unsigned scratch_n;
    bool uses_scratch;
    uint32_t t_ptr_fn_u32, t_ptr_fn_bool;
    int ngpr;                       /* highest GPR index + 1 (without temporaries) */
    uint32_t v_AR;                  /* uint[4] */
    uint32_t v_AL;                  /* uint */
    uint32_t v_act, v_pred;         /* bool */
    uint32_t v_stk[MAX_DEPTH];      /* bool */
    bool stk_known[MAX_DEPTH];
    int depth;
    bool act_known;                 /* act is statically true */
    uint32_t pv[4], ps;             /* previous group results (u32 ids, 0 = none) */
    loop_ctx loops[MAX_LOOPS];
    int nloops;
    int call_depth;
    bool saw_eop;
    uint32_t cell_cache[(128 + 4) * 4];   /* SSA value currently held by each GPR cell (valid within a basic block) */
    unsigned cf_budget;             /* total CF instructions emitted (guards CALL blow-up) */
    /* stage state */
    uint32_t v_out_pos, v_out_psize, v_out_clip;
    uint32_t v_param[R600ISA_MAX_VS_OUT];
    uint32_t v_color[8];
    uint32_t t_color_vec[8];
    uint32_t v_depth;
    uint32_t v_in_vid, v_in_iid, v_in_fragcoord, v_in_front, v_in_pointcoord;
    uint32_t v_psin[R600ISA_MAX_VS_OUT];
    /* textures */
    uint32_t v_tex[R600ISA_MAX_TEX];
    uint32_t t_tex_img[R600ISA_MAX_TEX];
    uint32_t v_smp[32];
    bool smp_cmp[32];
    uint32_t t_sampler;
    int next_binding;
    uint32_t grad_h[4], grad_v[4];   /* SET_GRADIENTS_H/V values (float ids) */
    bool have_grad;
    uint32_t t_ptr_fn_f32;
    /* geometry shader (R6xx ESGS/GSVS rings emulated with Vulkan VS+GS) */
    uint32_t v_gs_in[32];           /* Input arrays: ring slot -> vec4[nverts] */
    uint32_t v_in_primid, v_ring;
    unsigned gs_nverts, ring_nslots;
    struct gs_cexp {
        unsigned type, base;
        struct { uint8_t kind, slot, comp; } comp[4];     /* kind: 0 masked, 1 ring slot/comp, 2 const 0, 3 const 1 */
    } gexp[64];
    unsigned ngexp;
    struct gs_so {                  /* copy-shader MEM_STREAMn entries (GS transform feedback) */
        uint8_t buf, comp_mask, burst;
        uint16_t array_base, elem_size;
        struct { uint8_t kind, slot, comp; } comp[4][4];   /* [burst][component] */
    } gso[8];
    unsigned ngso;
    /* clip-space z conversion */
    bool gl_clip;
} tctx;

static void fail(tctx *c, const char *fmt, ...)
{
    va_list ap;

    if (c->failed) {
        return;
    }
    c->failed = true;
    va_start(ap, fmt);
    vsnprintf(c->err, sizeof(c->err), fmt, ap);
    va_end(ap);
}

static void warn(tctx *c, const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(c->out->log);

    va_start(ap, fmt);
    if (n + 2 < sizeof(c->out->log)) {
        vsnprintf(c->out->log + n, sizeof(c->out->log) - n, fmt, ap);
        n = strlen(c->out->log);
        if (n + 2 < sizeof(c->out->log)) {
            c->out->log[n++] = '\n';
            c->out->log[n] = 0;
        }
    }
    va_end(ap);
}

/* ------------------------------------------------------------------------------------------
 * Emission helpers
 * ---------------------------------------------------------------------------------------- */

static void ensure_open(tctx *c)
{
    if (!c->block_open) {
        uint32_t l = spvb_id(&c->b);
        memset(c->cell_cache, 0, sizeof(c->cell_cache));
        SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_Label, l);
        c->block_open = true;
        c->cur_label = l;
    }
}

static void label(tctx *c, uint32_t l)
{
    memset(c->cell_cache, 0, sizeof(c->cell_cache));
    SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_Label, l);
    c->block_open = true;
    c->cur_label = l;
}

static void branch(tctx *c, uint32_t target)
{
    ensure_open(c);
    SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_Branch, target);
    c->block_open = false;
}

static void cond_branch(tctx *c, uint32_t cond, uint32_t t, uint32_t f)
{
    ensure_open(c);
    SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_BranchConditional, cond, t, f);
    c->block_open = false;
}

static void sel_merge(tctx *c, uint32_t merge)
{
    ensure_open(c);
    SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_SelectionMerge, merge, 0);
}

/* result-id instructions */
static uint32_t emit_r(tctx *c, uint32_t op, uint32_t type, size_t n, const uint32_t *args)
{
    uint32_t w[16];
    uint32_t id;

    ensure_open(c);
    id = spvb_id(&c->b);
    w[0] = type;
    w[1] = id;
    if (n > 14) {
        n = 14;
    }
    memcpy(w + 2, args, n * sizeof(uint32_t));
    spvb_emit(&c->b, SPVB_SEC_BODY, op, n + 2, w);
    return id;
}
static uint32_t emit_rv(tctx *c, uint32_t op, uint32_t type, int n, ...)
{
    uint32_t args[14];
    va_list ap;
    int i;

    va_start(ap, n);
    for (i = 0; i < n && i < 14; i++) {
        args[i] = va_arg(ap, uint32_t);
    }
    va_end(ap);
    return emit_r(c, op, type, i, args);
}
#define R_(c, op, type, ...) \
    emit_rv((c), (op), (type), (int)(sizeof((uint32_t[]){ __VA_ARGS__ }) / sizeof(uint32_t)), __VA_ARGS__)

static uint32_t glsl(tctx *c, uint32_t type, uint32_t inst, uint32_t a)
{
    return R_(c, SPV_OP_ExtInst, type, c->ext_glsl, inst, a);
}
static uint32_t glsl2(tctx *c, uint32_t type, uint32_t inst, uint32_t a, uint32_t b)
{
    return R_(c, SPV_OP_ExtInst, type, c->ext_glsl, inst, a, b);
}
static uint32_t glsl3(tctx *c, uint32_t type, uint32_t inst, uint32_t a, uint32_t b, uint32_t d)
{
    return R_(c, SPV_OP_ExtInst, type, c->ext_glsl, inst, a, b, d);
}

/* ------------------------------------------------------------------------------------------
 * Types and constants
 * ---------------------------------------------------------------------------------------- */

enum { K_VOID = 1, K_BOOL, K_INT, K_FLOAT, K_VEC, K_PTR, K_ARRAY, K_FN, K_IMAGE, K_SAMPLER, K_SAMPIMG, K_CONST,
       K_CCOMP, K_NULL, K_STRUCT };

static uint32_t type_simple(tctx *c, uint32_t kind, uint32_t a, uint32_t b, uint32_t d, uint32_t e, uint32_t f,
                            uint32_t op, size_t nw, const uint32_t *ops)
{
    bool found;
    uint32_t id = spvb_cached(&c->b, kind, a, b, d, e, f, &found);
    uint32_t w[12];

    if (!found) {
        w[0] = id;
        memcpy(w + 1, ops, nw * sizeof(uint32_t));
        spvb_emit(&c->b, SPVB_SEC_TYPES, op, nw + 1, w);
    }
    return id;
}

static uint32_t ty_int(tctx *c, uint32_t width, uint32_t sign)
{
    const uint32_t o[] = { width, sign };
    return type_simple(c, K_INT, width, sign, 0, 0, 0, SPV_OP_TypeInt, 2, o);
}
static uint32_t ty_vec(tctx *c, uint32_t el, uint32_t n)
{
    const uint32_t o[] = { el, n };
    return type_simple(c, K_VEC, el, n, 0, 0, 0, SPV_OP_TypeVector, 2, o);
}
static uint32_t ty_ptr(tctx *c, uint32_t sc, uint32_t t)
{
    const uint32_t o[] = { sc, t };
    return type_simple(c, K_PTR, sc, t, 0, 0, 0, SPV_OP_TypePointer, 2, o);
}

static uint32_t const_u32(tctx *c, uint32_t v)
{
    bool found;
    uint32_t id = spvb_cached(&c->b, K_CONST, c->t_u32, v, 0, 0, 0, &found);
    if (!found) {
        SPVB_EMIT(&c->b, SPVB_SEC_TYPES, SPV_OP_Constant, c->t_u32, id, v);
    }
    return id;
}
static uint32_t const_i32(tctx *c, int32_t v)
{
    bool found;
    uint32_t id = spvb_cached(&c->b, K_CONST, c->t_i32, (uint32_t)v, 0, 0, 0, &found);
    if (!found) {
        SPVB_EMIT(&c->b, SPVB_SEC_TYPES, SPV_OP_Constant, c->t_i32, id, (uint32_t)v);
    }
    return id;
}
static uint32_t const_f32(tctx *c, float f)
{
    uint32_t v;
    bool found;
    uint32_t id;

    memcpy(&v, &f, 4);
    id = spvb_cached(&c->b, K_CONST, c->t_f32, v, 0, 0, 0, &found);
    if (!found) {
        SPVB_EMIT(&c->b, SPVB_SEC_TYPES, SPV_OP_Constant, c->t_f32, id, v);
    }
    return id;
}
static uint32_t const_u64(tctx *c, uint64_t v)
{
    bool found;
    uint32_t id = spvb_cached(&c->b, K_CONST, c->t_u64, (uint32_t)v, (uint32_t)(v >> 32), 0, 0, &found);
    if (!found) {
        SPVB_EMIT(&c->b, SPVB_SEC_TYPES, SPV_OP_Constant, c->t_u64, id, (uint32_t)v, (uint32_t)(v >> 32));
    }
    return id;
}
static uint32_t const_null(tctx *c, uint32_t type)
{
    bool found;
    uint32_t id = spvb_cached(&c->b, K_NULL, type, 0, 0, 0, 0, &found);
    if (!found) {
        SPVB_EMIT(&c->b, SPVB_SEC_TYPES, SPV_OP_ConstantNull, type, id);
    }
    return id;
}
static uint32_t const_vec4f(tctx *c, float x, float y, float z, float w)
{
    bool found;
    uint32_t cs[4] = { const_f32(c, x), const_f32(c, y), const_f32(c, z), const_f32(c, w) };
    uint32_t id = spvb_cached(&c->b, K_CCOMP, c->t_v4f, cs[0], cs[1], cs[2], cs[3], &found);
    if (!found) {
        SPVB_EMIT(&c->b, SPVB_SEC_TYPES, SPV_OP_ConstantComposite, c->t_v4f, id, cs[0], cs[1], cs[2], cs[3]);
    }
    return id;
}

/* Function-scope variable (hoisted into the entry block) */
static uint32_t new_fn_var(tctx *c, uint32_t type)
{
    uint32_t ptr = ty_ptr(c, SPV_SC_Function, type);
    uint32_t id = spvb_id(&c->b);
    SPVB_EMIT(&c->b, SPVB_SEC_VARS, SPV_OP_Variable, ptr, id, SPV_SC_Function);
    return id;
}

static uint32_t new_global_var(tctx *c, uint32_t type, uint32_t sc, bool iface)
{
    uint32_t ptr = ty_ptr(c, sc, type);
    uint32_t id = spvb_id(&c->b);
    SPVB_EMIT(&c->b, SPVB_SEC_TYPES, SPV_OP_Variable, ptr, id, sc);
    if (iface && c->niface < MAX_IFACE) {
        c->iface[c->niface++] = id;
    }
    return id;
}

static void decorate(tctx *c, uint32_t target, uint32_t dec, int nargs, uint32_t a0)
{
    if (nargs) {
        SPVB_EMIT(&c->b, SPVB_SEC_ANNOT, SPV_OP_Decorate, target, dec, a0);
    } else {
        SPVB_EMIT(&c->b, SPVB_SEC_ANNOT, SPV_OP_Decorate, target, dec);
    }
}

static uint32_t load(tctx *c, uint32_t type, uint32_t ptr)
{
    return R_(c, SPV_OP_Load, type, ptr);
}
static void store(tctx *c, uint32_t ptr, uint32_t val)
{
    ensure_open(c);
    SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_Store, ptr, val);
}
static uint32_t bitcast(tctx *c, uint32_t type, uint32_t v)
{
    return R_(c, SPV_OP_Bitcast, type, v);
}
static uint32_t f_of(tctx *c, uint32_t u) { return bitcast(c, c->t_f32, u); }
static uint32_t u_of(tctx *c, uint32_t f) { return bitcast(c, c->t_u32, f); }
static uint32_t i_of(tctx *c, uint32_t u) { return bitcast(c, c->t_i32, u); }
static uint32_t fop2(tctx *c, uint32_t op, uint32_t a, uint32_t b)
{
    uint32_t r = R_(c, op, c->t_f32, a, b);

    /* R600 evaluates MUL/ADD/MULADD unfused and identically in every pass; keep the host GPU from fusing them in vertex
     * shaders so positions are bit-identical between a depth pre-pass and the colour pass (depth EQUAL tests). */
    if ((c->is_vs || c->is_gs) && (op == SPV_OP_FMul || op == SPV_OP_FAdd || op == SPV_OP_FSub)) {
        SPVB_EMIT(&c->b, SPVB_SEC_ANNOT, SPV_OP_Decorate, r, SPV_DEC_NoContraction);
    }
    return r;
}
static uint32_t uop2(tctx *c, uint32_t op, uint32_t a, uint32_t b) { return R_(c, op, c->t_u32, a, b); }
static uint32_t cmp(tctx *c, uint32_t op, uint32_t a, uint32_t b) { return R_(c, op, c->t_bool, a, b); }
static uint32_t land(tctx *c, uint32_t a, uint32_t b)
{
    if (a == c->c_true) return b;
    if (b == c->c_true) return a;
    return R_(c, SPV_OP_LogicalAnd, c->t_bool, a, b);
}
static uint32_t lnot(tctx *c, uint32_t a) { return R_(c, SPV_OP_LogicalNot, c->t_bool, a); }

/* ------------------------------------------------------------------------------------------
 * DrawInfo access (push constant -> PhysicalStorageBuffer)
 * ---------------------------------------------------------------------------------------- */

static uint32_t di_off(int stage)
{
    return offsetof(r600_drawinfo, stage) + stage * sizeof(r600_drawinfo_stage);
}

static uint32_t c_u64_add_off(tctx *c, uint32_t base64, uint32_t off)
{
    return R_(c, SPV_OP_IAdd, c->t_u64, base64, const_u64(c, off));
}

static uint32_t u32_to_u64(tctx *c, uint32_t v) { return R_(c, SPV_OP_UConvert, c->t_u64, v); }

static uint32_t load_u32_at(tctx *c, uint32_t addr64)
{
    uint32_t p = R_(c, SPV_OP_ConvertUToPtr, c->t_psb_u32, addr64);
    return R_(c, SPV_OP_Load, c->t_u32, p, SPV_MEMACCESS_ALIGNED, 4);
}

static uint32_t stage_idx(tctx *c)
{
    return c->is_ps ? R600_STAGE_PS : c->is_gs ? R600_STAGE_GS : R600_STAGE_VS;
}

/* constant-file read: idx is a u32 id (constant or dynamic) */
static uint32_t cfile_load(tctx *c, uint32_t idx, uint32_t chan)
{
    uint32_t base = di_off(stage_idx(c)) + offsetof(r600_drawinfo_stage, cfile);
    uint32_t i = glsl2(c, c->t_u32, GLSL_UMin, idx, const_u32(c, R600_NUM_CFILE_CONSTS - 1));
    uint32_t off = uop2(c, SPV_OP_IMul, i, const_u32(c, 16));
    uint32_t a;

    off = uop2(c, SPV_OP_IAdd, off, const_u32(c, base + chan * 4));
    a = R_(c, SPV_OP_IAdd, c->t_u64, c->di_base, u32_to_u64(c, off));
    return load_u32_at(c, a);
}

typedef struct bufdesc { uint32_t base64, size, stride; } bufdesc;

static bufdesc load_bufdesc(tctx *c, uint32_t off)
{
    bufdesc d;
    uint32_t a = c_u64_add_off(c, c->di_base, off);
    uint32_t lo = load_u32_at(c, a);
    uint32_t a2 = c_u64_add_off(c, c->di_base, off + 4);
    uint32_t hi = load_u32_at(c, a2);
    uint32_t a3 = c_u64_add_off(c, c->di_base, off + 8);
    uint32_t a4 = c_u64_add_off(c, c->di_base, off + 12);
    uint32_t hi64 = R_(c, SPV_OP_ShiftLeftLogical, c->t_u64, u32_to_u64(c, hi), const_u32(c, 32));

    d.base64 = R_(c, SPV_OP_BitwiseOr, c->t_u64, hi64, u32_to_u64(c, lo));
    d.size = load_u32_at(c, a3);
    d.stride = load_u32_at(c, a4);
    return d;
}

/* Guarded 32-bit load from a described buffer: byte offset `boff` (u32 id); returns 0 if out of range. */
static uint32_t buf_load32(tctx *c, const bufdesc *d, uint32_t boff, uint32_t nbytes_const)
{
    uint32_t end = uop2(c, SPV_OP_IAdd, boff, const_u32(c, nbytes_const));
    uint32_t nz = cmp(c, SPV_OP_INotEqual, d->base64, const_u64(c, 0));
    uint32_t inb = land(c, cmp(c, SPV_OP_ULessThanEqual, end, d->size), cmp(c, SPV_OP_UGreaterThanEqual, end, boff));
    uint32_t ok = land(c, nz, inb);
    uint32_t addr = R_(c, SPV_OP_IAdd, c->t_u64, d->base64, u32_to_u64(c, boff));
    uint32_t safe = R_(c, SPV_OP_Select, c->t_u64, ok, addr, c->di_base);
    uint32_t v = load_u32_at(c, safe);

    return R_(c, SPV_OP_Select, c->t_u32, ok, v, c->c_u32_0);
}

static uint32_t kcache_load(tctx *c, uint32_t bank, uint32_t idx, uint32_t chan)
{
    bufdesc d = load_bufdesc(c, di_off(stage_idx(c)) + offsetof(r600_drawinfo_stage, kcache) +
                                bank * sizeof(r600_drawinfo_buffer));
    uint32_t boff = uop2(c, SPV_OP_IMul, idx, const_u32(c, 16));

    boff = uop2(c, SPV_OP_IAdd, boff, const_u32(c, chan * 4));
    return buf_load32(c, &d, boff, 4);
}

/* ------------------------------------------------------------------------------------------
 * Register file
 * ---------------------------------------------------------------------------------------- */

static uint32_t cell_const(tctx *c, unsigned gpr, unsigned chan)
{
    unsigned g = gpr >= R600ISA_SRC_TEMP_BASE ? (unsigned)c->ngpr + (gpr - R600ISA_SRC_TEMP_BASE) : gpr;
    return const_u32(c, g * 4 + chan);
}

static uint32_t gpr_ptr(tctx *c, uint32_t cell)
{
    return R_(c, SPV_OP_AccessChain, c->t_ptr_fn_u32, c->v_R, cell);
}

static uint32_t index_val(tctx *c, unsigned mode)
{
    if (mode == 4) {
        return load(c, c->t_u32, c->v_AL);
    } else {
        uint32_t p = R_(c, SPV_OP_AccessChain, c->t_ptr_fn_u32, c->v_AR, const_u32(c, mode < 4 ? mode : 0));
        return load(c, c->t_u32, p);
    }
}

static unsigned cell_index(const tctx *c, unsigned gpr, unsigned chan)
{
    unsigned g = gpr >= R600ISA_SRC_TEMP_BASE ? (unsigned)c->ngpr + (gpr - R600ISA_SRC_TEMP_BASE) : gpr;
    return g * 4 + chan;
}

static uint32_t read_gpr(tctx *c, unsigned gpr, unsigned chan, bool rel, unsigned mode)
{
    if (!rel || gpr >= R600ISA_SRC_TEMP_BASE) {
        unsigned ci = cell_index(c, gpr, chan);
        uint32_t v;

        if (ci < ARRAY_LEN(c->cell_cache) && c->cell_cache[ci]) {
            return c->cell_cache[ci];
        }
        v = load(c, c->t_u32, gpr_ptr(c, cell_const(c, gpr, chan)));
        if (ci < ARRAY_LEN(c->cell_cache)) {
            c->cell_cache[ci] = v;
        }
        return v;
    } else {
        uint32_t i = uop2(c, SPV_OP_IAdd, const_u32(c, gpr), index_val(c, mode));
        uint32_t cell = uop2(c, SPV_OP_IAdd, uop2(c, SPV_OP_IMul, i, const_u32(c, 4)), const_u32(c, chan));

        cell = glsl2(c, c->t_u32, GLSL_UMin, cell, const_u32(c, c->ngpr * 4 - 1));
        return load(c, c->t_u32, gpr_ptr(c, cell));
    }
}

static void write_gpr_cond(tctx *c, unsigned gpr, unsigned chan, bool rel, unsigned mode, uint32_t val, uint32_t cond)
{
    uint32_t cell;
    uint32_t p;
    bool dynamic = rel && gpr < R600ISA_SRC_TEMP_BASE;

    if (!dynamic) {
        cell = cell_const(c, gpr, chan);
    } else {
        uint32_t i = uop2(c, SPV_OP_IAdd, const_u32(c, gpr), index_val(c, mode));
        cell = uop2(c, SPV_OP_IAdd, uop2(c, SPV_OP_IMul, i, const_u32(c, 4)), const_u32(c, chan));
        cell = glsl2(c, c->t_u32, GLSL_UMin, cell, const_u32(c, c->ngpr * 4 - 1));
    }
    p = gpr_ptr(c, cell);
    if (cond != c->c_true) {
        uint32_t old = dynamic ? load(c, c->t_u32, p) : read_gpr(c, gpr, chan, false, 0);
        val = R_(c, SPV_OP_Select, c->t_u32, cond, val, old);
    }
    store(c, p, val);
    if (dynamic) {
        memset(c->cell_cache, 0, sizeof(c->cell_cache));
    } else {
        unsigned ci = cell_index(c, gpr, chan);
        if (ci < ARRAY_LEN(c->cell_cache)) {
            c->cell_cache[ci] = val;
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * ALU
 * ---------------------------------------------------------------------------------------- */

typedef struct clause_ctx {
    r600isa_kcache kc[2];
} clause_ctx;

static uint32_t read_src(tctx *c, const clause_ctx *cc, const r600isa_alu *a, int k)
{
    const r600isa_alu_src *s = &a->src[k];
    unsigned sel = s->sel;
    uint32_t v;

    if (sel < 128) {
        v = read_gpr(c, sel, s->chan, s->rel, a->index_mode);
    } else if (sel < 192) {
        const r600isa_kcache *kc = &cc->kc[(sel - 128) >> 5];
        uint32_t idx = const_u32(c, kc->addr * 16 + (sel & 31));
        if (s->rel) {
            idx = uop2(c, SPV_OP_IAdd, idx, index_val(c, a->index_mode));
        }
        v = kcache_load(c, kc->bank, idx, s->chan);
    } else if (sel >= R600ISA_SRC_CFILE_BASE && sel < 512) {
        uint32_t idx = const_u32(c, sel - R600ISA_SRC_CFILE_BASE);
        if (s->rel) {
            idx = uop2(c, SPV_OP_IAdd, idx, index_val(c, a->index_mode));
        }
        v = cfile_load(c, idx, s->chan);
    } else {
        switch (sel) {
        case R600ISA_SRC_0: v = c->c_u32_0; break;
        case R600ISA_SRC_1: v = const_u32(c, 0x3f800000); break;
        case R600ISA_SRC_1_INT: v = c->c_u32_1; break;
        case R600ISA_SRC_M_1_INT: v = const_u32(c, 0xffffffffu); break;
        case R600ISA_SRC_0_5: v = const_u32(c, 0x3f000000); break;
        case R600ISA_SRC_LITERAL: v = const_u32(c, s->literal); break;
        case R600ISA_SRC_PV: v = c->pv[s->chan] ? c->pv[s->chan] : c->c_u32_0; break;
        case R600ISA_SRC_PS: v = c->ps ? c->ps : c->c_u32_0; break;
        default:
            fail(c, "unsupported ALU source select %u", sel);
            v = c->c_u32_0;
            break;
        }
    }
    if (s->abs) {
        v = uop2(c, SPV_OP_BitwiseAnd, v, const_u32(c, 0x7fffffffu));
    }
    if (s->neg) {
        v = uop2(c, SPV_OP_BitwiseXor, v, const_u32(c, 0x80000000u));
    }
    return v;
}

static uint32_t ty_struct2u(tctx *c)
{
    const uint32_t o[] = { c->t_u32, c->t_u32 };
    return type_simple(c, K_STRUCT, c->t_u32, c->t_u32, 0, 0, 0, SPV_OP_TypeStruct, 2, o);
}

static uint32_t mul_legacy(tctx *c, uint32_t a, uint32_t b)
{
    uint32_t r = fop2(c, SPV_OP_FMul, a, b);
    uint32_t z = R_(c, SPV_OP_LogicalOr, c->t_bool, cmp(c, SPV_OP_FOrdEqual, a, c->c_f32_0),
                    cmp(c, SPV_OP_FOrdEqual, b, c->c_f32_0));
    return R_(c, SPV_OP_Select, c->t_f32, z, c->c_f32_0, r);
}

static uint32_t fbool(tctx *c, uint32_t cnd, bool as_int)
{
    if (as_int) {
        return R_(c, SPV_OP_Select, c->t_u32, cnd, const_u32(c, 0xffffffffu), c->c_u32_0);
    }
    return u_of(c, R_(c, SPV_OP_Select, c->t_f32, cnd, c->c_f32_1, c->c_f32_0));
}

/* comparison according to cc; kind: 0 float, 1 int, 2 uint */
static uint32_t cmp_cc(tctx *c, unsigned cc, int kind, uint32_t a, uint32_t b)
{
    static const uint32_t fops[] = { SPV_OP_FOrdEqual, SPV_OP_FOrdGreaterThan, SPV_OP_FOrdGreaterThanEqual,
                                     SPV_OP_FUnordNotEqual, SPV_OP_FOrdLessThan, SPV_OP_FOrdLessThanEqual };
    static const uint32_t iops[] = { SPV_OP_IEqual, SPV_OP_SGreaterThan, SPV_OP_SGreaterThanEqual,
                                     SPV_OP_INotEqual, SPV_OP_SLessThan, SPV_OP_SLessThanEqual };
    static const uint32_t uops[] = { SPV_OP_IEqual, SPV_OP_UGreaterThan, SPV_OP_UGreaterThanEqual,
                                     SPV_OP_INotEqual, SPV_OP_ULessThan, SPV_OP_ULessThanEqual };

    if (kind == 0) {
        return cmp(c, fops[cc], f_of(c, a), f_of(c, b));
    }
    return cmp(c, kind == 1 ? iops[cc] : uops[cc], a, b);
}

/* Evaluate one ALU op; *cnd is set for predicate/kill ops. Returns the u32 result. */
static uint32_t alu_op(tctx *c, const r600isa_alu *al, uint32_t s0, uint32_t s1, uint32_t s2, uint32_t *cnd)
{
    uint32_t t = c->t_f32;
    uint32_t fa = 0, fb = 0, fc = 0, r;
    unsigned op = al->opcode;
    uint32_t fl = al->info ? al->info->flags : 0;

    *cnd = 0;
    fa = f_of(c, s0);
    if (al->info && al->info->nsrc > 1) {
        fb = f_of(c, s1);
    }
    if (al->info && al->info->nsrc > 2) {
        fc = f_of(c, s2);
    }

    if (al->is_op3) {
        switch (op) {
        case OP3_MULADD: case OP3_MULADD_M2: case OP3_MULADD_M4: case OP3_MULADD_D2:
            r = fop2(c, SPV_OP_FAdd, mul_legacy(c, fa, fb), fc);
            goto muladd_scale;
        case OP3_MULADD_IEEE: case OP3_MULADD_IEEE_M2: case OP3_MULADD_IEEE_M4: case OP3_MULADD_IEEE_D2:
            r = fop2(c, SPV_OP_FAdd, fop2(c, SPV_OP_FMul, fa, fb), fc);
        muladd_scale: {
            unsigned sc = op & 3;
            if (sc == 1) r = fop2(c, SPV_OP_FMul, r, const_f32(c, 2.0f));
            else if (sc == 2) r = fop2(c, SPV_OP_FMul, r, const_f32(c, 4.0f));
            else if (sc == 3) r = fop2(c, SPV_OP_FMul, r, const_f32(c, 0.5f));
            return u_of(c, r);
        }
        case OP3_CNDE:
            return R_(c, SPV_OP_Select, c->t_u32, cmp(c, SPV_OP_FOrdEqual, fa, c->c_f32_0), s1, s2);
        case OP3_CNDGT:
            return R_(c, SPV_OP_Select, c->t_u32, cmp(c, SPV_OP_FOrdGreaterThan, fa, c->c_f32_0), s1, s2);
        case OP3_CNDGE:
            return R_(c, SPV_OP_Select, c->t_u32, cmp(c, SPV_OP_FOrdGreaterThanEqual, fa, c->c_f32_0), s1, s2);
        case OP3_CNDE_INT:
            return R_(c, SPV_OP_Select, c->t_u32, cmp(c, SPV_OP_IEqual, s0, c->c_u32_0), s1, s2);
        case OP3_CNDGT_INT:
            return R_(c, SPV_OP_Select, c->t_u32, cmp(c, SPV_OP_SGreaterThan, s0, c->c_u32_0), s1, s2);
        case OP3_CNDGE_INT:
            return R_(c, SPV_OP_Select, c->t_u32, cmp(c, SPV_OP_SGreaterThanEqual, s0, c->c_u32_0), s1, s2);
        case OP3_MUL_LIT: case OP3_MUL_LIT_M2: case OP3_MUL_LIT_M4: case OP3_MUL_LIT_D2: {
            /* D3D LIT helper: src0 * clamp(src1, -128, 128), or -FLT_MAX when src2 <= 0 (legacy 0*x = 0 rule) */
            uint32_t e = glsl3(c, t, GLSL_FClamp, fb, const_f32(c, -128.0f), const_f32(c, 128.0f));
            uint32_t m = mul_legacy(c, fa, e);
            uint32_t bad = cmp(c, SPV_OP_FOrdLessThanEqual, fc, c->c_f32_0);
            unsigned sc = op & 3;
            r = R_(c, SPV_OP_Select, t, bad, const_f32(c, -3.402823466e+38f), m);
            if (sc == 1) r = fop2(c, SPV_OP_FMul, r, const_f32(c, 2.0f));
            else if (sc == 2) r = fop2(c, SPV_OP_FMul, r, const_f32(c, 4.0f));
            else if (sc == 3) r = fop2(c, SPV_OP_FMul, r, const_f32(c, 0.5f));
            return u_of(c, r);
        }
        default:
            warn(c, "unsupported OP3 0x%02x (%s)", op, al->info ? al->info->name : "?");
            return c->c_u32_0;
        }
    }

    switch (op) {
    case OP2_ADD: return u_of(c, fop2(c, SPV_OP_FAdd, fa, fb));
    case OP2_MUL: return u_of(c, mul_legacy(c, fa, fb));
    case OP2_MUL_IEEE: return u_of(c, fop2(c, SPV_OP_FMul, fa, fb));
    case OP2_MAX: case OP2_MIN: {
        /* legacy: a > b ? a : b (a NaN in either operand yields b) */
        uint32_t cnd = cmp(c, op == OP2_MAX ? SPV_OP_FOrdGreaterThan : SPV_OP_FOrdLessThan, fa, fb);
        return R_(c, SPV_OP_Select, c->t_u32, cnd, s0, s1);
    }
    case OP2_MAX_DX10: case OP2_MIN_DX10: {
        /* IEEE: a NaN operand yields the other one */
        uint32_t m = glsl2(c, t, op == OP2_MAX_DX10 ? GLSL_FMax : GLSL_FMin, fa, fb);
        uint32_t na = R_(c, SPV_OP_IsNan, c->t_bool, fa), nb = R_(c, SPV_OP_IsNan, c->t_bool, fb);
        m = R_(c, SPV_OP_Select, t, nb, fa, R_(c, SPV_OP_Select, t, na, fb, m));
        return u_of(c, m);
    }
    case OP2_SETE: case OP2_SETGT: case OP2_SETGE: case OP2_SETNE:
        return fbool(c, cmp_cc(c, al->info->cc, 0, s0, s1), false);
    case OP2_SETE_DX10: case OP2_SETGT_DX10: case OP2_SETGE_DX10: case OP2_SETNE_DX10:
        return fbool(c, cmp_cc(c, al->info->cc, 0, s0, s1), true);
    case OP2_SETE_INT: case OP2_SETGT_INT: case OP2_SETGE_INT: case OP2_SETNE_INT:
        return fbool(c, cmp_cc(c, al->info->cc, 1, s0, s1), true);
    case OP2_SETGT_UINT: case OP2_SETGE_UINT:
        return fbool(c, cmp_cc(c, al->info->cc, 2, s0, s1), true);
    case OP2_FRACT: return u_of(c, glsl(c, t, GLSL_Fract, fa));
    case OP2_TRUNC: return u_of(c, glsl(c, t, GLSL_Trunc, fa));
    case OP2_CEIL: return u_of(c, glsl(c, t, GLSL_Ceil, fa));
    case OP2_RNDNE: return u_of(c, glsl(c, t, GLSL_RoundEven, fa));
    case OP2_FLOOR: return u_of(c, glsl(c, t, GLSL_Floor, fa));
    case OP2_MOV: return s0;
    case OP2_NOP: return c->c_u32_0;
    case OP2_MOVA: case OP2_MOVA_FLOOR: case OP2_MOVA_INT: case OP2_MOVA_GPR_INT: {
        uint32_t iv;
        if (op == OP2_MOVA_INT || op == OP2_MOVA_GPR_INT) {
            iv = i_of(c, s0);
        } else {
            uint32_t rf = glsl(c, t, op == OP2_MOVA ? GLSL_RoundEven : GLSL_Floor, fa);
            rf = glsl3(c, t, GLSL_FClamp, rf, const_f32(c, -256.0f), const_f32(c, 255.0f));
            iv = R_(c, SPV_OP_ConvertFToS, c->t_i32, rf);
        }
        iv = glsl3(c, c->t_i32, GLSL_SClamp, iv, const_i32(c, -256), const_i32(c, 255));
        return u_of(c, bitcast(c, c->t_f32, iv));
    }
    case OP2_PRED_SETE: case OP2_PRED_SETGT: case OP2_PRED_SETGE: case OP2_PRED_SETNE:
    case OP2_PRED_SETE_PUSH: case OP2_PRED_SETGT_PUSH: case OP2_PRED_SETGE_PUSH: case OP2_PRED_SETNE_PUSH:
        *cnd = cmp_cc(c, al->info->cc, 0, s0, s1);
        return u_of(c, R_(c, SPV_OP_Select, t, *cnd, c->c_f32_0, c->c_f32_1));
    case OP2_PRED_SETE_INT: case OP2_PRED_SETGT_INT: case OP2_PRED_SETGE_INT: case OP2_PRED_SETNE_INT:
    case OP2_PRED_SETE_PUSH_INT: case OP2_PRED_SETGT_PUSH_INT: case OP2_PRED_SETGE_PUSH_INT:
    case OP2_PRED_SETNE_PUSH_INT: case OP2_PRED_SETLT_PUSH_INT: case OP2_PRED_SETLE_PUSH_INT:
        *cnd = cmp_cc(c, al->info->cc, 1, s0, s1);
        return R_(c, SPV_OP_Select, c->t_u32, *cnd, c->c_u32_0, c->c_u32_1);
    case OP2_PRED_SETGT_UINT: case OP2_PRED_SETGE_UINT:
        *cnd = cmp_cc(c, al->info->cc, 2, s0, s1);
        return R_(c, SPV_OP_Select, c->t_u32, *cnd, c->c_u32_0, c->c_u32_1);
    case OP2_PRED_SET_INV:
        *cnd = cmp(c, SPV_OP_FOrdEqual, fa, c->c_f32_0);
        return u_of(c, R_(c, SPV_OP_Select, t, *cnd, c->c_f32_0, c->c_f32_1));
    case OP2_PRED_SET_CLR:
        *cnd = c->c_false;
        return const_u32(c, 0x7f7fffffu);
    case OP2_PRED_SET_RESTORE:
        *cnd = cmp(c, SPV_OP_FOrdEqual, fa, c->c_f32_0);
        return u_of(c, R_(c, SPV_OP_Select, t, *cnd, c->c_f32_0, c->c_f32_1));
    case OP2_PRED_SET_POP:
        warn(c, "PRED_SET_POP approximated");
        *cnd = cmp(c, SPV_OP_FOrdEqual, fa, fb);
        return u_of(c, R_(c, SPV_OP_Select, t, *cnd, c->c_f32_0, c->c_f32_1));
    case OP2_KILLE: case OP2_KILLGT: case OP2_KILLGE: case OP2_KILLNE:
        *cnd = cmp_cc(c, al->info->cc, 0, s0, s1);
        return fbool(c, *cnd, false);
    case OP2_KILLGT_UINT: case OP2_KILLGE_UINT:
        *cnd = cmp_cc(c, al->info->cc, 2, s0, s1);
        return fbool(c, *cnd, false);
    case OP2_KILLE_INT: case OP2_KILLGT_INT: case OP2_KILLGE_INT: case OP2_KILLNE_INT:
        *cnd = cmp_cc(c, al->info->cc, 1, s0, s1);
        return fbool(c, *cnd, false);
    case OP2_AND_INT: return uop2(c, SPV_OP_BitwiseAnd, s0, s1);
    case OP2_OR_INT: return uop2(c, SPV_OP_BitwiseOr, s0, s1);
    case OP2_XOR_INT: return uop2(c, SPV_OP_BitwiseXor, s0, s1);
    case OP2_NOT_INT: return R_(c, SPV_OP_Not, c->t_u32, s0);
    case OP2_ADD_INT: return uop2(c, SPV_OP_IAdd, s0, s1);
    case OP2_SUB_INT: return uop2(c, SPV_OP_ISub, s0, s1);
    case OP2_MAX_INT: return glsl2(c, c->t_u32, GLSL_SMax, s0, s1);
    case OP2_MIN_INT: return glsl2(c, c->t_u32, GLSL_SMin, s0, s1);
    case OP2_MAX_UINT: return glsl2(c, c->t_u32, GLSL_UMax, s0, s1);
    case OP2_MIN_UINT: return glsl2(c, c->t_u32, GLSL_UMin, s0, s1);
    case OP2_ASHR_INT:
        return uop2(c, SPV_OP_ShiftRightArithmetic, s0, uop2(c, SPV_OP_BitwiseAnd, s1, const_u32(c, 31)));
    case OP2_LSHR_INT:
        return uop2(c, SPV_OP_ShiftRightLogical, s0, uop2(c, SPV_OP_BitwiseAnd, s1, const_u32(c, 31)));
    case OP2_LSHL_INT:
        return uop2(c, SPV_OP_ShiftLeftLogical, s0, uop2(c, SPV_OP_BitwiseAnd, s1, const_u32(c, 31)));
    case OP2_MULLO_INT: case OP2_MULLO_UINT: return uop2(c, SPV_OP_IMul, s0, s1);
    case OP2_MULHI_INT: case OP2_MULHI_UINT: {
        uint32_t st = ty_struct2u(c);
        uint32_t m = R_(c, op == OP2_MULHI_INT ? SPV_OP_SMulExtended : SPV_OP_UMulExtended, st, s0, s1);
        return R_(c, SPV_OP_CompositeExtract, c->t_u32, m, 1);
    }
    case OP2_RECIP_UINT: case OP2_RECIP_INT: {
        uint32_t z = cmp(c, SPV_OP_IEqual, s0, c->c_u32_0);
        uint32_t den = R_(c, SPV_OP_Select, c->t_u32, z, c->c_u32_1, s0);
        uint32_t q = R_(c, SPV_OP_UDiv, c->t_u64, const_u64(c, 1ull << 32), u32_to_u64(c, den));
        uint32_t q32 = R_(c, SPV_OP_UConvert, c->t_u32, q);
        return R_(c, SPV_OP_Select, c->t_u32, z, const_u32(c, 0xffffffffu), q32);
    }
    case OP2_FLT_TO_INT: {
        uint32_t nan = R_(c, SPV_OP_IsNan, c->t_bool, fa);
        uint32_t cl = glsl3(c, t, GLSL_FClamp, fa, const_f32(c, -2147483648.0f), const_f32(c, 2147483520.0f));
        uint32_t v = bitcast(c, c->t_u32, R_(c, SPV_OP_ConvertFToS, c->t_i32, cl));
        v = R_(c, SPV_OP_Select, c->t_u32, cmp(c, SPV_OP_FOrdGreaterThanEqual, fa, const_f32(c, 2147483648.0f)),
               const_u32(c, 0x7fffffffu), v);
        return R_(c, SPV_OP_Select, c->t_u32, nan, c->c_u32_0, v);
    }
    case OP2_FLT_TO_UINT: {
        uint32_t nan = R_(c, SPV_OP_IsNan, c->t_bool, fa);
        uint32_t cl = glsl3(c, t, GLSL_FClamp, fa, c->c_f32_0, const_f32(c, 4294967040.0f));
        uint32_t v = R_(c, SPV_OP_ConvertFToU, c->t_u32, cl);
        v = R_(c, SPV_OP_Select, c->t_u32, cmp(c, SPV_OP_FOrdGreaterThanEqual, fa, const_f32(c, 4294967296.0f)),
               const_u32(c, 0xffffffffu), v);
        return R_(c, SPV_OP_Select, c->t_u32, nan, c->c_u32_0, v);
    }
    case OP2_INT_TO_FLT: return u_of(c, R_(c, SPV_OP_ConvertSToF, t, s0));
    case OP2_UINT_TO_FLT: return u_of(c, R_(c, SPV_OP_ConvertUToF, t, s0));
    case OP2_EXP_IEEE: return u_of(c, glsl(c, t, GLSL_Exp2, fa));
    case OP2_LOG_IEEE: return u_of(c, glsl(c, t, GLSL_Log2, fa));
    case OP2_LOG_CLAMPED:
        return u_of(c, glsl2(c, t, GLSL_FMax, glsl(c, t, GLSL_Log2, fa), const_f32(c, -3.402823466e+38f)));
    case OP2_RECIP_IEEE: return u_of(c, fop2(c, SPV_OP_FDiv, c->c_f32_1, fa));
    case OP2_RECIP_CLAMPED: case OP2_RECIP_FF: {
        uint32_t q = fop2(c, SPV_OP_FDiv, c->c_f32_1, fa);
        return u_of(c, glsl3(c, t, GLSL_FClamp, q, const_f32(c, -3.402823466e+38f), const_f32(c, 3.402823466e+38f)));
    }
    case OP2_RECIPSQRT_IEEE: return u_of(c, glsl(c, t, GLSL_InverseSqrt, fa));
    case OP2_RECIPSQRT_CLAMPED: case OP2_RECIPSQRT_FF: {
        /* legacy rsq: 1/sqrt(|x|), clamped */
        uint32_t q = glsl(c, t, GLSL_InverseSqrt, glsl(c, t, GLSL_FAbs, fa));
        return u_of(c, glsl3(c, t, GLSL_FClamp, q, const_f32(c, -3.402823466e+38f), const_f32(c, 3.402823466e+38f)));
    }
    case OP2_SQRT_IEEE: return u_of(c, glsl(c, t, GLSL_Sqrt, fa));
    case OP2_SIN: case OP2_COS: {
        /* R600/RV6xx take radians (Mesa reduces to [-pi, pi]); R7xx take revolutions (reduces to [-0.5, 0.5]) */
        uint32_t arg = r600isa_chip_is_r700(c->chip) ? fop2(c, SPV_OP_FMul, fa, const_f32(c, 6.28318530717958647692f)) : fa;
        return u_of(c, glsl(c, t, op == OP2_SIN ? GLSL_Sin : GLSL_Cos, arg));
    }
    default:
        warn(c, "unsupported ALU op 0x%02x (%s)", op, al->info ? al->info->name : "?");
        (void)fl; (void)fc;
        return c->c_u32_0;
    }
}

/* ------------------------------------------------------------------------------------------
 * ALU groups
 * ---------------------------------------------------------------------------------------- */

static uint32_t act_load(tctx *c)
{
    return c->act_known ? c->c_true : load(c, c->t_bool, c->v_act);
}

static void act_set(tctx *c, uint32_t v, bool known)
{
    store(c, c->v_act, v);
    c->act_known = known;
}

static uint32_t post_mod(tctx *c, const r600isa_alu *al, uint32_t val)
{
    uint32_t f;

    if (!al->omod && !al->clamp) {
        return val;
    }
    f = f_of(c, val);
    if (al->omod == 1) f = fop2(c, SPV_OP_FMul, f, const_f32(c, 2.0f));
    else if (al->omod == 2) f = fop2(c, SPV_OP_FMul, f, const_f32(c, 4.0f));
    else if (al->omod == 3) f = fop2(c, SPV_OP_FMul, f, const_f32(c, 0.5f));
    if (al->clamp) {
        uint32_t gt = cmp(c, SPV_OP_FOrdGreaterThan, f, c->c_f32_0);
        uint32_t m = glsl2(c, c->t_f32, GLSL_FMin, f, c->c_f32_1);
        f = R_(c, SPV_OP_Select, c->t_f32, gt, m, c->c_f32_0);
    }
    return u_of(c, f);
}

static void demote_if(tctx *c, uint32_t cond)
{
    uint32_t then = spvb_id(&c->b), m = spvb_id(&c->b);

    sel_merge(c, m);
    cond_branch(c, cond, then, m);
    label(c, then);
    ensure_open(c);
    SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_DemoteToHelperInvocation);
    branch(c, m);
    label(c, m);
}

static void exec_group(tctx *c, const clause_ctx *cc, const r600isa_alu_group *g)
{
    const r600isa_alu *sl[5] = { NULL };
    uint32_t res[5] = { 0 }, cnd[5] = { 0 }, ec[5] = { 0 };
    uint32_t act = act_load(c), pred = 0;
    bool did4 = false;
    unsigned i, s;
    uint32_t pv_new[4] = { 0 }, ps_new = 0;
    uint32_t act_next = 0;
    bool act_updates = false;

    for (i = 0; i < g->n; i++) {
        sl[g->alu[i].slot] = &g->alu[i];
    }
    /* execution conditions */
    for (s = 0; s < 5; s++) {
        const r600isa_alu *al = sl[s];
        if (!al) {
            continue;
        }
        if (al->pred_sel >= 2) {
            if (!pred) {
                pred = load(c, c->t_bool, c->v_pred);
            }
            ec[s] = land(c, act, al->pred_sel == 3 ? pred : lnot(c, pred));
        } else {
            ec[s] = act;
        }
    }

    /* phase 1: compute results (all reads happen before any write) */
    for (s = 0; s < 5; s++) {
        const r600isa_alu *al = sl[s];
        unsigned slots;

        if (!al) {
            continue;
        }
        if (!al->info) {
            warn(c, "unknown ALU opcode 0x%02x%s", al->opcode, al->is_op3 ? " (op3)" : "");
            res[s] = c->c_u32_0;
            continue;
        }
        slots = r600isa_chip_is_r700(c->chip) ? al->info->slots_r700 : al->info->slots_r600;
        if (slots & R600ISA_SLOT_4) {
            if (!did4) {
                uint32_t a[4], b[4], v = c->c_u32_0;
                unsigned k;

                did4 = true;
                for (k = 0; k < 4; k++) {
                    const r600isa_alu *q = sl[k];
                    if (q && q->info == al->info) {
                        a[k] = read_src(c, cc, q, 0);
                        b[k] = al->info->nsrc > 1 ? read_src(c, cc, q, 1) : c->c_u32_0;
                    } else {
                        a[k] = b[k] = c->c_u32_0;
                    }
                }
                if (al->opcode == OP2_DOT4 || al->opcode == OP2_DOT4_IEEE) {
                    uint32_t sum = 0;
                    for (k = 0; k < 4; k++) {
                        uint32_t fa = f_of(c, a[k]), fb = f_of(c, b[k]);
                        uint32_t p = al->opcode == OP2_DOT4 ? mul_legacy(c, fa, fb) : fop2(c, SPV_OP_FMul, fa, fb);
                        sum = sum ? fop2(c, SPV_OP_FAdd, sum, p) : p;
                    }
                    v = u_of(c, sum);
                } else if (al->opcode == OP2_MAX4) {
                    uint32_t m = f_of(c, a[0]);
                    for (k = 1; k < 4; k++) {
                        m = glsl2(c, c->t_f32, GLSL_FMax, m, f_of(c, a[k]));
                    }
                    v = u_of(c, m);
                } else if (al->opcode == OP2_CUBE) {
                    /* inputs: slot0 (z,y) slot1 (z,x) slot2 (x,z) slot3 (y,z) */
                    uint32_t x = f_of(c, b[1]), y = f_of(c, b[0]), z = f_of(c, a[0]);
                    uint32_t ax = glsl(c, c->t_f32, GLSL_FAbs, x), ay = glsl(c, c->t_f32, GLSL_FAbs, y),
                             az = glsl(c, c->t_f32, GLSL_FAbs, z);
                    uint32_t zmaj = land(c, cmp(c, SPV_OP_FOrdGreaterThanEqual, az, ax),
                                         cmp(c, SPV_OP_FOrdGreaterThanEqual, az, ay));
                    uint32_t ymaj = cmp(c, SPV_OP_FOrdGreaterThanEqual, ay, ax);
                    uint32_t nx = R_(c, SPV_OP_FNegate, c->t_f32, x), ny = R_(c, SPV_OP_FNegate, c->t_f32, y),
                             nz = R_(c, SPV_OP_FNegate, c->t_f32, z);
                    uint32_t xneg = cmp(c, SPV_OP_FOrdLessThan, x, c->c_f32_0),
                             yneg = cmp(c, SPV_OP_FOrdLessThan, y, c->c_f32_0),
                             zneg = cmp(c, SPV_OP_FOrdLessThan, z, c->c_f32_0);
                    /* per face: sc, tc, ma, id */
                    uint32_t sc_z = R_(c, SPV_OP_Select, c->t_f32, zneg, nx, x);
                    uint32_t tc_z = ny;
                    uint32_t id_z = R_(c, SPV_OP_Select, c->t_f32, zneg, const_f32(c, 5.0f), const_f32(c, 4.0f));
                    uint32_t sc_y = x;
                    uint32_t tc_y = R_(c, SPV_OP_Select, c->t_f32, yneg, nz, z);
                    uint32_t id_y = R_(c, SPV_OP_Select, c->t_f32, yneg, const_f32(c, 3.0f), const_f32(c, 2.0f));
                    uint32_t sc_x = R_(c, SPV_OP_Select, c->t_f32, xneg, z, nz);
                    uint32_t tc_x = ny;
                    uint32_t id_x = R_(c, SPV_OP_Select, c->t_f32, xneg, const_f32(c, 1.0f), c->c_f32_0);
                    uint32_t sc = R_(c, SPV_OP_Select, c->t_f32, zmaj, sc_z, R_(c, SPV_OP_Select, c->t_f32, ymaj, sc_y, sc_x));
                    uint32_t tc = R_(c, SPV_OP_Select, c->t_f32, zmaj, tc_z, R_(c, SPV_OP_Select, c->t_f32, ymaj, tc_y, tc_x));
                    uint32_t id = R_(c, SPV_OP_Select, c->t_f32, zmaj, id_z, R_(c, SPV_OP_Select, c->t_f32, ymaj, id_y, id_x));
                    uint32_t mj = R_(c, SPV_OP_Select, c->t_f32, zmaj, az, R_(c, SPV_OP_Select, c->t_f32, ymaj, ay, ax));
                    uint32_t ma = fop2(c, SPV_OP_FMul, mj, const_f32(c, 2.0f));
                    uint32_t outv[4] = { u_of(c, tc), u_of(c, sc), u_of(c, ma), u_of(c, id) };   /* (t, s, 2*major, face) */
                    for (k = 0; k < 4; k++) {
                        if (sl[k] && sl[k]->info == al->info) {
                            res[k] = post_mod(c, sl[k], outv[k]);
                        }
                    }
                    continue;
                }
                for (k = 0; k < 4; k++) {
                    if (sl[k] && sl[k]->info == al->info) {
                        res[k] = post_mod(c, sl[k], v);
                    }
                }
            }
        } else {
            uint32_t s0 = c->c_u32_0, s1 = c->c_u32_0, s2 = c->c_u32_0, cn = 0, v;

            if (al->info->nsrc > 0) s0 = read_src(c, cc, al, 0);
            if (al->info->nsrc > 1) s1 = read_src(c, cc, al, 1);
            if (al->info->nsrc > 2) s2 = read_src(c, cc, al, 2);
            v = alu_op(c, al, s0, s1, s2, &cn);
            res[s] = post_mod(c, al, v);
            cnd[s] = cn;
        }
    }

    /* phase 2: commit */
    for (s = 0; s < 5; s++) {
        const r600isa_alu *al = sl[s];
        uint32_t fl;

        if (!al || !al->info || !res[s]) {
            continue;
        }
        fl = al->info->flags;
        if (fl & R600ISA_AF_MOVA) {
            uint32_t p = R_(c, SPV_OP_AccessChain, c->t_ptr_fn_u32, c->v_AR, const_u32(c, al->dst_chan));
            uint32_t v = res[s];
            if (ec[s] != c->c_true) {
                v = R_(c, SPV_OP_Select, c->t_u32, ec[s], v, load(c, c->t_u32, p));
            }
            store(c, p, v);
        } else if (al->write_mask || al->is_op3) {
            write_gpr_cond(c, al->dst_gpr, al->dst_chan, al->dst_rel, al->index_mode, res[s], ec[s]);
        }
        if (cnd[s]) {
            if (fl & R600ISA_AF_KILL) {
                if (c->is_ps) {
                    demote_if(c, land(c, ec[s], cnd[s]));
                }
            }
            if (fl & (R600ISA_AF_PRED | R600ISA_AF_PRED_PUSH)) {
                bool upd_exec = al->update_exec || (fl & R600ISA_AF_PRED_PUSH);
                if (al->update_pred || (fl & R600ISA_AF_PRED_PUSH && al->update_pred)) {
                    uint32_t old = pred ? pred : load(c, c->t_bool, c->v_pred);
                    store(c, c->v_pred, ec[s] == c->c_true ? cnd[s] : R_(c, SPV_OP_Select, c->t_bool, ec[s], cnd[s], old));
                }
                if (upd_exec) {
                    uint32_t base = act_next ? act_next : act;
                    act_next = ec[s] == c->c_true ? cnd[s] : R_(c, SPV_OP_Select, c->t_bool, ec[s], cnd[s], base);
                    act_updates = true;
                }
            }
        }
        if (s < 4) {
            pv_new[s] = res[s];
        } else {
            ps_new = res[s];
        }
    }
    if (act_updates) {
        act_set(c, act_next, false);
    }
    for (i = 0; i < 4; i++) {
        c->pv[i] = pv_new[i];
    }
    c->ps = ps_new;
}

static void exec_alu_clause(tctx *c, r600isa_prog_id prog, const r600isa_cf *cf)
{
    uint32_t ndw = cf->count * 2, pos = 0;
    const uint32_t *dw = c->rd->read(c->rd->user, prog, cf->addr * 2, ndw);
    clause_ctx cc;
    unsigned guard = 0;

    if (!dw) {
        fail(c, "cannot read ALU clause at qword %u (%u qwords)", cf->addr, cf->count);
        return;
    }
    cc.kc[0] = cf->kcache[0];
    cc.kc[1] = cf->kcache[1];
    memset(c->pv, 0, sizeof(c->pv));
    c->ps = 0;
    while (pos < ndw && guard++ < 512) {
        r600isa_alu_group g;
        int r = r600isa_decode_alu_group(c->chip, dw + pos, ndw - pos, &g);

        if (r <= 0) {
            fail(c, "bad ALU group in clause at qword %u", cf->addr);
            return;
        }
        exec_group(c, &cc, &g);
        pos += r;
    }
}

/* ------------------------------------------------------------------------------------------
 * Vertex fetch
 * ---------------------------------------------------------------------------------------- */

enum {
    FMT_8 = 1, FMT_16 = 5, FMT_16_FLOAT = 6, FMT_8_8 = 7, FMT_32 = 13, FMT_32_FLOAT = 14, FMT_16_16 = 15,
    FMT_16_16_FLOAT = 16, FMT_2_10_10_10 = 25, FMT_8_8_8_8 = 26, FMT_10_10_10_2 = 27, FMT_32_32 = 29,
    FMT_32_32_FLOAT = 30, FMT_16_16_16_16 = 31, FMT_16_16_16_16_FLOAT = 32, FMT_32_32_32_32 = 34,
    FMT_32_32_32_32_FLOAT = 35,
};

/* extract `nbits` (<=32) at byte offset `boff` (u32 id) of a guarded buffer; returns raw bits */
static uint32_t swap_word(tctx *c, uint32_t x, unsigned mode)
{
    if (mode == 2) {            /* 8IN32 */
        uint32_t b0 = uop2(c, SPV_OP_ShiftLeftLogical, x, const_u32(c, 24));
        uint32_t b1 = uop2(c, SPV_OP_ShiftLeftLogical, uop2(c, SPV_OP_BitwiseAnd, x, const_u32(c, 0xff00)), const_u32(c, 8));
        uint32_t b2 = uop2(c, SPV_OP_BitwiseAnd, uop2(c, SPV_OP_ShiftRightLogical, x, const_u32(c, 8)), const_u32(c, 0xff00));
        uint32_t b3 = uop2(c, SPV_OP_ShiftRightLogical, x, const_u32(c, 24));
        return uop2(c, SPV_OP_BitwiseOr, uop2(c, SPV_OP_BitwiseOr, b0, b1), uop2(c, SPV_OP_BitwiseOr, b2, b3));
    }
    if (mode == 1) {            /* 8IN16 */
        uint32_t lo = uop2(c, SPV_OP_ShiftLeftLogical, uop2(c, SPV_OP_BitwiseAnd, x, const_u32(c, 0x00ff00ff)), const_u32(c, 8));
        uint32_t hi = uop2(c, SPV_OP_BitwiseAnd, uop2(c, SPV_OP_ShiftRightLogical, x, const_u32(c, 8)), const_u32(c, 0x00ff00ff));
        return uop2(c, SPV_OP_BitwiseOr, lo, hi);
    }
    return x;
}

static uint32_t buf_bits(tctx *c, const bufdesc *d, uint32_t boff, unsigned nbytes, unsigned nbits, unsigned endian)
{
    uint32_t end = uop2(c, SPV_OP_IAdd, boff, const_u32(c, nbytes));
    uint32_t nz = cmp(c, SPV_OP_INotEqual, d->base64, const_u64(c, 0));
    uint32_t inb = land(c, cmp(c, SPV_OP_ULessThanEqual, end, d->size), cmp(c, SPV_OP_UGreaterThanEqual, end, boff));
    uint32_t ok = land(c, nz, inb);
    uint32_t addr = R_(c, SPV_OP_IAdd, c->t_u64, d->base64, u32_to_u64(c, boff));
    uint32_t safe = R_(c, SPV_OP_Select, c->t_u64, ok, addr, c->di_base);
    uint32_t al = R_(c, SPV_OP_BitwiseAnd, c->t_u64, safe, const_u64(c, ~3ull));
    uint32_t low2 = R_(c, SPV_OP_UConvert, c->t_u32, R_(c, SPV_OP_BitwiseAnd, c->t_u64, safe, const_u64(c, 3)));
    uint32_t sh = uop2(c, SPV_OP_ShiftLeftLogical, low2, const_u32(c, 3));
    uint32_t lo = swap_word(c, load_u32_at(c, al), endian);
    uint32_t hi = swap_word(c, load_u32_at(c, R_(c, SPV_OP_IAdd, c->t_u64, al, const_u64(c, 4))), endian);
    uint32_t comb = R_(c, SPV_OP_BitwiseOr, c->t_u64,
                       R_(c, SPV_OP_ShiftLeftLogical, c->t_u64, u32_to_u64(c, hi), const_u32(c, 32)),
                       u32_to_u64(c, lo));
    uint32_t v = R_(c, SPV_OP_UConvert, c->t_u32, R_(c, SPV_OP_ShiftRightLogical, c->t_u64, comb, sh));

    if (nbits < 32) {
        v = uop2(c, SPV_OP_BitwiseAnd, v, const_u32(c, (1u << nbits) - 1));
    }
    return R_(c, SPV_OP_Select, c->t_u32, ok, v, c->c_u32_0);
}

/* convert a raw field to the destination number format; returns u32 bits (float or int) */
static uint32_t conv_field(tctx *c, uint32_t raw, unsigned nbits, bool is_float, unsigned num_format, bool sgn)
{
    uint32_t t = c->t_f32;
    uint32_t f;

    if (is_float) {
        if (nbits == 32) {
            return raw;
        }
        {
            uint32_t v2 = R_(c, SPV_OP_ExtInst, c->t_v2f, c->ext_glsl, 62 /* UnpackHalf2x16 */, raw);
            return u_of(c, R_(c, SPV_OP_CompositeExtract, t, v2, 0));
        }
    }
    if (nbits == 32 && num_format == 1) {
        return raw;
    }
    {
        uint32_t iv = raw;
        if (sgn && nbits < 32) {
            iv = R_(c, SPV_OP_BitFieldSExtract, c->t_u32, raw, c->c_u32_0, const_u32(c, nbits));
        }
        if (num_format == 1) {
            return iv;
        }
        f = sgn ? R_(c, SPV_OP_ConvertSToF, t, iv) : R_(c, SPV_OP_ConvertUToF, t, iv);
        if (num_format == 0) {
            if (sgn) {
                f = fop2(c, SPV_OP_FMul, f, const_f32(c, 1.0f / (float)((nbits == 32) ? 2147483647.0 : (double)((1u << (nbits - 1)) - 1))));
                f = glsl2(c, t, GLSL_FMax, f, const_f32(c, -1.0f));
            } else {
                f = fop2(c, SPV_OP_FMul, f, const_f32(c, (float)(1.0 / (nbits == 32 ? 4294967295.0 : (double)((1u << nbits) - 1)))));
            }
        }
        return u_of(c, f);
    }
}

/* unsigned 5-bit exponent float with `mb` mantissa bits packed in the low (5 + mb) bits */
static uint32_t small_float(tctx *c, uint32_t raw, unsigned mb)
{
    uint32_t mant = uop2(c, SPV_OP_BitwiseAnd, raw, const_u32(c, (1u << mb) - 1));
    uint32_t exp = uop2(c, SPV_OP_BitwiseAnd, uop2(c, SPV_OP_ShiftRightLogical, raw, const_u32(c, mb)), const_u32(c, 31));
    uint32_t fm = fop2(c, SPV_OP_FDiv, R_(c, SPV_OP_ConvertUToF, c->t_f32, mant), const_f32(c, (float)(1u << mb)));
    uint32_t norm = R_(c, SPV_OP_ExtInst, c->t_f32, c->ext_glsl, GLSL_Ldexp, fop2(c, SPV_OP_FAdd, c->c_f32_1, fm),
                       R_(c, SPV_OP_ISub, c->t_i32, bitcast(c, c->t_i32, exp), const_i32(c, 15)));
    uint32_t sub = fop2(c, SPV_OP_FMul, fm, const_f32(c, 6.103515625e-05f));
    uint32_t inf = R_(c, SPV_OP_Select, c->t_f32, cmp(c, SPV_OP_IEqual, mant, c->c_u32_0), const_f32(c, INFINITY),
                      const_f32(c, NAN));
    uint32_t r = R_(c, SPV_OP_Select, c->t_f32, cmp(c, SPV_OP_IEqual, exp, c->c_u32_0), sub,
                    R_(c, SPV_OP_Select, c->t_f32, cmp(c, SPV_OP_IEqual, exp, const_u32(c, 31)), inf, norm));
    return u_of(c, r);
}

static void gs_ring_fetch(tctx *c, const r600isa_vtx *v, uint32_t cond);

static void emit_vtx(tctx *c, const r600isa_vtx *vin, uint32_t cond)
{
    r600isa_vtx vcopy = *vin;
    const r600isa_vtx *v = &vcopy;
    unsigned slot = v->buffer_id >= 160 ? v->buffer_id - 160 : v->buffer_id;
    bool texbuf = v->buffer_id >= 18 && v->buffer_id < 34;
    unsigned ncomp = 0, bits = 0;
    bool is_float = false, packed = false;
    uint32_t comp[4] = { 0, 0, 0, 0 };
    uint32_t idx, boff, k;
    bufdesc d;
    uint32_t zero = c->c_u32_0;
    uint32_t one_f = const_u32(c, 0x3f800000);

    if (c->is_gs && v->fetch_type == 2 && v->buffer_id == R600ISA_GS_RING_BUFFER) {
        gs_ring_fetch(c, v, cond);
        return;
    }
    if (v->fetch_type == 2 && v->buffer_id < 16 && !v->use_const_fields) {
        /* constant-buffer fetch (relative addressing of constant buffers): vec4 at index GPR[src].x + offset/16 */
        unsigned k;
        uint32_t cidx = uop2(c, SPV_OP_IAdd, read_gpr(c, v->src_gpr, v->src_sel_x & 3, v->src_rel, 0),
                             const_u32(c, v->offset / 16));
        uint32_t cv[4];

        if (v->buffer_id >= 15) {
            warn(c, "fetch from driver constant buffer %u not supported", v->buffer_id);
            return;
        }
        for (k = 0; k < 4; k++) {
            cv[k] = kcache_load(c, v->buffer_id, cidx, k);
        }
        for (k = 0; k < 4; k++) {
            unsigned sel = v->dst_sel[k];
            uint32_t val;

            if (sel == 7) {
                continue;
            }
            val = sel < 4 ? cv[sel] : sel == 4 ? c->c_u32_0 : const_u32(c, 0x3f800000);
            write_gpr_cond(c, v->dst_gpr, k, v->dst_rel, 0, val, cond);
        }
        return;
    }
    if (v->op == 1) {
        /* SEMANTIC fetch: the semantic id selects the vertex resource through the SQ_VTX_SEMANTIC table (index n =
         * resource n; the data lands in GPR n - hardware semantics approximated, see docs/isa-notes.md) */
        unsigned n;
        for (n = 0; n < 32; n++) {
            if ((c->key->vtx_semantic[n] & 0xff) == v->semantic_id) {
                break;
            }
        }
        if (n >= 16) {
            warn(c, "SEMANTIC fetch of unmapped semantic %u", v->semantic_id);
            return;
        }
        warn(c, "SEMANTIC fetch approximated (dst GPR = table index)");
        vcopy.op = 0;
        vcopy.buffer_id = 160 + n;
        texbuf = false;
        slot = n;
        vcopy.dst_gpr = n;
        vcopy.use_const_fields = true;
    }
    if (v->op != 0) {
        warn(c, "unsupported vertex fetch op %u", v->op);
        return;
    }
    if (texbuf) {
#if R600_NUM_VTX_RES >= 32
        slot = 16 + (v->buffer_id - 18);
#else
        slot = v->buffer_id - 18;
#endif
        c->out->tex_used_mask |= 1ull << v->buffer_id;
    }
    if (slot >= R600_NUM_VTX_RES) {
        warn(c, "vertex buffer id %u out of range", v->buffer_id);
        return;
    }
    c->out->vs_input_mask |= 1u << slot;
    if (vcopy.use_const_fields && (texbuf ? c->key->tex[v->buffer_id].buf_fmt : (slot < 16 ? c->key->vtx_fmt[slot] : 0))) {
        /* format comes from the vertex resource constant (SQ_VTX_CONSTANT_WORD2): taken from the shader key */
        uint32_t f = texbuf ? c->key->tex[v->buffer_id].buf_fmt : c->key->vtx_fmt[slot];
        vcopy.use_const_fields = false;
        vcopy.data_format = f & 63;
        vcopy.num_format = (f >> 6) & 3;
        vcopy.format_comp = (f >> 8) & 1;
        vcopy.srf_mode = (f >> 9) & 1;
        vcopy.endian_swap = (f >> 10) & 3;
    }
    switch (v->use_const_fields ? FMT_32_32_32_32_FLOAT : v->data_format) {
    case FMT_8: ncomp = 1; bits = 8; break;
    case FMT_8_8: ncomp = 2; bits = 8; break;
    case FMT_8_8_8_8: ncomp = 4; bits = 8; break;
    case FMT_16: ncomp = 1; bits = 16; break;
    case FMT_16_16: ncomp = 2; bits = 16; break;
    case FMT_16_16_16_16: ncomp = 4; bits = 16; break;
    case FMT_16_FLOAT: ncomp = 1; bits = 16; is_float = true; break;
    case FMT_16_16_FLOAT: ncomp = 2; bits = 16; is_float = true; break;
    case FMT_16_16_16_16_FLOAT: ncomp = 4; bits = 16; is_float = true; break;
    case 44: ncomp = 3; bits = 8; break;                          /* 8_8_8 */
    case 45: ncomp = 3; bits = 16; break;                         /* 16_16_16 */
    case 46: ncomp = 3; bits = 16; is_float = true; break;        /* 16_16_16_FLOAT */
    case 47: ncomp = 3; bits = 32; break;                         /* 32_32_32 */
    case 48: ncomp = 3; bits = 32; is_float = true; break;        /* 32_32_32_FLOAT */
    case FMT_32: ncomp = 1; bits = 32; break;
    case FMT_32_32: ncomp = 2; bits = 32; break;
    case FMT_32_32_32_32: ncomp = 4; bits = 32; break;
    case FMT_32_FLOAT: ncomp = 1; bits = 32; is_float = true; break;
    case FMT_32_32_FLOAT: ncomp = 2; bits = 32; is_float = true; break;
    case FMT_32_32_32_32_FLOAT: ncomp = 4; bits = 32; is_float = true; break;
    case FMT_10_10_10_2: ncomp = 4; packed = true; break;
    case 25: ncomp = 4; packed = true; break;   /* 2_10_10_10 */
    case 8: ncomp = 3; packed = true; break;    /* 5_6_5 */
    case 21: case 22: case 23: case 24: ncomp = 3; packed = true; break;   /* 10_11_11 / 11_11_10 (+float) */
    case 11: ncomp = 4; packed = true; break;   /* 4_4_4_4 */
    case 10: ncomp = 4; packed = true; break;   /* 1_5_5_5 */
    case 12: ncomp = 4; packed = true; break;   /* 5_5_5_1 */
    case 17: ncomp = 2; packed = true; break;   /* 8_24 */
    case 19: ncomp = 2; packed = true; break;   /* 24_8 */
    default:
        warn(c, "unsupported vertex data format %u", v->data_format);
        break;
    }
    if (v->use_const_fields) {
        warn(c, "VTX USE_CONST_FIELDS: assuming 4xFLOAT32");
        is_float = true;
    }
    if (v->num_format == 1 && is_float) {
        is_float = false;
    }
    d = load_bufdesc(c, di_off(stage_idx(c)) + offsetof(r600_drawinfo_stage, vtx) + slot * sizeof(r600_drawinfo_buffer));
    idx = read_gpr(c, v->src_gpr, v->src_sel_x & 3, v->src_rel, 0);
    boff = uop2(c, SPV_OP_IAdd, uop2(c, SPV_OP_IMul, idx, d.stride), const_u32(c, v->offset));
    (void)zero;
    if (packed) {
        static const struct { unsigned bytes, n, sh[4], w[4]; } pk[] = {
            /* 10_10_10_2 */ { 4, 4, { 0, 10, 20, 30 }, { 10, 10, 10, 2 } },
            /* 2_10_10_10 */ { 4, 4, { 0, 2, 12, 22 }, { 2, 10, 10, 10 } },
            /* 5_6_5 */ { 2, 3, { 0, 5, 11, 0 }, { 5, 6, 5, 0 } },
            /* 4_4_4_4 */ { 2, 4, { 0, 4, 8, 12 }, { 4, 4, 4, 4 } },
            /* 1_5_5_5 */ { 2, 4, { 0, 1, 6, 11 }, { 1, 5, 5, 5 } },
            /* 5_5_5_1 */ { 2, 4, { 0, 5, 10, 15 }, { 5, 5, 5, 1 } },
            /* 8_24 */ { 4, 2, { 0, 8, 0, 0 }, { 8, 24, 0, 0 } },
            /* 24_8 */ { 4, 2, { 0, 24, 0, 0 }, { 24, 8, 0, 0 } },
            /* 10_11_11 */ { 4, 3, { 0, 10, 21, 0 }, { 10, 11, 11, 0 } },
            /* 11_11_10 */ { 4, 3, { 0, 11, 22, 0 }, { 11, 11, 10, 0 } },
        };
        bool pfloat = v->data_format == 22 || v->data_format == 24;
        unsigned pi = v->data_format == FMT_10_10_10_2 ? 0 : v->data_format == 25 ? 1 : v->data_format == 8 ? 2 :
                      v->data_format == 11 ? 3 : v->data_format == 10 ? 4 : v->data_format == 12 ? 5 :
                      v->data_format == 17 ? 6 : v->data_format == 19 ? 7 :
                      (v->data_format == 21 || v->data_format == 22) ? 8 : 9;
        uint32_t raw = buf_bits(c, &d, boff, pk[pi].bytes, pk[pi].bytes * 8, v->endian_swap);
        for (k = 0; k < pk[pi].n; k++) {
            uint32_t f = R_(c, SPV_OP_BitFieldUExtract, c->t_u32, raw, const_u32(c, pk[pi].sh[k]), const_u32(c, pk[pi].w[k]));
            comp[k] = pfloat ? small_float(c, f, pk[pi].w[k] == 10 ? 5 : 6) :
                      conv_field(c, f, pk[pi].w[k], false, v->num_format, v->format_comp);
        }
        for (; k < 4; k++) {
            comp[k] = k == 3 ? (v->num_format == 1 ? c->c_u32_1 : one_f) : c->c_u32_0;
        }
    } else {
        for (k = 0; k < ncomp; k++) {
            uint32_t o = uop2(c, SPV_OP_IAdd, boff, const_u32(c, k * bits / 8));
            uint32_t raw = buf_bits(c, &d, o, bits / 8, bits, v->endian_swap);
            comp[k] = conv_field(c, raw, bits, is_float, v->num_format, v->format_comp);
        }
        for (; k < 4; k++) {
            comp[k] = k == 3 ? (v->num_format == 1 ? c->c_u32_1 : one_f) : c->c_u32_0;
        }
    }
    for (k = 0; k < 4; k++) {
        unsigned sel = v->dst_sel[k];
        uint32_t val;

        if (sel == 7) {
            continue;
        }
        val = sel < 4 ? comp[sel] : sel == 4 ? c->c_u32_0 : one_f;
        write_gpr_cond(c, v->dst_gpr, k, v->dst_rel, 0, val, cond);
    }
}

/* ------------------------------------------------------------------------------------------
 * Texture fetch
 * ---------------------------------------------------------------------------------------- */

static uint32_t ty_image(tctx *c, unsigned dim, unsigned type, bool depth)
{
    static const unsigned spv_dim[] = { 0, SPV_Dim1D, SPV_Dim2D, SPV_Dim3D, SPV_DimCube, SPV_Dim1D, SPV_Dim2D, SPV_Dim2D, SPV_DimBuffer };
    uint32_t st = type == R600ISA_TEXT_SINT ? c->t_i32 : type == R600ISA_TEXT_UINT ? c->t_u32 : c->t_f32;
    unsigned arrayed = dim == R600ISA_DIM_1D_ARRAY || dim == R600ISA_DIM_2D_ARRAY;
    unsigned ms = dim == R600ISA_DIM_2D_MSAA;
    const uint32_t o[] = { st, spv_dim[dim], depth ? 1 : 0, arrayed, ms, 1, 0 };
    bool found;
    uint32_t id = spvb_cached(&c->b, K_IMAGE, st, spv_dim[dim], depth, arrayed, ms * 2 + (dim == R600ISA_DIM_BUFFER), &found);
    uint32_t w[8];

    if (!found) {
        w[0] = id;
        memcpy(w + 1, o, sizeof(o));
        spvb_emit(&c->b, SPVB_SEC_TYPES, SPV_OP_TypeImage, 8, w);
    }
    return id;
}

static void add_binding(tctx *c, unsigned kind, unsigned hw_slot, unsigned binding, const r600isa_tex_key *tk)
{
    r600isa_output *o = c->out;

    if (o->nbindings < R600ISA_MAX_BINDINGS) {
        r600isa_binding *b = &o->bindings[o->nbindings++];
        memset(b, 0, sizeof(*b));
        b->set = c->key->descriptor_set;
        b->kind = kind;
        b->binding = binding;
        b->hw_slot = hw_slot;
        if (tk) {
            b->dim = tk->dim;
            b->type = tk->type;
            b->depth = tk->depth;
        }
    }
}

static uint32_t get_tex_var(tctx *c, unsigned idx, const r600isa_tex_key *tk)
{
    if (!c->v_tex[idx]) {
        uint32_t t = ty_image(c, tk->dim, tk->type, tk->depth);
        uint32_t v = new_global_var(c, t, SPV_SC_UniformConstant, true);
        c->t_tex_img[idx] = t;
        decorate(c, v, SPV_DEC_DescriptorSet, 1, c->key->descriptor_set);
        decorate(c, v, SPV_DEC_Binding, 1, c->next_binding);
        add_binding(c, R600ISA_BIND_TEXTURE, idx, c->next_binding, tk);
        c->next_binding++;
        c->v_tex[idx] = v;
    }
    return c->v_tex[idx];
}

static uint32_t get_smp_var(tctx *c, unsigned sid)
{
    sid &= 31;
    if (!c->v_smp[sid]) {
        uint32_t v;
        if (!c->t_sampler) {
            const uint32_t o[] = { 0 };
            bool found;
            uint32_t id = spvb_cached(&c->b, K_SAMPLER, 0, 0, 0, 0, 0, &found);
            (void)o;
            if (!found) {
                SPVB_EMIT(&c->b, SPVB_SEC_TYPES, SPV_OP_TypeSampler, id);
            }
            c->t_sampler = id;
        }
        v = new_global_var(c, c->t_sampler, SPV_SC_UniformConstant, true);
        decorate(c, v, SPV_DEC_DescriptorSet, 1, c->key->descriptor_set);
        decorate(c, v, SPV_DEC_Binding, 1, c->next_binding);
        add_binding(c, R600ISA_BIND_SAMPLER, sid, c->next_binding, NULL);
        c->next_binding++;
        c->v_smp[sid] = v;
    }
    return c->v_smp[sid];
}

enum {
    TEX_LD = 3, TEX_RESINFO = 4, TEX_GET_NSAMPLES = 5, TEX_GET_LOD = 6, TEX_GRAD_H = 7, TEX_GRAD_V = 8,
    TEX_SET_GRAD_H = 0xb, TEX_SET_GRAD_V = 0xc, TEX_PASS = 0xd, TEX_SET_CUBEMAP_INDEX = 0xe, TEX_FETCH4 = 0xf,
    TEX_SAMPLE_BASE = 0x10,
};

static uint32_t compose_vec(tctx *c, uint32_t type, unsigned n, const uint32_t *e)
{
    if (n == 1) {
        return e[0];
    }
    {
        uint32_t w[6];
        unsigned i;
        w[0] = type;
        w[1] = 0;
        for (i = 0; i < n; i++) {
            w[2 + i] = e[i];
        }
        ensure_open(c);
        w[1] = spvb_id(&c->b);
        spvb_emit(&c->b, SPVB_SEC_BODY, SPV_OP_CompositeConstruct, n + 2, w);
        return w[1];
    }
}

static uint32_t ty_fvec(tctx *c, unsigned n) { return n == 1 ? c->t_f32 : n == 2 ? c->t_v2f : n == 3 ? c->t_v3f : c->t_v4f; }
static uint32_t ty_ivec(tctx *c, unsigned n) { return n == 1 ? c->t_i32 : n == 2 ? c->t_v2i : n == 3 ? c->t_v3i : c->t_v4i; }

static void emit_tex(tctx *c, const r600isa_tex *t, uint32_t cond)
{
    unsigned rid = t->resource_id, kidx = (rid >= R600ISA_MAX_TEX && rid >= 160) ? rid - 160 : rid;
    r600isa_tex_key tk = { 0 };
    uint32_t src[4], res[4];
    unsigned k, op = t->op;
    bool wrote_res = false;

    for (k = 0; k < 4; k++) {
        unsigned sel = t->src_sel[k];
        if (sel < 4) {
            src[k] = read_gpr(c, t->src_gpr, sel, t->src_rel, 0);
        } else {
            src[k] = sel == 5 ? const_u32(c, 0x3f800000) : c->c_u32_0;
        }
    }
    if (kidx < R600ISA_MAX_TEX) {
        tk = c->key->tex[kidx];
        if (tk.dim > R600ISA_DIM_BUFFER) tk.dim = R600ISA_DIM_NONE;
        if (tk.type > R600ISA_TEXT_UINT) tk.type = R600ISA_TEXT_FLOAT;
    }
    res[0] = res[1] = res[2] = c->c_u32_0;
    res[3] = const_u32(c, 0x3f800000);

    if (op == TEX_SET_GRAD_H || op == TEX_SET_GRAD_V) {
        for (k = 0; k < 4; k++) {
            if (op == TEX_SET_GRAD_H) c->grad_h[k] = f_of(c, src[k]); else c->grad_v[k] = f_of(c, src[k]);
        }
        c->have_grad = true;
        return;
    }
    if (op == TEX_PASS || op == TEX_SET_CUBEMAP_INDEX) {
        return;
    }
    if (op == TEX_GRAD_H || op == TEX_GRAD_V) {
        for (k = 0; k < 4; k++) {
            uint32_t f = f_of(c, src[k]);
            res[k] = (c->is_vs || c->is_gs) ? c->c_u32_0 : u_of(c, R_(c, op == TEX_GRAD_H ? SPV_OP_DPdx : SPV_OP_DPdy, c->t_f32, f));
        }
        wrote_res = true;
    } else if (tk.dim == R600ISA_DIM_NONE || tk.dim == R600ISA_DIM_BUFFER || tk.dim == R600ISA_DIM_2D_MSAA) {
        if (tk.dim != R600ISA_DIM_NONE) {
            warn(c, "texture dim %u not supported (resource %u)", tk.dim, rid);
        }
        wrote_res = true;
    } else {
        unsigned dim = tk.dim;
        unsigned ncoord = dim == R600ISA_DIM_1D ? 1 : (dim == R600ISA_DIM_2D || dim == R600ISA_DIM_1D_ARRAY) ? 2 : 3;
        unsigned nbase = dim == R600ISA_DIM_1D ? 1 : (dim == R600ISA_DIM_2D || dim == R600ISA_DIM_1D_ARRAY) ? (dim == R600ISA_DIM_2D ? 2 : 1) :
                         (dim == R600ISA_DIM_3D || dim == R600ISA_DIM_CUBE) ? 3 : 2;
        uint32_t tvar = get_tex_var(c, kidx, &tk);
        uint32_t timg = c->t_tex_img[kidx];
        uint32_t img = load(c, timg, tvar);
        uint32_t rt = tk.type == R600ISA_TEXT_SINT ? c->t_v4i : tk.type == R600ISA_TEXT_UINT ? c->t_v4u : c->t_v4f;
        uint32_t rv = 0;
        uint32_t fcoord[4];
        uint32_t coord, ccomp[3];

        for (k = 0; k < 4; k++) {
            fcoord[k] = f_of(c, src[k]);
        }
        if (op == TEX_GET_LOD) {
            uint32_t smv = get_smp_var(c, t->sampler_id);
            uint32_t sm = load(c, c->t_sampler, smv);
            uint32_t sit = type_simple(c, K_SAMPIMG, timg, 0, 0, 0, 0, SPV_OP_TypeSampledImage, 1, &timg);
            uint32_t si = R_(c, SPV_OP_SampledImage, sit, img, sm);
            uint32_t cc2 = dim == R600ISA_DIM_1D ? fcoord[0] :
                           (dim == R600ISA_DIM_2D || dim == R600ISA_DIM_1D_ARRAY) ? compose_vec(c, c->t_v2f, 2, fcoord) :
                           compose_vec(c, c->t_v3f, 3, fcoord);
            uint32_t ql = R_(c, SPV_OP_ImageQueryLod, c->t_v2f, si, cc2);
            res[0] = u_of(c, R_(c, SPV_OP_CompositeExtract, c->t_f32, ql, 0));
            res[1] = u_of(c, R_(c, SPV_OP_CompositeExtract, c->t_f32, ql, 1));
            res[2] = res[3] = c->c_u32_0;
            wrote_res = true;
            goto write;
        }
        if (op == TEX_RESINFO) {
            uint32_t lod = i_of(c, src[0]);
            unsigned nq = dim == R600ISA_DIM_1D ? 1 : (dim == R600ISA_DIM_2D || dim == R600ISA_DIM_CUBE || dim == R600ISA_DIM_1D_ARRAY) ? 2 : 3;
            uint32_t sz = R_(c, SPV_OP_ImageQuerySizeLod, ty_ivec(c, nq), img, lod);
            uint32_t lv = R_(c, SPV_OP_ImageQueryLevels, c->t_i32, img);
            for (k = 0; k < 3; k++) {
                if (k < nq) {
                    res[k] = nq == 1 ? bitcast(c, c->t_u32, sz) :
                             bitcast(c, c->t_u32, R_(c, SPV_OP_CompositeExtract, c->t_i32, sz, k));
                } else {
                    res[k] = c->c_u32_1;
                }
            }
            res[3] = bitcast(c, c->t_u32, lv);
            wrote_res = true;
            goto write;
        }
        if (op == TEX_LD) {
            uint32_t ic[3], lod = i_of(c, src[3]);
            for (k = 0; k < 3; k++) ic[k] = i_of(c, src[k]);
            if (dim == R600ISA_DIM_1D) coord = ic[0];
            else if (dim == R600ISA_DIM_2D || dim == R600ISA_DIM_1D_ARRAY) coord = compose_vec(c, c->t_v2i, 2, ic);
            else coord = compose_vec(c, c->t_v3i, 3, ic);
            if (dim == R600ISA_DIM_CUBE) {
                warn(c, "LD on cube texture");
                wrote_res = true;
                goto write;
            }
            rv = R_(c, SPV_OP_ImageFetch, rt, img, coord, SPV_IMG_LOD, lod);
            goto extract;
        }
        {
            uint32_t smv = get_smp_var(c, t->sampler_id);
            if (op >= TEX_SAMPLE_BASE && (op & 8)) {
                c->smp_cmp[t->sampler_id & 31] = true;
            }
            uint32_t sm = load(c, c->t_sampler, smv);
            uint32_t sit = type_simple(c, K_SAMPIMG, timg, 0, 0, 0, 0, SPV_OP_TypeSampledImage, 1, &timg);
            uint32_t si = R_(c, SPV_OP_SampledImage, sit, img, sm);
            bool dref = op >= TEX_SAMPLE_BASE && (op & 8);
            if (dref && dim == R600ISA_DIM_3D) {
                warn(c, "depth compare on 3D texture");
                wrote_res = true;
                goto write;
            }
            unsigned mode = op & 7;
            uint32_t lodv = 0, biasv = 0, dre = 0;
            uint32_t opmask = 0, opargs[6], nop = 0;
            uint32_t sret = dref ? c->t_f32 : rt;

            if (op < TEX_SAMPLE_BASE) {
                warn(c, "unsupported TEX op 0x%x", op);
                wrote_res = true;
                goto write;
            }
            (void)nbase;
            /* unnormalized coordinates -> normalized */
            for (k = 0; k < 3; k++) {
                ccomp[k] = fcoord[k];
            }
            if (dim != R600ISA_DIM_CUBE) {
                unsigned nn = dim == R600ISA_DIM_2D_ARRAY ? 2 : dim == R600ISA_DIM_1D_ARRAY ? 1 : ncoord;
                bool need = false;
                for (k = 0; k < nn; k++) if (!t->coord_type[k]) need = true;
                if (need) {
                    uint32_t nq = dim == R600ISA_DIM_1D ? 1 : (dim == R600ISA_DIM_2D || dim == R600ISA_DIM_1D_ARRAY) ? 2 : 3;
                    uint32_t sz = R_(c, SPV_OP_ImageQuerySizeLod, ty_ivec(c, nq), img, const_i32(c, 0));
                    for (k = 0; k < nn; k++) {
                        if (!t->coord_type[k]) {
                            uint32_t s1 = nq == 1 ? sz : R_(c, SPV_OP_CompositeExtract, c->t_i32, sz, k);
                            ccomp[k] = fop2(c, SPV_OP_FDiv, ccomp[k], R_(c, SPV_OP_ConvertSToF, c->t_f32, s1));
                        }
                    }
                }
                if (dim == R600ISA_DIM_2D && t->coord_type[1] && kidx < 16) {
                    /* the renderer may hold a shortened copy of a huge linear texture: rescale normalized t */
                    uint32_t va = c_u64_add_off(c, c->di_base, offsetof(r600_drawinfo, tex_vscale_m1) + (stage_idx(c) * 16 + kidx) * 4);
                    uint32_t fac = fop2(c, SPV_OP_FAdd, c->c_f32_1, f_of(c, load_u32_at(c, va)));

                    ccomp[1] = fop2(c, SPV_OP_FMul, ccomp[1], fac);
                }
            }
            if (dim == R600ISA_DIM_1D) {
                coord = ccomp[0];
            } else if (dim == R600ISA_DIM_2D) {
                coord = compose_vec(c, c->t_v2f, 2, ccomp);
            } else if (dim == R600ISA_DIM_3D) {
                coord = compose_vec(c, c->t_v3f, 3, ccomp);
            } else if (dim == R600ISA_DIM_1D_ARRAY) {
                uint32_t e[2] = { ccomp[0], glsl(c, c->t_f32, GLSL_RoundEven, fcoord[1]) };
                coord = compose_vec(c, c->t_v2f, 2, e);
            } else if (dim == R600ISA_DIM_2D_ARRAY) {
                uint32_t e[3] = { ccomp[0], ccomp[1], glsl(c, c->t_f32, GLSL_RoundEven, fcoord[2]) };
                coord = compose_vec(c, c->t_v3f, 3, e);
            } else { /* cube: (s', t', face) -> direction */
                uint32_t half_ = const_f32(c, 1.5f), two = const_f32(c, 2.0f), one = c->c_f32_1;
                uint32_t sc = fop2(c, SPV_OP_FMul, fop2(c, SPV_OP_FSub, fcoord[0], half_), two);
                uint32_t tc = fop2(c, SPV_OP_FMul, fop2(c, SPV_OP_FSub, fcoord[1], half_), two);
                uint32_t face = R_(c, SPV_OP_ConvertFToS, c->t_i32, glsl(c, c->t_f32, GLSL_RoundEven, fcoord[2]));
                uint32_t nsc = R_(c, SPV_OP_FNegate, c->t_f32, sc), ntc = R_(c, SPV_OP_FNegate, c->t_f32, tc);
                uint32_t none = R_(c, SPV_OP_FNegate, c->t_f32, one);
                /* +X (-1? see CUBE): +X:(1,-tc,-sc) -X:(-1,-tc,sc) +Y:(sc,1,tc) -Y:(sc,-1,-tc) +Z:(sc,-tc,1) -Z:(-sc,-tc,-1) */
                uint32_t dx[6] = { one, none, sc, sc, sc, nsc };
                uint32_t dy[6] = { ntc, ntc, one, none, ntc, ntc };
                uint32_t dz[6] = { nsc, sc, tc, ntc, one, none };
                uint32_t rx = dx[5], ry = dy[5], rz = dz[5];
                int f;
                for (f = 4; f >= 0; f--) {
                    uint32_t m = cmp(c, SPV_OP_IEqual, face, const_i32(c, f));
                    rx = R_(c, SPV_OP_Select, c->t_f32, m, dx[f], rx);
                    ry = R_(c, SPV_OP_Select, c->t_f32, m, dy[f], ry);
                    rz = R_(c, SPV_OP_Select, c->t_f32, m, dz[f], rz);
                }
                {
                    uint32_t e[3] = { rx, ry, rz };
                    coord = compose_vec(c, c->t_v3f, 3, e);
                }
            }
            if (dref) {
                dre = dim == R600ISA_DIM_CUBE ? fcoord[2] : fcoord[3];
                if (dim == R600ISA_DIM_CUBE) {
                    /* cube shadow: compare value comes in the w channel when z holds the face */
                    dre = fcoord[3];
                }
            }
            switch (mode) {
            case 0: break;
            case 1: lodv = fcoord[3]; break;
            case 2: biasv = fcoord[3]; break;
            case 3: lodv = c->c_f32_0; break;
            default: break;
            }
            if (mode == 3 || mode == 1) {
                opmask |= SPV_IMG_LOD;
                opargs[nop++] = lodv;
            } else if (mode == 2 && (c->is_vs || c->is_gs)) {
                opmask |= SPV_IMG_LOD;       /* no derivatives in the vertex stage: lod = bias */
                opargs[nop++] = biasv;
            } else if (mode == 2) {
                opmask |= SPV_IMG_BIAS;
                opargs[nop++] = biasv;
            } else if (mode == 0 && (c->is_vs || c->is_gs)) {
                opmask |= SPV_IMG_LOD;
                opargs[nop++] = c->c_f32_0;
            } else if (mode >= 4) {
                if (c->have_grad) {
                    uint32_t gx[3], gy[3];
                    unsigned ng = ncoord > 3 ? 3 : ncoord;
                    unsigned gdim = dim == R600ISA_DIM_2D_ARRAY ? 2 : dim == R600ISA_DIM_1D_ARRAY ? 1 : (dim == R600ISA_DIM_CUBE ? 3 : ng);
                    for (k = 0; k < gdim; k++) {
                        gx[k] = c->grad_h[k];
                        gy[k] = c->grad_v[k];
                    }
                    opmask |= SPV_IMG_GRAD;
                    opargs[nop++] = compose_vec(c, ty_fvec(c, gdim), gdim, gx);
                    opargs[nop++] = compose_vec(c, ty_fvec(c, gdim), gdim, gy);
                } else {
                    warn(c, "SAMPLE_G without gradients");
                }
                if (mode & 1 && mode != 4) {
                    /* _L / _LB variants carry lod/bias in w; approximate by ignoring */
                }
            }
            if ((t->offset[0] || t->offset[1] || t->offset[2]) && dim != R600ISA_DIM_CUBE) {
                unsigned nn = (dim == R600ISA_DIM_1D || dim == R600ISA_DIM_1D_ARRAY) ? 1 : (dim == R600ISA_DIM_3D) ? 3 : 2;
                uint32_t oc[3];
                bool found;
                uint32_t id;
                for (k = 0; k < nn; k++) oc[k] = const_i32(c, t->offset[k] / 2);
                if (nn == 1) {
                    opargs[nop++] = oc[0];
                } else {
                    id = spvb_cached(&c->b, K_CCOMP, ty_ivec(c, nn), oc[0], oc[1], nn > 2 ? oc[2] : 0, 99, &found);
                    if (!found) {
                        uint32_t w[6] = { ty_ivec(c, nn), id, oc[0], oc[1], nn > 2 ? oc[2] : 0 };
                        spvb_emit(&c->b, SPVB_SEC_TYPES, SPV_OP_ConstantComposite, nn + 2, w);
                    }
                    opargs[nop++] = id;
                }
                opmask |= SPV_IMG_CONSTOFFSET;
            }
            {
                uint32_t words[12], n = 0, rid_ = 0;
                uint32_t opc;
                bool explicit_lod;

                if ((c->is_vs || c->is_gs) && !(opmask & (SPV_IMG_LOD | SPV_IMG_GRAD))) {
                    /* no implicit derivatives in the vertex stage */
                    uint32_t cop[6], nc2 = 0, j;
                    if (opmask & SPV_IMG_CONSTOFFSET) {
                        cop[nc2++] = opargs[0];
                    }
                    opmask = SPV_IMG_LOD | (opmask & SPV_IMG_CONSTOFFSET);
                    nop = 0;
                    opargs[nop++] = c->c_f32_0;
                    for (j = 0; j < nc2; j++) opargs[nop++] = cop[j];
                }
                explicit_lod = (opmask & (SPV_IMG_LOD | SPV_IMG_GRAD)) != 0;

                if (dref) {
                    opc = explicit_lod ? SPV_OP_ImageSampleDrefExplicitLod : SPV_OP_ImageSampleDrefImplicitLod;
                } else {
                    opc = explicit_lod ? SPV_OP_ImageSampleExplicitLod : SPV_OP_ImageSampleImplicitLod;
                }
                words[n++] = sret;
                words[n++] = 0;
                words[n++] = si;
                words[n++] = coord;
                if (dref) words[n++] = dre;
                if (opmask) {
                    uint32_t j;
                    words[n++] = opmask;
                    for (j = 0; j < nop; j++) words[n++] = opargs[j];
                }
                ensure_open(c);
                rid_ = spvb_id(&c->b);
                words[1] = rid_;
                spvb_emit(&c->b, SPVB_SEC_BODY, opc, n, words);
                rv = rid_;
                if (dref) {
                    uint32_t e[4] = { rv, rv, rv, c->c_f32_1 };
                    rv = compose_vec(c, c->t_v4f, 4, e);
                }
            }
        }
extract:
        for (k = 0; k < 4; k++) {
            uint32_t et = tk.type == R600ISA_TEXT_SINT ? c->t_i32 : tk.type == R600ISA_TEXT_UINT ? c->t_u32 : c->t_f32;
            uint32_t e = R_(c, SPV_OP_CompositeExtract, et, rv, k);
            res[k] = et == c->t_u32 ? e : bitcast(c, c->t_u32, e);
        }
        wrote_res = true;
    }
write:
    if (!wrote_res) {
        return;
    }
    for (k = 0; k < 4; k++) {
        unsigned sel = t->dst_sel[k];
        uint32_t val;

        if (sel == 7) {
            continue;
        }
        val = sel < 4 ? res[sel] : sel == 4 ? c->c_u32_0 : const_u32(c, 0x3f800000);
        write_gpr_cond(c, t->dst_gpr, k, t->dst_rel, 0, val, cond);
    }
    if (kidx < R600ISA_MAX_TEX) {
        c->out->tex_used_mask |= 1ull << kidx;
    }
}

static void emit_mem_rd(tctx *c, const uint32_t w[4], uint32_t cond);

static void exec_fetch_clause(tctx *c, r600isa_prog_id prog, const r600isa_cf *cf)
{
    uint32_t cond = act_load(c);
    unsigned i;

    for (i = 0; i < cf->count && !c->failed; i++) {
        const uint32_t *w = c->rd->read(c->rd->user, prog, cf->addr * 2 + i * 4, 4);
        if (!w) {
            fail(c, "cannot read fetch clause at qword %u", cf->addr);
            return;
        }
        if ((w[0] & 0x1f) == 2) {
            emit_mem_rd(c, w, cond);
        } else if ((w[0] & 0x1f) < 2 && cf->op != R600ISA_CF_TEX && cf->op != R600ISA_CF_TEX_ACK) {
            r600isa_vtx v;
            r600isa_decode_vtx(c->chip, w, &v);
            emit_vtx(c, &v, cond);
        } else if ((w[0] & 0x1f) < 2) {
            r600isa_vtx v;
            r600isa_decode_vtx(c->chip, w, &v);
            emit_vtx(c, &v, cond);
        } else {
            r600isa_tex t;
            r600isa_decode_tex(c->chip, w, &t);
            emit_tex(c, &t, cond);
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Exports
 * ---------------------------------------------------------------------------------------- */

static uint32_t ptr_out(tctx *c, uint32_t type) { return ty_ptr(c, SPV_SC_Output, type); }

static uint32_t vec4_of_comps(tctx *c, uint32_t t, const uint32_t *e)
{
    return compose_vec(c, t, 4, e);
}

static void store_vec4_masked(tctx *c, uint32_t ptr, uint32_t vtype, uint32_t etype, const uint32_t *vals,
                              const bool *write, uint32_t cond, bool vals_are_u32)
{
    uint32_t e[4], old = 0, nv, k;

    for (k = 0; k < 4; k++) {
        if (write[k]) {
            e[k] = vals_are_u32 && etype != c->t_u32 ? bitcast(c, etype, vals[k]) : vals[k];
        } else {
            if (!old) {
                old = load(c, vtype, ptr);
            }
            e[k] = R_(c, SPV_OP_CompositeExtract, etype, old, k);
        }
    }
    nv = vec4_of_comps(c, vtype, e);
    if (cond != c->c_true) {
        if (!old) {
            old = load(c, vtype, ptr);
        }
        nv = R_(c, SPV_OP_Select, vtype, cond, nv, old);
    }
    store(c, ptr, nv);
}

/* DrawInfo.viewport_xform[i] */
static uint32_t off_f(tctx *c, unsigned i)
{
    uint32_t a = c_u64_add_off(c, c->di_base, offsetof(r600_drawinfo, viewport_xform) + i * 4);
    return f_of(c, load_u32_at(c, a));
}

static void export_values(tctx *c, unsigned exp_type, unsigned base, const uint32_t *vals, const bool *wr, uint32_t cond)
{
    unsigned k;

    if (exp_type == R600ISA_EXP_PIXEL) {
        if (!c->is_ps) return;
        if (base < 8 && c->v_color[base]) {
            uint32_t et = c->key->color_export_type[base] == 1 ? c->t_i32 :
                          c->key->color_export_type[base] == 2 ? c->t_u32 : c->t_f32;
            uint32_t fv[4];
            for (k = 0; k < 4; k++) fv[k] = et == c->t_f32 ? f_of(c, vals[k]) : vals[k];
            store_vec4_masked(c, c->v_color[base], c->t_color_vec[base], et, fv, wr, cond, et != c->t_f32);
            if (et == c->t_i32) { /* bitcast to signed done lazily below */ }
        } else if (base == 61 && c->v_depth) {
            uint32_t d = f_of(c, vals[0]);
            uint32_t old = load(c, c->t_f32, c->v_depth);
            store(c, c->v_depth, cond == c->c_true ? d : R_(c, SPV_OP_Select, c->t_f32, cond, d, old));
        }
    } else if (exp_type == R600ISA_EXP_POS) {
        if (!c->is_vs && !c->is_gs) return;
        if (base == 60) {
            uint32_t fv[4];
            uint32_t p = R_(c, SPV_OP_AccessChain, ptr_out(c, c->t_v4f), c->v_out_pos, const_u32(c, 0));
            for (k = 0; k < 4; k++) fv[k] = f_of(c, vals[k]);
            if ((c->key->pa_cl_vte_cntl & 0x700) && wr[0] && wr[1] && wr[2] && wr[3]) {
                /* pre-divided position outputs (see r600isa_key.pa_cl_vte_cntl) */
                uint32_t wv = fv[3];
                if (!(c->key->pa_cl_vte_cntl & (1u << 10))) {   /* W0_FMT=0: incoming w is already 1/w */
                    wv = fop2(c, SPV_OP_FDiv, c->c_f32_1, fv[3]);
                }
                if (c->key->pa_cl_vte_cntl & (1u << 8)) {
                    uint32_t xs = off_f(c, 0), xo = off_f(c, 1), ys = off_f(c, 2), yo = off_f(c, 3);
                    fv[0] = fop2(c, SPV_OP_FMul, fop2(c, SPV_OP_FDiv, fop2(c, SPV_OP_FSub, fv[0], xo), xs), wv);
                    fv[1] = fop2(c, SPV_OP_FMul, fop2(c, SPV_OP_FDiv, fop2(c, SPV_OP_FSub, fv[1], yo), ys), wv);
                }
                if (c->key->pa_cl_vte_cntl & (1u << 9)) {
                    uint32_t zs = off_f(c, 4), zo = off_f(c, 5);
                    fv[2] = fop2(c, SPV_OP_FMul, fop2(c, SPV_OP_FDiv, fop2(c, SPV_OP_FSub, fv[2], zo), zs), wv);
                }
                fv[3] = wv;
            }
            if (c->gl_clip && wr[2] && wr[3]) {
                uint32_t s = fop2(c, SPV_OP_FAdd, fv[2], fv[3]);
                fv[2] = fop2(c, SPV_OP_FMul, s, const_f32(c, 0.5f));
            }
            if (c->key->guard_band && wr[0] && wr[1]) {
#if R600_DRAWINFO_VERSION >= 5
                /* hardware has a large clip guard band; the renderer enlarges the Vulkan clip volume by K and we shrink x,y by 1/K */
                uint32_t ix = f_of(c, load_u32_at(c, c_u64_add_off(c, c->di_base, offsetof(r600_drawinfo, clip_inv))));
                uint32_t iy = f_of(c, load_u32_at(c, c_u64_add_off(c, c->di_base, offsetof(r600_drawinfo, clip_inv) + 4)));
                fv[0] = fop2(c, SPV_OP_FMul, fv[0], ix);
                fv[1] = fop2(c, SPV_OP_FMul, fv[1], iy);
#else
                warn(c, "guard_band needs R600_DRAWINFO_VERSION >= 5");
#endif
            }
            store_vec4_masked(c, p, c->t_v4f, c->t_f32, fv, wr, cond, false);
        } else if (base == 61) {
            if (c->key->pa_cl_vs_out_cntl & (1u << 16)) {
                uint32_t p = R_(c, SPV_OP_AccessChain, ptr_out(c, c->t_f32), c->v_out_pos, const_u32(c, 1));
                uint32_t d = f_of(c, vals[0]);
                uint32_t old = load(c, c->t_f32, p);
                store(c, p, cond == c->c_true ? d : R_(c, SPV_OP_Select, c->t_f32, cond, d, old));
                c->out->writes_point_size = true;
            }
        } else if ((base == 62 || base == 63) && c->out->writes_clip_dist) {
            unsigned first = (base - 62) * 4;
            for (k = 0; k < 4; k++) {
                unsigned ci = first + k;
                uint32_t p, d, old;
                if (!wr[k] || ci >= 8 || !(c->key->pa_cl_vs_out_cntl & (1u << ci))) return;
                p = R_(c, SPV_OP_AccessChain, ptr_out(c, c->t_f32), c->v_out_pos, const_u32(c, 2), const_u32(c, ci));
                d = f_of(c, vals[k]);
                old = load(c, c->t_f32, p);
                store(c, p, cond == c->c_true ? d : R_(c, SPV_OP_Select, c->t_f32, cond, d, old));
            }
        }
    } else if (exp_type == R600ISA_EXP_PARAM) {
        uint32_t fv[4];
        if ((!c->is_vs && !c->is_gs) || base >= R600ISA_MAX_VS_OUT || !c->v_param[base]) return;
        for (k = 0; k < 4; k++) fv[k] = f_of(c, vals[k]);
        store_vec4_masked(c, c->v_param[base], c->t_v4f, c->t_f32, fv, wr, cond, false);
    }
}

static void emit_export(tctx *c, const r600isa_cf *cf)
{
    uint32_t cond = act_load(c);
    unsigned b;

    for (b = 0; b < cf->burst_count; b++) {
        unsigned gpr = cf->rw_gpr + b, k;
        uint32_t vals[4];
        bool wr[4];

        for (k = 0; k < 4; k++) {
            unsigned sel = cf->sel[k];
            wr[k] = sel != 7;
            if (sel < 4) vals[k] = read_gpr(c, gpr, sel, cf->rw_rel, 0);
            else if (sel == 4) vals[k] = c->c_u32_0;
            else if (sel == 5) vals[k] = const_u32(c, 0x3f800000);
            else vals[k] = c->c_u32_0;
        }
        export_values(c, cf->exp_type, cf->array_base + b, vals, wr, cond);
    }
}


/* ------------------------------------------------------------------------------------------
 * Transform feedback (MEM_STREAMn): emulated with guarded PhysicalStorageBuffer stores
 * ---------------------------------------------------------------------------------------- */

#if R600_DRAWINFO_VERSION >= 3
static void psb_store32(tctx *c, uint32_t addr64, uint32_t val, uint32_t cond)
{
    uint32_t t = spvb_id(&c->b), m = spvb_id(&c->b);
    uint32_t p;

    sel_merge(c, m);
    cond_branch(c, cond, t, m);
    label(c, t);
    p = R_(c, SPV_OP_ConvertUToPtr, c->t_psb_u32, addr64);
    ensure_open(c);
    SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_Store, p, val, SPV_MEMACCESS_ALIGNED, 4);
    branch(c, m);
    label(c, m);
}

static void emit_stream_out(tctx *c, const r600isa_cf *cf)
{
    unsigned buf = cf->op - R600ISA_CF_MEM_STREAM0, b, k;
    bufdesc d;
    uint32_t ord, boff, act = act_load(c);

    if (!c->is_vs) {
        warn(c, "stream-out outside the vertex stage ignored");
        return;
    }
    d = load_bufdesc(c, offsetof(r600_drawinfo, so_buf) + buf * sizeof(r600_drawinfo_buffer));
    ord = uop2(c, SPV_OP_ISub, load(c, c->t_u32, c->v_in_vid),
               load_u32_at(c, c_u64_add_off(c, c->di_base, offsetof(r600_drawinfo, base_vertex))));
    boff = uop2(c, SPV_OP_IMul, ord, d.stride);
    for (b = 0; b < cf->burst_count; b++) {
        for (k = 0; k < 4; k++) {
            uint32_t off, end, ok;
            uint32_t val;

            if (!(cf->comp_mask & (1u << k))) {
                continue;
            }
            off = uop2(c, SPV_OP_IAdd, boff, const_u32(c, (cf->array_base + b * (cf->elem_size + 1) + k) * 4));
            end = uop2(c, SPV_OP_IAdd, off, const_u32(c, 4));
            ok = land(c, cmp(c, SPV_OP_INotEqual, d.base64, const_u64(c, 0)),
                      land(c, cmp(c, SPV_OP_ULessThanEqual, end, d.size), cmp(c, SPV_OP_UGreaterThanEqual, end, off)));
            ok = land(c, ok, act);
            val = read_gpr(c, cf->rw_gpr + b, k, false, 0);
            psb_store32(c, R_(c, SPV_OP_IAdd, c->t_u64, d.base64, u32_to_u64(c, off)), val, ok);
        }
    }
    c->out->uses_stream_out = true;
}
#else
static void emit_stream_out(tctx *c, const r600isa_cf *cf)
{
    warn(c, "stream-out (%s) needs R600_DRAWINFO_VERSION >= 3; ignored", r600isa_cf_op_name(cf->op));
}
#endif


/* ------------------------------------------------------------------------------------------
 * Geometry shaders / ES: ESGS and GSVS rings are emulated (ES -> Vulkan VS outputs, GS -> geometry shader)
 * ---------------------------------------------------------------------------------------- */

/* Interpret the GS copy shader: VTX fetches from the GSVS ring (slot = offset / 16) followed by exports. */
static void scan_copy_shader(tctx *c)
{
    struct { uint8_t kind, slot, comp; } m[128][4];
    uint32_t pc;
    r600isa_output *o = c->out;

    memset(m, 0, sizeof(m));
    c->ngexp = 0;
    for (pc = 0; pc < 1024; pc++) {
        const uint32_t *w = c->rd->read(c->rd->user, R600ISA_PROG_COPY, pc * 2, 2);
        r600isa_cf cf;
        unsigned i, k;

        if (!w) {
            break;
        }
        r600isa_decode_cf(c->chip, w, pc, &cf);
        if (cf.cls == R600ISA_CFC_FETCH) {
            for (i = 0; i < cf.count; i++) {
                const uint32_t *fw = c->rd->read(c->rd->user, R600ISA_PROG_COPY, cf.addr * 2 + i * 4, 4);
                r600isa_vtx v;
                if (!fw) {
                    fail(c, "cannot read copy shader fetch clause");
                    return;
                }
                r600isa_decode_vtx(c->chip, fw, &v);
                if (v.op != 0 || v.dst_gpr >= 128) {
                    continue;
                }
                for (k = 0; k < 4; k++) {
                    unsigned s = v.dst_sel[k];
                    if (s < 4) { m[v.dst_gpr][k].kind = 1; m[v.dst_gpr][k].slot = v.offset / 16; m[v.dst_gpr][k].comp = s; }
                    else if (s == 4) { m[v.dst_gpr][k].kind = 2; }
                    else if (s == 5) { m[v.dst_gpr][k].kind = 3; }
                }
                if ((unsigned)(v.offset / 16 + 1) > (unsigned)c->ring_nslots) c->ring_nslots = v.offset / 16 + 1;
            }
        } else if (cf.cls == R600ISA_CFC_EXPORT) {
            for (i = 0; i < cf.burst_count; i++) {
                unsigned gpr = cf.rw_gpr + i;
                struct gs_cexp *e;
                if (gpr >= 128 || c->ngexp >= 64) {
                    continue;
                }
                e = &c->gexp[c->ngexp++];
                e->type = cf.exp_type;
                e->base = cf.array_base + i;
                for (k = 0; k < 4; k++) {
                    unsigned s = cf.sel[k];
                    e->comp[k].kind = 0;
                    if (s < 4) {
                        e->comp[k].kind = m[gpr][s].kind;
                        e->comp[k].slot = m[gpr][s].slot;
                        e->comp[k].comp = m[gpr][s].comp;
                    } else if (s == 4) {
                        e->comp[k].kind = 2;
                    } else if (s == 5) {
                        e->comp[k].kind = 3;
                    }
                }
                if (e->type == R600ISA_EXP_POS) {
                    if (e->base == 60) o->writes_position = true;
                    if (e->base == 61 && (c->key->pa_cl_vs_out_cntl & (1u << 16))) o->writes_point_size = true;
                    if ((e->base == 62 || e->base == 63) && (c->key->pa_cl_vs_out_cntl & (0xffu << ((e->base - 62) * 4)))) {
                        o->writes_clip_dist = true;
                    }
                } else if (e->type == R600ISA_EXP_PARAM && e->base < R600ISA_MAX_VS_OUT) {
                    o->vs_param_mask |= 1u << e->base;
                }
            }
        } else if (cf.cls == R600ISA_CFC_MEM) {
#if R600_DRAWINFO_VERSION >= 6
            if (cf.op >= R600ISA_CF_MEM_STREAM0 && cf.op <= R600ISA_CF_MEM_STREAM3 && c->ngso < 8) {
                struct gs_so *so = &c->gso[c->ngso++];
                unsigned bi;
                so->buf = cf.op - R600ISA_CF_MEM_STREAM0;
                so->comp_mask = cf.comp_mask;
                so->burst = cf.burst_count > 4 ? 4 : cf.burst_count;
                so->array_base = cf.array_base;
                so->elem_size = cf.elem_size;
                for (bi = 0; bi < so->burst; bi++) {
                    for (k = 0; k < 4; k++) {
                        unsigned g = cf.rw_gpr + bi;
                        so->comp[bi][k].kind = g < 128 ? m[g][k].kind : 0;
                        so->comp[bi][k].slot = g < 128 ? m[g][k].slot : 0;
                        so->comp[bi][k].comp = g < 128 ? m[g][k].comp : 0;
                    }
                }
                c->out->uses_stream_out = true;
            } else
#endif
            warn(c, "GS copy shader memory op (%s) ignored", r600isa_cf_op_name(cf.op));
        }
        if (cf.eop && cf.cls != R600ISA_CFC_LOOP) {
            break;
        }
    }
    if (!c->ngexp) {
        warn(c, "GS copy shader has no exports");
    }
}

static void gs_ring_fetch(tctx *c, const r600isa_vtx *v, uint32_t cond)
{
    unsigned slot = v->offset / 16, k;
    uint32_t vidx, p, val4;

    if (slot >= 32 || !c->v_gs_in[slot]) {
        warn(c, "GS ring fetch of unknown slot %u", slot);
        return;
    }
    vidx = read_gpr(c, v->src_gpr, v->src_sel_x & 3, v->src_rel, 0);
    vidx = glsl2(c, c->t_u32, GLSL_UMin, vidx, const_u32(c, c->gs_nverts - 1));
    p = R_(c, SPV_OP_AccessChain, ty_ptr(c, SPV_SC_Input, c->t_v4u), c->v_gs_in[slot], vidx);
    val4 = load(c, c->t_v4u, p);
    for (k = 0; k < 4; k++) {
        unsigned sel = v->dst_sel[k];
        uint32_t val;

        if (sel == 7) {
            continue;
        }
        val = sel < 4 ? R_(c, SPV_OP_CompositeExtract, c->t_u32, val4, sel) :
              sel == 4 ? c->c_u32_0 : const_u32(c, 0x3f800000);
        write_gpr_cond(c, v->dst_gpr, k, v->dst_rel, 0, val, cond);
    }
}

/* MEM_RING export: ES -> VS output at Location slot; GS -> staging array for the next EMIT_VERTEX */
static void emit_mem_ring(tctx *c, const r600isa_cf *cf)
{
    uint32_t cond = act_load(c);
    unsigned b, k;

    for (b = 0; b < cf->burst_count; b++) {
        unsigned slot = (cf->array_base + b * 4) / 4;

        if (c->is_es) {
            uint32_t vals[4];
            bool wr[4];
            if (slot >= R600ISA_MAX_VS_OUT || !c->v_param[slot]) {
                continue;
            }
            for (k = 0; k < 4; k++) {
                wr[k] = (cf->comp_mask >> k) & 1;
                vals[k] = wr[k] ? read_gpr(c, cf->rw_gpr + b, k, false, 0) : c->c_u32_0;
            }
            /* ring data is transported as raw bits (uvec4) so integers survive denormal flushing */
            store_vec4_masked(c, c->v_param[slot], c->t_v4u, c->t_u32, vals, wr, cond, true);
        } else if (c->is_gs) {
            if (c->ring_nslots) {
                slot %= c->ring_nslots;
            }
            for (k = 0; k < 4; k++) {
                uint32_t p, val;
                if (!((cf->comp_mask >> k) & 1) || slot >= c->ring_nslots) {
                    continue;
                }
                p = R_(c, SPV_OP_AccessChain, c->t_ptr_fn_u32, c->v_ring, const_u32(c, slot * 4 + k));
                val = read_gpr(c, cf->rw_gpr + b, k, false, 0);
                if (cond != c->c_true) {
                    val = R_(c, SPV_OP_Select, c->t_u32, cond, val, load(c, c->t_u32, p));
                }
                store(c, p, val);
            }
        }
    }
}


#if R600_DRAWINFO_VERSION >= 6
/* GS transform feedback: each EmitVertex appends one vertex to every enabled buffer; the slot is taken with an atomic
 * increment of DrawInfo.so_count[buf] (initialised by the renderer to the buffer's current fill, in vertices). */
static void gs_stream_out(tctx *c)
{
    unsigned i, bi, k;
    uint32_t idx[4] = { 0, 0, 0, 0 };
    bool have[4] = { false, false, false, false };

    for (i = 0; i < c->ngso; i++) {
        const struct gs_so *so = &c->gso[i];
        bufdesc d;
        uint32_t boff;

        if (!have[so->buf]) {
            uint32_t a = c_u64_add_off(c, c->di_base, offsetof(r600_drawinfo, so_count) + so->buf * 4);
            uint32_t p = R_(c, SPV_OP_ConvertUToPtr, c->t_psb_u32, a);
            ensure_open(c);
            idx[so->buf] = R_(c, SPV_OP_AtomicIAdd, c->t_u32, p, const_u32(c, 1), c->c_u32_0, const_u32(c, 1));
            have[so->buf] = true;
        }
        d = load_bufdesc(c, offsetof(r600_drawinfo, so_buf) + so->buf * sizeof(r600_drawinfo_buffer));
        boff = uop2(c, SPV_OP_IMul, idx[so->buf], d.stride);
        for (bi = 0; bi < so->burst; bi++) {
            for (k = 0; k < 4; k++) {
                uint32_t off, end, ok, val;

                if (!(so->comp_mask & (1u << k))) {
                    continue;
                }
                switch (so->comp[bi][k].kind) {
                case 1: {
                    uint32_t p = R_(c, SPV_OP_AccessChain, c->t_ptr_fn_u32, c->v_ring,
                                    const_u32(c, so->comp[bi][k].slot * 4 + so->comp[bi][k].comp));
                    val = load(c, c->t_u32, p);
                    break;
                }
                case 3: val = const_u32(c, 0x3f800000); break;
                default: val = c->c_u32_0; break;
                }
                off = uop2(c, SPV_OP_IAdd, boff, const_u32(c, (so->array_base + bi * (so->elem_size + 1) + k) * 4));
                end = uop2(c, SPV_OP_IAdd, off, const_u32(c, 4));
                ok = land(c, cmp(c, SPV_OP_INotEqual, d.base64, const_u64(c, 0)),
                          land(c, cmp(c, SPV_OP_ULessThanEqual, end, d.size), cmp(c, SPV_OP_UGreaterThanEqual, end, off)));
                psb_store32(c, R_(c, SPV_OP_IAdd, c->t_u64, d.base64, u32_to_u64(c, off)), val, ok);
            }
        }
    }
}
#endif

static void emit_gs_vertex(tctx *c, bool emit, bool cut)
{
    uint32_t cond = act_load(c), t = spvb_id(&c->b), m = spvb_id(&c->b);
    unsigned i, k;

    sel_merge(c, m);
    cond_branch(c, cond, t, m);
    label(c, t);
    if (emit) {
        for (i = 0; i < c->ngexp; i++) {
            const struct gs_cexp *e = &c->gexp[i];
            uint32_t vals[4];
            bool wr[4];

            for (k = 0; k < 4; k++) {
                wr[k] = e->comp[k].kind != 0;
                switch (e->comp[k].kind) {
                case 1: {
                    uint32_t p = R_(c, SPV_OP_AccessChain, c->t_ptr_fn_u32, c->v_ring,
                                    const_u32(c, e->comp[k].slot * 4 + e->comp[k].comp));
                    vals[k] = load(c, c->t_u32, p);
                    break;
                }
                case 3: vals[k] = const_u32(c, 0x3f800000); break;
                default: vals[k] = c->c_u32_0; break;
                }
            }
            export_values(c, e->type, e->base, vals, wr, c->c_true);
        }
#if R600_DRAWINFO_VERSION >= 6
        gs_stream_out(c);
#endif
        ensure_open(c);
        SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_EmitVertex);
    }
    if (cut) {
        ensure_open(c);
        SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_EndPrimitive);
    }
    branch(c, m);
    label(c, m);
}


/* ------------------------------------------------------------------------------------------
 * Scratch (register spilling / indirect temp arrays): per-invocation Function array, vec4 granularity
 * ---------------------------------------------------------------------------------------- */

static void scratch_read(tctx *c, unsigned base, bool indexed, unsigned idx_gpr, unsigned idx_chan, unsigned array_size,
                         unsigned burst, unsigned dst_gpr, const uint8_t dsel[4], uint32_t cond)
{
    unsigned b, k;
    uint32_t ib = const_u32(c, base);

    if (!c->v_scratch) {
        return;
    }
    if (indexed) {
        uint32_t ix = read_gpr(c, idx_gpr, idx_chan & 3, false, 0);
        if (array_size) {
            ix = glsl2(c, c->t_u32, GLSL_UMin, ix, const_u32(c, array_size - 1));
        }
        ib = uop2(c, SPV_OP_IAdd, ib, ix);
    }
    for (b = 0; b < burst; b++) {
        uint32_t v[4];

        for (k = 0; k < 4; k++) {
            uint32_t di = uop2(c, SPV_OP_IAdd, uop2(c, SPV_OP_IMul, uop2(c, SPV_OP_IAdd, ib, const_u32(c, b)), const_u32(c, 4)),
                               const_u32(c, k));
            di = glsl2(c, c->t_u32, GLSL_UMin, di, const_u32(c, c->scratch_n - 1));
            v[k] = load(c, c->t_u32, R_(c, SPV_OP_AccessChain, c->t_ptr_fn_u32, c->v_scratch, di));
        }
        for (k = 0; k < 4; k++) {
            unsigned sel = dsel[k];
            if (sel == 7) {
                continue;
            }
            write_gpr_cond(c, dst_gpr + b, k, false, 0, sel < 4 ? v[sel] : sel == 4 ? c->c_u32_0 : const_u32(c, 0x3f800000), cond);
        }
    }
}

static void emit_mem_scratch(tctx *c, const r600isa_cf *cf)
{
    bool r7 = r600isa_chip_is_r700(c->chip);
    bool is_read = !r7 && (cf->exp_type & 2);
    bool indexed = cf->exp_type & 1;
    uint32_t cond = act_load(c);
    unsigned b, k;

    if (!c->v_scratch) {
        return;
    }
    if (is_read) {
        static const uint8_t ident[4] = { 0, 1, 2, 3 };
        uint8_t ds[4];
        for (k = 0; k < 4; k++) ds[k] = (cf->comp_mask >> k) & 1 ? ident[k] : 7;
        scratch_read(c, cf->array_base, indexed, cf->index_gpr, 0, cf->array_size, cf->burst_count, cf->rw_gpr, ds, cond);
        return;
    }
    {
        uint32_t ib = const_u32(c, cf->array_base);
        if (indexed) {
            uint32_t ix = read_gpr(c, cf->index_gpr, 0, false, 0);
            if (cf->array_size) {
                ix = glsl2(c, c->t_u32, GLSL_UMin, ix, const_u32(c, cf->array_size - 1));
            }
            ib = uop2(c, SPV_OP_IAdd, ib, ix);
        }
        for (b = 0; b < cf->burst_count; b++) {
            for (k = 0; k < 4; k++) {
                uint32_t di, p, val;
                if (!((cf->comp_mask >> k) & 1)) {
                    continue;
                }
                di = uop2(c, SPV_OP_IAdd, uop2(c, SPV_OP_IMul, uop2(c, SPV_OP_IAdd, ib, const_u32(c, b)), const_u32(c, 4)),
                          const_u32(c, k));
                di = glsl2(c, c->t_u32, GLSL_UMin, di, const_u32(c, c->scratch_n - 1));
                p = R_(c, SPV_OP_AccessChain, c->t_ptr_fn_u32, c->v_scratch, di);
                val = read_gpr(c, cf->rw_gpr + b, k, false, 0);
                if (cond != c->c_true) {
                    val = R_(c, SPV_OP_Select, c->t_u32, cond, val, load(c, c->t_u32, p));
                }
                store(c, p, val);
            }
        }
    }
}

/* R7xx READ_SCRATCH (MEM_RD word layout, mem_inst 2 in a fetch clause) */
static void emit_mem_rd(tctx *c, const uint32_t w[4], uint32_t cond)
{
    unsigned mem_op = (w[0] >> 8) & 7;
    bool indexed = (w[0] >> 12) & 1;
    unsigned src_gpr = (w[0] >> 16) & 0x7f, src_x = (w[0] >> 24) & 3, burst = ((w[0] >> 26) & 0xf) + 1;
    unsigned dst_gpr = w[1] & 0x7f;
    uint8_t dsel[4] = { (w[1] >> 9) & 7, (w[1] >> 12) & 7, (w[1] >> 15) & 7, (w[1] >> 18) & 7 };
    unsigned base = w[2] & 0x1fff, size = (w[2] >> 20) & 0xfff;

    if (mem_op != 0) {
        warn(c, "MEM read op %u (only READ_SCRATCH supported)", mem_op);
        return;
    }
    scratch_read(c, base, indexed, src_gpr, src_x, size, burst, dst_gpr, dsel, cond);
}

/* ------------------------------------------------------------------------------------------
 * Control flow
 * ---------------------------------------------------------------------------------------- */

static uint32_t stk_var(tctx *c, int d)
{
    if (!c->v_stk[d]) {
        c->v_stk[d] = new_fn_var(c, c->t_bool);
    }
    return c->v_stk[d];
}

static void do_push(tctx *c)
{
    if (c->depth >= MAX_DEPTH) {
        fail(c, "control-flow stack too deep");
        return;
    }
    store(c, stk_var(c, c->depth), act_load(c));
    c->stk_known[c->depth] = c->act_known;
    c->depth++;
}

static void do_pop(tctx *c, unsigned n)
{
    while (n-- && c->depth > 0) {
        c->depth--;
        if (c->stk_known[c->depth]) {
            act_set(c, c->c_true, true);
        } else {
            act_set(c, load(c, c->t_bool, c->v_stk[c->depth]), false);
        }
    }
}

static void do_else(tctx *c)
{
    uint32_t top, a;

    if (c->depth == 0) {
        warn(c, "ELSE with empty stack");
        return;
    }
    top = c->stk_known[c->depth - 1] ? c->c_true : load(c, c->t_bool, c->v_stk[c->depth - 1]);
    a = act_load(c);
    act_set(c, land(c, top, lnot(c, a)), false);
}

static void do_break_cont(tctx *c, bool is_break)
{
    uint32_t cond, t, m;
    loop_ctx *l;

    if (!c->nloops) {
        warn(c, "BREAK/CONTINUE outside loop");
        return;
    }
    l = &c->loops[c->nloops - 1];
    cond = act_load(c);
    t = spvb_id(&c->b);
    m = spvb_id(&c->b);
    sel_merge(c, m);
    cond_branch(c, cond, t, m);
    label(c, t);
    branch(c, is_break ? l->merge : l->cont);
    label(c, m);
}

static uint32_t bool_const_bit(tctx *c, unsigned idx, bool invert)
{
    uint32_t a = c_u64_add_off(c, c->di_base, di_off(stage_idx(c)) + offsetof(r600_drawinfo_stage, bool_const));
    uint32_t w = load_u32_at(c, a);
    uint32_t bit = R_(c, SPV_OP_BitwiseAnd, c->t_u32, R_(c, SPV_OP_ShiftRightLogical, c->t_u32, w, const_u32(c, idx & 31)),
                      c->c_u32_1);
    uint32_t b = cmp(c, SPV_OP_INotEqual, bit, c->c_u32_0);

    return invert ? lnot(c, b) : b;
}

/* returns true if the program ended (EOP) */
static bool emit_cf_range(tctx *c, r600isa_prog_id prog, uint32_t pc, uint32_t limit);

static bool emit_loop(tctx *c, r600isa_prog_id prog, const r600isa_cf *cf, uint32_t *next_pc)
{
    const uint32_t *ew = c->rd->read(c->rd->user, prog, (cf->addr - 1) * 2, 2);
    r600isa_cf endcf;
    uint32_t end = cf->addr - 1;
    uint32_t pre = spvb_id(&c->b), hdr = spvb_id(&c->b), body = spvb_id(&c->b), cont = spvb_id(&c->b),
             merge = spvb_id(&c->b), after = spvb_id(&c->b);
    uint32_t iter, act;
    bool known_before = c->act_known;
    int depth0 = c->depth;
    bool eop;
    loop_ctx *l;
    bool counted = cf->op != R600ISA_CF_LOOP_START_DX10;
    bool use_al = cf->op == R600ISA_CF_LOOP_START;

    if (!ew || cf->addr == 0) {
        fail(c, "bad LOOP_START target");
        return true;
    }
    r600isa_decode_cf(c->chip, ew, end, &endcf);
    if (endcf.op != R600ISA_CF_LOOP_END) {
        fail(c, "LOOP_START at %u: no LOOP_END at %u", cf->index, end);
        return true;
    }
    if (c->nloops >= MAX_LOOPS) {
        fail(c, "loops nested too deeply");
        return true;
    }
    *next_pc = cf->addr;
    act = act_load(c);
    sel_merge(c, after);
    cond_branch(c, act, pre, after);
    label(c, pre);
    iter = new_fn_var(c, c->t_u32);
    store(c, iter, c->c_u32_0);
    branch(c, hdr);
    label(c, hdr);
    ensure_open(c);
    SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_LoopMerge, merge, cont, 0);
    branch(c, body);
    label(c, body);
    l = &c->loops[c->nloops++];
    l->merge = merge;
    l->cont = cont;
    l->v_iter = iter;
    act_set(c, c->c_true, true);
    {
        /* iteration limit */
        uint32_t it = load(c, c->t_u32, iter);
        uint32_t limit, over, t1 = spvb_id(&c->b), m1 = spvb_id(&c->b);
        if (counted) {
            uint32_t off = di_off(stage_idx(c)) + offsetof(r600_drawinfo_stage, loop_const) + (cf->cf_const & 31) * 16;
            limit = load_u32_at(c, c_u64_add_off(c, c->di_base, off));
            if (use_al) {
                uint32_t init = load_u32_at(c, c_u64_add_off(c, c->di_base, off + 4));
                uint32_t inc = load_u32_at(c, c_u64_add_off(c, c->di_base, off + 8));
                uint32_t al = uop2(c, SPV_OP_IAdd, init, uop2(c, SPV_OP_IMul, it, inc));
                store(c, c->v_AL, al);
            }
        } else {
            limit = const_u32(c, 65536);
        }
        over = cmp(c, SPV_OP_UGreaterThanEqual, it, limit);
        sel_merge(c, m1);
        cond_branch(c, over, t1, m1);
        label(c, t1);
        branch(c, merge);
        label(c, m1);
    }
    eop = emit_cf_range(c, prog, cf->index + 1, end);
    branch(c, cont);
    label(c, cont);
    {
        uint32_t it = load(c, c->t_u32, iter);
        store(c, iter, uop2(c, SPV_OP_IAdd, it, c->c_u32_1));
    }
    branch(c, hdr);
    label(c, merge);
    c->nloops--;
    c->depth = depth0;
    act_set(c, c->c_true, true);
    branch(c, after);
    label(c, after);
    /* after the construct: entered invocations have act = true (== their pre-loop act),
     * skipped ones kept their false act */
    c->act_known = known_before;
    if (known_before) {
        act_set(c, c->c_true, true);
    }
    return eop;
}

static bool emit_cf_range(tctx *c, r600isa_prog_id prog, uint32_t pc, uint32_t limit)
{
    unsigned guard = 0;

    if (c->call_depth > MAX_CALL) {
        fail(c, "CALL nesting too deep");
        return true;
    }
    while (!c->failed && pc < limit && guard++ < 20000) {
        const uint32_t *w = c->rd->read(c->rd->user, prog, pc * 2, 2);
        r600isa_cf cf;
        uint32_t next = pc + 1;

        if (++c->cf_budget > 20000) {
            fail(c, "program too large after CALL expansion");
            return true;
        }

        if (!w) {
            fail(c, "cannot read CF instruction %u", pc);
            return true;
        }
        r600isa_decode_cf(c->chip, w, pc, &cf);
        switch (cf.op) {
        case R600ISA_CF_ALU: case R600ISA_CF_ALU_PUSH_BEFORE: case R600ISA_CF_ALU_POP_AFTER:
        case R600ISA_CF_ALU_POP2_AFTER: case R600ISA_CF_ALU_CONTINUE: case R600ISA_CF_ALU_BREAK:
        case R600ISA_CF_ALU_ELSE_AFTER:
            if (cf.op == R600ISA_CF_ALU_PUSH_BEFORE) do_push(c);
            exec_alu_clause(c, prog, &cf);
            if (cf.op == R600ISA_CF_ALU_POP_AFTER) do_pop(c, 1);
            else if (cf.op == R600ISA_CF_ALU_POP2_AFTER) do_pop(c, 2);
            else if (cf.op == R600ISA_CF_ALU_ELSE_AFTER) do_else(c);
            else if (cf.op == R600ISA_CF_ALU_BREAK) do_break_cont(c, true);
            else if (cf.op == R600ISA_CF_ALU_CONTINUE) do_break_cont(c, false);
            break;
        case R600ISA_CF_TEX: case R600ISA_CF_VTX: case R600ISA_CF_VTX_TC: case R600ISA_CF_TEX_ACK:
        case R600ISA_CF_VTX_ACK: case R600ISA_CF_VTX_TC_ACK:
            exec_fetch_clause(c, prog, &cf);
            break;
        case R600ISA_CF_EXPORT: case R600ISA_CF_EXPORT_DONE:
            emit_export(c, &cf);
            break;
        case R600ISA_CF_MEM_STREAM0: case R600ISA_CF_MEM_STREAM1: case R600ISA_CF_MEM_STREAM2:
        case R600ISA_CF_MEM_STREAM3:
            emit_stream_out(c, &cf);
            break;
        case R600ISA_CF_MEM_RING:
            emit_mem_ring(c, &cf);
            break;
        case R600ISA_CF_MEM_SCRATCH:
            emit_mem_scratch(c, &cf);
            break;
        case R600ISA_CF_EMIT_VERTEX: case R600ISA_CF_EMIT_CUT_VERTEX: case R600ISA_CF_CUT_VERTEX:
            if (!c->is_gs) {
                fail(c, "EMIT/CUT_VERTEX outside a geometry shader");
            } else if (cf.count == 0) {   /* stream 0 only (the count field selects the stream) */
                emit_gs_vertex(c, cf.op != R600ISA_CF_CUT_VERTEX, cf.op != R600ISA_CF_EMIT_VERTEX);
            }
            break;
        case R600ISA_CF_NOP: case R600ISA_CF_WAIT_ACK: case R600ISA_CF_END_PROGRAM:
            break;
        case R600ISA_CF_PUSH:
            do_push(c);
            break;
        case R600ISA_CF_ELSE:
            do_else(c);
            break;
        case R600ISA_CF_POP:
            do_pop(c, cf.pop_count ? cf.pop_count : 1);
            break;
        case R600ISA_CF_JUMP:
            if (cf.cond == R600ISA_COND_BOOL || cf.cond == R600ISA_COND_NOT_BOOL) {
                /* uniform branch on a boolean constant: [pc+1, addr) runs when the condition holds;
                 * if addr is an ELSE, the else part runs under the opposite condition. */
                uint32_t b = bool_const_bit(c, cf.cf_const, cf.cond == R600ISA_COND_NOT_BOOL);
                uint32_t t = spvb_id(&c->b), m = spvb_id(&c->b);
                bool eop, known = c->act_known;
                const uint32_t *tw = c->rd->read(c->rd->user, prog, cf.addr * 2, 2);
                r600isa_cf tc;
                uint32_t then_end = cf.addr, else_end = 0;

                if (tw) {
                    r600isa_decode_cf(c->chip, tw, cf.addr, &tc);
                    if (tc.op == R600ISA_CF_ELSE && tc.addr > cf.addr) {
                        else_end = tc.addr;
                    }
                }
                sel_merge(c, m);
                cond_branch(c, b, t, m);
                label(c, t);
                eop = emit_cf_range(c, prog, pc + 1, then_end);
                branch(c, m);
                label(c, m);
                (void)eop; (void)known;
                if (else_end) {
                    uint32_t t2 = spvb_id(&c->b), m2 = spvb_id(&c->b);
                    sel_merge(c, m2);
                    cond_branch(c, lnot(c, b), t2, m2);
                    label(c, t2);
                    emit_cf_range(c, prog, then_end + 1, else_end);
                    branch(c, m2);
                    label(c, m2);
                    next = else_end;
                } else {
                    next = then_end;
                }
            }
            break;
        case R600ISA_CF_CALL: {
            uint32_t cnd = c->c_true;
            bool eop;
            if (cf.cond == R600ISA_COND_BOOL || cf.cond == R600ISA_COND_NOT_BOOL) {
                cnd = bool_const_bit(c, cf.cf_const, cf.cond == R600ISA_COND_NOT_BOOL);
            }
            if (cnd != c->c_true) {
                uint32_t t = spvb_id(&c->b), m = spvb_id(&c->b);
                sel_merge(c, m);
                cond_branch(c, cnd, t, m);
                label(c, t);
                c->call_depth++;
                eop = emit_cf_range(c, prog, cf.addr, 0xffffffffu);
                c->call_depth--;
                branch(c, m);
                label(c, m);
            } else {
                c->call_depth++;
                eop = emit_cf_range(c, prog, cf.addr, 0xffffffffu);
                c->call_depth--;
            }
            (void)eop;
            break;
        }
        case R600ISA_CF_CALL_FS:
            c->call_depth++;
            emit_cf_range(c, R600ISA_PROG_FETCH, 0, 0xffffffffu);
            c->call_depth--;
            break;
        case R600ISA_CF_RET:
            return false;
        case R600ISA_CF_LOOP_START: case R600ISA_CF_LOOP_START_DX10: case R600ISA_CF_LOOP_START_NO_AL: {
            bool eop = emit_loop(c, prog, &cf, &next);
            (void)eop;
            break;
        }
        case R600ISA_CF_LOOP_BREAK:
            do_break_cont(c, true);
            break;
        case R600ISA_CF_LOOP_CONTINUE:
            do_break_cont(c, false);
            break;
        case R600ISA_CF_LOOP_END:
            return false;
        case R600ISA_CF_KILL:
            if (c->is_ps) {
                demote_if(c, act_load(c));
            }
            break;
        case R600ISA_CF_POP_JUMP:
            do_pop(c, cf.pop_count);
            break;
        case R600ISA_CF_POP_PUSH: case R600ISA_CF_PUSH_ELSE: case R600ISA_CF_POP_PUSH_ELSE:
            /* combined forms: composed from their halves (exact hardware pairing of the ELSE half is unverified) */
            warn(c, "combined CF op %s approximated", r600isa_cf_op_name(cf.op));
            if (cf.op != R600ISA_CF_PUSH_ELSE) do_pop(c, cf.pop_count);
            do_push(c);
            if (cf.op != R600ISA_CF_POP_PUSH) do_else(c);
            break;
        default:
            fail(c, "CF op %s (0x%x) at %u not supported", r600isa_cf_op_name(cf.op), cf.op, pc);
            break;
        }
        if (cf.eop && !(cf.cls == R600ISA_CFC_LOOP)) {
            c->saw_eop = true;
            return true;
        }
        pc = next;
    }
    return false;
}

/* ------------------------------------------------------------------------------------------
 * Pre-scan: register usage, exports, resources
 * ---------------------------------------------------------------------------------------- */

typedef struct scan_state {
    int maxgpr;
    bool rel;
    uint8_t visited[2][2048];
    int count;
} scan_state;

static void scan_gpr(scan_state *s, unsigned g)
{
    if (g < R600ISA_SRC_TEMP_BASE && (int)g > s->maxgpr) {
        s->maxgpr = g;
    }
}

static void scan_prog(tctx *c, scan_state *s, r600isa_prog_id prog)
{
    uint32_t work[2048];
    int nwork = 0;

    work[nwork++] = 0;
    while (nwork && !c->failed) {
        uint32_t pc = work[--nwork];

        while (pc < 2048 && !s->visited[prog][pc] && !c->failed) {
            const uint32_t *w = c->rd->read(c->rd->user, prog, pc * 2, 2);
            r600isa_cf cf;
            unsigned i;

            if (!w) {
                break;
            }
            s->visited[prog][pc] = 1;
            if (++s->count > 4000) {
                fail(c, "program too large");
                return;
            }
            r600isa_decode_cf(c->chip, w, pc, &cf);
            switch (cf.cls) {
            case R600ISA_CFC_ALU: {
                uint32_t ndw = cf.count * 2, pos = 0;
                const uint32_t *dw = c->rd->read(c->rd->user, prog, cf.addr * 2, ndw);
                if (!dw) {
                    fail(c, "cannot read ALU clause at qword %u", cf.addr);
                    return;
                }
                while (pos < ndw) {
                    r600isa_alu_group g;
                    int r = r600isa_decode_alu_group(c->chip, dw + pos, ndw - pos, &g);
                    if (r <= 0) {
                        fail(c, "bad ALU group in clause at qword %u", cf.addr);
                        return;
                    }
                    for (i = 0; i < g.n; i++) {
                        const r600isa_alu *a = &g.alu[i];
                        unsigned k, ns = a->info ? a->info->nsrc : 0;
                        if (a->write_mask || a->is_op3) scan_gpr(s, a->dst_gpr);
                        if (a->dst_rel) s->rel = true;
                        for (k = 0; k < ns; k++) {
                            if (a->src[k].sel < 128) scan_gpr(s, a->src[k].sel);
                            if (a->src[k].rel) s->rel = true;
                        }
                        if (a->info && (a->info->flags & R600ISA_AF_KILL)) c->out->uses_kill = true;
                    }
                    pos += r;
                }
                break;
            }
            case R600ISA_CFC_FETCH:
                for (i = 0; i < cf.count; i++) {
                    const uint32_t *fw = c->rd->read(c->rd->user, prog, cf.addr * 2 + i * 4, 4);
                    if (!fw) {
                        fail(c, "cannot read fetch clause at qword %u", cf.addr);
                        return;
                    }
                    if ((fw[0] & 0x1f) == 2) {
                        c->uses_scratch = true;
                        scan_gpr(s, fw[1] & 0x7f);
                        scan_gpr(s, (fw[0] >> 16) & 0x7f);
                    } else if ((fw[0] & 0x1f) < 2) {
                        r600isa_vtx v;
                        r600isa_decode_vtx(c->chip, fw, &v);
                        scan_gpr(s, v.dst_gpr);
                        scan_gpr(s, v.src_gpr);
                        if (c->is_gs && v.fetch_type == 2 && v.buffer_id == R600ISA_GS_RING_BUFFER && v.offset / 16 < 32) {
                            c->out->gs_input_slots |= 1u << (v.offset / 16);
                        }
                    } else {
                        r600isa_tex t;
                        r600isa_decode_tex(c->chip, fw, &t);
                        scan_gpr(s, t.dst_gpr);
                        scan_gpr(s, t.src_gpr);
                    }
                }
                break;
            case R600ISA_CFC_EXPORT:
                scan_gpr(s, cf.rw_gpr + cf.burst_count - 1);
                for (i = 0; i < cf.burst_count; i++) {
                    unsigned base = cf.array_base + i;
                    r600isa_output *o = c->out;
                    if (cf.exp_type == R600ISA_EXP_PIXEL) {
                        if (base < 8) {
                            o->ps_color_mask |= 1u << base;
                            for (unsigned k = 0; k < 4; k++) if (cf.sel[k] != 7) o->ps_color_comp_mask[base] |= 1u << k;
                        } else if (base == 61) {
                            o->writes_depth = true;
                        }
                    } else if (cf.exp_type == R600ISA_EXP_POS) {
                        if (base == 60) o->writes_position = true;
                        if (base == 61 && (c->key->pa_cl_vs_out_cntl & (1u << 16))) o->writes_point_size = true;
                        if (base == 62 || base == 63) {
                            if (c->key->pa_cl_vs_out_cntl & (0xffu << ((base - 62) * 4))) o->writes_clip_dist = true;
                        }
                    } else if (cf.exp_type == R600ISA_EXP_PARAM && base < R600ISA_MAX_VS_OUT) {
                        o->vs_param_mask |= 1u << base;
                    }
                }
                break;
            case R600ISA_CFC_MEM:
                scan_gpr(s, cf.rw_gpr + cf.burst_count - 1);
                if (cf.op >= R600ISA_CF_MEM_STREAM0 && cf.op <= R600ISA_CF_MEM_STREAM3) {
                    c->out->uses_stream_out = true;
                } else if (cf.op == R600ISA_CF_MEM_SCRATCH) {
                    c->uses_scratch = true;
                } else if (cf.op == R600ISA_CF_MEM_RING && (c->is_es || c->is_gs)) {
                    if (c->is_es) {
                        for (i = 0; i < cf.burst_count; i++) {
                            unsigned slot = (cf.array_base + i * 4) / 4;
                            if (slot < R600ISA_MAX_VS_OUT) c->out->vs_param_mask |= 1u << slot;
                        }
                    }
                } else {
                    warn(c, "memory export CF %s ignored", r600isa_cf_op_name(cf.op));
                }
                break;
            default:
                break;
            }
            if (cf.op == R600ISA_CF_CALL_FS) {
                scan_prog(c, s, R600ISA_PROG_FETCH);
            }
            if ((cf.cls == R600ISA_CFC_FLOW || cf.cls == R600ISA_CFC_CALL || cf.cls == R600ISA_CFC_LOOP) &&
                cf.op != R600ISA_CF_CALL_FS && cf.addr < 2048 && !s->visited[prog][cf.addr] && nwork < 2000) {
                work[nwork++] = cf.addr;
            }
            if (cf.op == R600ISA_CF_KILL) {
                c->out->uses_kill = true;
            }
            if (cf.op == R600ISA_CF_RET || cf.op == R600ISA_CF_END_PROGRAM || (cf.eop && cf.cls != R600ISA_CFC_LOOP)) {
                break;
            }
            pc++;
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Module setup
 * ---------------------------------------------------------------------------------------- */

static void setup_types(tctx *c)
{
    spvb *b = &c->b;
    bool found;
    const uint32_t zero = 0;

    (void)zero;
    c->t_void = spvb_cached(b, K_VOID, 0, 0, 0, 0, 0, &found);
    SPVB_EMIT(b, SPVB_SEC_TYPES, SPV_OP_TypeVoid, c->t_void);
    c->t_bool = spvb_cached(b, K_BOOL, 0, 0, 0, 0, 0, &found);
    SPVB_EMIT(b, SPVB_SEC_TYPES, SPV_OP_TypeBool, c->t_bool);
    c->t_u32 = ty_int(c, 32, 0);
    c->t_i32 = ty_int(c, 32, 1);
    c->t_u64 = ty_int(c, 64, 0);
    c->t_f32 = spvb_cached(b, K_FLOAT, 32, 0, 0, 0, 0, &found);
    SPVB_EMIT(b, SPVB_SEC_TYPES, SPV_OP_TypeFloat, c->t_f32, 32);
    c->t_v2f = ty_vec(c, c->t_f32, 2);
    c->t_v3f = ty_vec(c, c->t_f32, 3);
    c->t_v4f = ty_vec(c, c->t_f32, 4);
    c->t_v2u = ty_vec(c, c->t_u32, 2);
    c->t_v3u = ty_vec(c, c->t_u32, 3);
    c->t_v4u = ty_vec(c, c->t_u32, 4);
    c->t_v2i = ty_vec(c, c->t_i32, 2);
    c->t_v3i = ty_vec(c, c->t_i32, 3);
    c->t_v4i = ty_vec(c, c->t_i32, 4);
    c->c_true = spvb_id(b);
    SPVB_EMIT(b, SPVB_SEC_TYPES, SPV_OP_ConstantTrue, c->t_bool, c->c_true);
    c->c_false = spvb_id(b);
    SPVB_EMIT(b, SPVB_SEC_TYPES, SPV_OP_ConstantFalse, c->t_bool, c->c_false);
    c->c_u32_0 = const_u32(c, 0);
    c->c_u32_1 = const_u32(c, 1);
    c->c_f32_0 = const_f32(c, 0.0f);
    c->c_f32_1 = const_f32(c, 1.0f);
    c->t_fn_void = spvb_cached(b, K_FN, c->t_void, 0, 0, 0, 0, &found);
    SPVB_EMIT(b, SPVB_SEC_TYPES, SPV_OP_TypeFunction, c->t_fn_void, c->t_void);
    c->t_psb_u32 = ty_ptr(c, SPV_SC_PhysicalStorageBuffer, c->t_u32);
    c->t_ptr_fn_u32 = ty_ptr(c, SPV_SC_Function, c->t_u32);
    c->t_ptr_fn_bool = ty_ptr(c, SPV_SC_Function, c->t_bool);
    c->ext_glsl = spvb_id(b);
    spvb_emit_str(b, SPVB_SEC_IMPORT, SPV_OP_ExtInstImport, 1, &c->ext_glsl, "GLSL.std.450");
}

static uint32_t new_array_type(tctx *c, uint32_t el, uint32_t n)
{
    uint32_t len = const_u32(c, n);
    bool found;
    uint32_t id = spvb_cached(&c->b, K_ARRAY, el, len, 0, 0, 0, &found);

    if (!found) {
        SPVB_EMIT(&c->b, SPVB_SEC_TYPES, SPV_OP_TypeArray, id, el, len);
    }
    return id;
}

static uint32_t out_var_vec4(tctx *c, uint32_t vt, unsigned loc)
{
    uint32_t v = new_global_var(c, vt, SPV_SC_Output, true);
    decorate(c, v, SPV_DEC_Location, 1, loc);
    return v;
}

static uint32_t in_var(tctx *c, uint32_t t, unsigned loc)
{
    uint32_t v = new_global_var(c, t, SPV_SC_Input, true);
    decorate(c, v, SPV_DEC_Location, 1, loc);
    return v;
}

static uint32_t in_builtin(tctx *c, uint32_t t, unsigned bi)
{
    uint32_t v = new_global_var(c, t, SPV_SC_Input, true);
    decorate(c, v, SPV_DEC_BuiltIn, 1, bi);
    return v;
}


/* PS input i -> VS PARAM location (or -1: constant input) */
static int ps_input_loc(const r600isa_key *key, unsigned i)
{
    unsigned sem = key->spi_ps_input_cntl[i] & 0xff;

    if (key->use_spi_vs_out_id) {
        unsigned n;
        for (n = 0; n < 32; n++) {
            if (((key->spi_vs_out_id[n / 4] >> (8 * (n % 4))) & 0xff) == sem) {
                return n;
            }
        }
        return -1;
    }
    if (key->vs_loc_identity || key->vs_param_loc[sem & 31] == 0xff) {
        return sem & 31;
    }
    return key->vs_param_loc[sem & 31] & 31;
}

static void default_input_val(uint32_t cntl, float v[4])
{
    switch ((cntl >> 8) & 3) {
    case 0: v[0] = v[1] = v[2] = v[3] = 0; break;
    case 1: v[0] = v[1] = v[2] = 0; v[3] = 1; break;
    case 2: v[0] = v[1] = v[2] = 1; v[3] = 0; break;
    default: v[0] = v[1] = v[2] = v[3] = 1; break;
    }
}

static void setup_stage_io(tctx *c)
{
    r600isa_output *o = c->out;
    unsigned i;

    if (c->is_vs || c->is_gs) {
        /* gl_PerVertex { vec4 Position; float PointSize; float ClipDistance[8]; } */
        uint32_t clip_t = new_array_type(c, c->t_f32, 8);
        uint32_t members[3] = { c->t_v4f, c->t_f32, clip_t };
        uint32_t st = spvb_id(&c->b);
        uint32_t w[5];
        unsigned nm = o->writes_clip_dist ? 3 : 2;

        w[0] = st;
        memcpy(w + 1, members, sizeof(members));
        spvb_emit(&c->b, SPVB_SEC_TYPES, SPV_OP_TypeStruct, nm + 1, w);
        decorate(c, st, SPV_DEC_Block, 0, 0);
        SPVB_EMIT(&c->b, SPVB_SEC_ANNOT, SPV_OP_MemberDecorate, st, 0, SPV_DEC_BuiltIn, SPV_BI_Position);
        SPVB_EMIT(&c->b, SPVB_SEC_ANNOT, SPV_OP_MemberDecorate, st, 0, SPV_DEC_Invariant);
        SPVB_EMIT(&c->b, SPVB_SEC_ANNOT, SPV_OP_MemberDecorate, st, 1, SPV_DEC_BuiltIn, SPV_BI_PointSize);
        if (nm == 3) {
            SPVB_EMIT(&c->b, SPVB_SEC_ANNOT, SPV_OP_MemberDecorate, st, 2, SPV_DEC_BuiltIn, SPV_BI_ClipDistance);
        }
        c->v_out_pos = new_global_var(c, st, SPV_SC_Output, true);
        for (i = 0; i < R600ISA_MAX_VS_OUT; i++) {
            if (o->vs_param_mask & (1u << i)) {
                c->v_param[i] = out_var_vec4(c, c->is_es ? c->t_v4u : c->t_v4f, i);
            }
        }
        if (c->is_gs) {
            uint32_t arr = new_array_type(c, c->t_v4u, c->gs_nverts);
            for (i = 0; i < 32; i++) {
                if (o->gs_input_slots & (1u << i)) {
                    c->v_gs_in[i] = in_var(c, arr, i);
                }
            }
            c->v_in_primid = in_builtin(c, c->t_u32, SPV_BI_PrimitiveId);
        } else {
            c->v_in_vid = in_builtin(c, c->t_u32, SPV_BI_VertexIndex);
            c->v_in_iid = in_builtin(c, c->t_u32, SPV_BI_InstanceIndex);
            o->uses_vertex_id = o->uses_instance_id = true;
        }
    } else {
        uint32_t in0 = c->key->spi_ps_in_control_0, in1 = c->key->spi_ps_in_control_1;
        unsigned ninterp = in0 & 0x3f;

        for (i = 0; i < 8; i++) {
            if (o->ps_color_mask & (1u << i)) {
                uint32_t vt = c->key->color_export_type[i] == 1 ? c->t_v4i : c->key->color_export_type[i] == 2 ? c->t_v4u : c->t_v4f;
                c->t_color_vec[i] = vt;
                c->v_color[i] = out_var_vec4(c, vt, i);
            }
        }
        if (o->writes_depth) {
            c->v_depth = new_global_var(c, c->t_f32, SPV_SC_Output, true);
            decorate(c, c->v_depth, SPV_DEC_BuiltIn, 1, SPV_BI_FragDepth);
        }
        if ((in0 & (1u << 8)) || o->writes_depth) {
            c->v_in_fragcoord = in_builtin(c, c->t_v4f, SPV_BI_FragCoord);
            o->uses_frag_coord = true;
        }
        if (in1 & (1u << 8)) {
            c->v_in_front = in_builtin(c, c->t_bool, SPV_BI_FrontFacing);
            o->uses_front_face = true;
        }
        for (i = 0; i < ninterp && i < R600ISA_MAX_PS_IN; i++) {
            uint32_t cntl = c->key->spi_ps_input_cntl[i];
            int loc = ps_input_loc(c->key, i);

            if (cntl & (1u << 17)) {          /* PT_SPRITE_TEX: (PointCoord.xy, 0, 1) */
                if (!c->v_in_pointcoord) {
                    c->v_in_pointcoord = in_builtin(c, c->t_v2f, SPV_BI_PointCoord);
                }
                continue;
            }
            if (loc < 0) {
                continue;
            }
            if (!c->v_psin[loc]) {
                uint32_t v = in_var(c, c->t_v4f, loc);
                if (cntl & (1u << 10)) decorate(c, v, SPV_DEC_Flat, 0, 0);
                else {
                    if (cntl & (1u << 11)) decorate(c, v, SPV_DEC_Centroid, 0, 0);
                    if (cntl & (1u << 12)) decorate(c, v, SPV_DEC_NoPerspective, 0, 0);
                }
                c->v_psin[loc] = v;
                o->ps_input_mask |= 1u << loc;
            }
        }
    }
}

static void preamble_init(tctx *c)
{
    r600isa_output *o = c->out;
    unsigned i;
    uint32_t ncells = (c->ngpr + 4) * 4;
    uint32_t arrt = new_array_type(c, c->t_u32, ncells);
    uint32_t pt;

    c->v_R = new_fn_var(c, arrt);
    c->v_AR = new_fn_var(c, new_array_type(c, c->t_u32, 4));
    c->v_AL = new_fn_var(c, c->t_u32);
    c->v_act = new_fn_var(c, c->t_bool);
    c->v_pred = new_fn_var(c, c->t_bool);
    store(c, c->v_R, const_null(c, arrt));
    store(c, c->v_AR, const_null(c, new_array_type(c, c->t_u32, 4)));
    store(c, c->v_AL, c->c_u32_0);
    store(c, c->v_act, c->c_true);
    store(c, c->v_pred, c->c_false);
    c->act_known = true;

    /* DrawInfo base address from the push constant */
    pt = ty_ptr(c, SPV_SC_PushConstant, c->t_u64);
    c->di_base = load(c, c->t_u64, R_(c, SPV_OP_AccessChain, pt, c->v_pc, const_u32(c, 0)));
    if (c->uses_scratch) {
        uint32_t st = new_array_type(c, c->t_u32, c->scratch_n);
        c->v_scratch = new_fn_var(c, st);
        store(c, c->v_scratch, const_null(c, st));
    }
    if (c->is_gs) {
        uint32_t rt = new_array_type(c, c->t_u32, (c->ring_nslots ? c->ring_nslots : 1) * 4);
        c->v_ring = new_fn_var(c, rt);
        store(c, c->v_ring, const_null(c, rt));
    }

    if (c->is_vs || c->is_gs) {
        uint32_t zero4 = const_vec4f(c, 0, 0, 0, 0);
        uint32_t pos = R_(c, SPV_OP_AccessChain, ptr_out(c, c->t_v4f), c->v_out_pos, const_u32(c, 0));
        uint32_t psz = R_(c, SPV_OP_AccessChain, ptr_out(c, c->t_f32), c->v_out_pos, const_u32(c, 1));
        store(c, pos, zero4);
        store(c, psz, c->c_f32_1);
        if (o->writes_clip_dist) {
            for (i = 0; i < 8; i++) {
                uint32_t p = R_(c, SPV_OP_AccessChain, ptr_out(c, c->t_f32), c->v_out_pos, const_u32(c, 2), const_u32(c, i));
                store(c, p, c->c_f32_0);
            }
        }
        for (i = 0; i < R600ISA_MAX_VS_OUT; i++) {
            if (c->v_param[i]) store(c, c->v_param[i], c->is_es ? const_null(c, c->t_v4u) : zero4);
        }
        if (c->is_gs) {
            /* ESGS ring offsets in R0.x, R0.y, R0.w, R1.x, R1.y, R1.z are replaced by input-vertex indices 0..5;
             * R0.z = primitive id */
            static const unsigned regs[6][2] = { { 0, 0 }, { 0, 1 }, { 0, 3 }, { 1, 0 }, { 1, 1 }, { 1, 2 } };
            unsigned vi;
            for (vi = 0; vi < 6; vi++) {
                store(c, gpr_ptr(c, cell_const(c, regs[vi][0], regs[vi][1])), const_u32(c, vi));
            }
            store(c, gpr_ptr(c, cell_const(c, 0, 2)), load(c, c->t_u32, c->v_in_primid));
        } else {
            store(c, gpr_ptr(c, cell_const(c, 0, 0)), load(c, c->t_u32, c->v_in_vid));
            store(c, gpr_ptr(c, cell_const(c, 0, 3)), load(c, c->t_u32, c->v_in_iid));
        }
    } else {
        uint32_t in0 = c->key->spi_ps_in_control_0, in1 = c->key->spi_ps_in_control_1;
        unsigned ninterp = in0 & 0x3f, k;
        uint32_t zero4 = const_vec4f(c, 0, 0, 0, 0);

        for (i = 0; i < 8; i++) {
            if (c->v_color[i]) store(c, c->v_color[i], const_null(c, c->t_color_vec[i]));
        }
        (void)zero4;
        if (c->v_depth) {
            uint32_t fc = load(c, c->t_v4f, c->v_in_fragcoord);
            store(c, c->v_depth, R_(c, SPV_OP_CompositeExtract, c->t_f32, fc, 2));
        }
        for (i = 0; i < ninterp && i < R600ISA_MAX_PS_IN; i++) {
            uint32_t cntl = c->key->spi_ps_input_cntl[i];
            int loc = ps_input_loc(c->key, i);
            uint32_t vals[4];

            if (cntl & (1u << 17)) {
                uint32_t pc2 = load(c, c->t_v2f, c->v_in_pointcoord);
                vals[0] = u_of(c, R_(c, SPV_OP_CompositeExtract, c->t_f32, pc2, 0));
                vals[1] = u_of(c, R_(c, SPV_OP_CompositeExtract, c->t_f32, pc2, 1));
                vals[2] = c->c_u32_0;
                vals[3] = const_u32(c, 0x3f800000);
            } else if (loc < 0) {
                float dv[4];
                default_input_val(cntl, dv);
                for (k = 0; k < 4; k++) vals[k] = u_of(c, const_f32(c, dv[k]));
            } else {
                uint32_t v = load(c, c->t_v4f, c->v_psin[loc]);
                for (k = 0; k < 4; k++) vals[k] = u_of(c, R_(c, SPV_OP_CompositeExtract, c->t_f32, v, k));
            }
            for (k = 0; k < 4; k++) {
                store(c, gpr_ptr(c, cell_const(c, i, k)), vals[k]);
            }
        }
        if (in0 & (1u << 8)) {
            unsigned addr = (in0 >> 10) & 0x1f;
            uint32_t fc = load(c, c->t_v4f, c->v_in_fragcoord);
            for (k = 0; k < 4; k++) {
                uint32_t e = R_(c, SPV_OP_CompositeExtract, c->t_f32, fc, k);
                store(c, gpr_ptr(c, cell_const(c, addr, k)), u_of(c, e));
            }
        }
        if (in1 & (1u << 8)) {
            unsigned addr = (in1 >> 12) & 0x1f, chan = (in1 >> 9) & 3;
            uint32_t front = load(c, c->t_bool, c->v_in_front);
            uint32_t val;
            if (in1 & (1u << 11)) {
                val = R_(c, SPV_OP_Select, c->t_u32, front, const_u32(c, 0xffffffffu), c->c_u32_0);
            } else {
                val = R_(c, SPV_OP_Select, c->t_u32, front, const_u32(c, 0x3f800000), const_u32(c, 0xbf800000));
            }
            store(c, gpr_ptr(c, cell_const(c, addr, chan)), val);
        }
    }
}

void r600isa_output_free(r600isa_output *out)
{
    free(out->words);
    memset(out, 0, sizeof(*out));
}

int r600isa_translate(const r600isa_key *key, const r600isa_reader *rd, r600isa_output *out)
{
    tctx *c = calloc(1, sizeof(*c));
    scan_state *sc = calloc(1, sizeof(*sc));
    int rc = -1;
    uint32_t fn_main, entry_model;
    uint32_t w[6];
    size_t nw = 0;

    if (!c || !sc) {
        free(c);
        free(sc);
        return -1;
    }
    memset(out, 0, sizeof(*out));
    spvb_init(&c->b);
    c->key = key;
    c->rd = rd;
    c->out = out;
    c->chip = key->chip;
    c->is_vs = key->stage == R600ISA_STAGE_VS || key->stage == R600ISA_STAGE_ES;
    c->is_es = key->stage == R600ISA_STAGE_ES;
    c->is_gs = key->stage == R600ISA_STAGE_GS;
    c->is_ps = key->stage == R600ISA_STAGE_PS;
    c->gl_clip = !(key->pa_cl_clip_cntl & (1u << 19));
    c->next_binding = key->first_binding;
    if (!c->is_vs && !c->is_ps && !c->is_gs) {
        fail(c, "bad shader stage %d", key->stage);
        goto done;
    }
    if (c->is_gs) {
        static const unsigned nv[5] = { 1, 2, 4, 3, 6 };
        c->gs_nverts = nv[key->gs_in_prim > 4 ? 3 : key->gs_in_prim];
    }
    setup_types(c);
    sc->maxgpr = 0;
    scan_prog(c, sc, R600ISA_PROG_MAIN);
    if (c->failed) {
        goto done;
    }
    c->ngpr = sc->maxgpr + 1;
    if (c->is_vs && c->ngpr < 1) c->ngpr = 1;
    if (sc->rel && c->ngpr < 124) c->ngpr = 124;
    if (c->is_ps) {
        uint32_t in0 = key->spi_ps_in_control_0, in1 = key->spi_ps_in_control_1;
        unsigned ni = in0 & 0x3f;
        if ((int)ni > c->ngpr) c->ngpr = ni;
        if ((in0 & (1u << 8)) && (int)(((in0 >> 10) & 0x1f) + 1) > c->ngpr) c->ngpr = ((in0 >> 10) & 0x1f) + 1;
        if ((in1 & (1u << 8)) && (int)(((in1 >> 12) & 0x1f) + 1) > c->ngpr) c->ngpr = ((in1 >> 12) & 0x1f) + 1;
    }
    c->scratch_n = key->scratch_dwords ? key->scratch_dwords : 1024;
    if (c->scratch_n < 16) c->scratch_n = 16;
    if (c->scratch_n > 16384) c->scratch_n = 16384;
    if (c->is_gs && c->ngpr < 2) c->ngpr = 2;
    if (c->ngpr > 124) c->ngpr = 124;
    out->ngpr = c->ngpr;
    if (c->is_gs) {
        scan_copy_shader(c);
        if (c->failed) {
            goto done;
        }
    }

    /* push constant block: { uint64 draw_info } */
    {
        uint32_t st = spvb_id(&c->b);
        w[0] = st;
        w[1] = c->t_u64;
        spvb_emit(&c->b, SPVB_SEC_TYPES, SPV_OP_TypeStruct, 2, w);
        decorate(c, st, SPV_DEC_Block, 0, 0);
        SPVB_EMIT(&c->b, SPVB_SEC_ANNOT, SPV_OP_MemberDecorate, st, 0, SPV_DEC_Offset, 0);
        c->v_pc = new_global_var(c, st, SPV_SC_PushConstant, true);
    }
    setup_stage_io(c);

    /* function */
    fn_main = c->main_id = spvb_id(&c->b);
    SPVB_EMIT(&c->b, SPVB_SEC_VARS, SPV_OP_Function, c->t_void, fn_main, 0, c->t_fn_void);
    {
        uint32_t entry = spvb_id(&c->b);
        SPVB_EMIT(&c->b, SPVB_SEC_VARS, SPV_OP_Label, entry);
        c->block_open = true;
        c->cur_label = entry;
    }
    preamble_init(c);
    emit_cf_range(c, R600ISA_PROG_MAIN, 0, 0xffffffffu);
    if (c->is_ps && (key->sx_alpha_test_control & (1u << 3)) && !(key->sx_alpha_test_control & (1u << 8)) &&
        (key->sx_alpha_test_control & 7) != 7 && c->v_color[0] && c->t_color_vec[0] == c->t_v4f && !c->failed) {
        /* fixed-function alpha test (no Vulkan equivalent): compare MRT0.a with DrawInfo.alpha_ref */
        unsigned fn = key->sx_alpha_test_control & 7;
        uint32_t col = load(c, c->t_v4f, c->v_color[0]);
        uint32_t a = R_(c, SPV_OP_CompositeExtract, c->t_f32, col, 3);
        uint32_t ref = f_of(c, load_u32_at(c, c_u64_add_off(c, c->di_base, offsetof(r600_drawinfo, alpha_ref))));
        static const uint32_t ops[8] = { 0, SPV_OP_FOrdLessThan, SPV_OP_FOrdEqual, SPV_OP_FOrdLessThanEqual,
                                         SPV_OP_FOrdGreaterThan, SPV_OP_FUnordNotEqual, SPV_OP_FOrdGreaterThanEqual, 0 };
        uint32_t pass = fn == 0 ? c->c_false : cmp(c, ops[fn], a, ref);
        demote_if(c, lnot(c, pass));
        out->uses_kill = true;
    }
    ensure_open(c);
    SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_Return);
    SPVB_EMIT(&c->b, SPVB_SEC_BODY, SPV_OP_FunctionEnd);
    if (c->failed) {
        goto done;
    }

    /* capabilities, entry point, modes */
    SPVB_EMIT(&c->b, SPVB_SEC_CAPS, SPV_OP_Capability, SPV_CAP_Shader);
    SPVB_EMIT(&c->b, SPVB_SEC_CAPS, SPV_OP_Capability, SPV_CAP_Int64);
    SPVB_EMIT(&c->b, SPVB_SEC_CAPS, SPV_OP_Capability, SPV_CAP_PhysicalStorageBufferAddresses);
    SPVB_EMIT(&c->b, SPVB_SEC_CAPS, SPV_OP_Capability, SPV_CAP_SignedZeroInfNanPreserve);
    if (key->flush_denorms) {
        SPVB_EMIT(&c->b, SPVB_SEC_CAPS, SPV_OP_Capability, SPV_CAP_DenormFlushToZero);
    }
    if (out->tex_used_mask || c->next_binding) {
        SPVB_EMIT(&c->b, SPVB_SEC_CAPS, SPV_OP_Capability, SPV_CAP_ImageQuery);
        SPVB_EMIT(&c->b, SPVB_SEC_CAPS, SPV_OP_Capability, SPV_CAP_Sampled1D);
    }
    if (out->writes_clip_dist) {
        SPVB_EMIT(&c->b, SPVB_SEC_CAPS, SPV_OP_Capability, SPV_CAP_ClipDistance);
    }
    if (c->is_gs) {
        SPVB_EMIT(&c->b, SPVB_SEC_CAPS, SPV_OP_Capability, SPV_CAP_Geometry);
    }
    if (out->uses_kill && c->is_ps) {
        SPVB_EMIT(&c->b, SPVB_SEC_CAPS, SPV_OP_Capability, SPV_CAP_DemoteToHelperInvocation);
    }
    SPVB_EMIT(&c->b, SPVB_SEC_MEM, SPV_OP_MemoryModel, SPV_ADDR_PHYS64, SPV_MEM_GLSL450);
    entry_model = c->is_gs ? SPV_EM_Geometry : c->is_vs ? SPV_EM_Vertex : SPV_EM_Fragment;
    {
        uint32_t ew[4 + MAX_IFACE];
        int i, n = 0;
        ew[n++] = entry_model;
        ew[n++] = fn_main;
        /* name string "main" = 'm','a','i','n',0 -> 2 words */
        ew[n++] = 0x6e69616d;
        ew[n++] = 0;
        for (i = 0; i < c->niface; i++) ew[n++] = c->iface[i];
        spvb_emit(&c->b, SPVB_SEC_ENTRY, SPV_OP_EntryPoint, n, ew);
    }
    /* R600 ALUs are IEEE-754 (inf/NaN/signed zero) except the legacy MUL rules which are explicit */
    SPVB_EMIT(&c->b, SPVB_SEC_MODE, SPV_OP_ExecutionMode, fn_main, SPV_MODE_SignedZeroInfNanPreserve, 32);
    if (key->flush_denorms) {
        SPVB_EMIT(&c->b, SPVB_SEC_MODE, SPV_OP_ExecutionMode, fn_main, SPV_MODE_DenormFlushToZero, 32);
    }
    if (c->is_gs) {
        static const unsigned in_modes[5] = { SPV_MODE_InputPoints, SPV_MODE_InputLines, SPV_MODE_InputLinesAdjacency,
                                              SPV_MODE_Triangles, SPV_MODE_InputTrianglesAdjacency };
        static const unsigned out_modes[3] = { SPV_MODE_OutputPoints, SPV_MODE_OutputLineStrip, SPV_MODE_OutputTriangleStrip };
        SPVB_EMIT(&c->b, SPVB_SEC_MODE, SPV_OP_ExecutionMode, fn_main, in_modes[key->gs_in_prim > 4 ? 3 : key->gs_in_prim]);
        SPVB_EMIT(&c->b, SPVB_SEC_MODE, SPV_OP_ExecutionMode, fn_main, out_modes[key->gs_out_prim > 2 ? 2 : key->gs_out_prim]);
        SPVB_EMIT(&c->b, SPVB_SEC_MODE, SPV_OP_ExecutionMode, fn_main, SPV_MODE_OutputVertices,
                  key->gs_max_vertices ? key->gs_max_vertices : 1);
        SPVB_EMIT(&c->b, SPVB_SEC_MODE, SPV_OP_ExecutionMode, fn_main, SPV_MODE_Invocations, 1);
    }
    if (c->is_ps) {
        SPVB_EMIT(&c->b, SPVB_SEC_MODE, SPV_OP_ExecutionMode, fn_main, SPV_MODE_OriginUpperLeft);
        if (c->v_depth) {
            SPVB_EMIT(&c->b, SPVB_SEC_MODE, SPV_OP_ExecutionMode, fn_main, SPV_MODE_DepthReplacing);
        }
    }
    for (unsigned bi = 0; bi < out->nbindings; bi++) {
        if (out->bindings[bi].kind == R600ISA_BIND_SAMPLER) {
            out->bindings[bi].compare = c->smp_cmp[out->bindings[bi].hw_slot & 31];
        }
    }
    out->words = spvb_finish(&c->b, &nw, 0x4b530001);
    out->nwords = nw;
    rc = out->words ? 0 : -1;

done:
    if (c->failed) {
        snprintf(out->log + strlen(out->log), sizeof(out->log) - strlen(out->log), "error: %s", c->err);
        rc = -1;
    }
    spvb_free(&c->b);
    free(c);
    free(sc);
    return rc;
}
