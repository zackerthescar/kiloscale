/*
 * Numerical tests: hand-assembled R600 shaders are translated to SPIR-V and executed on the host GPU
 * through a tiny Vulkan harness; results are compared with the expected R600 semantics.
 * Exit code 77 (skipped) if no Vulkan 1.3 device with the required features is available.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdbool.h>
#include "r600isa.h"
#include "r600asm.h"
#include "vkrun.h"

static vkrun *g_vk;
static r600_chip g_chip = R600_CHIP_R600;
static int g_fail, g_pass;
static r600isa_output g_vs, g_vs_vte, g_vs_gl, g_vs_gb;
static const unsigned SEL_XYZW[4] = { 0, 1, 2, 3 };

static void init_key(r600isa_key *k, r600isa_stage st)
{
    memset(k, 0, sizeof(*k));
    k->chip = g_chip;
    k->stage = st;
    k->vs_loc_identity = true;
    k->pa_cl_clip_cntl = 1u << 19;     /* DX clip space: no z conversion */
}

/* full-screen triangle VS: R0.x = vertex id; AR = id; R1 = C[8 + AR]; export POS R1 */
static int build_vs(void)
{
    asm_prog p;
    r600isa_key key;
    r600isa_mem_reader rd;
    a_alu g[5];
    unsigned c0;

    memset(&p, 0, sizeof(p));
    g[0] = ANW(A1(0x18 /* MOVA_INT */, 0, 0, S(A_R(0), 0)));
    asm_group(&p, g, 1);
    {
        int k;
        for (k = 0; k < 4; k++) {
            g[k] = A1(0x19 /* MOV */, 1, k, SREL(A_C(8), k));
        }
        asm_group(&p, g, 4);
    }
    asm_cf_alu_end(&p, 8, 0, p.nclause / 2);
    c0 = 0;
    (void)c0;
    asm_cf_export(&p, EXP_POS, 60, 1, SEL_XYZW, 1, CFI_EXPORT_DONE, 1);
    asm_finish(&p, NULL, 0);
    init_key(&key, R600ISA_STAGE_VS);
    r600isa_mem_reader_init(&rd, p.dw, p.ndw, NULL, 0);
    if (r600isa_translate(&key, &rd.base, &g_vs)) {
        printf("VS translate failed: %s\n", g_vs.log);
        return -1;
    }
    key.pa_cl_vte_cntl = (1u << 8) | (1u << 9);                   /* pre-divided xy/z, incoming w = 1/w (W0_FMT=0) */
    if (r600isa_translate(&key, &rd.base, &g_vs_vte)) {
        printf("VS(vte) translate failed: %s\n", g_vs_vte.log);
        return -1;
    }
    key.pa_cl_vte_cntl = 0x43f;                                   /* Mesa GL: all scale/offset enables + W0_FMT, XY/Z_FMT=0 */
    if (r600isa_translate(&key, &rd.base, &g_vs_gl)) {
        printf("VS(gl vte) translate failed: %s\n", g_vs_gl.log);
        return -1;
    }
    key.pa_cl_vte_cntl = 0;
    key.guard_band = true;
    if (r600isa_translate(&key, &rd.base, &g_vs_gb)) {
        printf("VS(guard band) translate failed: %s\n", g_vs_gb.log);
        return -1;
    }
    return 0;
}

static void di_set_tri(r600_drawinfo *di)
{
    static const float pos[3][4] = { { -1, -1, 0, 1 }, { 3, -1, 0, 1 }, { -1, 3, 0, 1 } };
    memcpy(&di->stage[R600_STAGE_VS].cfile[8][0], pos, sizeof(pos));
}

typedef struct tcase {
    const char *name;
    asm_prog *p;
    r600isa_key key;
    r600_drawinfo *di;
    vkrun_tex *tex;
    unsigned ntex;
    unsigned nrt;
    bool cmp;                 /* depth-compare samplers */
    bool bits;                /* compare bit patterns (ints / NaNs) */
    unsigned w, h;            /* render target size (default 1x1); all w*h pixels of RT0 are compared */
    unsigned vte;             /* 1: pre-divided window-coordinate VS, 2: Mesa GL VTE (0x43f) VS with w != 1 */
    const float *expect;      /* nrt*4 floats */
    float tol;
} tcase;

static void run_case(tcase *t)
{
    r600isa_mem_reader rd;
    r600isa_output ps;
    vkrun_job job;
    float out[4 * 4 * 4 * 4];
    int rc;
    unsigned i, nrt = t->nrt ? t->nrt : 1;
    bool ok = true;

    memset(&ps, 0, sizeof(ps));
    r600isa_mem_reader_init(&rd, t->p->dw, t->p->ndw, NULL, 0);
    rc = r600isa_translate(&t->key, &rd.base, &ps);
    if (rc) {
        printf("FAIL %s: translate: %s\n", t->name, ps.log);
        g_fail++;
        return;
    }
    di_set_tri(t->di);
    if (t->vte == 3) {
        /* guard band: huge 'window-pixel' coordinates, shrunk by clip_inv = 0.25 */
        static const float gp[3][4] = { { 1, -10, 0, 1 }, { 1, 10, 0, 1 }, { -10, 0, 0, 1 } };
        memcpy(&t->di->stage[R600_STAGE_VS].cfile[8][0], gp, sizeof(gp));
#if R600_DRAWINFO_VERSION >= 5
        t->di->clip_inv[0] = t->di->clip_inv[1] = 0.25f;
#endif
    } else if (t->vte == 2) {
        static const float cp[3][4] = { { -2, -2, 0, 2 }, { 6, -2, 0, 2 }, { -2, 6, 0, 2 } };
        memcpy(&t->di->stage[R600_STAGE_VS].cfile[8][0], cp, sizeof(cp));
    } else if (t->vte) {
        /* window-space triangle (0,0) (2,0) (0,2); viewport_xform scale .5 offset .5 maps it to the same NDC */
        static const float wp[3][4] = { { 0, 0, 0, 1 }, { 2, 0, 0, 1 }, { 0, 2, 0, 1 } };
        static const float xf[6] = { 0.5f, 0.5f, 0.5f, 0.5f, 1.0f, 0.0f };
        memcpy(&t->di->stage[R600_STAGE_VS].cfile[8][0], wp, sizeof(wp));
        memcpy(t->di->viewport_xform, xf, sizeof(xf));
    }
    memset(&job, 0, sizeof(job));
    {
        const r600isa_output *vo = t->vte == 3 ? &g_vs_gb : t->vte == 2 ? &g_vs_gl : t->vte ? &g_vs_vte : &g_vs;
        job.vs = vo->words; job.nvs = vo->nwords;
    }
    job.ps = ps.words; job.nps = ps.nwords;
    job.binds = ps.bindings; job.nbinds = ps.nbindings;
    job.tex = t->tex; job.ntex = t->ntex; job.compare_sampler = t->cmp;
    job.width = t->w ? t->w : 1;
    job.height = t->h ? t->h : 1;
    job.nrt = nrt;
    job.di = t->di;
    job.nvertices = 3;
    job.out = out;
    if (vkrun_draw(g_vk, &job)) {
        printf("FAIL %s: draw\n", t->name);
        g_fail++;
        r600isa_output_free(&ps);
        return;
    }
    for (i = 0; i < nrt * 4 * (t->w ? t->w * t->h : 1); i++) {
        float e = t->expect[i], g = out[i];
        float tol = t->tol > 0 ? t->tol : 1e-6f;
        if (t->bits) {
            if (memcmp(&e, &g, 4) && !(isnan(e) && isnan(g) && (t->name[0] == 'I' || t->name[0] == 'M'))) ok = false;
        } else if (!(fabsf(e - g) <= tol * (1.0f + fabsf(e))) && !(isnan(e) && isnan(g))) {
            ok = false;
        }
    }
    if (ok) {
        g_pass++;
        printf("ok   %s\n", t->name);
    } else {
        g_fail++;
        printf("FAIL %s: expected", t->name);
        for (i = 0; i < nrt * 4; i++) { uint32_t u; memcpy(&u, &t->expect[i], 4); printf(" %g(%08x)", t->expect[i], u); }
        printf("\n          got     ");
        for (i = 0; i < nrt * 4; i++) { uint32_t u; memcpy(&u, &out[i], 4); printf(" %g(%08x)", out[i], u); }
        printf("\n");
        if (ps.log[0]) printf("          log: %s\n", ps.log);
    }
    r600isa_output_free(&ps);
}

static r600_drawinfo *new_di(void)
{
    r600_drawinfo *di = calloc(1, sizeof(*di));
    di->version = R600_DRAWINFO_VERSION;
    return di;
}
#define PSC(di, i, a, b, c, d) do { float v_[4] = { a, b, c, d }; memcpy((di)->stage[R600_STAGE_PS].cfile[i], v_, 16); } while (0)
#define PSCI(di, i, a, b, c, d) do { uint32_t v_[4] = { a, b, c, d }; memcpy((di)->stage[R600_STAGE_PS].cfile[i], v_, 16); } while (0)

/* export R<gpr> as pixel MRT n and finish */
static void exp_ps(asm_prog *p, unsigned gpr, unsigned base, unsigned eop)
{
    asm_cf_export(p, EXP_PIXEL, base, gpr, SEL_XYZW, 1, CFI_EXPORT_DONE, eop);
}

static asm_prog *new_prog(void) { return calloc(1, sizeof(asm_prog)); }

#define ROUNDF(x) ((float)(x))

static void test_arith(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g1[5], g2[5];
    tcase t;
    float e[4];

    /* x: R0.x = C0.x + C0.y ; y: R0.y = C0.x * C0.y ; z: MULADD C0.x*C0.y + C0.z ; w: MAX(C0.x, C0.w) */
    g1[0] = A2(0x00, 0, 0, S(A_C(0), 0), S(A_C(0), 1));
    g1[1] = A2(0x01, 0, 1, S(A_C(0), 0), S(A_C(0), 1));
    g1[2] = A3(0x10, 0, 2, S(A_C(0), 0), S(A_C(0), 1), S(A_C(0), 2));
    g1[3] = A2(0x03, 0, 3, S(A_C(0), 0), S(A_C(0), 3));
    asm_group(p, g1, 4);
    (void)g2;
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    PSC(di, 0, 1.5f, 2.0f, 0.25f, -3.0f);
    e[0] = 3.5f; e[1] = 3.0f; e[2] = 3.25f; e[3] = 1.5f;
    memset(&t, 0, sizeof(t));
    t.name = "alu add/mul/muladd/max";
    t.p = p; t.di = di; t.expect = e;
    init_key(&t.key, R600ISA_STAGE_PS);
    run_case(&t);
    free(p); free(di);
}

static void test_pv_trans(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4];

    /* group0: x: ADD R1.x = C0.x + C0.y ; t: RECIP_IEEE R1.y = 1/C0.z  (trans slot, dst chan y)
     * group1: x: MUL R0.x = PV.x * 2 ; y: MUL R0.y = PS * 1 ; z: MOV R0.z = 0.5 ; w: SQRT(C0.w) in t -> R0.w */
    g[0] = A2(0x00, 1, 0, S(A_C(0), 0), S(A_C(0), 1));
    g[1] = A1(0x66, 1, 1, S(A_C(0), 2));
    asm_group(p, g, 2);
    g[0] = A2(0x01, 0, 0, S(A_PV, 0), S(A_1, 0));
    g[0].src[1] = SLITF(2.0f, 0);
    g[1] = A2(0x01, 0, 1, S(A_PS, 0), S(A_1, 0));
    g[2] = A1(0x19, 0, 2, S(A_05, 0));
    g[3] = A1(0x6a, 0, 3, S(A_C(0), 3));
    asm_group(p, g, 4);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    PSC(di, 0, 1.0f, 2.0f, 4.0f, 9.0f);
    e[0] = 6.0f; e[1] = 0.25f; e[2] = 0.5f; e[3] = 3.0f;
    memset(&t, 0, sizeof(t));
    t.name = "PV/PS forwarding, trans RECIP/SQRT, literal";
    t.p = p; t.di = di; t.expect = e; t.tol = 1e-5f;
    init_key(&t.key, R600ISA_STAGE_PS);
    run_case(&t);
    free(p); free(di);
}

static void test_dot4(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4];
    int k;

    /* R0.x = dot(C0, C1) ; R0.y = dot(C0, C2) ; z,w = 7, 8 */
    for (k = 0; k < 4; k++) {
        g[k] = A2(0x50, 0, k, S(A_C(0), k), S(A_C(1), k));
        g[k].write = (k == 0);
    }
    asm_group(p, g, 4);
    for (k = 0; k < 4; k++) {
        g[k] = A2(0x50, 0, k, S(A_C(0), k), S(A_C(2), k));
        g[k].write = (k == 1);
    }
    asm_group(p, g, 4);
    g[0] = A1(0x19, 0, 2, SLITF(7.0f, 0));
    g[1] = A1(0x19, 0, 3, SLITF(8.0f, 1));
    asm_group(p, g, 2);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    PSC(di, 0, 1, 2, 3, 4);
    PSC(di, 1, 5, 6, 7, 8);
    PSC(di, 2, 1, 0, -1, 0.5f);
    e[0] = 70; e[1] = -2 + 2; e[1] = 1 - 3 + 2; e[2] = 7; e[3] = 8;
    memset(&t, 0, sizeof(t));
    t.name = "DOT4 (4-slot) + literals";
    t.p = p; t.di = di; t.expect = e;
    init_key(&t.key, R600ISA_STAGE_PS);
    run_case(&t);
    free(p); free(di);
}

static void test_int(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4];
    uint32_t ei[4];

    /* C0 as ints (a=100, b=7, c=-5, d=3).
     * x = a + b (ADD_INT) ; y = a >> 2 (LSHR) ; z = MAX_INT(c, d) ; w = INT_TO_FLT(c * d) -> -15.0 */
    g[0] = A2(0x34, 0, 0, S(A_C(0), 0), S(A_C(0), 1));
    g[1] = A2(0x71, 0, 1, S(A_C(0), 0), SLIT(2, 0));
    g[2] = A2(0x36, 0, 2, S(A_C(0), 2), S(A_C(0), 3));
    g[3] = A2(0x73, 1, 3, S(A_C(0), 2), S(A_C(0), 3));   /* MULLO_INT in trans -> R1.w */
    asm_group(p, g, 4);
    g[0] = A1(0x6c, 0, 3, S(A_R(1), 3));                  /* INT_TO_FLT */
    asm_group(p, g, 1);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    PSCI(di, 0, 100, 7, (uint32_t)-5, 3);
    ei[0] = 107; ei[1] = 25; ei[2] = 3;
    memcpy(&e[0], &ei[0], 4); memcpy(&e[1], &ei[1], 4); memcpy(&e[2], &ei[2], 4);
    e[3] = -15.0f;
    memset(&t, 0, sizeof(t));
    t.name = "integer ALU (ADD/LSHR/MAX/MULLO/INT_TO_FLT)";
    t.p = p; t.di = di; t.expect = e;
    init_key(&t.key, R600ISA_STAGE_PS);
    run_case(&t);
    free(p); free(di);
}

/* if (C0.x > 0.5) R0 = C1 else R0 = C2 ; classic Mesa sequence */
static void test_ifelse(float cx, const float *want, const char *name)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    unsigned s, k, cf_jump, cf_else;
    float e[4];

    /* 0: ALU_PUSH_BEFORE { PRED_SETGT_PUSH-less: PRED_SETGT __ , C0.x, 0.5 UPDATE_EXEC UPDATE_PRED } */
    s = p->nclause;
    g[0] = A2(0x21, 0, 0, S(A_C(0), 0), S(A_05, 0));
    g[0].write = 0; g[0].upd_exec = 1; g[0].upd_pred = 1;
    asm_group(p, g, 1);
    asm_cf_alu(p, 9, s, (p->nclause - s) / 2, 0, 0, 0);
    cf_jump = p->ncf;
    asm_cf_flow(p, CFI_JUMP, 0, 1, 0, 0, 0);          /* addr patched */
    s = p->nclause;
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 0, k, S(A_C(1), k));
    asm_group(p, g, 4);
    asm_cf_alu(p, 8, s, (p->nclause - s) / 2, 0, 0, 0);
    cf_else = p->ncf;
    asm_cf_flow(p, CFI_ELSE, 0, 1, 0, 0, 0);
    p->cf[cf_jump][0] = cf_else;
    s = p->nclause;
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 0, k, S(A_C(2), k));
    asm_group(p, g, 4);
    asm_cf_alu(p, 0xa /* ALU_POP_AFTER */, s, (p->nclause - s) / 2, 0, 0, 0);
    p->cf[cf_else][0] = p->ncf;
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    PSC(di, 0, cx, 0, 0, 0);
    PSC(di, 1, 1, 2, 3, 4);
    PSC(di, 2, 10, 20, 30, 40);
    memcpy(e, want, sizeof(e));
    memset(&t, 0, sizeof(t));
    t.name = name;
    t.p = p; t.di = di; t.expect = e;
    init_key(&t.key, R600ISA_STAGE_PS);
    run_case(&t);
    free(p); free(di);
}

/* loop: R1.x = 0; loop { R1.x += 1; if R1.x >= C0.x break } ; R0.x = R1.x */
static void test_loop(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    unsigned s, cf_ls, cf_le;
    float e[4];

    s = p->nclause;
    g[0] = A1(0x19, 1, 0, S(A_0, 0));
    asm_group(p, g, 1);
    g[0] = A1(0x19, 2, 0, S(A_0, 0));                 /* R2.x = 0 */
    asm_group(p, g, 1);
    asm_cf_alu(p, 8, s, (p->nclause - s) / 2, 0, 0, 0);
    cf_ls = p->ncf;
    asm_cf_flow(p, CFI_LOOP_START_DX10, 0, 0, 0, 0, 0);
    s = p->nclause;
    g[0] = A2(0x00, 1, 0, S(A_R(1), 0), S(A_1, 0));    /* R1.x += 1.0 */
    asm_group(p, g, 1);
    g[0] = A2(0x00, 2, 0, S(A_R(2), 0), SLITF(10.0f, 0));  /* R2.x += 10 (side effect per iteration) */
    asm_group(p, g, 1);
    g[0] = A2(0x23, 0, 0, S(A_R(1), 0), S(A_C(0), 0));  /* PRED_SETNE ... not used */
    (void)g;
    g[0] = A2(0x22 /* PRED_SETGE */, 0, 0, S(A_R(1), 0), S(A_C(0), 0));
    g[0].write = 0; g[0].upd_exec = 1; g[0].upd_pred = 1;
    asm_group(p, g, 1);
    asm_cf_alu(p, 9 /* PUSH_BEFORE */, s, (p->nclause - s) / 2, 0, 0, 0);
    asm_cf_flow(p, CFI_LOOP_BREAK, 0, 0, 0, 0, 0);
    asm_cf_flow(p, CFI_POP, 0, 1, 0, 0, 0);
    cf_le = p->ncf;
    asm_cf_flow(p, CFI_LOOP_END, cf_ls + 1, 0, 0, 0, 0);
    p->cf[cf_ls][0] = cf_le + 1;
    p->cf[cf_ls + 2][0] = cf_le;      /* BREAK -> LOOP_END */
    s = p->nclause;
    g[0] = A1(0x19, 0, 0, S(A_R(1), 0));
    g[1] = A1(0x19, 0, 1, S(A_R(2), 0));
    g[2] = A1(0x19, 0, 2, S(A_0, 0));
    g[3] = A1(0x19, 0, 3, S(A_1, 0));
    asm_group(p, g, 4);
    asm_cf_alu(p, 8, s, (p->nclause - s) / 2, 0, 0, 0);
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    PSC(di, 0, 5.0f, 0, 0, 0);
    e[0] = 5; e[1] = 50; e[2] = 0; e[3] = 1;
    memset(&t, 0, sizeof(t));
    t.name = "DX10 loop with predicated break";
    t.p = p; t.di = di; t.expect = e;
    init_key(&t.key, R600ISA_STAGE_PS);
    run_case(&t);
    free(p); free(di);
}

static void test_kill(float cx, float want_r, const char *name)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4] = { 0, 0, 0, 0 };
    unsigned k;

    /* R0 = 1 ; KILLGT C0.x, 0.5 (ALU executes kill), export */
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 0, k, S(A_1, 0));
    asm_group(p, g, 4);
    g[0] = A2(0x2d, 0, 0, S(A_C(0), 0), S(A_05, 0));
    g[0].write = 0;
    asm_group(p, g, 1);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    PSC(di, 0, cx, 0, 0, 0);
    e[0] = e[1] = e[2] = e[3] = want_r;
    memset(&t, 0, sizeof(t));
    t.name = name;
    t.p = p; t.di = di; t.expect = e;
    init_key(&t.key, R600ISA_STAGE_PS);
    run_case(&t);
    free(p); free(di);
}

static void test_call_bool(unsigned boolmask, const float *want, const char *name)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    unsigned s, k, cf_call_a, cf_call_b, sub_a, sub_b;
    float e[4];

    cf_call_a = p->ncf;
    asm_cf_flow(p, CFI_CALL, 0, 0, 2 /* BOOL */, 0, 0);
    cf_call_b = p->ncf;
    asm_cf_flow(p, CFI_CALL, 0, 0, 3 /* NOT_BOOL */, 0, 0);
    exp_ps(p, 0, 0, 1);
    sub_a = p->ncf;
    s = p->nclause;
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 0, k, S(A_C(1), k));
    asm_group(p, g, 4);
    asm_cf_alu(p, 8, s, (p->nclause - s) / 2, 0, 0, 0);
    asm_cf_flow(p, CFI_RET, 0, 0, 0, 0, 0);
    sub_b = p->ncf;
    s = p->nclause;
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 0, k, S(A_C(2), k));
    asm_group(p, g, 4);
    asm_cf_alu(p, 8, s, (p->nclause - s) / 2, 0, 0, 0);
    asm_cf_flow(p, CFI_RET, 0, 0, 0, 0, 0);
    p->cf[cf_call_a][0] = sub_a;
    p->cf[cf_call_b][0] = sub_b;
    asm_finish(p, NULL, 0);
    PSC(di, 1, 1, 2, 3, 4);
    PSC(di, 2, 10, 20, 30, 40);
    di->stage[R600_STAGE_PS].bool_const = boolmask;
    memcpy(e, want, sizeof(e));
    memset(&t, 0, sizeof(t));
    t.name = name;
    t.p = p; t.di = di; t.expect = e;
    init_key(&t.key, R600ISA_STAGE_PS);
    run_case(&t);
    free(p); free(di);
}

static void test_kcache(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4];
    unsigned k;
    float *cb;
    uint64_t addr = vkrun_alloc(g_vk, 4096, (void **)&cb);

    /* constant buffer 3: line 2 (consts 32..47): KC0[0..1] = consts 32,33 ; KC1 = bank 3 line 0 */
    for (k = 0; k < 1024; k++) cb[k] = k * 1.0f;
    di->stage[R600_STAGE_PS].kcache[3].addr = addr;
    di->stage[R600_STAGE_PS].kcache[3].size = 4096;
    for (k = 0; k < 4; k++) g[k] = A2(0x00, 0, k, S(A_KC0(1), k), S(A_KC0(0), k));
    asm_group(p, g, 4);
    /* kcache bank 3, mode LOCK_1 (1), addr 2 (line of 16 consts) -> KC0[n] = const 32+n */
    asm_cf_alu(p, 8, 0, p->nclause / 2, 3, 1, 2);
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    for (k = 0; k < 4; k++) e[k] = (33 * 4 + k) + (32 * 4 + k);
    memset(&t, 0, sizeof(t));
    t.name = "kcache (bank 3 line 2) + guarded loads";
    t.p = p; t.di = di; t.expect = e;
    init_key(&t.key, R600ISA_STAGE_PS);
    run_case(&t);
    free(p); free(di);
}

static void tex_case(const char *name, unsigned dim_unnorm, float u, float v, const float *want)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    static float texels[4 * 4 * 4];
    static vkrun_tex vt;
    unsigned x, y, s;
    float e[4];

    for (y = 0; y < 4; y++) for (x = 0; x < 4; x++) {
        float *tx = &texels[(y * 4 + x) * 4];
        tx[0] = x; tx[1] = y; tx[2] = x + y * 4; tx[3] = 1;
    }
    vt.w = vt.h = 4; vt.rgba = texels;
    g[0] = A1(0x19, 1, 0, S(A_C(0), 0));
    g[1] = A1(0x19, 1, 1, S(A_C(0), 1));
    asm_group(p, g, 2);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    /* TEX clause: SAMPLE R0.xyzw, R1.xy01, t0, s0 */
    s = p->ncf;
    asm_cf(p, 0, 0);
    p->cf[s][1] = 0x01u << 23 | (1u << 31);          /* TEX, count 1 : addr patched below */
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    {
        /* append fetch instruction after the clauses (16-byte aligned qword address) */
        unsigned off = p->ndw;
        uint32_t w0, w1, w2;
        if (off & 3) off += 4 - (off & 3);
        w0 = 0x10 | (0 << 8) | (1 << 16);                      /* SAMPLE, rid 0, src R1 */
        w1 = 0 | (0 << 9) | (1 << 12) | (2 << 15) | (3 << 18) | ((dim_unnorm ? 0u : 1u) << 28) |
             ((dim_unnorm ? 0u : 1u) << 29);
        w2 = (0 << 15) | (0 << 20) | (1 << 23) | (4 << 26) | (5 << 29);
        p->dw[off] = w0; p->dw[off + 1] = w1; p->dw[off + 2] = w2; p->dw[off + 3] = 0;
        p->ndw = off + 4;
        p->dw[s * 2] = off / 2;
    }
    PSC(di, 0, u, v, 0, 0);
    memcpy(e, want, sizeof(e));
    memset(&t, 0, sizeof(t));
    t.name = name;
    t.p = p; t.di = di; t.expect = e; t.tex = &vt; t.ntex = 1;
    init_key(&t.key, R600ISA_STAGE_PS);
    t.key.tex[0].dim = R600ISA_DIM_2D;
    run_case(&t);
    free(p); free(di);
}


/* ---- VS with fetch shader (CALL_FS) and vertex formats ---- */
static uint32_t vtx_w0(unsigned buf, unsigned src_gpr, unsigned mfc)
{
    return 0 | (0 << 5) | (buf << 8) | (src_gpr << 16) | (0u << 24) | (mfc << 26);
}
static uint32_t vtx_w1(unsigned dst_gpr, const unsigned dsel[4], unsigned fmt, unsigned numfmt, unsigned comp_signed)
{
    return dst_gpr | (dsel[0] << 9) | (dsel[1] << 12) | (dsel[2] << 15) | (dsel[3] << 18) | (fmt << 22) |
           (numfmt << 28) | (comp_signed << 30);
}

static void test_vs_fetch(void)
{
    asm_prog vs, fs;
    uint32_t fsdw[64];
    r600isa_key key;
    r600isa_output vso, pso;
    r600isa_mem_reader rd;
    r600_drawinfo *di = new_di();
    asm_prog *pp = new_prog();
    a_alu g[5];
    unsigned k, s;
    uint8_t *vb;
    uint64_t vaddr = vkrun_alloc(g_vk, 4096, (void **)&vb);
    float out[4 * 4];
    vkrun_job job;
    static const unsigned xyzw[4] = { 0, 1, 2, 3 };
    float expect[16] = { 0 };
    static const char *names[4] = { "f32x4", "u8x4 norm", "s16x2 norm + const", "u8 int @25 + 10_10_10_2" };
    bool ok = true;
    unsigned nfs;

    memset(&vs, 0, sizeof(vs));
    memset(&vso, 0, sizeof(vso));
    memset(&pso, 0, sizeof(pso));
    /* vertex buffer: stride 32 */
    for (k = 0; k < 3; k++) {
        uint8_t *v = vb + k * 32;
        float f[4] = { 1.5f + k, -2.0f, 0.25f, 8.0f };
        int16_t s16[2] = { -32768, 16384 };
        uint32_t packed = 1023u | (512u << 10) | (0u << 20) | (3u << 30);
        memcpy(v, f, 16);
        v[16] = 0; v[17] = 128; v[18] = 255; v[19] = 64;
        memcpy(v + 20, s16, 4);
        v[25] = 200;
        memcpy(v + 28, &packed, 4);
    }
    di->stage[R600_STAGE_VS].vtx[0].addr = vaddr;
    di->stage[R600_STAGE_VS].vtx[0].size = 96;
    di->stage[R600_STAGE_VS].vtx[0].stride = 32;

    /* fetch shader: CF0 VTX (4 fetches) @ dword 8, CF1 RET */
    memset(fsdw, 0, sizeof(fsdw));
    fsdw[0] = 4;                      /* qword addr of clause (dword 8) */
    fsdw[1] = (0x02u << 23) | (3u << 10) | (1u << 31);       /* VTX, count-1 = 3 */
    fsdw[2] = 0;
    fsdw[3] = (CFI_RET << 23) | (1u << 31) | (1u << 21);
    {
        unsigned d1[4] = { 0, 1, 2, 3 };
        uint32_t *w = &fsdw[8];
        /* R1 = f32x4 @0 */
        w[0] = vtx_w0(160, 0, 15); w[1] = vtx_w1(1, d1, 35, 2, 1); w[2] = 0 | (1 << 19); w[3] = 0;
        /* R2 = 8_8_8_8 UNORM @16 */
        w += 4;
        w[0] = vtx_w0(160, 0, 15); w[1] = vtx_w1(2, d1, 26, 0, 0); w[2] = 16 | (1 << 19); w[3] = 0;
        /* R3 = 16_16 SNORM @20, z=0, w=1 (dst_sel 4/5) */
        w += 4;
        {
            unsigned d2[4] = { 0, 1, 4, 5 };
            w[0] = vtx_w0(160, 0, 15); w[1] = vtx_w1(3, d2, 15, 0, 1); w[2] = 20 | (1 << 19); w[3] = 0;
        }
        /* R4 = x: 8-bit INT @25 ; then second fetch packed 10_10_10_2 would overwrite -- use y,z,w masked */
        w += 4;
        {
            unsigned d3[4] = { 0, 7, 7, 7 };
            w[0] = vtx_w0(160, 0, 15); w[1] = vtx_w1(4, d3, 1, 1, 0); w[2] = 25 | (1 << 19); w[3] = 0;
        }
        nfs = 8 + 16;
    }
    /* but we want 10_10_10_2 as well: put it in R5 and move into R4.yzw? Use 5th fetch + MOVs instead: keep simple */

    /* main VS: CALL_FS ; ALU: AR = R0.x ; R6 = C[8+AR] ; exports: POS R6, PARAM0..3 = R1..R4 (burst) */
    asm_cf_flow(&vs, 0x13 /* CALL_FS */, 0, 0, 0, 0, 0);
    g[0] = ANW(A1(0x18, 0, 0, S(A_R(0), 0)));
    asm_group(&vs, g, 1);
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 6, k, SREL(A_C(8), k));
    asm_group(&vs, g, 4);
    asm_cf_alu(&vs, 8, 0, vs.nclause / 2, 0, 0, 0);
    asm_cf_export(&vs, EXP_POS, 60, 6, xyzw, 1, CFI_EXPORT, 0);
    asm_cf_export(&vs, EXP_PARAM, 0, 1, xyzw, 4, CFI_EXPORT_DONE, 1);
    asm_finish(&vs, NULL, 0);
    init_key(&key, R600ISA_STAGE_VS);
    {
        r600isa_mem_reader r2;
        r600isa_mem_reader_init(&r2, vs.dw, vs.ndw, fsdw, nfs);
        if (r600isa_translate(&key, &r2.base, &vso)) {
            printf("FAIL vs fetch: translate VS: %s\n", vso.log);
            g_fail++;
            return;
        }
    }
    /* PS: 4 flat inputs -> R0..R3 -> MRT 0..3 */
    asm_cf_export(pp, EXP_PIXEL, 0, 0, xyzw, 4, CFI_EXPORT_DONE, 1);
    asm_finish(pp, NULL, 0);
    init_key(&key, R600ISA_STAGE_PS);
    key.spi_ps_in_control_0 = 4;
    for (k = 0; k < 4; k++) key.spi_ps_input_cntl[k] = k | (1u << 10);
    r600isa_mem_reader_init(&rd, pp->dw, pp->ndw, NULL, 0);
    if (r600isa_translate(&key, &rd.base, &pso)) {
        printf("FAIL vs fetch: translate PS: %s\n", pso.log);
        g_fail++;
        return;
    }
    di_set_tri(di);
    memset(&job, 0, sizeof(job));
    job.vs = vso.words; job.nvs = vso.nwords; job.ps = pso.words; job.nps = pso.nwords;
    job.binds = pso.bindings; job.nbinds = pso.nbindings;
    job.width = job.height = 1; job.nrt = 4; job.di = di; job.nvertices = 3; job.out = out;
    if (vkrun_draw(g_vk, &job)) { printf("FAIL vs fetch: draw\n"); g_fail++; return; }
    /* expected for vertex 0 (flat) */
    expect[0] = 1.5f; expect[1] = -2.0f; expect[2] = 0.25f; expect[3] = 8.0f;
    expect[4] = 0.0f; expect[5] = 128 / 255.0f; expect[6] = 1.0f; expect[7] = 64 / 255.0f;
    expect[8] = -1.0f; expect[9] = 16384 / 32767.0f; expect[10] = 0.0f; expect[11] = 1.0f;
    { uint32_t u = 200; memcpy(&expect[12], &u, 4); }
    expect[13] = expect[14] = expect[15] = 0.0f;
    for (k = 0; k < 4; k++) {
        unsigned j;
        bool good = true;
        for (j = 0; j < 4; j++) {
            float e = expect[k * 4 + j], gv = out[k * 4 + j];
            if (!(fabsf(e - gv) <= 1e-5f * (1.0f + fabsf(e)))) good = false;
        }
        if (!good) {
            ok = false;
            printf("FAIL vertex fetch %s: expected %g %g %g %g got %g %g %g %g\n", names[k],
                   expect[k * 4], expect[k * 4 + 1], expect[k * 4 + 2], expect[k * 4 + 3],
                   out[k * 4], out[k * 4 + 1], out[k * 4 + 2], out[k * 4 + 3]);
        }
    }
    if (ok) {
        printf("ok   VS fetch shader inlining + vertex formats (f32x4, u8x4n, s16x2n, unaligned u8 int)\n");
        g_pass++;
    } else {
        g_fail++;
    }
    r600isa_output_free(&vso);
    r600isa_output_free(&pso);
    free(di); free(pp);
}

/* ---- generic texture tests ---- */
typedef struct texspec {
    const char *name;
    unsigned dim;               /* r600isa_tex_dim */
    vkrun_tex tex;
    unsigned op;
    unsigned src_sel[4];
    unsigned coord_type[4];
    int offset[3];
    float c0[4];
    bool cube_seq;
    float expect[4];
    int lod_bias;
} texspec;

static void run_texspec(const texspec *ts)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    unsigned s, k, src_gpr = 1;
    uint32_t w0, w1, w2, off;

    if (ts->cube_seq) {
        /* Mesa sequence: CUBE(R.zzxy, R.yxzz) ; RCP |ma| ; MULADD x/y*rcp + 1.5 */
        static const unsigned s0[4] = { 2, 2, 0, 1 }, s1[4] = { 1, 0, 2, 2 };
        for (k = 0; k < 4; k++) g[k] = A2(0x52, 2, k, S(A_C(0), s0[k]), S(A_C(0), s1[k]));
        asm_group(p, g, 4);
        g[0] = A1(0x66, 3, 2, SA(A_R(2), 2));
        asm_group(p, g, 1);
        g[0] = A3(0x10, 2, 0, S(A_R(2), 0), S(A_R(3), 2), SLITF(1.5f, 0));
        g[1] = A3(0x10, 2, 1, S(A_R(2), 1), S(A_R(3), 2), SLITF(1.5f, 0));
        asm_group(p, g, 2);
        src_gpr = 2;
    } else {
        for (k = 0; k < 4; k++) g[k] = A1(0x19, 1, k, S(A_C(0), k));
        asm_group(p, g, 4);
    }
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    s = p->ncf;
    asm_cf(p, 0, (0x01u << 23) | (1u << 31));
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    off = p->ndw;
    if (off & 3) off += 4 - (off & 3);
    w0 = ts->op | (0 << 8) | (src_gpr << 16);
    w1 = 0 | (0 << 9) | (1 << 12) | (2 << 15) | (3 << 18) | (((unsigned)ts->lod_bias & 0x7f) << 21) |
         (ts->coord_type[0] << 28) | (ts->coord_type[1] << 29) | (ts->coord_type[2] << 30) | ((unsigned)ts->coord_type[3] << 31);
    w2 = ((unsigned)ts->offset[0] & 31) | (((unsigned)ts->offset[1] & 31) << 5) | (((unsigned)ts->offset[2] & 31) << 10) |
         (ts->src_sel[0] << 20) | (ts->src_sel[1] << 23) | (ts->src_sel[2] << 26) | ((unsigned)ts->src_sel[3] << 29);
    p->dw[off] = w0; p->dw[off + 1] = w1; p->dw[off + 2] = w2; p->dw[off + 3] = 0;
    p->ndw = off + 4;
    p->dw[s * 2] = off / 2;
    PSC(di, 0, ts->c0[0], ts->c0[1], ts->c0[2], ts->c0[3]);
    memset(&t, 0, sizeof(t));
    t.name = ts->name;
    t.p = p; t.di = di; t.expect = ts->expect; t.tex = (vkrun_tex *)&ts->tex; t.ntex = 1; t.tol = 1e-5f;
    init_key(&t.key, R600ISA_STAGE_PS);
    t.key.tex[0].dim = ts->dim;
    run_case(&t);
    free(p); free(di);
}

static void test_textures(void)
{
    static float cube[6 * 4 * 4 * 4];
    static float arr[3 * 2 * 2 * 4];
    static float vol[2 * 2 * 2 * 4];
    static float mips[(16 + 4 + 1) * 4];
    static float row[4 * 4];
    unsigned f, x, y, z, l;
    texspec ts;

    for (f = 0; f < 6; f++) for (y = 0; y < 4; y++) for (x = 0; x < 4; x++) {
        float *t = &cube[(((f * 4) + y) * 4 + x) * 4];
        t[0] = f; t[1] = x; t[2] = y; t[3] = 1;
    }
    for (f = 0; f < 3; f++) for (y = 0; y < 2; y++) for (x = 0; x < 2; x++) {
        float *t = &arr[(((f * 2) + y) * 2 + x) * 4];
        t[0] = f; t[1] = x; t[2] = y; t[3] = 1;
    }
    for (z = 0; z < 2; z++) for (y = 0; y < 2; y++) for (x = 0; x < 2; x++) {
        float *t = &vol[(((z * 2) + y) * 2 + x) * 4];
        t[0] = x; t[1] = y; t[2] = z; t[3] = 1;
    }
    {
        unsigned off = 0, sz[3] = { 4, 2, 1 };
        for (l = 0; l < 3; l++) {
            for (y = 0; y < sz[l]; y++) for (x = 0; x < sz[l]; x++) {
                float *t = &mips[off++ * 4];
                t[0] = l; t[1] = x; t[2] = y; t[3] = 1;
            }
        }
    }
    for (x = 0; x < 4; x++) { row[x * 4] = x * 10; row[x * 4 + 1] = 1; row[x * 4 + 2] = 2; row[x * 4 + 3] = 3; }

#define TS_BEGIN() memset(&ts, 0, sizeof(ts)); ts.src_sel[0] = 0; ts.src_sel[1] = 1; ts.src_sel[2] = 2; ts.src_sel[3] = 3; \
    ts.coord_type[0] = ts.coord_type[1] = ts.coord_type[2] = ts.coord_type[3] = 1
    /* cube: +X, -Y, +Z via the CUBE op sequence; tex src swizzle (y, x, w, z) as Mesa */
    {
        static const float dirs[3][4] = { { 1, 0.1f, 0.2f, 0 }, { 0.3f, -1, 0.2f, 0 }, { 0.5f, -0.5f, 1, 0 } };
        static const float exp[3][4] = { { 0, 1, 1, 1 }, { 3, 2, 1, 1 }, { 4, 3, 3, 1 } };
        static const char *nm[3] = { "cube +X via CUBE op", "cube -Y via CUBE op", "cube +Z via CUBE op" };
        unsigned i;
        for (i = 0; i < 3; i++) {
            TS_BEGIN();
            ts.name = nm[i]; ts.dim = R600ISA_DIM_CUBE; ts.tex = (vkrun_tex){ 4, 4, VKT_CUBE, 0, 1, cube };
            ts.op = 0x10; ts.cube_seq = true;
            ts.src_sel[0] = 1; ts.src_sel[1] = 0; ts.src_sel[2] = 3; ts.src_sel[3] = 2;
            memcpy(ts.c0, dirs[i], 16); memcpy(ts.expect, exp[i], 16);
            run_texspec(&ts);
        }
    }
    TS_BEGIN();
    ts.name = "2D array layer select"; ts.dim = R600ISA_DIM_2D_ARRAY; ts.tex = (vkrun_tex){ 2, 2, VKT_2D_ARRAY, 3, 1, arr };
    ts.op = 0x10; ts.c0[0] = 0.75f; ts.c0[1] = 0.25f; ts.c0[2] = 2.0f; ts.expect[0] = 2; ts.expect[1] = 1; ts.expect[2] = 0; ts.expect[3] = 1;
    run_texspec(&ts);
    TS_BEGIN();
    ts.name = "3D texture"; ts.dim = R600ISA_DIM_3D; ts.tex = (vkrun_tex){ 2, 2, VKT_3D, 2, 1, vol };
    ts.op = 0x10; ts.c0[0] = 0.75f; ts.c0[1] = 0.25f; ts.c0[2] = 0.9f; ts.expect[0] = 1; ts.expect[1] = 0; ts.expect[2] = 1; ts.expect[3] = 1;
    run_texspec(&ts);
    TS_BEGIN();
    ts.name = "1D texture"; ts.dim = R600ISA_DIM_1D; ts.tex = (vkrun_tex){ 4, 1, VKT_1D, 0, 1, row };
    ts.op = 0x10; ts.c0[0] = 0.6f; ts.expect[0] = 20; ts.expect[1] = 1; ts.expect[2] = 2; ts.expect[3] = 3;
    run_texspec(&ts);
    TS_BEGIN();
    ts.name = "SAMPLE_L lod=1"; ts.dim = R600ISA_DIM_2D; ts.tex = (vkrun_tex){ 4, 4, VKT_2D, 0, 3, mips };
    ts.op = 0x11; ts.c0[0] = 0.9f; ts.c0[1] = 0.1f; ts.c0[3] = 1.0f; ts.expect[0] = 1; ts.expect[1] = 1; ts.expect[2] = 0; ts.expect[3] = 1;
    run_texspec(&ts);
    TS_BEGIN();
    ts.name = "SAMPLE_LZ"; ts.dim = R600ISA_DIM_2D; ts.tex = (vkrun_tex){ 4, 4, VKT_2D, 0, 3, mips };
    ts.op = 0x13; ts.c0[0] = 0.9f; ts.c0[1] = 0.9f; ts.c0[3] = 5.0f; ts.expect[0] = 0; ts.expect[1] = 3; ts.expect[2] = 3; ts.expect[3] = 1;
    run_texspec(&ts);
    TS_BEGIN();
    ts.name = "SAMPLE with texel offset (+1,+0)"; ts.dim = R600ISA_DIM_2D; ts.tex = (vkrun_tex){ 4, 4, VKT_2D, 0, 3, mips };
    ts.op = 0x10; ts.offset[0] = 2; ts.c0[0] = 0.1f; ts.c0[1] = 0.6f; ts.expect[0] = 0; ts.expect[1] = 1; ts.expect[2] = 2; ts.expect[3] = 1;
    run_texspec(&ts);
    TS_BEGIN();
    ts.name = "LD (texel fetch, lod 1)"; ts.dim = R600ISA_DIM_2D; ts.tex = (vkrun_tex){ 4, 4, VKT_2D, 0, 3, mips };
    ts.op = 0x03;
    { uint32_t ci[4] = { 1, 0, 0, 1 }; memcpy(ts.c0, ci, 16); }
    ts.expect[0] = 1; ts.expect[1] = 1; ts.expect[2] = 0; ts.expect[3] = 1;
    run_texspec(&ts);
    TS_BEGIN();
    ts.name = "GET_TEXTURE_RESINFO"; ts.dim = R600ISA_DIM_2D; ts.tex = (vkrun_tex){ 4, 4, VKT_2D, 0, 3, mips };
    ts.op = 0x04;
    { uint32_t ei[4] = { 4, 4, 1, 3 }; memcpy(ts.expect, ei, 16); }
    run_texspec(&ts);
}

/* ---- PS inputs: interpolation, flat, defaults, fragcoord, face ---- */
static void test_ps_inputs(void)
{
    asm_prog vs, *pp = new_prog();
    r600isa_key key;
    r600isa_output vso, pso;
    r600isa_mem_reader rd;
    r600_drawinfo *di = new_di();
    a_alu g[5];
    unsigned k;
    float out[4 * 4 * 4];
    vkrun_job job;
    static const unsigned xyzw[4] = { 0, 1, 2, 3 };
    float expect[16], p0[4] = { 1, 2, 3, 4 }, p1[4] = { 5, 6, 7, 8 }, p2[4] = { 9, 10, 11, 12 };
    bool ok = true;

    memset(&vs, 0, sizeof(vs));
    memset(&vso, 0, sizeof(vso));
    memset(&pso, 0, sizeof(pso));
    g[0] = ANW(A1(0x18, 0, 0, S(A_R(0), 0)));
    asm_group(&vs, g, 1);
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 1, k, SREL(A_C(8), k));
    asm_group(&vs, g, 4);
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 2, k, SREL(A_C(16), k));
    asm_group(&vs, g, 4);
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 3, k, SREL(A_C(24), k));
    asm_group(&vs, g, 4);
    asm_cf_alu(&vs, 8, 0, vs.nclause / 2, 0, 0, 0);
    asm_cf_export(&vs, EXP_POS, 60, 1, xyzw, 1, CFI_EXPORT, 0);
    asm_cf_export(&vs, EXP_PARAM, 0, 2, xyzw, 2, CFI_EXPORT_DONE, 1);
    asm_finish(&vs, NULL, 0);
    init_key(&key, R600ISA_STAGE_VS);
    r600isa_mem_reader_init(&rd, vs.dw, vs.ndw, NULL, 0);
    if (r600isa_translate(&key, &rd.base, &vso)) { printf("FAIL ps inputs: VS: %s\n", vso.log); g_fail++; return; }

    /* PS: GPR0 = in0 (sem 9 -> param1), GPR1 = in1 (sem 5 -> param0, flat), GPR2 = in2 (sem 77: default 3),
     * GPR3 = fragcoord, GPR4.x = face -> R5.x = |face| ; export R0,R1,R2,R3 as MRT0..3 */
    g[0] = A1(0x19, 5, 0, SA(A_R(4), 0));
    asm_group(pp, g, 1);
    asm_cf_alu(pp, 8, 0, pp->nclause / 2, 0, 0, 0);
    asm_cf_export(pp, EXP_PIXEL, 0, 0, xyzw, 4, CFI_EXPORT_DONE, 0);
    asm_cf_export(pp, EXP_PIXEL, 3, 5, xyzw, 1, CFI_EXPORT_DONE, 1);   /* MRT3 = (|face|, ...) overrides gpr3 export */
    asm_finish(pp, NULL, 0);
    init_key(&key, R600ISA_STAGE_PS);
    key.use_spi_vs_out_id = true;
    key.spi_vs_out_id[0] = 5 | (9u << 8);
    key.spi_ps_in_control_0 = 3 | (1u << 8) | (3u << 10);                 /* NUM_INTERP 3, POSITION_ENA addr 3 */
    key.spi_ps_in_control_1 = (1u << 8) | (0u << 9) | (4u << 12);          /* FRONT_FACE_ENA chan 0 addr 4 */
    key.spi_ps_input_cntl[0] = 9;
    key.spi_ps_input_cntl[1] = 5 | (1u << 10);
    key.spi_ps_input_cntl[2] = 77 | (3u << 8);
    r600isa_mem_reader_init(&rd, pp->dw, pp->ndw, NULL, 0);
    if (r600isa_translate(&key, &rd.base, &pso)) { printf("FAIL ps inputs: PS: %s\n", pso.log); g_fail++; return; }
    di_set_tri(di);
    {
        static const float pos[3][4] = { { -1, -1, 0, 1 }, { 3, -1, 0, 1 }, { -1, 3, 0, 1 } };
        memcpy(di->stage[R600_STAGE_VS].cfile[16], p0, 16);
        memcpy(di->stage[R600_STAGE_VS].cfile[17], p1, 16);
        memcpy(di->stage[R600_STAGE_VS].cfile[18], p2, 16);
        memcpy(di->stage[R600_STAGE_VS].cfile[24], p2, 16);
        memcpy(di->stage[R600_STAGE_VS].cfile[25], p0, 16);
        memcpy(di->stage[R600_STAGE_VS].cfile[26], p1, 16);
        (void)pos;
    }
    memset(&job, 0, sizeof(job));
    job.vs = vso.words; job.nvs = vso.nwords; job.ps = pso.words; job.nps = pso.nwords;
    job.binds = pso.bindings; job.nbinds = pso.nbindings;
    job.width = job.height = 1; job.nrt = 4; job.di = di; job.nvertices = 3; job.out = out;
    if (vkrun_draw(g_vk, &job)) { printf("FAIL ps inputs: draw\n"); g_fail++; return; }
    /* param1 (sem 9) = {p2,p0,p1} per vertex weights .5 .25 .25 */
    for (k = 0; k < 4; k++) expect[k] = 0.5f * p2[k] + 0.25f * p0[k] + 0.25f * p1[k];
    for (k = 0; k < 4; k++) expect[4 + k] = p0[k];                         /* flat: provoking vertex 0 */
    for (k = 0; k < 4; k++) expect[8 + k] = 1.0f;                         /* default val 3 */
    expect[12] = 1.0f; expect[13] = expect[14] = expect[15] = 0.0f;       /* |face| in .x, rest of R5 = 0 */
    for (k = 0; k < 16; k++) {
        if (!(fabsf(expect[k] - out[k]) <= 1e-5f * (1 + fabsf(expect[k])))) ok = false;
    }
    if (ok) { printf("ok   PS inputs: perspective varying, flat, SPI_VS_OUT_ID mapping, default value, face\n"); g_pass++; }
    else {
        g_fail++;
        printf("FAIL PS inputs:\n  expected");
        for (k = 0; k < 16; k++) printf(" %g", expect[k]);
        printf("\n  got     ");
        for (k = 0; k < 16; k++) printf(" %g", out[k]);
        printf("\n");
    }
    /* fragcoord check in a second draw: export position GPR3 as MRT0 */
    r600isa_output_free(&pso);
    r600isa_output_free(&vso);
    free(di); free(pp);
}

static void test_misc(void)
{
    asm_prog *p;
    r600_drawinfo *di;
    a_alu g[5];
    tcase t;
    float e[4];
    unsigned k;

    /* alpha test: export (0,0,0,0.3) ; GREATER than ref */
    {
        float refs[2] = { 0.5f, 0.2f };
        unsigned i;
        for (i = 0; i < 2; i++) {
            p = new_prog(); di = new_di();
            g[0] = A1(0x19, 0, 3, SLITF(0.3f, 0));
            asm_group(p, g, 1);
            asm_cf_alu_end(p, 8, 0, p->nclause / 2);
            exp_ps(p, 0, 0, 1);
            asm_finish(p, NULL, 0);
            di->alpha_ref = refs[i];
            memset(&t, 0, sizeof(t));
            init_key(&t.key, R600ISA_STAGE_PS);
            t.key.sx_alpha_test_control = 4 | (1u << 3);     /* GREATER, enabled */
            e[0] = e[1] = e[2] = 0; e[3] = i ? 0.3f : 0.0f;
            t.name = i ? "alpha test GREATER passes" : "alpha test GREATER kills";
            t.p = p; t.di = di; t.expect = e;
            run_case(&t);
            free(p); free(di);
        }
    }
    /* fragcoord */
    {
        static const unsigned xyzw[4] = { 0, 1, 2, 3 };
        p = new_prog(); di = new_di();
        asm_cf_export(p, EXP_PIXEL, 0, 0, xyzw, 1, CFI_EXPORT_DONE, 1);
        asm_finish(p, NULL, 0);
        memset(&t, 0, sizeof(t));
        init_key(&t.key, R600ISA_STAGE_PS);
        t.key.spi_ps_in_control_0 = (1u << 8) | (0u << 10);   /* POSITION_ENA, addr 0 */
        e[0] = 0.5f; e[1] = 0.5f; e[2] = 0.0f; e[3] = 1.0f;
        t.name = "fragcoord preload (x,y,z,1/w)";
        t.p = p; t.di = di; t.expect = e;
        run_case(&t);
        free(p); free(di);
    }
    /* modifiers: omod *2, clamp, neg/abs; x = MUL(-|C0.x|, C0.y) omod*2 ; y = ADD clamp(C0.x + 3) ; z = MUL_IEEE(0, inf) = NaN-free? ; w legacy MUL(0, inf) = 0 */
    {
        p = new_prog(); di = new_di();
        g[0] = A2(0x01, 0, 0, SN(A_C(0), 0), S(A_C(0), 1));
        g[0].src[0].abs = 1; g[0].src[0].neg = 1; g[0].omod = 1;
        g[1] = A2(0x00, 0, 1, S(A_C(0), 0), SLITF(3.0f, 0));
        g[1].clamp = 1;
        g[2] = A2(0x02, 0, 2, S(A_0, 0), S(A_C(0), 2));
        g[3] = A2(0x01, 0, 3, S(A_0, 0), S(A_C(0), 2));
        asm_group(p, g, 4);
        asm_cf_alu_end(p, 8, 0, p->nclause / 2);
        exp_ps(p, 0, 0, 1);
        asm_finish(p, NULL, 0);
        PSC(di, 0, -2.0f, 4.0f, INFINITY, 0);
        e[0] = -16.0f; e[1] = 1.0f; e[2] = NAN; e[3] = 0.0f;
        memset(&t, 0, sizeof(t));
        init_key(&t.key, R600ISA_STAGE_PS);
        t.name = "neg/abs/omod/clamp, MUL_IEEE vs legacy MUL (0*inf)";
        t.p = p; t.di = di; t.expect = e;
        run_case(&t);
        free(p); free(di);
    }
    /* predicate select: pred = (C0.x == 1) ; R0.x = 1 ; R0.y = 2 if pred ; R0.z = 3 if !pred */
    {
        unsigned vals[2] = { 0, 1 };
        unsigned i;
        for (i = 0; i < 2; i++) {
            p = new_prog(); di = new_di();
            g[0] = A2(0x20, 0, 0, S(A_C(0), 0), S(A_1, 0));
            g[0].write = 0; g[0].upd_pred = 1;
            asm_group(p, g, 1);
            g[0] = A1(0x19, 0, 0, S(A_1, 0));
            g[1] = A1(0x19, 0, 1, SLITF(2.0f, 0)); g[1].pred_sel = 3;
            g[2] = A1(0x19, 0, 2, SLITF(3.0f, 1)); g[2].pred_sel = 2;
            g[3] = A1(0x19, 0, 3, S(A_0, 0));
            asm_group(p, g, 4);
            asm_cf_alu_end(p, 8, 0, p->nclause / 2);
            exp_ps(p, 0, 0, 1);
            asm_finish(p, NULL, 0);
            PSC(di, 0, vals[i] ? 1.0f : 0.0f, 0, 0, 0);
            e[0] = 1; e[1] = vals[i] ? 2 : 0; e[2] = vals[i] ? 0 : 3; e[3] = 0;
            memset(&t, 0, sizeof(t));
            init_key(&t.key, R600ISA_STAGE_PS);
            t.name = vals[i] ? "pred_sel (pred true)" : "pred_sel (pred false)";
            t.p = p; t.di = di; t.expect = e;
            run_case(&t);
            free(p); free(di);
        }
    }
    (void)k;
}

static void test_nested_loop(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4];
    unsigned s, k, ls, le;

    s = p->nclause;
    g[0] = A1(0x19, 1, 0, S(A_0, 0));
    g[1] = A1(0x19, 2, 0, S(A_0, 0));
    asm_group(p, g, 2);
    for (k = 0; k < 4; k++) {
        g[0] = A1(0x19, 10 + k, 0, SLITF(1.0f + k, 0));
        asm_group(p, g, 1);
    }
    asm_cf_alu(p, 8, s, (p->nclause - s) / 2, 0, 0, 0);
    ls = p->ncf;
    asm_cf_flow(p, CFI_LOOP_START, 0, 0, 0, 0, 0);
    /* body: acc += R[10+AL].x ; n += 1 */
    s = p->nclause;
    g[0] = A2(0x00, 1, 0, S(A_R(1), 0), SREL(A_R(10), 0));
    g[0].index_mode = 4;
    asm_group(p, g, 1);
    g[0] = A2(0x00, 2, 0, S(A_R(2), 0), S(A_1, 0));
    asm_group(p, g, 1);
    asm_cf_alu(p, 8, s, (p->nclause - s) / 2, 0, 0, 0);
    /* if (acc > 4) */
    s = p->nclause;
    g[0] = A2(0x21, 0, 0, S(A_R(1), 0), SLITF(4.0f, 0)); g[0].write = 0; g[0].upd_exec = 1; g[0].upd_pred = 1;
    asm_group(p, g, 1);
    asm_cf_alu(p, 9, s, (p->nclause - s) / 2, 0, 0, 0);
    asm_cf_flow(p, CFI_JUMP, 11, 1, 0, 0, 0);
    /*   if (R[10+AL] > 3) */
    s = p->nclause;
    g[0] = A2(0x21, 0, 0, SREL(A_R(10), 0), SLITF(3.0f, 0)); g[0].write = 0; g[0].upd_exec = 1; g[0].upd_pred = 1;
    g[0].index_mode = 4;
    asm_group(p, g, 1);
    asm_cf_alu(p, 9, s, (p->nclause - s) / 2, 0, 0, 0);
    k = p->ncf;
    asm_cf_flow(p, CFI_JUMP, 0, 1, 0, 0, 0);
    s = p->nclause;
    g[0] = A2(0x00, 1, 0, S(A_R(1), 0), SLITF(100.0f, 0));
    asm_group(p, g, 1);
    asm_cf_alu(p, 8, s, (p->nclause - s) / 2, 0, 0, 0);
    p->cf[k][0] = p->ncf;
    asm_cf_flow(p, CFI_ELSE, 0, 1, 0, 0, 0);
    p->cf[p->ncf - 1][0] = p->ncf + 1;
    s = p->nclause;
    g[0] = A2(0x00, 1, 0, S(A_R(1), 0), SLITF(10.0f, 0));
    asm_group(p, g, 1);
    asm_cf_alu(p, 0xa, s, (p->nclause - s) / 2, 0, 0, 0);
    asm_cf_flow(p, CFI_POP, p->ncf + 1, 1, 0, 0, 0);
    le = p->ncf;
    asm_cf_flow(p, CFI_LOOP_END, ls + 1, 0, 0, 0, 0);
    p->cf[ls][0] = le + 1;
    s = p->nclause;
    g[0] = A1(0x19, 0, 0, S(A_R(1), 0));
    g[1] = A1(0x19, 0, 1, S(A_R(2), 0));
    g[2] = A1(0x19, 0, 2, S(A_0, 0));
    g[3] = A1(0x19, 0, 3, S(A_1, 0));
    asm_group(p, g, 4);
    asm_cf_alu(p, 8, s, (p->nclause - s) / 2, 0, 0, 0);
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    di->stage[R600_STAGE_PS].loop_const[0][0] = 4;
    di->stage[R600_STAGE_PS].loop_const[0][1] = 0;
    di->stage[R600_STAGE_PS].loop_const[0][2] = 1;
    e[0] = 120; e[1] = 4; e[2] = 0; e[3] = 1;
    memset(&t, 0, sizeof(t));
    init_key(&t.key, R600ISA_STAGE_PS);
    t.name = "counted loop + AL index + nested if/else with stack";
    t.p = p; t.di = di; t.expect = e;
    run_case(&t);
    free(p); free(di);
}

static void test_gradients(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4] = { 1, 1, 0, 1 };
    unsigned k, s, off;
    static float mips[(16 + 4 + 1) * 4];
    static vkrun_tex vt;
    unsigned l, x, y, o2 = 0, sz[3] = { 4, 2, 1 };

    for (l = 0; l < 3; l++) for (y = 0; y < sz[l]; y++) for (x = 0; x < sz[l]; x++) {
        float *tx = &mips[o2++ * 4];
        tx[0] = l; tx[1] = x; tx[2] = y; tx[3] = 1;
    }
    vt = (vkrun_tex){ 4, 4, VKT_2D, 0, 3, mips };
    /* R1 = ddx (0.5,0,0,0) ; R2 = ddy (0,0.5,0,0) ; R3 = coord (0.9, 0.1) */
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 1, k, k == 0 ? SLITF(0.5f, 0) : S(A_0, 0));
    asm_group(p, g, 4);
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 2, k, k == 1 ? SLITF(0.5f, 0) : S(A_0, 0));
    asm_group(p, g, 4);
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 3, k, S(A_C(0), k));
    asm_group(p, g, 4);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    s = p->ncf;
    asm_cf(p, 0, (0x01u << 23) | (1u << 31) | (2u << 10));    /* TEX, 3 fetches */
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    off = p->ndw;
    if (off & 3) off += 4 - (off & 3);
    {
        uint32_t *w = &p->dw[off];
        unsigned ss[4] = { 0, 1, 2, 3 };
        /* SET_GRADIENTS_H R1 */
        w[0] = 0x0b | (0 << 8) | (1 << 16); w[1] = (7 << 9) | (7 << 12) | (7 << 15) | (7 << 18);
        w[2] = (ss[0] << 20) | (ss[1] << 23) | (ss[2] << 26) | (ss[3] << 29); w[3] = 0;
        w += 4;
        w[0] = 0x0c | (0 << 8) | (2 << 16); w[1] = (7 << 9) | (7 << 12) | (7 << 15) | (7 << 18);
        w[2] = (ss[0] << 20) | (ss[1] << 23) | (ss[2] << 26) | (ss[3] << 29); w[3] = 0;
        w += 4;
        /* SAMPLE_G R0 <- R3 */
        w[0] = 0x14 | (0 << 8) | (3 << 16);
        w[1] = 0 | (0 << 9) | (1 << 12) | (2 << 15) | (3 << 18) | (0xfu << 28);
        w[2] = (ss[0] << 20) | (ss[1] << 23) | (ss[2] << 26) | (ss[3] << 29); w[3] = 0;
        p->ndw = off + 12;
        p->dw[s * 2] = off / 2;
    }
    PSC(di, 0, 0.9f, 0.1f, 0, 0);
    memset(&t, 0, sizeof(t));
    init_key(&t.key, R600ISA_STAGE_PS);
    t.key.tex[0].dim = R600ISA_DIM_2D;
    t.name = "SET_GRADIENTS_H/V + SAMPLE_G selects mip level 1";
    t.p = p; t.di = di; t.expect = e; t.tex = &vt; t.ntex = 1;
    run_case(&t);
    free(p); free(di);
}

static void test_vte(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    unsigned k;

    for (k = 0; k < 4; k++) g[k] = A1(0x19, 0, k, S(A_C(0), k));
    asm_group(p, g, 4);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    PSC(di, 0, 0.25f, 0.5f, 0.75f, 1.0f);
    memset(&t, 0, sizeof(t));
    init_key(&t.key, R600ISA_STAGE_PS);
    t.name = "VS window-space position (PA_CL_VTE_CNTL XY/Z/W0 formats)";
    t.p = p; t.di = di; t.expect = e; t.vte = 1;
    run_case(&t);
    t.name = "VS clip-space position with normal w=2 and PA_CL_VTE_CNTL=0x43f (Mesa GL)";
    t.vte = 2;
    run_case(&t);
    free(p); free(di);
#if R600_DRAWINFO_VERSION >= 5
    {
        /* guard-band compensation: right edge at x=1 shrinks to x=0.25, so only the left pixel column is covered */
        asm_prog *p2 = new_prog();
        r600_drawinfo *di2 = new_di();
        a_alu g2[5];
        float e2[16];
        unsigned q;

        for (k = 0; k < 4; k++) g2[k] = A1(0x19, 0, k, S(A_C(0), k));
        asm_group(p2, g2, 4);
        asm_cf_alu_end(p2, 8, 0, p2->nclause / 2);
        exp_ps(p2, 0, 0, 1);
        asm_finish(p2, NULL, 0);
        PSC(di2, 0, 1, 1, 1, 1);
        for (q = 0; q < 16; q++) e2[q] = ((q / 4) & 1) ? 0.0f : 1.0f;     /* pixels (x,y): x=0 covered, x=1 not */
        memset(&t, 0, sizeof(t));
        init_key(&t.key, R600ISA_STAGE_PS);
        t.name = "VS guard-band compensation (clip_inv scales x,y)";
        t.p = p2; t.di = di2; t.expect = e2; t.vte = 3; t.w = t.h = 2;
        run_case(&t);
        free(p2); free(di2);
    }
#endif
}

static void test_shadow(void)
{
    static float depth[4] = { 0.2f, 0.4f, 0.6f, 0.8f };
    static vkrun_tex vt;
    unsigned i;
    /* 2x2 depth texture; SAMPLE_C at texel (1,0) (depth 0.4) with ref in .w: ref<=0.4 -> 1.0 else 0.0 */
    for (i = 0; i < 2; i++) {
        asm_prog *p = new_prog();
        r600_drawinfo *di = new_di();
        a_alu g[5];
        tcase t;
        float e[4];
        unsigned k, s, off;
        uint32_t w0, w1, w2;

        vt = (vkrun_tex){ 2, 2, VKT_2D, 0, 1, depth, true };
        for (k = 0; k < 4; k++) g[k] = A1(0x19, 1, k, S(A_C(0), k));
        asm_group(p, g, 4);
        asm_cf_alu_end(p, 8, 0, p->nclause / 2);
        s = p->ncf;
        asm_cf(p, 0, (0x01u << 23) | (1u << 31));
        exp_ps(p, 0, 0, 1);
        asm_finish(p, NULL, 0);
        off = p->ndw;
        if (off & 3) off += 4 - (off & 3);
        w0 = 0x18 | (1 << 16);                                       /* SAMPLE_C R0 <- R1 */
        w1 = (0 << 9) | (1 << 12) | (2 << 15) | (3 << 18) | (1u << 28) | (1u << 29) | (1u << 30) | (1u << 31);
        w2 = (0 << 20) | (1 << 23) | (2 << 26) | (3u << 29);
        p->dw[off] = w0; p->dw[off + 1] = w1; p->dw[off + 2] = w2; p->dw[off + 3] = 0;
        p->ndw = off + 4;
        p->dw[s * 2] = off / 2;
        PSC(di, 0, 0.75f, 0.25f, 0, i ? 0.5f : 0.3f);
        e[0] = e[1] = e[2] = i ? 0.0f : 1.0f; e[3] = 1.0f;
        memset(&t, 0, sizeof(t));
        init_key(&t.key, R600ISA_STAGE_PS);
        t.key.tex[0].dim = R600ISA_DIM_2D;
        t.key.tex[0].depth = true;
        t.name = i ? "SAMPLE_C depth compare (fail)" : "SAMPLE_C depth compare (pass)";
        t.p = p; t.di = di; t.expect = e; t.tex = &vt; t.ntex = 1; t.cmp = true;
        run_case(&t);
        free(p); free(di);
    }
}

typedef struct vspec { unsigned off, fmt, numfmt, sgn, endian; unsigned dsel[4]; bool const_fields; unsigned sem; } vspec;

static void vtx_run(const char *name, const vspec sp[4], const uint8_t *vdata, const float *expect, unsigned vfmt_key)
{
    asm_prog vs, *pp = new_prog();
    uint32_t fsdw[64];
    r600isa_key key;
    r600isa_output vso, pso;
    r600isa_mem_reader rd;
    r600_drawinfo *di = new_di();
    a_alu g[5];
    unsigned k;
    uint8_t *vb;
    uint64_t vaddr = vkrun_alloc(g_vk, 4096, (void **)&vb);
    float out[16];
    vkrun_job job;
    static const unsigned xyzw[4] = { 0, 1, 2, 3 };
    bool ok = true;

    memset(&vs, 0, sizeof(vs));
    memset(&vso, 0, sizeof(vso));
    memset(&pso, 0, sizeof(pso));
    for (k = 0; k < 3; k++) memcpy(vb + k * 32, vdata, 32);
    di->stage[R600_STAGE_VS].vtx[0].addr = vaddr;
    di->stage[R600_STAGE_VS].vtx[0].size = 96;
    di->stage[R600_STAGE_VS].vtx[0].stride = 32;
    di->stage[R600_STAGE_VS].vtx[1] = di->stage[R600_STAGE_VS].vtx[0];
    memset(fsdw, 0, sizeof(fsdw));
    fsdw[0] = 4;
    fsdw[1] = (0x02u << 23) | (3u << 10) | (1u << 31);
    fsdw[3] = (CFI_RET << 23) | (1u << 31) | (1u << 21);
    for (k = 0; k < 4; k++) {
        uint32_t *w = &fsdw[8 + k * 4];
        w[0] = vtx_w0(160, 0, 15);
        w[1] = vtx_w1(1 + k, sp[k].dsel, sp[k].fmt, sp[k].numfmt, sp[k].sgn);
        w[2] = sp[k].off | (sp[k].endian << 16) | (1 << 19);
        if (sp[k].sem) {
            w[0] = (w[0] & ~0x1fu) | 1;                   /* SEMANTIC fetch */
            w[1] = (w[1] & ~0xffu) | sp[k].sem;          /* semantic id replaces the dst GPR field */
            w[1] = (w[1] & ~((63u << 22) | (3u << 28) | (1u << 30))) | (1u << 21);
        }
        if (sp[k].const_fields) {
            w[1] |= 1u << 21;      /* USE_CONST_FIELDS: format comes from the key */
            w[1] &= ~((63u << 22) | (3u << 28) | (1u << 30));
        }
    }
    asm_cf_flow(&vs, 0x13, 0, 0, 0, 0, 0);
    g[0] = ANW(A1(0x18, 0, 0, S(A_R(0), 0)));
    asm_group(&vs, g, 1);
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 6, k, SREL(A_C(8), k));
    asm_group(&vs, g, 4);
    asm_cf_alu(&vs, 8, 0, vs.nclause / 2, 0, 0, 0);
    asm_cf_export(&vs, EXP_POS, 60, 6, xyzw, 1, CFI_EXPORT, 0);
    asm_cf_export(&vs, EXP_PARAM, 0, 1, xyzw, 4, CFI_EXPORT_DONE, 1);
    asm_finish(&vs, NULL, 0);
    init_key(&key, R600ISA_STAGE_VS);
    key.vtx_fmt[0] = vfmt_key;
    for (k = 0; k < 4; k++) {
        if (sp[k].sem) {
            key.vtx_semantic[1] = sp[k].sem;       /* table index 1 -> resource 1 (same buffer), GPR 1 */
            key.vtx_fmt[1] = 35 | (2 << 6) | (1 << 8);
        }
    }
    {
        r600isa_mem_reader r2;
        r600isa_mem_reader_init(&r2, vs.dw, vs.ndw, fsdw, 24);
        if (r600isa_translate(&key, &r2.base, &vso)) { printf("FAIL %s: VS: %s\n", name, vso.log); g_fail++; return; }
    }
    asm_cf_export(pp, EXP_PIXEL, 0, 0, xyzw, 4, CFI_EXPORT_DONE, 1);
    asm_finish(pp, NULL, 0);
    init_key(&key, R600ISA_STAGE_PS);
    key.spi_ps_in_control_0 = 4;
    for (k = 0; k < 4; k++) key.spi_ps_input_cntl[k] = k | (1u << 10);
    r600isa_mem_reader_init(&rd, pp->dw, pp->ndw, NULL, 0);
    if (r600isa_translate(&key, &rd.base, &pso)) { printf("FAIL %s: PS: %s\n", name, pso.log); g_fail++; return; }
    di_set_tri(di);
    memset(&job, 0, sizeof(job));
    job.vs = vso.words; job.nvs = vso.nwords; job.ps = pso.words; job.nps = pso.nwords;
    job.width = job.height = 1; job.nrt = 4; job.di = di; job.nvertices = 3; job.out = out;
    if (vkrun_draw(g_vk, &job)) { printf("FAIL %s: draw\n", name); g_fail++; return; }
    for (k = 0; k < 16; k++) {
        if (memcmp(&expect[k], &out[k], 4) && !(fabsf(expect[k] - out[k]) <= 2e-5f * (1.0f + fabsf(expect[k])))) ok = false;
    }
    if (ok) { printf("ok   %s\n", name); g_pass++; }
    else {
        printf("FAIL %s:\n  expected", name);
        for (k = 0; k < 16; k++) printf(" %g", expect[k]);
        printf("\n  got     ");
        for (k = 0; k < 16; k++) printf(" %g", out[k]);
        printf("\n");
        g_fail++;
    }
    r600isa_output_free(&vso); r600isa_output_free(&pso);
    free(di); free(pp);
}

static void test_vtx_formats(void)
{
    uint8_t v[32] = { 0 };
    float ex[16];
    static const vspec s1[4] = {
        { 0, 35, 2, 1, 2, { 0, 1, 2, 3 } },      /* 32_32_32_32_FLOAT, 8IN32 swapped */
        { 16, 25, 0, 0, 0, { 0, 1, 2, 3 } },     /* 2_10_10_10 UNORM */
        { 20, 8, 0, 0, 0, { 0, 1, 2, 5 } },      /* 5_6_5 UNORM */
        { 24, 24, 0, 0, 0, { 0, 1, 2, 5 } },     /* 11_11_10 FLOAT */
    };
    {
        float f[4] = { 1.5f, -2.0f, 0.25f, 100.0f };
        unsigned i;
        uint32_t u;
        for (i = 0; i < 4; i++) {
            memcpy(&u, &f[i], 4);
            u = (u >> 24) | ((u >> 8) & 0xff00) | ((u << 8) & 0xff0000) | (u << 24);
            memcpy(v + i * 4, &u, 4);
        }
        u = 3u | (511u << 2) | (0u << 12) | (1023u << 22);       /* x2=3 y10=511 z10=0 w10=1023 */
        memcpy(v + 16, &u, 4);
        { uint16_t h = 31u | (63u << 5) | (0u << 11); memcpy(v + 20, &h, 2); }
        /* 11_11_10: x = 1.0 (exp 15, mant 0 -> 0x3c0), y = 2.0 (exp 16 -> 0x400), z(10 bit) = 0.5 (exp 14 -> 0x1c0 >> ...) */
        { uint32_t p = 0x3c0u | (0x400u << 11) | (0x1c0u << 22); memcpy(v + 24, &p, 4); }
    }
    ex[0] = 1.5f; ex[1] = -2.0f; ex[2] = 0.25f; ex[3] = 100.0f;
    ex[4] = 3.0f / 3; ex[5] = 511.0f / 1023; ex[6] = 0.0f; ex[7] = 1.0f;
    ex[8] = 1.0f; ex[9] = 1.0f; ex[10] = 0.0f; ex[11] = 1.0f;
    ex[12] = 1.0f; ex[13] = 2.0f; ex[14] = 0.5f; ex[15] = 1.0f;
    vtx_run("vertex formats: endian 8IN32 f32x4, 2_10_10_10n, 5_6_5n, 11_11_10f", s1, v, ex, 0);
    {
        static const vspec s3[4] = {
            { 0, 48, 2, 1, 0, { 0, 1, 2, 3 } },       /* 32_32_32_FLOAT (w -> 1.0) */
            { 12, 47, 1, 1, 0, { 0, 1, 2, 3 } },      /* 32_32_32 INT signed (w -> 1) */
            { 24, 44, 0, 0, 0, { 0, 1, 2, 3 } },      /* 8_8_8 UNORM */
            { 0, 46, 2, 1, 0, { 0, 1, 2, 5 } },       /* 16_16_16_FLOAT: halves of 0x3c00.. */
        };
        uint8_t v3[32];
        float e3[16], f3[3] = { 0.5f, -1.5f, 8.0f };
        int32_t i3[3] = { -7, 99, 1000 };
        uint32_t ui;
        uint16_t hh[3] = { 0x3c00, 0x4000, 0xc000 };      /* 1, 2, -2 */
        memset(v3, 0, 32);
        memcpy(v3, f3, 12); memcpy(v3 + 12, i3, 12);
        v3[24] = 255; v3[25] = 51; v3[26] = 0;
        e3[0] = 0.5f; e3[1] = -1.5f; e3[2] = 8.0f; e3[3] = 1.0f;
        ui = (uint32_t)-7; memcpy(&e3[4], &ui, 4); ui = 99; memcpy(&e3[5], &ui, 4); ui = 1000; memcpy(&e3[6], &ui, 4);
        ui = 1; memcpy(&e3[7], &ui, 4);
        e3[8] = 1.0f; e3[9] = 51 / 255.0f; e3[10] = 0.0f; e3[11] = 1.0f;
        /* 4th attribute reads the float words at offset 0 as halves: 0x0000, 0x3f00 -> 0, 1.75 ... compute below */
        e3[12] = 0.0f; e3[13] = 0.0f; e3[14] = 0.0f; e3[15] = 1.0f;
        {
            uint16_t *hp = (uint16_t *)v3;
            (void)hh;
            /* floats 0.5f = 0x3f000000 -> halves 0x0000, 0x3f00 */
            e3[12] = 0.0f;
            { uint16_t h = hp[1]; /* 0x3f00 */ (void)h; e3[13] = 1.75f; }
            { uint16_t h2 = hp[2]; /* low half of -1.5f = 0x0000 .. */ (void)h2; e3[14] = 0.0f; }
        }
        vtx_run("vertex formats: 32_32_32 float/int, 8_8_8, 16_16_16 float", s3, v3, e3, 0);
    }
    {
        /* USE_CONST_FIELDS: all four fetches take the format of resource 0 from the key: 8_8_8_8 UNORM */
        static const vspec s2[4] = {
            { 16, 0, 0, 0, 0, { 0, 1, 2, 3 }, true }, { 16, 0, 0, 0, 0, { 3, 2, 1, 0 }, true },
            { 16, 0, 0, 0, 0, { 0, 1, 4, 5 }, true }, { 16, 0, 0, 0, 0, { 7, 7, 7, 7 }, true },
        };
        uint8_t v2[32] = { 0 };
        float e2[16] = { 0 };
        v2[16] = 255; v2[17] = 128; v2[18] = 0; v2[19] = 51;
        e2[0] = 1; e2[1] = 128 / 255.0f; e2[2] = 0; e2[3] = 51 / 255.0f;
        e2[4] = 51 / 255.0f; e2[5] = 0; e2[6] = 128 / 255.0f; e2[7] = 1;
        e2[8] = 1; e2[9] = 128 / 255.0f; e2[10] = 0; e2[11] = 1;
        vtx_run("vertex fetch USE_CONST_FIELDS from key (8_8_8_8 unorm)", s2, v2, e2, 26);
    }
    {
        /* SEMANTIC fetch (semantic 7 -> table index 1 -> R1) followed by three normal fetches into R2..R4 */
        static const vspec s4[4] = {
            { 0, 0, 0, 0, 0, { 0, 1, 2, 3 }, true, 7 }, { 0, 35, 2, 1, 0, { 0, 1, 2, 3 } },
            { 0, 35, 2, 1, 0, { 3, 2, 1, 0 } }, { 0, 35, 2, 1, 0, { 0, 0, 5, 5 } },
        };
        uint8_t v4[32] = { 0 };
        float f4[4] = { 1.0f, 2.0f, 3.0f, 4.0f }, e4[16] = { 1, 2, 3, 4, 1, 2, 3, 4, 4, 3, 2, 1, 1, 1, 1, 1 };
        memcpy(v4, f4, 16);
        vtx_run("vertex SEMANTIC fetch via SQ_VTX_SEMANTIC table", s4, v4, e4, 0);
    }
}

static void test_lit(void)
{
    unsigned i;
    for (i = 0; i < 2; i++) {
        asm_prog *p = new_prog();
        r600_drawinfo *di = new_di();
        a_alu g[5];
        tcase t;
        float e[4] = { 0, 0, 0, 0 };

        /* R1.x = LOG_CLAMPED(C0.y) ; R1.y = MUL_LIT(R1.x, C0.w, C0.x) ; R0.x = EXP_IEEE(R1.y) */
        g[0] = A1(0x62, 1, 0, S(A_C(0), 1));
        asm_group(p, g, 1);
        g[0] = A3(0x0c, 1, 1, S(A_R(1), 0), S(A_C(0), 3), S(A_C(0), 0));
        asm_group(p, g, 1);
        g[0] = A1(0x61, 0, 0, S(A_R(1), 1));
        asm_group(p, g, 1);
        asm_cf_alu_end(p, 8, 0, p->nclause / 2);
        exp_ps(p, 0, 0, 1);
        asm_finish(p, NULL, 0);
        PSC(di, 0, i ? -0.5f : 0.5f, 0.25f, 0, 3.0f);
        e[0] = i ? 0.0f : 0.015625f;
        memset(&t, 0, sizeof(t));
        init_key(&t.key, R600ISA_STAGE_PS);
        t.name = i ? "MUL_LIT (x<=0 -> 0)" : "MUL_LIT (lit specular term)";
        t.p = p; t.di = di; t.expect = e; t.tol = 1e-4f;
        run_case(&t);
        free(p); free(di);
    }
}

#if R600_DRAWINFO_VERSION >= 3
static void test_streamout(void)
{
    asm_prog vs, *pp = new_prog();
    r600isa_key key;
    r600isa_output vso, pso;
    r600isa_mem_reader rd;
    r600_drawinfo *di = new_di();
    a_alu g[5];
    unsigned k;
    float *sob;
    uint64_t addr = vkrun_alloc(g_vk, 4096, (void **)&sob);
    float out[4];
    vkrun_job job;
    static const unsigned xyzw[4] = { 0, 1, 2, 3 };
    bool ok = true;

    memset(&vs, 0, sizeof(vs));
    memset(&vso, 0, sizeof(vso));
    memset(&pso, 0, sizeof(pso));
    g[0] = ANW(A1(0x18, 0, 0, S(A_R(0), 0)));
    asm_group(&vs, g, 1);
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 1, k, SREL(A_C(8), k));
    asm_group(&vs, g, 4);
    asm_cf_alu(&vs, 8, 0, vs.nclause / 2, 0, 0, 0);
    asm_cf_export(&vs, EXP_POS, 60, 1, xyzw, 1, CFI_EXPORT_DONE, 0);
    /* MEM_STREAM1: comps y,z,w of R1 at dword offset 1 of a 24-byte vertex record (array_base = 2 - start_comp 1) */
    asm_cf(&vs, 1 | (0u << 13) | (1u << 15), (0u << 17) | (0xE << 12) | (0x21u << 23) | (1u << 21) | (1u << 31));
    asm_finish(&vs, NULL, 0);
    init_key(&key, R600ISA_STAGE_VS);
    r600isa_mem_reader_init(&rd, vs.dw, vs.ndw, NULL, 0);
    if (r600isa_translate(&key, &rd.base, &vso)) { printf("FAIL streamout: VS: %s\n", vso.log); g_fail++; return; }
    asm_cf_export(pp, EXP_PIXEL, 0, 0, xyzw, 1, CFI_EXPORT_DONE, 1);
    asm_finish(pp, NULL, 0);
    init_key(&key, R600ISA_STAGE_PS);
    r600isa_mem_reader_init(&rd, pp->dw, pp->ndw, NULL, 0);
    if (r600isa_translate(&key, &rd.base, &pso)) { printf("FAIL streamout: PS: %s\n", pso.log); g_fail++; return; }
    di_set_tri(di);
    di->so_buf[1].addr = addr;
    di->so_buf[1].size = 24 * 3;
    di->so_buf[1].stride = 24;
    memset(&job, 0, sizeof(job));
    job.vs = vso.words; job.nvs = vso.nwords; job.ps = pso.words; job.nps = pso.nwords;
    job.width = job.height = 1; job.nrt = 1; job.di = di; job.nvertices = 3; job.out = out;
    if (vkrun_draw(g_vk, &job)) { printf("FAIL streamout: draw\n"); g_fail++; return; }
    {
        /* vertex v: record at dword 6*v: [junk, y, z, w, ...]; positions: (-1,-1,0,1) (3,-1,0,1) (-1,3,0,1) */
        static const float pos[3][4] = { { -1, -1, 0, 1 }, { 3, -1, 0, 1 }, { -1, 3, 0, 1 } };
        for (k = 0; k < 3; k++) {
            float *rec = sob + 6 * k;
            if (rec[2] != pos[k][1] + 0 || rec[3] != pos[k][2] || rec[4] != pos[k][3] || rec[0] != 0.0f) ok = false;
            (void)rec;
        }
    }
    printf("%s   stream-out MEM_STREAM1 via PSB stores\n", ok ? "ok" : "FAIL");
    if (ok) g_pass++; else {
        g_fail++;
        for (k = 0; k < 18; k++) printf(" %g", sob[k]);
        printf("\n");
    }
    r600isa_output_free(&vso); r600isa_output_free(&pso);
    free(di); free(pp);
}
#endif

/* R700-only encoding difference: shifts (and other trans-only R600 ops) are legal in the vector slots, so one group
 * can hold LSHR_INT in x and a transcendental in t */
static void test_r700_slots(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4];
    uint32_t ei;

    g[0] = A2(0x71, 0, 0, S(A_C(0), 0), SLIT(2, 0));      /* LSHR_INT R0.x = C0.x >> 2 (x slot) */
    g[1] = A2(0x72, 0, 1, S(A_C(0), 1), SLIT(3, 0));      /* LSHL_INT R0.y = C0.y << 3 (y slot) */
    g[2] = A1(0x66, 0, 3, S(A_C(0), 2));                  /* RECIP_IEEE R0.w (t slot) */
    asm_group(p, g, 3);
    g[0] = A1(0x19, 0, 2, S(A_0, 0));
    asm_group(p, g, 1);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    PSCI(di, 0, 100, 3, 0, 0);
    { float f = 4.0f; memcpy(&di->stage[R600_STAGE_PS].cfile[0][2], &f, 4); }
    ei = 25; memcpy(&e[0], &ei, 4);
    ei = 24; memcpy(&e[1], &ei, 4);
    e[2] = 0.0f; e[3] = 0.25f;
    memset(&t, 0, sizeof(t));
    init_key(&t.key, R600ISA_STAGE_PS);
    t.name = "R700 slot rules: LSHR/LSHL in vector slots + RECIP in t";
    t.p = p; t.di = di; t.expect = e;
    run_case(&t);
    free(p); free(di);
}

/* ---- geometry shader (ES -> ESGS ring -> GS -> GSVS ring -> copy shader) ---- */
static uint32_t ring_fetch_w0(unsigned src_gpr, unsigned src_chan)
{
    return 0 | (2u << 5) | (17u << 8) | (src_gpr << 16) | (src_chan << 24) | (15u << 26);   /* NO_INDEX_OFFSET, GS ring buffer */
}

static void test_geometry_shader(void)
{
    asm_prog es, gs, copy, *pp = new_prog();
    r600isa_key key;
    r600isa_output eo, go, po;
    r600isa_mem_reader rd;
    r600_drawinfo *di = new_di();
    a_alu g[5];
    unsigned k, v, s;
    float out[4];
    vkrun_job job;
    static const unsigned xyzw[4] = { 0, 1, 2, 3 };
    static const unsigned d4[4] = { 0, 1, 2, 3 };
    uint32_t off;
    uint32_t cop[64];
    float p0[4] = { 1, 2, 3, 4 }, p1[4] = { 5, 6, 7, 8 }, p2[4] = { 9, 10, 11, 12 };
    float expect[4];
    bool ok = true;
    float *sob = NULL;
    uint64_t sob_addr = 0;

    memset(&es, 0, sizeof(es)); memset(&gs, 0, sizeof(gs)); memset(&copy, 0, sizeof(copy));
    memset(&eo, 0, sizeof(eo)); memset(&go, 0, sizeof(go)); memset(&po, 0, sizeof(po));

    /* ES: R1 = C[8+vid] (position), R2 = C[16+vid]; MEM_RING slot0 <- R1, slot1 <- R2 */
    g[0] = ANW(A1(0x18, 0, 0, S(A_R(0), 0)));
    asm_group(&es, g, 1);
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 1, k, SREL(A_C(8), k));
    asm_group(&es, g, 4);
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 2, k, SREL(A_C(16), k));
    asm_group(&es, g, 4);
    asm_cf_alu(&es, 8, 0, es.nclause / 2, 0, 0, 0);
    asm_cf(&es, 0 | (0u << 13) | (1u << 15), (0xFu << 12) | (0x26u << 23) | (1u << 31));          /* MEM_RING slot 0 (array_base 0 dwords) */
    asm_cf(&es, 4 | (0u << 13) | (2u << 15), (0xFu << 12) | (0x26u << 23) | (1u << 21) | (1u << 31));  /* slot 1, EOP */
    asm_finish(&es, NULL, 0);

    /* GS: ring fetch slot0/1 of vertices 0,1,2 (offset regs R0.x, R0.y, R0.w) into R2/R3, R4/R5, R6/R7 */
    asm_cf(&gs, 0, (0x02u << 23) | (5u << 10) | (1u << 31));    /* VTX clause with 6 fetches (patched addr) */
    s = gs.ncf;
    /* ALU: R3 += C0 ; R5 += C0 ; R7 += C0 */
    g[0] = A2(0x00, 3, 0, S(A_R(3), 0), S(A_C(0), 0));
    g[1] = A2(0x00, 3, 1, S(A_R(3), 1), S(A_C(0), 1));
    g[2] = A2(0x00, 3, 2, S(A_R(3), 2), S(A_C(0), 2));
    g[3] = A2(0x00, 3, 3, S(A_R(3), 3), S(A_C(0), 3));
    asm_group(&gs, g, 4);
    asm_cf_alu(&gs, 8, 0, gs.nclause / 2, 0, 0, 0);
    for (v = 0; v < 3; v++) {
        unsigned pr = 2 + v * 2;
        asm_cf(&gs, 0 | (1u << 13) | (pr << 15) | (7u << 23) | (3u << 30), (0xFu << 12) | (0x26u << 23) | (1u << 31));     /* WRITE_IND slot0 */
        asm_cf(&gs, 4 | (1u << 13) | ((pr + 1) << 15) | (7u << 23) | (3u << 30), (0xFu << 12) | (0x26u << 23) | (1u << 31)); /* slot1 */
        asm_cf_flow(&gs, 0x15, 0, 0, 0, 0, 0);                 /* EMIT_VERTEX */
    }
    asm_cf_flow(&gs, 0x17, 0, 0, 0, 0, 0);                    /* CUT_VERTEX */
    asm_cf(&gs, 0, (1u << 21) | (1u << 31));                  /* NOP, EOP */
    asm_finish(&gs, NULL, 0);
    {
        /* clause of 6 ring fetches after the program, 16-byte aligned */
        unsigned base = gs.ndw;
        uint32_t *w;
        static const unsigned vsrc[3][2] = { { 0, 0 }, { 0, 1 }, { 0, 3 } };
        if (base & 3) base += 4 - (base & 3);
        w = &gs.dw[base];
        for (v = 0; v < 3; v++) {
            unsigned sl;
            for (sl = 0; sl < 2; sl++) {
                w[0] = ring_fetch_w0(vsrc[v][0], vsrc[v][1]);
                w[1] = vtx_w1(2 + v * 2 + sl, d4, 35, 2, 1);
                w[2] = sl * 16 | (1 << 19);
                w[3] = 0;
                w += 4;
            }
        }
        gs.ndw = base + 24;
        gs.dw[0] = base / 2;
    }
    (void)s;

    /* copy shader: fetch slot0 -> R1, slot1 -> R2 (vertex id in R0.x), [MEM_STREAM0 R2 -> so_buf[0]], export POS R1, PARAM0 R2 */
    memset(cop, 0, sizeof(cop));
    cop[0] = 4; cop[1] = (0x02u << 23) | (1u << 10) | (1u << 31);                 /* VTX clause at dword 8, 2 fetches */
#if R600_DRAWINFO_VERSION >= 6
    cop[2] = 0 | (2u << 15); cop[3] = (0xFu << 12) | (0x20u << 23) | (1u << 31);   /* MEM_STREAM0 R2.xyzw base 0 */
#else
    cop[2] = 0; cop[3] = (0x00u << 23) | (1u << 31);                              /* NOP */
#endif
    cop[4] = 60 | (EXP_POS << 13) | (1u << 15);
    cop[5] = 0 | (1 << 3) | (2 << 6) | (3 << 9) | (CFI_EXPORT << 23) | (1u << 31);
    cop[6] = 0 | (EXP_PARAM << 13) | (2u << 15);
    cop[7] = 0 | (1 << 3) | (2 << 6) | (3 << 9) | (CFI_EXPORT_DONE << 23) | (1u << 21) | (1u << 31);
    cop[8] = (17u << 8) | (15u << 26) | (2u << 5);
    cop[9] = vtx_w1(1, d4, 35, 2, 1); cop[10] = 0 | (1 << 19);
    cop[12] = cop[8]; cop[13] = vtx_w1(2, d4, 35, 2, 1); cop[14] = 16 | (1 << 19);

    /* PS: flat input 0 -> MRT0 */
    asm_cf_export(pp, EXP_PIXEL, 0, 0, xyzw, 1, CFI_EXPORT_DONE, 1);
    asm_finish(pp, NULL, 0);

    init_key(&key, R600ISA_STAGE_ES);
    r600isa_mem_reader_init(&rd, es.dw, es.ndw, NULL, 0);
    if (r600isa_translate(&key, &rd.base, &eo)) { printf("FAIL geometry shader: ES: %s\n", eo.log); g_fail++; return; }
    init_key(&key, R600ISA_STAGE_GS);
    key.gs_in_prim = 3; key.gs_out_prim = 2; key.gs_max_vertices = 3;
    r600isa_mem_reader_init(&rd, gs.dw, gs.ndw, NULL, 0);
    r600isa_mem_reader_set_copy(&rd, cop, 16);
    if (r600isa_translate(&key, &rd.base, &go)) { printf("FAIL geometry shader: GS: %s\n", go.log); g_fail++; return; }
    init_key(&key, R600ISA_STAGE_PS);
    key.spi_ps_in_control_0 = 1;
    key.spi_ps_input_cntl[0] = 0 | (1u << 10);
    r600isa_mem_reader_init(&rd, pp->dw, pp->ndw, NULL, 0);
    if (r600isa_translate(&key, &rd.base, &po)) { printf("FAIL geometry shader: PS: %s\n", po.log); g_fail++; return; }
    di_set_tri(di);
    memcpy(di->stage[R600_STAGE_VS].cfile[16], p0, 16);
    memcpy(di->stage[R600_STAGE_VS].cfile[17], p1, 16);
    memcpy(di->stage[R600_STAGE_VS].cfile[18], p2, 16);
    { float add[4] = { 100, 200, 300, 400 }; memcpy(di->stage[R600_STAGE_GS].cfile[0], add, 16); }
#if R600_DRAWINFO_VERSION >= 6
    sob = NULL;
    sob_addr = vkrun_alloc(g_vk, 4096, (void **)&sob);
    memset(sob, 0, 256);
    di->so_buf[0].addr = sob_addr; di->so_buf[0].size = 256; di->so_buf[0].stride = 16;
#endif
    memset(&job, 0, sizeof(job));
    job.vs = eo.words; job.nvs = eo.nwords; job.gs = go.words; job.ngs = go.nwords;
    job.ps = po.words; job.nps = po.nwords;
    job.width = job.height = 1; job.nrt = 1; job.di = di; job.nvertices = 3; job.out = out;
    if (vkrun_draw(g_vk, &job)) { printf("FAIL geometry shader: draw\n"); g_fail++; return; }
    for (k = 0; k < 4; k++) {
        expect[k] = p0[k] + (k + 1) * 100.0f;
        if (!(fabsf(expect[k] - out[k]) <= 1e-5f)) ok = false;
    }
#if R600_DRAWINFO_VERSION >= 6
    {
        static const float so_exp[12] = { 101, 202, 303, 404, 5, 6, 7, 8, 9, 10, 11, 12 };   /* GS adds C0 to vertex 0 only */
        for (k = 0; k < 12; k++) if (sob[k] != so_exp[k]) ok = false;
    }
#endif
    if (ok) { printf("ok   geometry shader: ES ring writes, GS ring fetch/emit, copy shader exports + GS stream-out\n"); g_pass++; }
    else {
        printf("FAIL geometry shader: expected %g %g %g %g got %g %g %g %g\n", expect[0], expect[1], expect[2], expect[3],
               out[0], out[1], out[2], out[3]);
        g_fail++;
    }
    off = 0; (void)off; (void)d4;
    r600isa_output_free(&eo); r600isa_output_free(&go); r600isa_output_free(&po);
    free(di); free(pp);
}

static void test_cb_fetch(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4];
    float *cbm;
    uint64_t addr = vkrun_alloc(g_vk, 4096, (void **)&cbm);
    unsigned k, s, off;
    uint32_t w0, w1, w2;
    static const unsigned d4[4] = { 0, 1, 2, 3 };

    for (k = 0; k < 1024; k++) cbm[k] = k;
    di->stage[R600_STAGE_PS].kcache[1].addr = addr;
    di->stage[R600_STAGE_PS].kcache[1].size = 4096;
    g[0] = A1(0x19, 1, 0, SLIT(5, 0));                       /* R1.x = index 5 (integer) */
    asm_group(p, g, 1);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    s = p->ncf;
    asm_cf(p, 0, (0x02u << 23) | (1u << 31));                /* VTX clause, 1 fetch */
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    off = p->ndw;
    if (off & 3) off += 4 - (off & 3);
    w0 = (2u << 5) | (1u << 8) | (1u << 16) | (0u << 24) | (15u << 26);     /* NO_INDEX_OFFSET, buffer 1, R1.x */
    w1 = vtx_w1(0, d4, 35, 2, 1);
    w2 = 32 | (1 << 19);                                    /* offset 32 bytes = +2 vec4 */
    p->dw[off] = w0; p->dw[off + 1] = w1; p->dw[off + 2] = w2; p->dw[off + 3] = 0;
    p->ndw = off + 4;
    p->dw[s * 2] = off / 2;
    for (k = 0; k < 4; k++) e[k] = (5 + 2) * 4 + k;
    memset(&t, 0, sizeof(t));
    init_key(&t.key, R600ISA_STAGE_PS);
    t.name = "constant-buffer VFETCH (relative constant addressing)";
    t.p = p; t.di = di; t.expect = e;
    run_case(&t);
    free(p); free(di);
}

static void test_buffer_texture(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4];
    float *bm;
    uint64_t addr = vkrun_alloc(g_vk, 4096, (void **)&bm);
    unsigned k, s, off;
    uint32_t w0, w1, w2;
    static const unsigned d4[4] = { 0, 1, 2, 3 };

    for (k = 0; k < 256; k++) bm[k] = 0.5f * k;
#if R600_NUM_VTX_RES >= 32
    di->stage[R600_STAGE_PS].vtx[16 + 0].addr = addr;
    di->stage[R600_STAGE_PS].vtx[16 + 0].size = 4096;
    di->stage[R600_STAGE_PS].vtx[16 + 0].stride = 16;
#else
    di->stage[R600_STAGE_PS].vtx[0].addr = addr;
    di->stage[R600_STAGE_PS].vtx[0].size = 4096;
    di->stage[R600_STAGE_PS].vtx[0].stride = 16;
#endif
    g[0] = A1(0x19, 1, 0, SLIT(3, 0));                        /* index 3 */
    asm_group(p, g, 1);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    s = p->ncf;
    asm_cf(p, 0, (0x02u << 23) | (1u << 31));
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    off = p->ndw;
    if (off & 3) off += 4 - (off & 3);
    w0 = (2u << 5) | (18u << 8) | (1u << 16) | (15u << 26);   /* NO_INDEX_OFFSET, resource 18 (buffer texture 0) */
    w1 = vtx_w1(0, d4, 0, 0, 0) | (1u << 21);                /* USE_CONST_FIELDS */
    w2 = 0 | (1 << 19);
    p->dw[off] = w0; p->dw[off + 1] = w1; p->dw[off + 2] = w2; p->dw[off + 3] = 0;
    p->ndw = off + 4;
    p->dw[s * 2] = off / 2;
    for (k = 0; k < 4; k++) e[k] = 0.5f * (3 * 4 + k);
    memset(&t, 0, sizeof(t));
    init_key(&t.key, R600ISA_STAGE_PS);
    t.key.tex[18].dim = R600ISA_DIM_BUFFER;
    t.key.tex[18].buf_fmt = 35 | (2 << 6) | (1 << 8);
    t.name = "buffer texture VFETCH (USE_CONST_FIELDS, format from key)";
    t.p = p; t.di = di; t.expect = e;
    run_case(&t);
    free(p); free(di);
}

#define NANBITS 0x7fc00000u
static void bits_to(float *f, uint32_t v) { memcpy(f, &v, 4); }
static uint32_t fb(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

typedef struct egroup { a_alu a[5]; unsigned n; } egroup;

/* run groups, constants c0 in C0, expect bit patterns in R0.xyzw */
static void edge_case(const char *name, const egroup *gr, unsigned ng, const uint32_t c0[4], const uint32_t ex[4], bool flush)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    tcase t;
    float e[4];
    unsigned k;

    for (k = 0; k < ng; k++) {
        a_alu tmp[5];
        memcpy(tmp, gr[k].a, sizeof(tmp));
        asm_group(p, tmp, gr[k].n);
    }
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    PSCI(di, 0, c0[0], c0[1], c0[2], c0[3]);
    for (k = 0; k < 4; k++) bits_to(&e[k], ex[k]);
    memset(&t, 0, sizeof(t));
    init_key(&t.key, R600ISA_STAGE_PS);
    t.key.flush_denorms = flush;
    t.name = name;
    t.p = p; t.di = di; t.expect = e; t.bits = true;
    run_case(&t);
    free(p); free(di);
}

static void test_edge_semantics(void)
{
    egroup g[4];
    uint32_t c[4], x[4];

    memset(g, 0, sizeof(g));
    /* MAX/MIN with NaN: legacy = (a > b ? a : b); DX10 = IEEE (NaN operand ignored) */
    c[0] = NANBITS; c[1] = fb(1.0f); c[2] = 0; c[3] = 0;
    g[0].a[0] = A2(0x03, 0, 0, S(A_C(0), 0), S(A_C(0), 1));      /* MAX(NaN, 1) -> 1 */
    g[0].a[1] = A2(0x03, 0, 1, S(A_C(0), 1), S(A_C(0), 0));      /* MAX(1, NaN) -> NaN */
    g[0].a[2] = A2(0x05, 0, 2, S(A_C(0), 0), S(A_C(0), 1));      /* MAX_DX10(NaN, 1) -> 1 */
    g[0].a[3] = A2(0x05, 0, 3, S(A_C(0), 1), S(A_C(0), 0));      /* MAX_DX10(1, NaN) -> 1 */
    g[0].n = 4;
    x[0] = fb(1.0f); x[1] = NANBITS; x[2] = fb(1.0f); x[3] = fb(1.0f);
    edge_case("MAX/MAX_DX10 NaN handling", g, 1, c, x, false);

    /* float -> int / uint: truncation, saturation, NaN -> 0 */
    memset(g, 0, sizeof(g));
    c[0] = fb(-1.7f); c[1] = fb(3e9f); c[2] = NANBITS; c[3] = fb(-5.0f);
    g[0].a[0] = A1(0x6b, 0, 0, S(A_C(0), 0)); g[0].n = 1;       /* FLT_TO_INT(-1.7) = -1 */
    g[1].a[0] = A1(0x6b, 0, 1, S(A_C(0), 1)); g[1].n = 1;       /* FLT_TO_INT(3e9) = INT_MAX */
    g[2].a[0] = A1(0x6b, 0, 2, S(A_C(0), 2)); g[2].n = 1;       /* FLT_TO_INT(NaN) = 0 */
    g[3].a[0] = A1(0x79, 0, 3, S(A_C(0), 3)); g[3].n = 1;       /* FLT_TO_UINT(-5) = 0 */
    x[0] = 0xffffffffu; x[1] = 0x7fffffffu; x[2] = 0; x[3] = 0;
    edge_case("FLT_TO_INT/UINT truncate + saturate", g, 4, c, x, false);

    /* reciprocal / rsq / log / exp special values */
    memset(g, 0, sizeof(g));
    c[0] = fb(-4.0f); c[1] = 0; c[2] = fb(-INFINITY); c[3] = 0;
    g[0].a[0] = A1(0x67, 0, 0, S(A_C(0), 0)); g[0].n = 1;       /* RECIPSQRT_CLAMPED(-4) = 0.5 (uses |x|) */
    g[1].a[0] = A1(0x64, 0, 1, S(A_C(0), 1)); g[1].n = 1;       /* RECIP_CLAMPED(0) = +FLT_MAX */
    g[2].a[0] = A1(0x62, 0, 2, S(A_C(0), 1)); g[2].n = 1;       /* LOG_CLAMPED(0) = -FLT_MAX */
    g[3].a[0] = A1(0x61, 0, 3, S(A_C(0), 2)); g[3].n = 1;       /* EXP_IEEE(-inf) = 0 */
    x[0] = fb(0.5f); x[1] = 0x7f7fffffu; x[2] = 0xff7fffffu; x[3] = 0;
    edge_case("RSQ_CLAMPED(|x|) RECIP_CLAMPED LOG_CLAMPED EXP", g, 4, c, x, false);
    memset(g, 0, sizeof(g));
    c[0] = fb(-4.0f); c[1] = 0; c[2] = 0; c[3] = 0;
    g[0].a[0] = A1(0x69, 0, 0, S(A_C(0), 0)); g[0].n = 1;       /* RECIPSQRT_IEEE(-4) = NaN */
    g[1].a[0] = A1(0x66, 0, 1, S(A_C(0), 1)); g[1].n = 1;       /* RECIP_IEEE(0) = +inf */
    g[2].a[0] = A1(0x63, 0, 2, S(A_C(0), 1)); g[2].n = 1;       /* LOG_IEEE(0) = -inf */
    g[3].a[0] = A1(0x6a, 0, 3, S(A_C(0), 0)); g[3].n = 1;       /* SQRT_IEEE(-4) = NaN */
    x[0] = NANBITS; x[1] = 0x7f800000u; x[2] = 0xff800000u; x[3] = NANBITS;
    edge_case("IEEE RSQ(neg)=NaN RECIP(0)=inf LOG(0)=-inf", g, 4, c, x, false);

    /* SET*: float / DX10 (all-ones) / int variants, NaN rules */
    memset(g, 0, sizeof(g));
    c[0] = fb(2.0f); c[1] = fb(1.0f); c[2] = NANBITS; c[3] = 5;
    g[0].a[0] = A2(0x0d, 0, 0, S(A_C(0), 0), S(A_C(0), 1));     /* SETGT_DX10(2,1) = 0xffffffff */
    g[0].a[1] = A2(0x0e, 0, 1, S(A_C(0), 2), S(A_C(0), 1));     /* SETGE_DX10(NaN,1) = 0 */
    g[0].a[2] = A2(0x0b, 0, 2, S(A_C(0), 2), S(A_C(0), 2));     /* SETNE(NaN,NaN) = 1.0 */
    g[0].a[3] = A2(0x3a, 0, 3, S(A_C(0), 3), S(A_C(0), 3));     /* SETE_INT(5,5) = 0xffffffff */
    g[0].n = 4;
    x[0] = 0xffffffffu; x[1] = 0; x[2] = fb(1.0f); x[3] = 0xffffffffu;
    edge_case("SETGT_DX10 / SETGE_DX10(NaN) / SETNE(NaN) / SETE_INT", g, 1, c, x, false);

    /* SIN/COS: radians on R600/RV6xx, revolutions on R7xx */
    memset(g, 0, sizeof(g));
    {
        bool r7 = r600isa_chip_is_r700(g_chip);
        c[0] = fb(r7 ? 0.25f : 1.57079632679f); c[1] = fb(r7 ? 0.5f : 3.14159265359f); c[2] = c[3] = 0;
        g[0].a[0] = A1(0x6e, 0, 0, S(A_C(0), 0)); g[0].n = 1;   /* SIN(quarter turn) = 1 */
        g[1].a[0] = A1(0x6f, 0, 1, S(A_C(0), 1)); g[1].n = 1;   /* COS(half turn) = -1 */
        g[2].a[0] = A1(0x19, 0, 2, S(A_0, 0)); g[2].n = 1;
        g[3].a[0] = A1(0x19, 0, 3, S(A_0, 0)); g[3].n = 1;
        x[0] = fb(1.0f); x[1] = fb(-1.0f); x[2] = 0; x[3] = 0;
        edge_case(r7 ? "SIN/COS take revolutions (R7xx)" : "SIN/COS take radians (R6xx)", g, 4, c, x, false);
    }

    /* denormal flush (DenormFlushToZero execution mode when key.flush_denorms) */
    memset(g, 0, sizeof(g));
    c[0] = fb(1e-39f); c[1] = fb(1.0f); c[2] = c[3] = 0;
    g[0].a[0] = A2(0x01, 0, 0, S(A_C(0), 0), S(A_C(0), 1));     /* MUL(denormal, 1) */
    g[0].a[1] = A2(0x00, 0, 1, S(A_C(0), 0), S(A_C(0), 3));     /* ADD(denormal, 0) */
    g[0].n = 2;
    g[1].a[0] = A1(0x19, 0, 2, S(A_0, 0)); g[1].n = 1;
    g[2].a[0] = A1(0x19, 0, 3, S(A_0, 0)); g[2].n = 1;
    x[0] = 0; x[1] = 0; x[2] = 0; x[3] = 0;
    edge_case("denormal inputs flushed with key.flush_denorms", g, 3, c, x, true);
}

static void test_scratch(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4];
    unsigned k, s, off;
    bool r7 = r600isa_chip_is_r700(g_chip);

    for (k = 0; k < 4; k++) g[k] = A1(0x19, 1, k, S(A_C(0), k));          /* R1 = C0 */
    asm_group(p, g, 4);
    g[0] = A1(0x19, 2, 0, SLIT(2, 0));                                    /* R2.x = 2 (index) */
    asm_group(p, g, 1);
    for (k = 0; k < 4; k++) g[k] = A1(0x19, 4, k, S(A_C(1), k));          /* R4 = C1 */
    asm_group(p, g, 4);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    asm_cf(p, 3 | (0u << 13) | (1u << 15), (0xFu << 12) | (1u << 17) * 0 | (0x24u << 23) | (1u << 31));        /* WRITE base 3 <- R1 */
    asm_cf(p, 5 | (1u << 13) | (4u << 15) | (2u << 23), (0xFu << 12) | (0x24u << 23) | (1u << 31));            /* WRITE_IND base 5 + R2.x <- R4 */
    g[0] = A1(0x19, 1, 0, S(A_0, 0)); g[1] = A1(0x19, 1, 1, S(A_0, 0));
    p->nclause += 0;
    {
        unsigned st = p->nclause;
        asm_group(p, g, 2);
        asm_cf_alu(p, 8, st, (p->nclause - st) / 2, 0, 0, 0);
    }
    s = p->ncf;
    if (!r7) {
        asm_cf(p, 3 | (2u << 13) | (5u << 15), (0xFu << 12) | (0x24u << 23) | (1u << 31));                    /* READ base 3 -> R5 */
        asm_cf(p, 5 | (3u << 13) | (6u << 15) | (2u << 23), (0xFu << 12) | (0x24u << 23) | (1u << 31));        /* READ_IND base 5 + R2.x -> R6 */
    } else {
        asm_cf(p, 0, (0x02u << 23) | (1u << 10) | (1u << 31));                                                 /* VTX clause, 2 mem reads */
    }
    {
        unsigned st = p->nclause;
        g[0] = A1(0x19, 0, 0, S(A_R(5), 0)); g[1] = A1(0x19, 0, 1, S(A_R(5), 1));
        g[2] = A1(0x19, 0, 2, S(A_R(6), 2)); g[3] = A1(0x19, 0, 3, S(A_R(6), 3));
        asm_group(p, g, 4);
        asm_cf_alu(p, 8, st, (p->nclause - st) / 2, 0, 0, 0);
    }
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    if (r7) {
        uint32_t *w;
        off = p->ndw;
        if (off & 3) off += 4 - (off & 3);
        w = &p->dw[off];
        w[0] = 2 | (3u << 5) | (0u << 8) | (0u << 12);                                 /* READ_SCRATCH direct */
        w[1] = 5 | (0u << 9) | (1u << 12) | (2u << 15) | (3u << 18);
        w[2] = 3;
        w[4] = 2 | (3u << 5) | (1u << 12) | (2u << 16) | (0u << 24);                   /* indexed by R2.x */
        w[5] = 6 | (0u << 9) | (1u << 12) | (2u << 15) | (3u << 18);
        w[6] = 5;
        p->ndw = off + 8;
        p->dw[s * 2] = off / 2;
    }
    PSC(di, 0, 1.5f, 2.5f, 3.5f, 4.5f);
    PSC(di, 1, 10.0f, 20.0f, 30.0f, 40.0f);
    e[0] = 1.5f; e[1] = 2.5f; e[2] = 30.0f; e[3] = 40.0f;
    memset(&t, 0, sizeof(t));
    init_key(&t.key, R600ISA_STAGE_PS);
    t.name = r7 ? "scratch: MEM_SCRATCH write + READ_SCRATCH fetch (R7xx)" : "scratch: MEM_SCRATCH write/read, indexed (R6xx)";
    t.p = p; t.di = di; t.expect = e;
    run_case(&t);
    free(p); free(di);
}
static void test_ps_vfetch_const_fields(void)
{
    asm_prog *p = new_prog();
    r600_drawinfo *di = new_di();
    a_alu g[5];
    tcase t;
    float e[4];
    float *bm;
    uint64_t addr = vkrun_alloc(g_vk, 4096, (void **)&bm);
    unsigned k, s, off;
    static const unsigned d4[4] = { 0, 1, 2, 3 };

    for (k = 0; k < 256; k++) bm[k] = 0.5f * k;
    di->stage[R600_STAGE_PS].vtx[0].addr = addr;
    di->stage[R600_STAGE_PS].vtx[0].size = 4096;
    di->stage[R600_STAGE_PS].vtx[0].stride = 16;
    g[0] = A1(0x19, 1, 0, SLIT(3, 0));                        /* index 3 */
    asm_group(p, g, 1);
    asm_cf_alu_end(p, 8, 0, p->nclause / 2);
    s = p->ncf;
    asm_cf(p, 0, (0x02u << 23) | (1u << 31));
    exp_ps(p, 0, 0, 1);
    asm_finish(p, NULL, 0);
    off = p->ndw;
    if (off & 3) off += 4 - (off & 3);
    /* NO_INDEX_OFFSET, buffer 0, R1.x, USE_CONST_FIELDS: a normal vertex-buffer fetch (Apple PS upload path), not a CB fetch */
    p->dw[off] = (2u << 5) | (0u << 8) | (1u << 16) | (15u << 26);
    p->dw[off + 1] = vtx_w1(0, d4, 0, 0, 0) | (1u << 21);
    p->dw[off + 2] = 0 | (1 << 19);
    p->dw[off + 3] = 0;
    p->ndw = off + 4;
    p->dw[s * 2] = off / 2;
    for (k = 0; k < 4; k++) e[k] = 0.5f * (3 * 4 + k);
    memset(&t, 0, sizeof(t));
    init_key(&t.key, R600ISA_STAGE_PS);
    t.key.vtx_fmt[0] = 35 | (2 << 6) | (1 << 8);          /* 32_32_32_32 float-scaled */
    t.name = "PS VFETCH resource 0 + USE_CONST_FIELDS is a buffer fetch (not a CB fetch)";
    t.p = p; t.di = di; t.expect = e;
    run_case(&t);
    free(p); free(di);
}

static void run_all(void)
{
    if (build_vs()) {
        g_fail++;
        return;
    }
    if (g_chip == R600_CHIP_RV770) test_r700_slots();
    test_arith();
    test_pv_trans();
    test_dot4();
    test_int();
    {
        static const float a[4] = { 1, 2, 3, 4 }, b[4] = { 10, 20, 30, 40 };
        test_ifelse(0.9f, a, "if/else (then)");
        test_ifelse(0.1f, b, "if/else (else)");
    }
    test_loop();
    test_kill(0.9f, 0.0f, "KILLGT kills");
    test_kill(0.1f, 1.0f, "KILLGT keeps");
    {
        static const float a[4] = { 1, 2, 3, 4 }, b[4] = { 10, 20, 30, 40 };
        test_call_bool(1, a, "CALL BOOL true");
        test_call_bool(0, b, "CALL NOT_BOOL");
    }
    test_kcache();
    {
        static const float a[4] = { 2, 1, 6, 1 }, b[4] = { 3, 3, 15, 1 };
        tex_case("sample, unnormalized coords", 1, 2.5f, 1.5f, a);
        tex_case("sample, normalized coords", 0, 0.8f, 0.9f, b);
    }
    test_vs_fetch();
    test_vtx_formats();
    test_textures();
    test_ps_inputs();
    test_misc();
    test_nested_loop();
    test_gradients();
    test_vte();
    test_shadow();
    test_lit();
    test_geometry_shader();
    test_cb_fetch();
    test_buffer_texture();
    test_ps_vfetch_const_fields();
    test_edge_semantics();
    test_scratch();
#if R600_DRAWINFO_VERSION >= 3
    test_streamout();
#endif
}

int main(void)
{
    static const r600_chip chips[] = { R600_CHIP_R600, R600_CHIP_RV630, R600_CHIP_RV770 };
    unsigned i;

    g_vk = vkrun_create();
    if (!g_vk) {
        printf("no usable Vulkan 1.3 device; skipping\n");
        return 77;
    }
    printf("device: %s\n", vkrun_device_name(g_vk));
    for (i = 0; i < sizeof(chips) / sizeof(chips[0]); i++) {
        g_chip = chips[i];
        printf("--- chip %d\n", (int)g_chip);
        r600isa_output_free(&g_vs);
        r600isa_output_free(&g_vs_vte);
        r600isa_output_free(&g_vs_gl);
        r600isa_output_free(&g_vs_gb);
        run_all();
    }
    printf("%d passed, %d failed\n", g_pass, g_fail);
    vkrun_destroy(g_vk);
    return g_fail ? 1 : 0;
}
