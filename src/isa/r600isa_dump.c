/*
 * Shader keys, cache hashing, and capture/replay dump files.
 *
 * Copyright (c) 2026 KiloScale contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "r600isa.h"

#define DUMP_MAGIC 0x44533652u     /* "R6SD" */

size_t r600isa_key_pack(const r600isa_key *k, uint32_t *w)
{
    size_t n = 0, i;
    bool vs = k->stage == R600ISA_STAGE_VS, ps = k->stage == R600ISA_STAGE_PS;

    memset(w, 0, R600ISA_KEY_WORDS * sizeof(uint32_t));
    w[n++] = (uint32_t)k->chip;
    w[n++] = (uint32_t)k->stage;
    w[n++] = vs ? k->pa_cl_vs_out_cntl : 0;
    w[n++] = k->pa_cl_clip_cntl;
    w[n++] = vs ? k->pa_cl_vte_cntl : 0;
    w[n++] = k->first_binding | ((uint32_t)k->descriptor_set << 16);
    w[n++] = ps ? ((k->use_spi_vs_out_id ? 1u : 0) | (k->vs_loc_identity ? 2u : 0)) : 0;
    for (i = 0; i < 10; i++) w[n++] = ps ? k->spi_vs_out_id[i] : 0;
    for (i = 0; i < R600ISA_MAX_VS_OUT; i += 4) {
        w[n++] = ps ? (k->vs_param_loc[i] | (k->vs_param_loc[i + 1] << 8) | (k->vs_param_loc[i + 2] << 16) |
                       ((uint32_t)k->vs_param_loc[i + 3] << 24)) : 0;
    }
    w[n++] = ps ? k->spi_ps_in_control_0 : 0;
    w[n++] = ps ? k->spi_ps_in_control_1 : 0;
    for (i = 0; i < R600ISA_MAX_PS_IN; i++) w[n++] = ps ? k->spi_ps_input_cntl[i] : 0;
    w[n++] = ps ? k->sx_alpha_test_control : 0;
    w[n++] = ps ? k->cb_shader_mask : 0;
    for (i = 0; i < 8; i++) w[n++] = ps ? k->color_export_type[i] : 0;
    for (i = 0; i < R600ISA_MAX_TEX; i++) {
        w[n++] = k->tex[i].dim | ((uint32_t)k->tex[i].type << 8) | ((k->tex[i].depth ? 1u : 0) << 16) |
                 ((uint32_t)(k->tex[i].buf_fmt & 0xfff) << 17);
    }
    w[n++] = (k->ps_depth_export_allowed ? 1u : 0) | (k->robust_buffers ? 2u : 0) | (k->dual_source ? 4u : 0) | (k->flush_denorms ? 8u : 0) | (k->guard_band ? 16u : 0);
    for (i = 0; i < 8; i++) w[n++] = k->reserved[i];
    for (i = 0; i < 16; i++) w[n++] = (vs || k->stage == R600ISA_STAGE_ES) ? k->vtx_fmt[i] : 0;
    for (i = 0; i < 32; i++) w[n++] = (vs || k->stage == R600ISA_STAGE_ES) ? k->vtx_semantic[i] : 0;
    w[n++] = k->stage == R600ISA_STAGE_GS ? (k->gs_in_prim | ((uint32_t)k->gs_out_prim << 8) | ((uint32_t)k->gs_max_vertices << 16)) : 0;
    w[n++] = k->scratch_dwords;
    return n;
}

int r600isa_key_unpack(r600isa_key *k, const uint32_t *w, size_t nwords)
{
    size_t n = 0, i;
    uint32_t t;

    if (nwords < 110 || nwords > R600ISA_KEY_WORDS) {
        return -1;
    }
    memset(k, 0, sizeof(*k));
    k->chip = (r600_chip)w[n++];
    k->stage = (r600isa_stage)w[n++];
    k->pa_cl_vs_out_cntl = w[n++];
    k->pa_cl_clip_cntl = w[n++];
    k->pa_cl_vte_cntl = w[n++];
    t = w[n++];
    k->first_binding = t & 0xffff;
    k->descriptor_set = t >> 16;
    t = w[n++];
    k->use_spi_vs_out_id = t & 1;
    k->vs_loc_identity = (t >> 1) & 1;
    for (i = 0; i < 10; i++) k->spi_vs_out_id[i] = w[n++];
    for (i = 0; i < R600ISA_MAX_VS_OUT; i += 4) {
        t = w[n++];
        k->vs_param_loc[i] = t & 0xff;
        k->vs_param_loc[i + 1] = (t >> 8) & 0xff;
        k->vs_param_loc[i + 2] = (t >> 16) & 0xff;
        k->vs_param_loc[i + 3] = t >> 24;
    }
    k->spi_ps_in_control_0 = w[n++];
    k->spi_ps_in_control_1 = w[n++];
    for (i = 0; i < R600ISA_MAX_PS_IN; i++) k->spi_ps_input_cntl[i] = w[n++];
    k->sx_alpha_test_control = w[n++];
    k->cb_shader_mask = w[n++];
    for (i = 0; i < 8; i++) k->color_export_type[i] = w[n++];
    for (i = 0; i < R600ISA_MAX_TEX; i++) {
        t = w[n++];
        k->tex[i].dim = t & 0xff;
        k->tex[i].type = (t >> 8) & 0xff;
        k->tex[i].depth = (t >> 16) & 1;
        k->tex[i].buf_fmt = (t >> 17) & 0xfff;
    }
    t = w[n++];
    k->ps_depth_export_allowed = t & 1;
    k->robust_buffers = (t >> 1) & 1;
    k->dual_source = (t >> 2) & 1;
    k->flush_denorms = (t >> 3) & 1;
    k->guard_band = (t >> 4) & 1;
    for (i = 0; i < 8; i++) k->reserved[i] = w[n++];
    if (nwords == n + 17) {          /* version 3 layout: vtx_fmt[16], gs word */
        for (i = 0; i < 16; i++) k->vtx_fmt[i] = w[n++];
        t = w[n++];
        k->gs_in_prim = t & 0xff;
        k->gs_out_prim = (t >> 8) & 0xff;
        k->gs_max_vertices = t >> 16;
    } else if (nwords >= n + 16 + 32 + 1) {
        for (i = 0; i < 16; i++) k->vtx_fmt[i] = w[n++];
        for (i = 0; i < 32; i++) k->vtx_semantic[i] = w[n++];
        t = w[n++];
        k->gs_in_prim = t & 0xff;
        k->gs_out_prim = (t >> 8) & 0xff;
        k->gs_max_vertices = t >> 16;
        if (nwords > n) {
            k->scratch_dwords = w[n++];
        }
    }
    return 0;
}

static uint64_t fnv_words(uint64_t h, const uint32_t *w, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) {
        uint32_t v = w[i];
        int b;
        for (b = 0; b < 4; b++) {
            h ^= (v >> (8 * b)) & 0xff;
            h *= 0x100000001b3ull;
        }
    }
    return h;
}

uint64_t r600isa_cache_hash(const r600isa_key *key, const uint32_t *main_dw, uint32_t main_ndw,
                            const uint32_t *fs_dw, uint32_t fs_ndw)
{
    uint32_t kw[R600ISA_KEY_WORDS];
    size_t n = r600isa_key_pack(key, kw);
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t lens[2] = { main_ndw, fs_ndw };

    h = fnv_words(h, kw, n);
    h = fnv_words(h, lens, 2);
    if (main_dw) h = fnv_words(h, main_dw, main_ndw);
    if (fs_dw) h = fnv_words(h, fs_dw, fs_ndw);
    return h;
}

uint64_t r600isa_cache_hash_gs(const r600isa_key *key, const uint32_t *gs_dw, uint32_t gs_ndw,
                               const uint32_t *copy_dw, uint32_t copy_ndw)
{
    uint64_t h = r600isa_cache_hash(key, gs_dw, gs_ndw, NULL, 0);
    uint32_t n = copy_ndw;

    h = fnv_words(h, &n, 1);
    return copy_dw ? fnv_words(h, copy_dw, copy_ndw) : h;
}

uint32_t r600isa_program_extent(r600_chip chip, const r600isa_reader *rd, r600isa_prog_id prog)
{
    enum { MAXCF = 4096 };
    uint8_t *seen = calloc(MAXCF, 1);
    uint32_t *work = malloc(MAXCF * sizeof(uint32_t));
    uint32_t nwork = 0, end = 0, pc;
    bool fs_needed = false;

    if (!seen || !work) {
        free(seen);
        free(work);
        return 0;
    }
    work[nwork++] = 0;
    while (nwork) {
        pc = work[--nwork];
        for (; pc < MAXCF && !seen[pc]; pc++) {
            const uint32_t *w = rd->read(rd->user, prog, pc * 2, 2);
            r600isa_cf cf;
            uint32_t e;

            if (!w) {
                break;
            }
            seen[pc] = 1;
            r600isa_decode_cf(chip, w, pc, &cf);
            e = (pc + 1) * 2;
            if (e > end) end = e;
            if (cf.cls == R600ISA_CFC_ALU) {
                e = (cf.addr + cf.count) * 2;
                if (e > end) end = e;
            } else if (cf.cls == R600ISA_CFC_FETCH) {
                e = cf.addr * 2 + cf.count * 4;
                if (e > end) end = e;
            }
            if (cf.op == R600ISA_CF_CALL_FS) {
                fs_needed = true;
            } else if ((cf.cls == R600ISA_CFC_FLOW || cf.cls == R600ISA_CFC_CALL || cf.cls == R600ISA_CFC_LOOP) &&
                       cf.addr < MAXCF && !seen[cf.addr] && nwork < MAXCF - 1) {
                work[nwork++] = cf.addr;
            }
            if (cf.op == R600ISA_CF_RET || cf.op == R600ISA_CF_END_PROGRAM || (cf.eop && cf.cls != R600ISA_CFC_LOOP)) {
                break;
            }
        }
    }
    (void)fs_needed;
    free(seen);
    free(work);
    return end;
}

uint8_t *r600isa_dump_serialize(const r600isa_key *key, const uint32_t *main_dw, uint32_t main_ndw,
                                const uint32_t *fs_dw, uint32_t fs_ndw, size_t *size_out)
{
    return r600isa_dump_serialize3(key, main_dw, main_ndw, fs_dw, fs_ndw, NULL, 0, size_out);
}

uint8_t *r600isa_dump_serialize3(const r600isa_key *key, const uint32_t *main_dw, uint32_t main_ndw,
                                 const uint32_t *fs_dw, uint32_t fs_ndw, const uint32_t *copy_dw, uint32_t copy_ndw,
                                 size_t *size_out)
{
    uint32_t kw[R600ISA_KEY_WORDS];
    size_t nk = r600isa_key_pack(key, kw);
    size_t total = (6 + nk + main_ndw + fs_ndw + copy_ndw) * 4;
    uint32_t *o = malloc(total);

    if (!o) {
        return NULL;
    }
    o[0] = DUMP_MAGIC;
    o[1] = R600ISA_KEY_VERSION;
    o[2] = (uint32_t)nk;
    o[3] = main_ndw;
    o[4] = fs_ndw;
    o[5] = copy_ndw;
    memcpy(o + 6, kw, nk * 4);
    if (main_ndw) memcpy(o + 6 + nk, main_dw, main_ndw * 4);
    if (fs_ndw) memcpy(o + 6 + nk + main_ndw, fs_dw, fs_ndw * 4);
    if (copy_ndw) memcpy(o + 6 + nk + main_ndw + fs_ndw, copy_dw, copy_ndw * 4);
    *size_out = total;
    return (uint8_t *)o;
}

int r600isa_dump_parse(const uint8_t *buf, size_t size, r600isa_dump *out)
{
    const uint32_t *w = (const uint32_t *)buf;
    uint64_t need;

    if (size < 24 || ((uintptr_t)buf & 3) || w[0] != DUMP_MAGIC || (w[1] != R600ISA_KEY_VERSION && w[1] != 3)) {
        return -1;
    }
    need = 6ull + w[2] + (uint64_t)w[3] + w[4] + w[5];
    if (need * 4 != size || w[2] > R600ISA_KEY_WORDS) {
        return -1;
    }
    if (r600isa_key_unpack(&out->key, w + 6, w[2])) {
        return -1;
    }
    out->main_ndw = w[3];
    out->fs_ndw = w[4];
    out->copy_ndw = w[5];
    out->main_dw = w + 6 + w[2];
    out->fs_dw = w + 6 + w[2] + w[3];
    out->copy_dw = w + 6 + w[2] + w[3] + w[4];
    return 0;
}

void r600isa_dump_reader(const r600isa_dump *d, r600isa_mem_reader *rd)
{
    r600isa_mem_reader_init(rd, d->main_dw, d->main_ndw, d->fs_ndw ? d->fs_dw : NULL, d->fs_ndw);
    if (d->copy_ndw) {
        r600isa_mem_reader_set_copy(rd, d->copy_dw, d->copy_ndw);
    }
}

uint64_t r600isa_last_dump_hash;

int r600isa_dump_to_dir(const char *dir, const r600isa_key *key, const r600isa_reader *rd)
{
    uint32_t mn = r600isa_program_extent(key->chip, rd, R600ISA_PROG_MAIN), fn = 0, cn = 0;
    const uint32_t *md, *fd = NULL, *cd = NULL;
    uint8_t *buf;
    size_t size;
    char path[1024];
    FILE *f;
    uint64_t h;
    r600isa_cf cf;
    uint32_t pc;

    if (!mn) {
        return -1;
    }
    md = rd->read(rd->user, R600ISA_PROG_MAIN, 0, mn);
    if (!md) {
        return -1;
    }
    /* does the program call a fetch shader? */
    for (pc = 0; pc < mn / 2; pc++) {
        r600isa_decode_cf(key->chip, md + pc * 2, pc, &cf);
        if (cf.op == R600ISA_CF_CALL_FS) {
            fn = r600isa_program_extent(key->chip, rd, R600ISA_PROG_FETCH);
            break;
        }
    }
    if (fn) {
        fd = rd->read(rd->user, R600ISA_PROG_FETCH, 0, fn);
        if (!fd) fn = 0;
    }
    if (key->stage == R600ISA_STAGE_GS) {
        cn = r600isa_program_extent(key->chip, rd, R600ISA_PROG_COPY);
        if (cn) {
            cd = rd->read(rd->user, R600ISA_PROG_COPY, 0, cn);
            if (!cd) cn = 0;
        }
    }
    h = r600isa_cache_hash(key, md, mn, fd, fn);
    if (key->stage == R600ISA_STAGE_GS) {
        h = r600isa_cache_hash_gs(key, md, mn, cd, cn);
    }
    r600isa_last_dump_hash = h;
    snprintf(path, sizeof(path), "%s/%s_%016llx.r6sd", dir,
             key->stage == R600ISA_STAGE_PS ? "ps" : key->stage == R600ISA_STAGE_VS ? "vs" : key->stage == R600ISA_STAGE_ES ? "es" : "gs",
             (unsigned long long)h);
    f = fopen(path, "rb");
    if (f) {
        fclose(f);
        return 0;
    }
    buf = r600isa_dump_serialize3(key, md, mn, fd, fn, cd, cn, &size);
    if (!buf) {
        return -1;
    }
    f = fopen(path, "wb");
    if (!f) {
        free(buf);
        return -1;
    }
    fwrite(buf, 1, size, f);
    fclose(f);
    free(buf);
    return 0;
}
