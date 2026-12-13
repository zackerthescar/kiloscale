/*
 * R600/R700 shader decoder.
 *
 * Copyright (c) 2026 KiloScale contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <string.h>
#include <stdlib.h>
#include "r600isa.h"
#include "r600isa_internal.h"

struct r600isa_fetch_info {
    const char *name;
    int opcode;
    int kind;       /* 1 = VTX, 2 = TEX sample, 3 = TEX misc */
    int usegrad;
};

#include "r600isa_optab.h"

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define FIELD(w, shift, bits) (((w) >> (shift)) & ((1u << (bits)) - 1u))

int r600isa_debug;

bool r600isa_chip_is_r700(r600_chip chip)
{
    return chip >= R600_CHIP_RS780;
}

const r600isa_alu_info *r600isa_alu_lookup(r600_chip chip, bool is_op3, unsigned opcode)
{
    bool r7 = r600isa_chip_is_r700(chip);
    size_t i;

    for (i = 0; i < ARRAY_LEN(r600isa_alu_table); i++) {
        const r600isa_alu_info *a = &r600isa_alu_table[i];
        if ((a->nsrc == 3) != is_op3 || a->opcode != opcode) {
            continue;
        }
        if (!(r7 ? a->slots_r700 : a->slots_r600)) {
            continue;
        }
        return a;
    }
    return NULL;
}

const struct r600isa_fetch_info *r600isa_fetch_lookup(bool vtx, unsigned opcode)
{
    size_t i;

    for (i = 0; i < ARRAY_LEN(r600isa_fetch_table); i++) {
        const struct r600isa_fetch_info *f = &r600isa_fetch_table[i];
        if ((f->kind == 1) == vtx && f->opcode == (int)opcode) {
            return f;
        }
    }
    return NULL;
}

int r600isa_decode_cf(r600_chip chip, const uint32_t w[2], uint32_t cf_index, r600isa_cf *c)
{
    uint32_t w0 = w[0], w1 = w[1];
    unsigned inst7 = FIELD(w1, 23, 7);

    memset(c, 0, sizeof(*c));
    c->index = cf_index;
    c->w0 = w0;
    c->w1 = w1;
    c->wqm = FIELD(w1, 30, 1);
    c->barrier = FIELD(w1, 31, 1);

    if (inst7 >= 0x40) {
        /* ALU clause */
        c->op = 0x100 | FIELD(w1, 26, 4);
        c->cls = R600ISA_CFC_ALU;
        c->addr = FIELD(w0, 0, 22);
        c->kcache[0].bank = FIELD(w0, 22, 4);
        c->kcache[1].bank = FIELD(w0, 26, 4);
        c->kcache[0].mode = FIELD(w0, 30, 2);
        c->kcache[1].mode = FIELD(w1, 0, 2);
        c->kcache[0].addr = FIELD(w1, 2, 8);
        c->kcache[1].addr = FIELD(w1, 10, 8);
        c->count = FIELD(w1, 18, 7) + 1;
        c->uses_waterfall = !r600isa_chip_is_r700(chip) && FIELD(w1, 25, 1);
        switch (c->op) {
        case R600ISA_CF_ALU: case R600ISA_CF_ALU_PUSH_BEFORE: case R600ISA_CF_ALU_POP_AFTER:
        case R600ISA_CF_ALU_POP2_AFTER: case R600ISA_CF_ALU_CONTINUE: case R600ISA_CF_ALU_BREAK:
        case R600ISA_CF_ALU_ELSE_AFTER:
            break;
        default:
            c->op = R600ISA_CF_UNKNOWN;
            c->cls = R600ISA_CFC_MISC;
            break;
        }
        return 0;
    }

    c->op = inst7;
    c->eop = FIELD(w1, 21, 1);
    c->vpm = FIELD(w1, 22, 1);

    switch (inst7) {
    case R600ISA_CF_TEX: case R600ISA_CF_VTX: case R600ISA_CF_VTX_TC:
    case R600ISA_CF_TEX_ACK: case R600ISA_CF_VTX_ACK: case R600ISA_CF_VTX_TC_ACK:
        c->cls = R600ISA_CFC_FETCH;
        c->addr = w0;
        c->count = FIELD(w1, 10, 3) + (FIELD(w1, 19, 1) << 3) + 1;
        break;
    case R600ISA_CF_EXPORT: case R600ISA_CF_EXPORT_DONE:
        c->cls = R600ISA_CFC_EXPORT;
        goto export_common;
    case R600ISA_CF_MEM_STREAM0: case R600ISA_CF_MEM_STREAM1: case R600ISA_CF_MEM_STREAM2:
    case R600ISA_CF_MEM_STREAM3: case R600ISA_CF_MEM_SCRATCH: case R600ISA_CF_MEM_REDUCT:
    case R600ISA_CF_MEM_RING: case R600ISA_CF_MEM_EXPORT:
        c->cls = R600ISA_CFC_MEM;
    export_common:
        c->array_base = FIELD(w0, 0, 13);
        c->exp_type = FIELD(w0, 13, 2);
        c->rw_gpr = FIELD(w0, 15, 7);
        c->rw_rel = FIELD(w0, 22, 1);
        c->index_gpr = FIELD(w0, 23, 7);
        c->elem_size = FIELD(w0, 30, 2);
        c->burst_count = FIELD(w1, 17, 4) + 1;
        if (c->cls == R600ISA_CFC_EXPORT) {
            c->sel[0] = FIELD(w1, 0, 3);
            c->sel[1] = FIELD(w1, 3, 3);
            c->sel[2] = FIELD(w1, 6, 3);
            c->sel[3] = FIELD(w1, 9, 3);
        } else {
            c->array_size = FIELD(w1, 0, 12);
            c->comp_mask = FIELD(w1, 12, 4);
        }
        break;
    case R600ISA_CF_LOOP_START: case R600ISA_CF_LOOP_START_DX10: case R600ISA_CF_LOOP_START_NO_AL:
    case R600ISA_CF_LOOP_END: case R600ISA_CF_LOOP_CONTINUE: case R600ISA_CF_LOOP_BREAK:
        c->cls = R600ISA_CFC_LOOP;
        goto flow_common;
    case R600ISA_CF_JUMP: case R600ISA_CF_PUSH: case R600ISA_CF_PUSH_ELSE: case R600ISA_CF_ELSE:
    case R600ISA_CF_POP: case R600ISA_CF_POP_JUMP: case R600ISA_CF_POP_PUSH:
    case R600ISA_CF_POP_PUSH_ELSE:
        c->cls = R600ISA_CFC_FLOW;
        goto flow_common;
    case R600ISA_CF_CALL: case R600ISA_CF_CALL_FS:
        c->cls = R600ISA_CFC_CALL;
    flow_common:
        c->addr = w0;
        c->pop_count = FIELD(w1, 0, 3);
        c->cf_const = FIELD(w1, 3, 5);
        c->cond = FIELD(w1, 8, 2);
        c->call_count = FIELD(w1, 13, 6);
        break;
    case R600ISA_CF_NOP: case R600ISA_CF_RET: case R600ISA_CF_EMIT_VERTEX:
    case R600ISA_CF_EMIT_CUT_VERTEX: case R600ISA_CF_CUT_VERTEX: case R600ISA_CF_KILL:
    case R600ISA_CF_END_PROGRAM: case R600ISA_CF_WAIT_ACK:
        c->cls = R600ISA_CFC_MISC;
        c->addr = w0;
        c->pop_count = FIELD(w1, 0, 3);
        c->cond = FIELD(w1, 8, 2);
        c->cf_const = FIELD(w1, 3, 5);
        break;
    default:
        c->op = R600ISA_CF_UNKNOWN;
        c->cls = R600ISA_CFC_MISC;
        break;
    }
    (void)chip;
    return 0;
}

static unsigned alu_src_nlit_chan(const r600isa_alu *a)
{
    unsigned mask = 0, i;

    if (!a->info) {
        return 0;
    }
    for (i = 0; i < a->info->nsrc; i++) {
        if (a->src[i].sel == R600ISA_SRC_LITERAL) {
            mask |= 1u << a->src[i].chan;
        }
    }
    return mask;
}

int r600isa_decode_alu_group(r600_chip chip, const uint32_t *dw, uint32_t avail, r600isa_alu_group *g)
{
    uint32_t pos = 0, litmask = 0;
    bool r7 = r600isa_chip_is_r700(chip);
    bool occupied[5] = { false };
    unsigned i;

    memset(g, 0, sizeof(*g));
    for (;;) {
        r600isa_alu *a;
        uint32_t w0, w1;

        if (g->n >= 5 || pos + 2 > avail) {
            return -1;
        }
        a = &g->alu[g->n];
        w0 = dw[pos];
        w1 = dw[pos + 1];
        pos += 2;

        a->src[0].sel = FIELD(w0, 0, 9);
        a->src[0].rel = FIELD(w0, 9, 1);
        a->src[0].chan = FIELD(w0, 10, 2);
        a->src[0].neg = FIELD(w0, 12, 1);
        a->src[1].sel = FIELD(w0, 13, 9);
        a->src[1].rel = FIELD(w0, 22, 1);
        a->src[1].chan = FIELD(w0, 23, 2);
        a->src[1].neg = FIELD(w0, 25, 1);
        a->index_mode = FIELD(w0, 26, 3);
        a->pred_sel = FIELD(w0, 29, 2);
        a->last = FIELD(w0, 31, 1);

        a->bank_swizzle = FIELD(w1, 18, 3);
        a->dst_gpr = FIELD(w1, 21, 7);
        a->dst_rel = FIELD(w1, 28, 1);
        a->dst_chan = FIELD(w1, 29, 2);
        a->clamp = FIELD(w1, 31, 1);
        a->is_op3 = FIELD(w1, 15, 3) != 0;
        if (a->is_op3) {
            a->src[2].sel = FIELD(w1, 0, 9);
            a->src[2].rel = FIELD(w1, 9, 1);
            a->src[2].chan = FIELD(w1, 10, 2);
            a->src[2].neg = FIELD(w1, 12, 1);
            a->opcode = FIELD(w1, 13, 5);
            a->write_mask = true;
        } else {
            a->src[0].abs = FIELD(w1, 0, 1);
            a->src[1].abs = FIELD(w1, 1, 1);
            a->update_exec = FIELD(w1, 2, 1);
            a->update_pred = FIELD(w1, 3, 1);
            a->write_mask = FIELD(w1, 4, 1);
            a->fog_merge = FIELD(w1, 5, 1);
            a->omod = FIELD(w1, 6, 2);
            a->opcode = FIELD(w1, 8, 7);
        }
        a->info = r600isa_alu_lookup(chip, a->is_op3, a->opcode);
        g->n++;
        if (a->last) {
            break;
        }
    }

    /* slot assignment */
    for (i = 0; i < g->n; i++) {
        r600isa_alu *a = &g->alu[i];
        unsigned slots = a->info ? (r7 ? a->info->slots_r700 : a->info->slots_r600) : R600ISA_SLOT_V;

        if (slots & R600ISA_SLOT_4) {
            a->slot = a->dst_chan;
        } else if (!(slots & R600ISA_SLOT_V)) {
            a->slot = 4;
        } else if (occupied[a->dst_chan] && (int)i == g->n - 1) {
            a->slot = 4;
        } else {
            a->slot = a->dst_chan;
        }
        if (a->slot < 5) {
            occupied[a->slot] = true;
        }
        litmask |= alu_src_nlit_chan(a);
    }
    (void)alu_src_nlit_chan;
    if (litmask) {
        unsigned n = 32 - __builtin_clz(litmask);
        if (pos + ((n + 1) & ~1u) > avail) {
            return -1;
        }
        for (i = 0; i < n; i++) {
            g->literal[i] = dw[pos + i];
        }
        g->nlit = n;
        pos += (n + 1) & ~1u;
        for (i = 0; i < g->n; i++) {
            unsigned s;
            for (s = 0; s < 3; s++) {
                if (g->alu[i].src[s].sel == R600ISA_SRC_LITERAL) {
                    g->alu[i].src[s].literal = g->literal[g->alu[i].src[s].chan];
                }
            }
        }
    }
    g->ndw = pos;
    return pos;
}

static int sext(unsigned v, unsigned bits)
{
    return (int)(v << (32 - bits)) >> (32 - bits);
}

void r600isa_decode_tex(r600_chip chip, const uint32_t w[4], r600isa_tex *t)
{
    const struct r600isa_fetch_info *fi;

    memset(t, 0, sizeof(*t));
    t->op = FIELD(w[0], 0, 5);
    t->bc_frac_mode = FIELD(w[0], 5, 1);
    t->whole_quad = FIELD(w[0], 7, 1);
    t->resource_id = FIELD(w[0], 8, 8);
    t->src_gpr = FIELD(w[0], 16, 7);
    t->src_rel = FIELD(w[0], 23, 1);
    t->alt_const = FIELD(w[0], 24, 1);
    t->dst_gpr = FIELD(w[1], 0, 7);
    t->dst_rel = FIELD(w[1], 7, 1);
    t->dst_sel[0] = FIELD(w[1], 9, 3);
    t->dst_sel[1] = FIELD(w[1], 12, 3);
    t->dst_sel[2] = FIELD(w[1], 15, 3);
    t->dst_sel[3] = FIELD(w[1], 18, 3);
    t->lod_bias = sext(FIELD(w[1], 21, 7), 7);
    t->coord_type[0] = FIELD(w[1], 28, 1);
    t->coord_type[1] = FIELD(w[1], 29, 1);
    t->coord_type[2] = FIELD(w[1], 30, 1);
    t->coord_type[3] = FIELD(w[1], 31, 1);
    t->offset[0] = sext(FIELD(w[2], 0, 5), 5);
    t->offset[1] = sext(FIELD(w[2], 5, 5), 5);
    t->offset[2] = sext(FIELD(w[2], 10, 5), 5);
    t->sampler_id = FIELD(w[2], 15, 5);
    t->src_sel[0] = FIELD(w[2], 20, 3);
    t->src_sel[1] = FIELD(w[2], 23, 3);
    t->src_sel[2] = FIELD(w[2], 26, 3);
    t->src_sel[3] = FIELD(w[2], 29, 3);
    fi = r600isa_fetch_lookup(false, t->op);
    t->name = fi ? fi->name : "TEX_UNKNOWN";
    t->valid = fi != NULL;
    (void)chip;
}

void r600isa_decode_vtx(r600_chip chip, const uint32_t w[4], r600isa_vtx *v)
{
    const struct r600isa_fetch_info *fi;

    memset(v, 0, sizeof(*v));
    v->op = FIELD(w[0], 0, 5);
    v->fetch_type = FIELD(w[0], 5, 2);
    v->whole_quad = FIELD(w[0], 7, 1);
    v->buffer_id = FIELD(w[0], 8, 8);
    v->src_gpr = FIELD(w[0], 16, 7);
    v->src_rel = FIELD(w[0], 23, 1);
    v->src_sel_x = FIELD(w[0], 24, 2);
    v->mega_fetch_count = FIELD(w[0], 26, 6);
    v->dst_sel[0] = FIELD(w[1], 9, 3);
    v->dst_sel[1] = FIELD(w[1], 12, 3);
    v->dst_sel[2] = FIELD(w[1], 15, 3);
    v->dst_sel[3] = FIELD(w[1], 18, 3);
    v->use_const_fields = FIELD(w[1], 21, 1);
    v->data_format = FIELD(w[1], 22, 6);
    v->num_format = FIELD(w[1], 28, 2);
    v->format_comp = FIELD(w[1], 30, 1);
    v->srf_mode = FIELD(w[1], 31, 1);
    if (v->op == 1) {
        v->semantic_id = FIELD(w[1], 0, 8);
    } else {
        v->dst_gpr = FIELD(w[1], 0, 7);
        v->dst_rel = FIELD(w[1], 7, 1);
    }
    v->offset = FIELD(w[2], 0, 16);
    v->endian_swap = FIELD(w[2], 16, 2);
    v->const_buf_no_stride = FIELD(w[2], 18, 1);
    v->mega_fetch = FIELD(w[2], 19, 1);
    v->alt_const = FIELD(w[2], 20, 1);
    fi = r600isa_fetch_lookup(true, v->op);
    v->name = fi ? fi->name : "VTX_UNKNOWN";
    (void)chip;
}

static const uint32_t *mem_read(void *user, r600isa_prog_id prog, uint32_t off, uint32_t n)
{
    r600isa_mem_reader *r = user;

    if (prog > R600ISA_PROG_COPY || !r->dw[prog] || (uint64_t)off + n > r->ndw[prog]) {
        return NULL;
    }
    return r->dw[prog] + off;
}

void r600isa_mem_reader_init(r600isa_mem_reader *r, const uint32_t *main_dw, uint32_t main_ndw,
                             const uint32_t *fs_dw, uint32_t fs_ndw)
{
    r->dw[0] = main_dw; r->ndw[0] = main_ndw;
    r->dw[1] = fs_dw; r->ndw[1] = fs_ndw;
    r->dw[2] = NULL; r->ndw[2] = 0;
    r->base.read = mem_read;
    r->base.user = r;
}

void r600isa_mem_reader_set_copy(r600isa_mem_reader *r, const uint32_t *dw, uint32_t ndw)
{
    r->dw[2] = dw;
    r->ndw[2] = ndw;
}
