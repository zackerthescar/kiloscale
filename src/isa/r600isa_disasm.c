/*
 * R600/R700 shader disassembler (Mesa-like syntax).
 *
 * Copyright (c) 2026 KiloScale contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <math.h>
#include "r600isa.h"
#include "r600isa_internal.h"

typedef struct sbuf { char *p; size_t n, cap; } sbuf;

static void sb_printf(sbuf *s, const char *fmt, ...)
{
    va_list ap;
    int k;

    for (;;) {
        va_start(ap, fmt);
        k = vsnprintf(s->p + s->n, s->cap - s->n, fmt, ap);
        va_end(ap);
        if (k < 0) {
            return;
        }
        if ((size_t)k < s->cap - s->n) {
            s->n += k;
            return;
        }
        s->cap = s->cap * 2 + k + 64;
        s->p = realloc(s->p, s->cap);
    }
}

const char *r600isa_cf_op_name(unsigned op)
{
    switch (op) {
    case R600ISA_CF_NOP: return "NOP";
    case R600ISA_CF_TEX: return "TEX";
    case R600ISA_CF_VTX: return "VTX";
    case R600ISA_CF_VTX_TC: return "VTX_TC";
    case R600ISA_CF_LOOP_START: return "LOOP_START";
    case R600ISA_CF_LOOP_END: return "LOOP_END";
    case R600ISA_CF_LOOP_START_DX10: return "LOOP_START_DX10";
    case R600ISA_CF_LOOP_START_NO_AL: return "LOOP_START_NO_AL";
    case R600ISA_CF_LOOP_CONTINUE: return "LOOP_CONTINUE";
    case R600ISA_CF_LOOP_BREAK: return "LOOP_BREAK";
    case R600ISA_CF_JUMP: return "JUMP";
    case R600ISA_CF_PUSH: return "PUSH";
    case R600ISA_CF_PUSH_ELSE: return "PUSH_ELSE";
    case R600ISA_CF_ELSE: return "ELSE";
    case R600ISA_CF_POP: return "POP";
    case R600ISA_CF_POP_JUMP: return "POP_JUMP";
    case R600ISA_CF_POP_PUSH: return "POP_PUSH";
    case R600ISA_CF_POP_PUSH_ELSE: return "POP_PUSH_ELSE";
    case R600ISA_CF_CALL: return "CALL";
    case R600ISA_CF_CALL_FS: return "CALL_FS";
    case R600ISA_CF_RET: return "RET";
    case R600ISA_CF_EMIT_VERTEX: return "EMIT_VERTEX";
    case R600ISA_CF_EMIT_CUT_VERTEX: return "EMIT_CUT_VERTEX";
    case R600ISA_CF_CUT_VERTEX: return "CUT_VERTEX";
    case R600ISA_CF_KILL: return "KILL";
    case R600ISA_CF_END_PROGRAM: return "END_PROGRAM";
    case R600ISA_CF_WAIT_ACK: return "WAIT_ACK";
    case R600ISA_CF_TEX_ACK: return "TEX_ACK";
    case R600ISA_CF_VTX_ACK: return "VTX_ACK";
    case R600ISA_CF_VTX_TC_ACK: return "VTX_TC_ACK";
    case R600ISA_CF_MEM_STREAM0: return "MEM_STREAM0";
    case R600ISA_CF_MEM_STREAM1: return "MEM_STREAM1";
    case R600ISA_CF_MEM_STREAM2: return "MEM_STREAM2";
    case R600ISA_CF_MEM_STREAM3: return "MEM_STREAM3";
    case R600ISA_CF_MEM_SCRATCH: return "MEM_SCRATCH";
    case R600ISA_CF_MEM_REDUCT: return "MEM_REDUCT";
    case R600ISA_CF_MEM_RING: return "MEM_RING";
    case R600ISA_CF_EXPORT: return "EXPORT";
    case R600ISA_CF_EXPORT_DONE: return "EXPORT_DONE";
    case R600ISA_CF_MEM_EXPORT: return "MEM_EXPORT";
    case R600ISA_CF_ALU: return "ALU";
    case R600ISA_CF_ALU_PUSH_BEFORE: return "ALU_PUSH_BEFORE";
    case R600ISA_CF_ALU_POP_AFTER: return "ALU_POP_AFTER";
    case R600ISA_CF_ALU_POP2_AFTER: return "ALU_POP2_AFTER";
    case R600ISA_CF_ALU_CONTINUE: return "ALU_CONTINUE";
    case R600ISA_CF_ALU_BREAK: return "ALU_BREAK";
    case R600ISA_CF_ALU_ELSE_AFTER: return "ALU_ELSE_AFTER";
    default: return "CF_UNKNOWN";
    }
}

static const char swz_chars[] = "xyzw01?_";

static void fmt_index(sbuf *s, unsigned mode)
{
    static const char *const names[] = { "AR.x", "AR.y", "AR.z", "AR.w", "AL", "G", "G+AR.x", "?" };
    sb_printf(s, "+%s", names[mode & 7]);
}

static void fmt_src(sbuf *s, const r600isa_alu *a, int k, const r600isa_alu_group *g)
{
    const r600isa_alu_src *src = &a->src[k];
    unsigned sel = src->sel;
    bool chan = true;

    if (src->neg) {
        sb_printf(s, "-");
    }
    if (src->abs) {
        sb_printf(s, "|");
    }
    if (sel < R600ISA_SRC_TEMP_BASE) {
        sb_printf(s, "R");
        if (src->rel) { sb_printf(s, "["); sb_printf(s, "%u", sel); fmt_index(s, a->index_mode); sb_printf(s, "]"); }
        else sb_printf(s, "%u", sel);
    } else if (sel < 128) {
        sb_printf(s, "T%u", sel - 124);
    } else if (sel < 192) {
        sb_printf(s, "KC%u[%u", (sel - 128) >> 5, sel & 31);
        if (src->rel) fmt_index(s, a->index_mode);
        sb_printf(s, "]");
    } else if (sel >= R600ISA_SRC_CFILE_BASE && sel < 512) {
        sb_printf(s, "C");
        if (src->rel) { sb_printf(s, "["); sb_printf(s, "%u", sel - 256); fmt_index(s, a->index_mode); sb_printf(s, "]"); }
        else sb_printf(s, "%u", sel - 256);
    } else {
        chan = false;
        switch (sel) {
        case R600ISA_SRC_0: sb_printf(s, "0.0"); break;
        case R600ISA_SRC_1: sb_printf(s, "1.0"); break;
        case R600ISA_SRC_1_INT: sb_printf(s, "1"); break;
        case R600ISA_SRC_M_1_INT: sb_printf(s, "-1"); break;
        case R600ISA_SRC_0_5: sb_printf(s, "0.5"); break;
        case R600ISA_SRC_LITERAL: {
            float f; uint32_t u = src->literal;
            memcpy(&f, &u, 4);
            sb_printf(s, "(0x%08X %g)", u, (double)f);
            chan = true;
            break;
        }
        case R600ISA_SRC_PV: sb_printf(s, "PV"); chan = true; break;
        case R600ISA_SRC_PS: sb_printf(s, "PS"); break;
        default: sb_printf(s, "??sel%u", sel); break;
        }
    }
    if (chan && sel != R600ISA_SRC_LITERAL) {
        sb_printf(s, ".%c", swz_chars[src->chan]);
    } else if (sel == R600ISA_SRC_LITERAL) {
        sb_printf(s, ".%c", swz_chars[src->chan]);
    }
    if (src->abs) {
        sb_printf(s, "|");
    }
    (void)g;
}

static void disasm_alu_clause(sbuf *s, r600_chip chip, const r600isa_reader *rd, r600isa_prog_id prog,
                              const r600isa_cf *cf)
{
    uint32_t dwoff = cf->addr * 2, end = dwoff + cf->count * 2;
    unsigned gi = 0;

    while (dwoff < end) {
        const uint32_t *dw = rd->read(rd->user, prog, dwoff, 2);
        r600isa_alu_group g;
        uint32_t avail = end - dwoff + 8;
        const uint32_t *all = NULL;
        int r;
        unsigned i;

        for (; avail >= 2 && !(all = rd->read(rd->user, prog, dwoff, avail)); avail -= 2) {
        }
        if (!all) {
            all = dw;
            avail = 2;
        }
        if (!dw) {
            sb_printf(s, "      <unreadable clause at dword %u>\n", dwoff);
            return;
        }
        r = r600isa_decode_alu_group(chip, all, avail, &g);
        if (r < 0) {
            sb_printf(s, "      <bad ALU group at dword %u>\n", dwoff);
            return;
        }
        for (i = 0; i < g.n; i++) {
            const r600isa_alu *a = &g.alu[i];
            const char *nm = a->info ? a->info->name : "ALU_UNKNOWN";
            unsigned k, nsrc = a->info ? a->info->nsrc : (a->is_op3 ? 3 : 2);

            if (i == 0) {
                sb_printf(s, "    %3u  ", gi);
            } else {
                sb_printf(s, "         ");
            }
            sb_printf(s, "%c: %s%s", "xyzwt"[a->slot], nm, a->clamp ? "_SAT" : "");
            if (a->pred_sel >= 2) {
                sb_printf(s, " (PRED_SEL_%s)", a->pred_sel == 3 ? "ONE" : "ZERO");
            }
            sb_printf(s, " ");
            if (a->write_mask || (a->info && (a->info->flags & (R600ISA_AF_PRED | R600ISA_AF_KILL)))) {
                if (a->write_mask) {
                    unsigned d = a->dst_gpr;
                    if (d >= 124) {
                        sb_printf(s, "T%u.%c", d - 124, swz_chars[a->dst_chan]);
                    } else if (a->dst_rel) {
                        sb_printf(s, "R[%u", d); fmt_index(s, a->index_mode); sb_printf(s, "].%c", swz_chars[a->dst_chan]);
                    } else {
                        sb_printf(s, "R%u.%c", d, swz_chars[a->dst_chan]);
                    }
                } else {
                    sb_printf(s, "____");
                }
            } else {
                sb_printf(s, "____");
            }
            for (k = 0; k < nsrc; k++) {
                sb_printf(s, ", ");
                fmt_src(s, a, k, &g);
            }
            if (a->omod) {
                static const char *const om[] = { "", " *2", " *4", " /2" };
                sb_printf(s, "%s", om[a->omod]);
            }
            if (a->update_exec) sb_printf(s, " UPDATE_EXEC_MASK");
            if (a->update_pred) sb_printf(s, " UPDATE_PRED");
            if (a->last) sb_printf(s, " LAST");
            sb_printf(s, "\n");
        }
        if (g.nlit) {
            unsigned i2;
            sb_printf(s, "         lit:");
            for (i2 = 0; i2 < g.nlit; i2++) {
                float f;
                memcpy(&f, &g.literal[i2], 4);
                sb_printf(s, " %c=0x%08X(%g)", swz_chars[i2], g.literal[i2], (double)f);
            }
            sb_printf(s, "\n");
        }
        dwoff += g.ndw;
        gi++;
    }
}

static const char *const sel_names[] = { "x", "y", "z", "w", "0", "1", "?", "_" };

static void fmt_sel4(sbuf *s, const uint8_t sel[4])
{
    int i;
    for (i = 0; i < 4; i++) {
        sb_printf(s, "%s", sel_names[sel[i] & 7]);
    }
}

static const char *const fmt_names[] = {
    "INVALID", "8", "4_4", "3_3_2", "RESERVED_4", "16", "16_FLOAT", "8_8", "5_6_5", "6_5_5", "1_5_5_5",
    "4_4_4_4", "5_5_5_1", "32", "32_FLOAT", "16_16", "16_16_FLOAT", "8_24", "8_24_FLOAT", "24_8",
    "24_8_FLOAT", "10_11_11", "10_11_11_FLOAT", "11_11_10", "11_11_10_FLOAT", "2_10_10_10", "8_8_8_8",
    "10_10_10_2", "X24_8_32_FLOAT", "32_32", "32_32_FLOAT", "16_16_16_16", "16_16_16_16_FLOAT",
    "RESERVED_33", "32_32_32_32", "32_32_32_32_FLOAT", "1", "?", "GB_GR", "BG_RG", "32_AS_8", "32_AS_8_8",
    "5_9_9_9_SHAREDEXP", "8_8_8", "16_16_16", "16_16_16_FLOAT", "32_32_32", "32_32_32_FLOAT",
};

static void disasm_fetch_clause(sbuf *s, r600_chip chip, const r600isa_reader *rd, r600isa_prog_id prog,
                                const r600isa_cf *cf)
{
    unsigned i;
    bool is_vtx = cf->op == R600ISA_CF_VTX || cf->op == R600ISA_CF_VTX_ACK ||
                  cf->op == R600ISA_CF_VTX_TC || cf->op == R600ISA_CF_VTX_TC_ACK;

    for (i = 0; i < cf->count; i++) {
        const uint32_t *w = rd->read(rd->user, prog, cf->addr * 2 + i * 4, 4);
        if (!w) {
            sb_printf(s, "      <unreadable fetch at qword %u>\n", cf->addr);
            return;
        }
        /* In a TEX clause words can still be vtx fetches (opcode 0/1 + mem/vtx encodings are
         * distinguished by the CF type on R600); decode by CF type. */
        if (is_vtx) {
            r600isa_vtx v;
            r600isa_decode_vtx(chip, w, &v);
            sb_printf(s, "    %3u  %s R%u.", i, v.name, v.dst_gpr);
            fmt_sel4(s, v.dst_sel);
            sb_printf(s, ", R%u.%s, RID:%u", v.src_gpr, sel_names[v.src_sel_x & 7], v.buffer_id);
            if (v.fetch_type == 1) sb_printf(s, " INSTANCE");
            if (v.fetch_type == 2) sb_printf(s, " NO_INDEX_OFFSET");
            if (v.use_const_fields) {
                sb_printf(s, " USE_CONST_FIELDS");
            } else {
                sb_printf(s, " FMT(%s %s %s%s)", v.data_format < 49 ? fmt_names[v.data_format] : "?",
                          v.num_format == 0 ? "NORM" : v.num_format == 1 ? "INT" : "SCALED",
                          v.format_comp ? "SIGNED" : "UNSIGNED", v.srf_mode ? " ZERO_CLAMP_MINUS_ONE" : "");
            }
            sb_printf(s, " MFC:%u OFFSET:%u", v.mega_fetch_count, v.offset);
            if (v.endian_swap) sb_printf(s, " ENDIAN:%u", v.endian_swap);
            sb_printf(s, "\n");
        } else {
            r600isa_tex t;
            r600isa_decode_tex(chip, w, &t);
            sb_printf(s, "    %3u  %s R%u.", i, t.name, t.dst_gpr);
            fmt_sel4(s, t.dst_sel);
            sb_printf(s, ", R%u.", t.src_gpr);
            fmt_sel4(s, t.src_sel);
            sb_printf(s, ", t%u, s%u", t.resource_id, t.sampler_id);
            if (t.coord_type[0] | t.coord_type[1] | t.coord_type[2] | t.coord_type[3]) {
                sb_printf(s, " CT:%c%c%c%c", t.coord_type[0] ? 'N' : 'U', t.coord_type[1] ? 'N' : 'U',
                          t.coord_type[2] ? 'N' : 'U', t.coord_type[3] ? 'N' : 'U');
            }
            if (t.offset[0] || t.offset[1] || t.offset[2]) {
                sb_printf(s, " OFFSET:(%d,%d,%d)", t.offset[0], t.offset[1], t.offset[2]);
            }
            if (t.lod_bias) sb_printf(s, " LOD_BIAS:%d", t.lod_bias);
            sb_printf(s, "\n");
        }
    }
}

static void disasm_cf(sbuf *s, r600_chip chip, const r600isa_reader *rd, r600isa_prog_id prog,
                      const r600isa_cf *cf)
{
    static const char *const exp_types[] = { "PIXEL", "POS", "PARAM", "?" };

    sb_printf(s, "%03u  %08X %08X  %-16s", cf->index, cf->w0, cf->w1, r600isa_cf_op_name(cf->op));
    switch (cf->cls) {
    case R600ISA_CFC_ALU: {
        unsigned i;
        sb_printf(s, " ADDR(%u) CNT(%u)", cf->addr, cf->count);
        for (i = 0; i < 2; i++) {
            if (cf->kcache[i].mode) {
                sb_printf(s, " KCACHE%u(CB%u:%u-%u%s)", i, cf->kcache[i].bank, cf->kcache[i].addr * 16,
                          cf->kcache[i].addr * 16 + cf->kcache[i].mode * 16 - 1,
                          cf->kcache[i].mode == 3 ? " LOOP" : "");
            }
        }
        if (cf->uses_waterfall) sb_printf(s, " WATERFALL");
        sb_printf(s, "\n");
        disasm_alu_clause(s, chip, rd, prog, cf);
        return;
    }
    case R600ISA_CFC_FETCH:
        sb_printf(s, " ADDR(%u) CNT(%u)%s\n", cf->addr, cf->count, cf->vpm ? " VPM" : "");
        disasm_fetch_clause(s, chip, rd, prog, cf);
        return;
    case R600ISA_CFC_EXPORT: {
        unsigned i;
        sb_printf(s, " %s %u", exp_types[cf->exp_type & 3], cf->array_base);
        if (cf->burst_count > 1) sb_printf(s, "-%u", cf->array_base + cf->burst_count - 1);
        sb_printf(s, " R%u", cf->rw_gpr);
        if (cf->burst_count > 1) sb_printf(s, "-%u", cf->rw_gpr + cf->burst_count - 1);
        sb_printf(s, ".");
        for (i = 0; i < 4; i++) sb_printf(s, "%s", sel_names[cf->sel[i] & 7]);
        sb_printf(s, " ES:%u", cf->elem_size);
        break;
    }
    case R600ISA_CFC_MEM:
        sb_printf(s, " type:%u base:%u R%u burst:%u mask:%x size:%u", cf->exp_type, cf->array_base, cf->rw_gpr,
                  cf->burst_count, cf->comp_mask, cf->array_size);
        break;
    case R600ISA_CFC_FLOW: case R600ISA_CFC_LOOP: case R600ISA_CFC_CALL:
        sb_printf(s, " ADDR(%u)", cf->addr);
        if (cf->pop_count) sb_printf(s, " POP(%u)", cf->pop_count);
        if (cf->cond) sb_printf(s, " COND(%s b%u)", cf->cond == 1 ? "FALSE" : cf->cond == 2 ? "BOOL" : "NOT_BOOL", cf->cf_const);
        if (cf->cls == R600ISA_CFC_LOOP && cf->op != R600ISA_CF_LOOP_END && cf->op != R600ISA_CF_LOOP_BREAK &&
            cf->op != R600ISA_CF_LOOP_CONTINUE) {
            sb_printf(s, " LCONST(%u)", cf->cf_const);
        }
        break;
    default:
        if (cf->pop_count) sb_printf(s, " POP(%u)", cf->pop_count);
        break;
    }
    if (cf->eop) sb_printf(s, " EOP");
    if (cf->vpm) sb_printf(s, " VPM");
    sb_printf(s, "\n");
}

char *r600isa_disasm(r600_chip chip, const r600isa_reader *rd, r600isa_prog_id prog)
{
    enum { MAXCF = 8192 };
    sbuf s = { malloc(1024), 0, 1024 };
    uint8_t *seen = calloc(MAXCF, 1);
    uint32_t *work = malloc(MAXCF * sizeof(uint32_t));
    uint32_t nwork = 0, i;

    s.p[0] = 0;
    work[nwork++] = 0;
    /* reachability: follow fall-through until EOP/RET, and every branch/call/loop target */
    while (nwork) {
        uint32_t pc = work[--nwork];

        for (; pc < MAXCF && !(seen[pc] & 1); pc++) {
            const uint32_t *w = rd->read(rd->user, prog, pc * 2, 2);
            r600isa_cf cf;

            if (!w) {
                break;
            }
            seen[pc] |= 1;
            r600isa_decode_cf(chip, w, pc, &cf);
            if ((cf.cls == R600ISA_CFC_FLOW || cf.cls == R600ISA_CFC_CALL || cf.cls == R600ISA_CFC_LOOP) &&
                cf.op != R600ISA_CF_CALL_FS && cf.addr < MAXCF && !(seen[cf.addr] & 1) && nwork < MAXCF) {
                work[nwork++] = cf.addr;
            }
            if (cf.eop || cf.op == R600ISA_CF_RET || cf.op == R600ISA_CF_END_PROGRAM) {
                break;
            }
        }
    }
    for (i = 0; i < MAXCF; i++) {
        const uint32_t *w;
        r600isa_cf cf;

        if (!seen[i]) {
            continue;
        }
        w = rd->read(rd->user, prog, i * 2, 2);
        r600isa_decode_cf(chip, w, i, &cf);
        disasm_cf(&s, chip, rd, prog, &cf);
    }
    free(seen);
    free(work);
    return s.p;
}

void r600isa_disasm_file(r600_chip chip, const r600isa_reader *rd, r600isa_prog_id prog, FILE *f)
{
    char *t = r600isa_disasm(chip, rd, prog);
    fputs(t, f);
    free(t);
}
