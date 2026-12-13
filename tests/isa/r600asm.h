/* Tiny R600 shader assembler used by the unit tests (encoders only; layouts per the R600 ISA). */
#ifndef R600ASM_H
#define R600ASM_H
#include <stdint.h>
#include <string.h>
#include "r600isa.h"

#ifndef ASM_MAX_DW
#define ASM_MAX_DW 2048
#endif

typedef struct asm_prog {
    uint32_t dw[ASM_MAX_DW];
    unsigned ncf;           /* number of CF instructions emitted */
    unsigned ndw;           /* dwords used (CF area + clauses) */
    unsigned cf_base;       /* dword offset where clauses start (set by asm_finish) */
    uint32_t cf[ASM_MAX_DW / 4][2];
    uint32_t clauses[ASM_MAX_DW * 3 / 4];
    unsigned nclause;
} asm_prog;

/* selectors */
#define A_R(n)   (n)
#define A_T(n)   (124 + (n))
#define A_KC0(n) (128 + (n))
#define A_KC1(n) (160 + (n))
#define A_C(n)   (256 + (n))
#define A_0      248
#define A_1      249
#define A_1I     250
#define A_M1I    251
#define A_05     252
#define A_LIT    253
#define A_PV     254
#define A_PS     255

typedef struct a_src { unsigned sel, chan; int neg, abs, rel; uint32_t lit; } a_src;
static inline a_src S(unsigned sel, unsigned chan) { a_src s = { sel, chan, 0, 0, 0, 0 }; return s; }
static inline a_src SN(unsigned sel, unsigned chan) { a_src s = { sel, chan, 1, 0, 0, 0 }; return s; }
static inline a_src SA(unsigned sel, unsigned chan) { a_src s = { sel, chan, 0, 1, 0, 0 }; return s; }
static inline a_src SREL(unsigned sel, unsigned chan) { a_src s = { sel, chan, 0, 0, 1, 0 }; return s; }
static inline a_src SLIT(uint32_t v, unsigned chan) { a_src s = { A_LIT, chan, 0, 0, 0, v }; return s; }
static inline a_src SLITF(float f, unsigned chan) { uint32_t v; memcpy(&v, &f, 4); return SLIT(v, chan); }

typedef struct a_alu {
    unsigned op, nsrc;
    int op3;
    a_src src[3];
    unsigned dst, chan;
    int write, clamp, omod, upd_exec, upd_pred, pred_sel, rel_dst, index_mode;
} a_alu;

static inline a_alu A2(unsigned op, unsigned dst, unsigned chan, a_src s0, a_src s1)
{
    a_alu a; memset(&a, 0, sizeof(a));
    a.op = op; a.nsrc = 2; a.src[0] = s0; a.src[1] = s1; a.dst = dst; a.chan = chan; a.write = 1;
    return a;
}
static inline a_alu A1(unsigned op, unsigned dst, unsigned chan, a_src s0)
{
    a_alu a = A2(op, dst, chan, s0, S(A_0, 0));
    a.nsrc = 1;
    return a;
}
static inline a_alu A3(unsigned op, unsigned dst, unsigned chan, a_src s0, a_src s1, a_src s2)
{
    a_alu a; memset(&a, 0, sizeof(a));
    a.op = op; a.op3 = 1; a.nsrc = 3; a.src[0] = s0; a.src[1] = s1; a.src[2] = s2; a.dst = dst; a.chan = chan; a.write = 1;
    return a;
}
static inline a_alu ANW(a_alu a) { a.write = 0; return a; }

/* append a group (up to 5 instrs, last gets LAST); literals appended as needed */
static inline void asm_group(asm_prog *p, a_alu *al, unsigned n)
{
    unsigned i, k, litmask = 0;
    uint32_t lit[4] = { 0 };

    for (i = 0; i < n; i++) {
        uint32_t w0, w1;
        a_alu *a = &al[i];
        for (k = 0; k < a->nsrc; k++) {
            if (a->src[k].sel == A_LIT) { litmask |= 1u << a->src[k].chan; lit[a->src[k].chan] = a->src[k].lit; }
        }
        w0 = (a->src[0].sel & 0x1ff) | (a->src[0].rel << 9) | (a->src[0].chan << 10) | (a->src[0].neg << 12) |
             ((a->src[1].sel & 0x1ff) << 13) | (a->src[1].rel << 22) | (a->src[1].chan << 23) | (a->src[1].neg << 25) |
             ((a->index_mode & 7) << 26) | ((a->pred_sel & 3) << 29) | ((i == n - 1) ? 1u << 31 : 0);
        w1 = (a->dst << 21) | (a->rel_dst << 28) | (a->chan << 29) | ((unsigned)a->clamp << 31);
        if (a->op3) {
            w1 |= (a->src[2].sel & 0x1ff) | (a->src[2].rel << 9) | (a->src[2].chan << 10) | (a->src[2].neg << 12) |
                  (a->op << 13);
        } else {
            w1 |= (a->src[0].abs << 0) | (a->src[1].abs << 1) | (a->upd_exec << 2) | (a->upd_pred << 3) |
                  (a->write << 4) | ((a->omod & 3) << 6) | (a->op << 8);
        }
        p->clauses[p->nclause++] = w0;
        p->clauses[p->nclause++] = w1;
    }
    if (litmask) {
        unsigned nl = 32 - __builtin_clz(litmask);
        for (i = 0; i < ((nl + 1) & ~1u); i++) p->clauses[p->nclause++] = i < 4 ? lit[i] : 0;
    }
}

static inline void asm_cf(asm_prog *p, uint32_t w0, uint32_t w1)
{
    p->cf[p->ncf][0] = w0;
    p->cf[p->ncf][1] = w1;
    p->ncf++;
}

/* CF instruction builders; clause addresses are fixed up in asm_finish (flagged by addr == ~0 marker kept in `cl_off`) */
typedef struct { unsigned cf_index, clause_dw_off; } asm_fix;

static inline void asm_cf_alu(asm_prog *p, unsigned cf_alu_op /* 8..15 */, unsigned clause_start_dw_in_clauses,
                              unsigned nqwords, unsigned kc_bank0, unsigned kc_mode0, unsigned kc_addr0)
{
    /* word0: addr (patched later) | bank0<<22 | mode0<<30 ; word1: addr0<<2 | count-1<<18 | inst<<26 | barrier */
    asm_cf(p, (kc_bank0 << 22) | ((uint32_t)kc_mode0 << 30) | (clause_start_dw_in_clauses / 2),
           (kc_addr0 << 2) | ((nqwords - 1) << 18) | (cf_alu_op << 26) | (1u << 31));
}
static inline void asm_cf_alu_end(asm_prog *p, unsigned cf_alu_op, unsigned start_dw, unsigned nq)
{
    asm_cf_alu(p, cf_alu_op, start_dw, nq, 0, 0, 0);
}
static inline void asm_cf_flow(asm_prog *p, unsigned inst, unsigned addr, unsigned pop, unsigned cond, unsigned cfconst,
                               unsigned eop)
{
    asm_cf(p, addr, pop | (cfconst << 3) | (cond << 8) | (eop << 21) | (inst << 23) | (1u << 31));
}
static inline void asm_cf_export(asm_prog *p, unsigned type, unsigned base, unsigned gpr, const unsigned sel[4],
                                 unsigned burst, unsigned inst, unsigned eop)
{
    asm_cf(p, base | (type << 13) | (gpr << 15),
           sel[0] | (sel[1] << 3) | (sel[2] << 6) | (sel[3] << 9) | ((burst - 1) << 17) | (eop << 21) | (inst << 23) |
           (1u << 31));
}

/* The assembled layout: [CF words][pad to even qword][clauses...]; clause addresses are CF-area-relative.
 * All clause start offsets passed to asm_cf_* are relative to `clauses`; asm_finish patches them. */
static inline unsigned asm_finish(asm_prog *p, unsigned *fix_alu_cf, unsigned nfix)
{
    unsigned i;
    unsigned cf_dw = p->ncf * 2;
    unsigned base = cf_dw; /* clauses start right after the CF area (qword aligned by construction) */

    (void)fix_alu_cf; (void)nfix;
    for (i = 0; i < p->ncf; i++) {
        uint32_t w1 = p->cf[i][1];
        unsigned inst = (w1 >> 23) & 0x7f;
        p->dw[i * 2] = p->cf[i][0];
        p->dw[i * 2 + 1] = w1;
        if (inst >= 0x40) {
            p->dw[i * 2] += base / 2;      /* ALU clause address, qwords */
        }
    }
    memcpy(p->dw + base, p->clauses, p->nclause * 4);
    p->ndw = base + p->nclause;
    p->cf_base = base;
    return p->ndw;
}

#define EXP_PIXEL 0
#define EXP_POS 1
#define EXP_PARAM 2
#define CFI_JUMP 0x0a
#define CFI_PUSH 0x0b
#define CFI_ELSE 0x0d
#define CFI_POP 0x0e
#define CFI_CALL 0x12
#define CFI_RET 0x14
#define CFI_LOOP_START 0x04
#define CFI_LOOP_END 0x05
#define CFI_LOOP_START_DX10 0x06
#define CFI_LOOP_CONT 0x08
#define CFI_LOOP_BREAK 0x09
#define CFI_EXPORT 0x27
#define CFI_EXPORT_DONE 0x28
#define CFI_KILL 0x18
#define CFI_NOP 0x00
#endif
