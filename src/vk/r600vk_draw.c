/*
 * r600vk draw path: state decode, shader/pipeline caches, resource binding, draw submission.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <math.h>
#include "r600vk_internal.h"
#include "r600vk_rect_gs.h"

/* Debug switches are read once per call site (they are constant for the process; getenv() in the draw path is a linear scan). */
#define RV_ENV(name) ({ static const char *rv_env_v_; static bool rv_env_i_; if (!rv_env_i_) { rv_env_v_ = getenv(name); rv_env_i_ = true; } rv_env_v_; })

/* ---- register addresses used here ---- */
#define R_DB_DEPTH_SIZE       0x28000u
#define R_DB_DEPTH_VIEW       0x28004u
#define R_DB_DEPTH_BASE       0x2800cu
#define R_DB_DEPTH_INFO       0x28010u
#define R_PA_SC_SCREEN_TL     0x28030u
#define R_PA_SC_SCREEN_BR     0x28034u
#define R_CB_COLOR0_BASE      0x28040u
#define R_CB_COLOR0_SIZE      0x28060u
#define R_CB_COLOR0_INFO      0x280a0u
#define R_PA_SC_WINDOW_OFFSET 0x28200u
#define R_PA_SC_WIN_SCISSOR_TL 0x28204u
#define R_PA_SC_WIN_SCISSOR_BR 0x28208u
#define R_CB_TARGET_MASK      0x28238u
#define R_CB_SHADER_MASK      0x2823cu
#define R_PA_SC_GEN_SCISSOR_TL 0x28240u
#define R_PA_SC_GEN_SCISSOR_BR 0x28244u
#define R_PA_SC_VPORT_SCISSOR_TL 0x28250u
#define R_PA_SC_VPORT_SCISSOR_BR 0x28254u
#define R_SX_MISC             0x28350u
#define R_CB_BLEND_RED        0x28414u
#define R_SX_ALPHA_TEST_CTL   0x28410u
#define R_SX_ALPHA_REF        0x28438u
#define R_DB_STENCILREFMASK   0x28430u
#define R_DB_STENCILREFMASK_BF 0x28434u
#define R_PA_CL_VPORT_XSCALE  0x2843cu     /* xscale, xoff, yscale, yoff, zscale, zoff */
#define R_VGT_INDX_OFFSET     0x28408u
#define R_CB_BLEND0_CONTROL   0x28780u
#define R_DB_DEPTH_CONTROL    0x28800u
#define R_CB_BLEND_CONTROL    0x28804u
#define R_CB_COLOR_CONTROL    0x28808u
#define R_PA_CL_CLIP_CNTL     0x28810u
#define R_PA_SU_SC_MODE_CNTL  0x28814u
#define R_PA_CL_VTE_CNTL      0x28818u
#define R_PA_CL_VS_OUT_CNTL   0x2881cu
#define R_SQ_PGM_START_PS     0x28840u
#define R_SQ_PGM_START_VS     0x28858u
#define R_SQ_PGM_START_FS     0x28894u
#define R_SPI_VS_OUT_ID_0     0x28614u
#define R_SPI_PS_INPUT_CNTL_0 0x28644u
#define R_SPI_PS_IN_CONTROL_0 0x286ccu
#define R_SPI_PS_IN_CONTROL_1 0x286d0u
#define R_SQ_ALU_CONST_BUFFER_SIZE_PS_0 0x28140u
#define R_SQ_ALU_CONST_BUFFER_SIZE_VS_0 0x28180u
#define R_SQ_ALU_CONST_CACHE_PS_0 0x28940u
#define R_SQ_ALU_CONST_CACHE_VS_0 0x28980u
#define R_PA_SC_MODE_CNTL     0x28a4cu
#define R_PA_SU_LINE_CNTL     0x28a08u
#define R_PA_SU_POLY_OFFSET_CLAMP 0x28dfcu
#define R_PA_SU_POLY_OFFSET_FRONT_SCALE 0x28e00u
#define R_PA_SU_POLY_OFFSET_FRONT_OFFSET 0x28e04u
#define R_VGT_PRIMITIVE_TYPE  0x8958u
#define R_VGT_GS_MODE         0x28a40u
#define R_VGT_GS_OUT_PRIM_TYPE 0x28a6cu
#define R_VGT_GS_MAX_VERT_OUT 0x28b38u
#define R_SQ_PGM_START_ES     0x28880u
#define R_SQ_PGM_START_GS     0x2886cu
#define R_VGT_STRMOUT_EN      0x28ab0u
#define R_VGT_STRMOUT_SIZE_0  0x28ad0u     /* +0 size, +4 stride, +8 base, +12 offset; 16 per buffer */
#define R_VGT_STRMOUT_BUFFER_EN 0x28b20u

#define CTXR(d, reg) DCTX(d, reg)
#define CTXF(d, reg) u2f(DCTX(d, reg))

static inline float u2f(uint32_t v)
{
    float f;

    memcpy(&f, &v, 4);
    return f;
}

/* ------------------------------------------------------------------------------------------ */

/* Like rv_read_gpu but tolerant of partially mapped ranges: unreadable 4 KiB pages read as zero.
 * Returns false only when nothing at all could be read. */
bool rv_read_gpu_partial(r600vk *rv, uint64_t gpu_addr, void *dst, uint64_t len)
{
    uint64_t done = 0, good = 0;

    if (rv_read_gpu(rv, gpu_addr, dst, len)) {
        return true;
    }
    while (done < len) {
        uint64_t chunk = 4096 - ((gpu_addr + done) & 4095);

        chunk = chunk > len - done ? len - done : chunk;
        if (rv_read_gpu(rv, gpu_addr + done, (uint8_t *)dst + done, chunk)) {
            good += chunk;
        } else {
            memset((uint8_t *)dst + done, 0, chunk);
        }
        done += chunk;
    }
    if (rv->trace) {
        rv_log(rv, 2, "partial read at %#" PRIx64 ": %" PRIu64 " of %" PRIu64 " bytes mapped", gpu_addr, good, len);
    }
    return good > 0;
}

bool rv_read_gpu(r600vk *rv, uint64_t gpu_addr, void *dst, uint64_t len)
{
    uint64_t off, contig;

    if (rv_vram_off(rv, gpu_addr, &off, &contig) && contig >= len) {
        rv_cpu_sync(rv, off, len);
        rv_flush_range(rv, off, len);
        memcpy(dst, (uint8_t *)rv->host.vram + off, len);
        return true;
    }
    rv_flush_range(rv, rv->host.vram_size + gpu_addr, len);
    return rv->host.read_gpu_mem && rv->host.read_gpu_mem(rv->host.opaque, gpu_addr, dst, len);
}

/* ---- shader cache ---- */

typedef struct reader_ctx {
    r600vk *rv;
    uint64_t base[3];
    struct rv_read *reads;
    uint32_t n, cap;
    uint64_t bytes;
    bool failed;
} reader_ctx;

static const uint32_t *shader_read(void *user, r600isa_prog_id prog, uint32_t off, uint32_t ndw)
{
    reader_ctx *c = user;
    uint32_t *buf;

    if (!c->base[prog] || ndw > 1u << 16 || c->n >= 2048 || c->bytes + ndw * 4ull > (8u << 20)) {
        c->failed = true;        /* bounded: guest shader memory may contain a CF loop / garbage */
        return NULL;
    }
    c->bytes += ndw * 4ull;
    buf = malloc(ndw * 4);
    if (!buf || !rv_read_gpu(c->rv, c->base[prog] + (uint64_t)off * 4, buf, ndw * 4)) {
        rv_log(c->rv, 1, "shader read failed: prog %d gpu addr %#" PRIx64 " (+%u dwords)", (int)prog, c->base[prog] + (uint64_t)off * 4, ndw);
        free(buf);
        c->failed = true;
        return NULL;
    }
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 16;
        c->reads = realloc(c->reads, c->cap * sizeof(*c->reads));
    }
    c->reads[c->n++] = (struct rv_read){ prog, off, ndw, buf };
    return buf;
}

static void shader_free(r600vk *rv, rv_shader *s)
{
    if (!s->used) {
        return;
    }
    for (uint32_t i = 0; i < s->nreads; i++) {
        free(s->reads[i].data);
    }
    free(s->reads);
    if (s->module) {
        vkDestroyShaderModule(rv->dev, s->module, NULL);
    }
    r600isa_output_free(&s->out);
    memset(s, 0, sizeof(*s));
}

static bool shader_valid(r600vk *rv, const rv_shader *s, const uint64_t base[3])
{
    /* one read per program covering all chunks the translator looked at (they are few and close together) */
    for (int prog = 0; prog < 3; prog++) {
        uint32_t lo = UINT32_MAX, hi = 0;
        uint8_t tmp[2048];
        uint8_t *p;
        bool ok;

        for (uint32_t i = 0; i < s->nreads; i++) {
            const struct rv_read *r = &s->reads[i];

            if ((int)r->prog != prog) {
                continue;
            }
            lo = r->off < lo ? r->off : lo;
            hi = r->off + r->ndw > hi ? r->off + r->ndw : hi;
        }
        if (lo == UINT32_MAX) {
            continue;
        }
        if ((hi - lo) * 4ull > (64u << 10)) {
            for (uint32_t i = 0; i < s->nreads; i++) {          /* sparse: per-chunk reads */
                const struct rv_read *r = &s->reads[i];
                uint32_t *q = malloc(r->ndw * 4);
                bool same;

                if (!q || (int)r->prog != prog) {
                    free(q);
                    continue;
                }
                same = rv_read_gpu(rv, base[prog] + (uint64_t)r->off * 4, q, r->ndw * 4) && !memcmp(q, r->data, r->ndw * 4);
                free(q);
                if (!same) {
                    return false;
                }
            }
            continue;
        }
        p = (hi - lo) * 4 <= sizeof(tmp) ? tmp : malloc((hi - lo) * 4);
        if (!p) {
            return false;
        }
        ok = rv_read_gpu(rv, base[prog] + (uint64_t)lo * 4, p, (hi - lo) * 4);
        for (uint32_t i = 0; ok && i < s->nreads; i++) {
            const struct rv_read *r = &s->reads[i];

            if ((int)r->prog == prog && memcmp(p + (uint64_t)(r->off - lo) * 4, r->data, r->ndw * 4)) {
                ok = false;
            }
        }
        if (p != tmp) {
            free(p);
        }
        if (!ok) {
            return false;
        }
    }
    return true;
}

static rv_shader *shader_get(r600vk *rv, const r600isa_key *key, uint64_t main_addr, uint64_t fs_addr,
                             uint64_t copy_addr)
{
    uint64_t base[3] = { main_addr, fs_addr, copy_addr };
    rv_shader *slot = NULL, *lru = NULL;

    for (int i = 0; i < RV_MAX_SHADERS; i++) {
        rv_shader *s = &rv->shaders[i];

        if (!s->used) {
            slot = slot ? slot : s;
            continue;
        }
        if (!lru || s->stamp < lru->stamp) {
            lru = s;
        }
        if (s->addr == main_addr && s->fs_addr == fs_addr && s->copy_addr == copy_addr && !memcmp(&s->key, key, sizeof(*key))) {
            if (shader_valid(rv, s, base)) {
                s->stamp = ++rv->stamp;
                return s->out.words ? s : NULL;
            }
            shader_free(rv, s);
            slot = s;
            break;
        }
    }
    if (!slot) {
        slot = lru;
        shader_free(rv, slot);
    }
    {
        reader_ctx rc = { .rv = rv, .base = { main_addr, fs_addr, copy_addr } };
        r600isa_reader rd = { .read = shader_read, .user = &rc };
        int ret;

        slot->used = true;
        slot->id = ++rv->gen;
        slot->key = *key;
        slot->addr = main_addr;
        slot->fs_addr = fs_addr;
        slot->copy_addr = copy_addr;
        uint64_t t_xl = rv->stats ? rv_now_ns() : 0;

        ret = r600isa_translate(key, &rd, &slot->out);
        if (rv->stats) {
            rv->st_xl_n++;
            rv->st_xl_ns += rv_now_ns() - t_xl;
        }
        {
            const char *dd = getenv("R600_SHADER_DUMP");

            if (dd) {
                r600isa_dump_to_dir(dd, key, &rd);
                slot->dump_hash = r600isa_last_dump_hash;
            }
        }
        if (rv->trace && !ret) {
            char *dis = r600isa_disasm(key->chip, &rd, R600ISA_PROG_MAIN);

            if (key->stage == R600ISA_STAGE_VS && fs_addr) {
                char *fdis = r600isa_disasm(key->chip, &rd, R600ISA_PROG_FETCH);

                if (fdis) {
                    rv_log(rv, 2, "fetch shader @%#" PRIx64 ":\n%s", fs_addr, fdis);
                    free(fdis);
                }
            }

            if (dis) {
                rv_log(rv, 2, "shader %s @%#" PRIx64 " (id %" PRIu64 "):\n%s", key->stage == R600ISA_STAGE_PS ? "PS" : "VS",
                       main_addr, slot->id, dis);
                free(dis);
            }
        }
        slot->reads = rc.reads;
        slot->nreads = rc.n;
        slot->stamp = ++rv->stamp;
        if (ret || !slot->out.words) {
            rv_log(rv, 0, "shader translation failed (stage %d @%#" PRIx64 "): %s", key->stage,
                   main_addr, slot->out.log);
            r600isa_output_free(&slot->out);
            slot->out.words = NULL;     /* keep the entry as a negative cache */
            return NULL;
        }
        if (slot->out.log[0]) {
            rv_log(rv, 1, "shader (stage %d): %s", key->stage, slot->out.log);
        }
        {
            VkShaderModuleCreateInfo ci = {
                .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                .codeSize = slot->out.nwords * 4, .pCode = slot->out.words,
            };
            if (CK_VK(rv, vkCreateShaderModule(rv->dev, &ci, NULL, &slot->module))) {
                return NULL;
            }
        }
        rv->n_shaders++;
    }
    return slot;
}

/* ---- sampler cache ---- */

static VkSamplerAddressMode addr_mode(uint32_t m)
{
    switch (m) {
    case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 2: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 3: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    }
}

static VkSampler sampler_get(r600vk *rv, const uint32_t w[3], bool compare)
{
    VkSamplerCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    uint32_t mag = FLD(w[0], 9, 3), min = FLD(w[0], 12, 3), mip = FLD(w[0], 17, 2);
    uint32_t bc = FLD(w[0], 22, 2), cmp = FLD(w[0], 26, 3);
    int32_t bias = (int32_t)(FLD(w[1], 20, 12) << 20) >> 20;
    rv_sampler *slot = NULL;
    uint32_t cmpflag = compare ? 1 + cmp : 0;

    for (int i = 0; i < RV_MAX_SAMPLERS; i++) {
        rv_sampler *s = &rv->samplers[i];

        if (s->used && s->words[0] == w[0] && s->words[1] == w[1] && s->compare == cmpflag) {
            return s->samp;
        }
        if (!s->used && !slot) {
            slot = s;
        }
    }
    si.magFilter = (mag & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = (min & 3) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = addr_mode(FLD(w[0], 0, 3));
    si.addressModeV = addr_mode(FLD(w[0], 3, 3));
    si.addressModeW = addr_mode(FLD(w[0], 6, 3));
    si.mipLodBias = bias / 64.0f;
    si.minLod = FLD(w[1], 0, 10) / 64.0f;
    si.maxLod = (mip == 0 || RV_ENV("R600VK_NOMIP")) ? 0.25f : FLD(w[1], 10, 10) / 64.0f;
    if (mip == 0) {
        si.minLod = 0;
    }
    si.borderColor = bc == 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK :
                     bc == 2 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    si.compareEnable = compare;
    si.compareOp = (VkCompareOp)cmp;
    si.maxAnisotropy = 1.0f;
    if (!slot) {
        slot = &rv->samplers[0];
        rv_cmd_submit_keep(rv);
        vkDeviceWaitIdle(rv->dev);
        vkDestroySampler(rv->dev, slot->samp, NULL);
    }
    if (CK_VK(rv, vkCreateSampler(rv->dev, &si, NULL, &slot->samp))) {
        return VK_NULL_HANDLE;
    }
    slot->used = true;
    slot->words[0] = w[0];
    slot->words[1] = w[1];
    slot->words[2] = w[2];
    slot->compare = cmpflag;
    return slot->samp;
}

/* ---- primitive decoding ---- */

typedef struct prim_info {
    VkPrimitiveTopology topo;
    bool rect;          /* RECTLIST: geometry-shader emulation */
    int expand;         /* 0 native, 1 quads, 2 quad strip, 3 line loop */
    bool adj;           /* adjacency topology (needs a GS) */
    uint8_t gs_in;      /* GS input primitive class: 0 points 1 lines 2 lines_adj 3 triangles 4 triangles_adj */
} prim_info;

static bool prim_decode(uint32_t pt, prim_info *p)
{
    memset(p, 0, sizeof(*p));
    p->gs_in = 3;
    switch (pt) {
    case R600_PT_POINTLIST: p->topo = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; p->gs_in = 0; break;
    case R600_PT_LINELIST: p->topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; p->gs_in = 1; break;
    case R600_PT_LINESTRIP: p->topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; p->gs_in = 1; break;
    case R600_PT_LINELIST_ADJ: p->topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY; p->adj = true; p->gs_in = 2; break;
    case R600_PT_LINESTRIP_ADJ: p->topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY; p->adj = true; p->gs_in = 2; break;
    case R600_PT_TRILIST_ADJ: p->topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY; p->adj = true; p->gs_in = 4; break;
    case R600_PT_TRISTRIP_ADJ: p->topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY; p->adj = true; p->gs_in = 4; break;
    case R600_PT_TRILIST: p->topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; p->gs_in = 3; break;
    case R600_PT_TRIFAN: case R600_PT_POLYGON: p->topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; break;
    case R600_PT_TRISTRIP: p->topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    case R600_PT_RECTLIST: p->topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; p->rect = true; break;
    case R600_PT_QUADLIST: p->topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; p->expand = 1; break;
    case R600_PT_QUADSTRIP: p->topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; p->expand = 2; break;
    case R600_PT_LINELOOP: p->topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; p->expand = 3; break;
    default: return false;
    }
    return true;
}

/* Build a u32 index list for the draw into the upload arena.  Returns the count (0 on failure). */
static uint32_t build_indices(r600vk *rv, const r600_draw *d, const prim_info *pi, uint32_t *out_first,
                              VkDeviceSize *out_off)
{
    uint32_t n = d->num_indices, cnt = 0;
    uint32_t *src = NULL, *dst;
    uint32_t *idx;
    uint64_t maxout = (uint64_t)n * 3 + 8;       /* QUADSTRIP: 6 indices per 2 vertices */
    void *p;
    uint64_t a;

    (void)out_first;
    if (n > (1u << 24)) {
        rv_log(rv, 0, "draw with %u indices refused", n);
        return 0;
    }
    /* source indices */
    idx = calloc((uint64_t)(n ? n : 1), 4);
    if (!idx) {
        return 0;
    }
    if (d->kind == R600_DRAW_AUTO) {
        for (uint32_t i = 0; i < n; i++) {
            idx[i] = i;
        }
    } else if (d->kind == R600_DRAW_IMMD) {
        if (RV_ENV("R600VK_IMMLOG")) {
            static unsigned nl_;

            if (nl_++ < 60) {
                rv_log(rv, 0, "IMMD n=%u dwords=%u index_size=%u swap=%u first=%08x %08x %08x", n, d->num_imm_indices, d->index_size, d->index_swap,
                       d->imm_indices ? d->imm_indices[0] : 0, d->imm_indices ? d->imm_indices[1] : 0, d->imm_indices ? d->imm_indices[2] : 0);
            }
        }
        if (!d->imm_indices || d->num_imm_indices * (d->index_size == 16 ? 2u : 1u) < n) {
            static unsigned nshort;

            if (nshort++ < 40) {
                rv_log(rv, 0, "IMMD indices short: n=%u dwords=%u size=%u ptr=%d", n, d->num_imm_indices, d->index_size, d->imm_indices != NULL);
            }
        }
        for (uint32_t i = 0; d->imm_indices && i < n && i < d->num_imm_indices * (d->index_size == 16 ? 2u : 1u); i++) {
            idx[i] = d->index_size == 16 ?
                     ((const uint16_t *)d->imm_indices)[i] : d->imm_indices[i];
        }
    } else {
        uint32_t isz = d->index_size == 16 ? 2 : 4;
        uint8_t *raw = malloc((uint64_t)n * isz);

        if (!raw || !rv_read_gpu(rv, d->index_gpu_addr, raw, (uint64_t)n * isz)) {
            free(raw);
            free(idx);
            rv_log(rv, 0, "index buffer %#" PRIx64 " unreadable", d->index_gpu_addr);
            return 0;
        }
        for (uint32_t i = 0; i < n; i++) {
            idx[i] = isz == 2 ? ((uint16_t *)raw)[i] : ((uint32_t *)raw)[i];
        }
        free(raw);
    }
    src = idx;
    a = rv_up_alloc(rv, maxout * 4 + 16, 16, &p);
    if (!a) {
        free(idx);
        return 0;
    }
    dst = p;
    switch (pi->expand) {
    case 1:
        for (uint32_t q = 0; q + 3 < n; q += 4) {
            dst[cnt++] = src[q]; dst[cnt++] = src[q + 1]; dst[cnt++] = src[q + 2];
            dst[cnt++] = src[q]; dst[cnt++] = src[q + 2]; dst[cnt++] = src[q + 3];
        }
        break;
    case 2:
        for (uint32_t q = 0; q + 3 < n; q += 2) {
            dst[cnt++] = src[q]; dst[cnt++] = src[q + 1]; dst[cnt++] = src[q + 3];
            dst[cnt++] = src[q]; dst[cnt++] = src[q + 3]; dst[cnt++] = src[q + 2];
        }
        break;
    case 3:
        for (uint32_t i = 0; i < n; i++) {
            dst[cnt++] = src[i];
        }
        if (n > 1) {
            dst[cnt++] = src[0];
        }
        break;
    default:
        for (uint32_t i = 0; i < n; i++) {
            dst[cnt++] = src[i];
        }
        break;
    }
    free(idx);
    *out_off = a - rv->up_addr;
    return cnt;
}


/* ---- pipelines ---- */

static VkBlendFactor blend_factor(uint32_t f, bool dual)
{
    switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 2: return VK_BLEND_FACTOR_SRC_COLOR;
    case 3: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 5: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_DST_ALPHA;
    case 7: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_DST_COLOR;
    case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 13: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 14: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 15: return dual ? VK_BLEND_FACTOR_SRC1_COLOR : VK_BLEND_FACTOR_ONE;
    case 16: return dual ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR : VK_BLEND_FACTOR_ZERO;
    case 17: return dual ? VK_BLEND_FACTOR_SRC1_ALPHA : VK_BLEND_FACTOR_ONE;
    case 18: return dual ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA : VK_BLEND_FACTOR_ZERO;
    case 19: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 20: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendOp blend_op(uint32_t f)
{
    switch (f) {
    case 0: return VK_BLEND_OP_ADD;
    case 1: return VK_BLEND_OP_SUBTRACT;          /* src - dst */
    case 2: return VK_BLEND_OP_MIN;
    case 3: return VK_BLEND_OP_MAX;
    case 4: return VK_BLEND_OP_REVERSE_SUBTRACT;  /* dst - src */
    default: return VK_BLEND_OP_ADD;
    }
}

static VkStencilOp stencil_op(uint32_t v)
{
    return (VkStencilOp)(v & 7);        /* hw order matches Vulkan's enum values 0..7 */
}

static const uint8_t rop_lut[16] = { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 };

static rv_pipe *pipe_get(r600vk *rv, const rv_pipe_key *key, rv_shader *vs, rv_shader *ps, rv_shader *gs,
                         bool dual)
{
    rv_pipe *slot = NULL, *lru = NULL;
    VkDescriptorSetLayoutBinding lb[2 * R600ISA_MAX_BINDINGS];
    uint32_t nlb = 0;

    for (int i = 0; i < RV_MAX_PIPES; i++) {
        rv_pipe *p = &rv->pipes[i];

        if (p->used && !memcmp(&p->key, key, sizeof(*key))) {
            p->stamp = ++rv->stamp;
            return p;
        }
        if (!p->used) {
            slot = slot ? slot : p;
        } else if (!lru || p->stamp < lru->stamp) {
            lru = p;
        }
    }
    if (!slot) {
        slot = lru;
        rv_cmd_submit_keep(rv);
        vkDeviceWaitIdle(rv->dev);
        vkDestroyPipeline(rv->dev, slot->pipe, NULL);
        vkDestroyPipelineLayout(rv->dev, slot->layout, NULL);
        vkDestroyDescriptorSetLayout(rv->dev, slot->dsl, NULL);
        memset(slot, 0, sizeof(*slot));
    }

    rv_shader *stages[2] = { vs, ps };
    for (int s = 0; s < 2; s++) {
        if (!stages[s]) {
            continue;
        }
        for (uint32_t i = 0; i < stages[s]->out.nbindings; i++) {
            const r600isa_binding *b = &stages[s]->out.bindings[i];
            bool dup = false;

            for (uint32_t k = 0; k < nlb; k++) {
                if (lb[k].binding == b->binding) {
                    lb[k].stageFlags |= s ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
                    dup = true;
                }
            }
            if (dup) {
                continue;
            }
            lb[nlb++] = (VkDescriptorSetLayoutBinding){
                .binding = b->binding,
                .descriptorType = b->kind == R600ISA_BIND_TEXTURE ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE :
                                  VK_DESCRIPTOR_TYPE_SAMPLER,
                .descriptorCount = 1,
                .stageFlags = s ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT,
            };
        }
    }
    VkDescriptorSetLayoutCreateInfo dli = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = nlb, .pBindings = lb,
    };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
                                VK_SHADER_STAGE_GEOMETRY_BIT, 0, 8 };
    VkPipelineLayoutCreateInfo pli = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &slot->dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr,
    };
    if (CK_VK(rv, vkCreateDescriptorSetLayout(rv->dev, &dli, NULL, &slot->dsl)) ||
        CK_VK(rv, vkCreatePipelineLayout(rv->dev, &pli, NULL, &slot->layout))) {
        return NULL;
    }

    VkPipelineShaderStageCreateInfo st[3];
    uint32_t nst = 0;

    st[nst++] = (VkPipelineShaderStageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
        .module = vs->module, .pName = "main" };
    if (key->use_gs || gs) {
        st[nst++] = (VkPipelineShaderStageCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_GEOMETRY_BIT,
            .module = gs ? gs->module : rv->rect_gs, .pName = "main" };
    }
    if (!key->discard) {
        st[nst++] = (VkPipelineShaderStageCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = ps->module, .pName = "main" };
    }

    VkPipelineVertexInputStateCreateInfo vin = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = key->topology,
    };
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .rasterizerDiscardEnable = key->discard, .depthClampEnable = key->depth_clamp, .polygonMode = key->poly_mode, .cullMode = key->cull,
        .frontFace = key->front_cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .depthBiasEnable = key->depth_bias_en, .lineWidth = 1.0f,
    };
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT prov = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT,
        .provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT,
    };
    if (key->prov_last && rv->has_provoking) {
        rs.pNext = &prov;
    }
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    uint32_t dc = key->depth_ctl;
    bool has_stencil = key->depth_fmt == VK_FORMAT_D24_UNORM_S8_UINT;
    VkStencilOpState sf = {
        .failOp = stencil_op(FLD(dc, 11, 3)), .passOp = stencil_op(FLD(dc, 14, 3)),
        .depthFailOp = stencil_op(FLD(dc, 17, 3)), .compareOp = (VkCompareOp)FLD(dc, 8, 3),
    };
    VkStencilOpState sb = sf;
    if (dc & (1u << 7)) {
        sb = (VkStencilOpState){
            .failOp = stencil_op(FLD(dc, 23, 3)), .passOp = stencil_op(FLD(dc, 26, 3)),
            .depthFailOp = stencil_op(FLD(dc, 29, 3)), .compareOp = (VkCompareOp)FLD(dc, 20, 3),
        };
    }
    VkPipelineDepthStencilStateCreateInfo dss = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = key->depth_fmt && (dc & 2) ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = key->depth_fmt && (dc & 4) ? VK_TRUE : VK_FALSE,
        /* EQUAL (second pass after a depth pre-pass) is not bit-exact across differently compiled vertex shaders on a host GPU:
         * accept anything not behind the pre-pass depth instead */
        .depthCompareOp = (FLD(dc, 4, 3) == 2 && RV_ENV("R600VK_EQUAL_AS_ALWAYS")) ? VK_COMPARE_OP_ALWAYS :
                          (FLD(dc, 4, 3) == 2 && RV_ENV("R600VK_EQUAL_AS_LEQUAL")) ? VK_COMPARE_OP_LESS_OR_EQUAL : (VkCompareOp)FLD(dc, 4, 3),
        .stencilTestEnable = has_stencil && (dc & 1) ? VK_TRUE : VK_FALSE,
        .front = sf, .back = sb, .maxDepthBounds = 1.0f,
    };
    VkPipelineColorBlendAttachmentState cba[8];
    for (uint32_t i = 0; i < key->nrt; i++) {
        uint32_t cw = key->blend[i][0], aw = key->blend[i][1];

        cba[i] = (VkPipelineColorBlendAttachmentState){ .colorWriteMask = key->rt_mask[i] };
        if (key->blend_en[i]) {
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(FLD(cw, 0, 5), dual);
            cba[i].colorBlendOp = blend_op(FLD(cw, 5, 3));
            cba[i].dstColorBlendFactor = blend_factor(FLD(cw, 8, 5), dual);
            cba[i].srcAlphaBlendFactor = blend_factor(FLD(aw, 16, 5), dual);
            cba[i].alphaBlendOp = blend_op(FLD(aw, 21, 3));
            cba[i].dstAlphaBlendFactor = blend_factor(FLD(aw, 24, 5), dual);
        }
    }
    VkPipelineColorBlendStateCreateInfo cbs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .logicOpEnable = key->logic_op != 0xff, .logicOp = key->logic_op != 0xff ? key->logic_op : 0,
        .attachmentCount = key->nrt, .pAttachments = cba,
    };
    VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_LINE_WIDTH,
    };
    VkPipelineDynamicStateCreateInfo dsi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = sizeof(dyn) / sizeof(dyn[0]), .pDynamicStates = dyn,
    };
    VkFormat cfmts[8];
    for (uint32_t i = 0; i < key->nrt; i++) {
        cfmts[i] = key->rt_fmt[i];
    }
    VkPipelineRenderingCreateInfo ri = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = key->nrt,
        .pColorAttachmentFormats = cfmts, .depthAttachmentFormat = key->depth_fmt,
        .stencilAttachmentFormat = has_stencil ? key->depth_fmt : VK_FORMAT_UNDEFINED,
    };
    VkGraphicsPipelineCreateInfo gp = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
        .stageCount = nst, .pStages = st, .pVertexInputState = &vin, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pDepthStencilState = &dss, .pColorBlendState = &cbs, .pDynamicState = &dsi, .layout = slot->layout,
    };
    uint64_t t_gp = rv->stats ? rv_now_ns() : 0;
    VkResult gpr = vkCreateGraphicsPipelines(rv->dev, VK_NULL_HANDLE, 1, &gp, NULL, &slot->pipe);

    if (rv->stats) {
        rv->st_pipe_n++;
        rv->st_pipe_ns += rv_now_ns() - t_gp;
    }
    if (CK_VK(rv, gpr)) {
        vkDestroyPipelineLayout(rv->dev, slot->layout, NULL);
        vkDestroyDescriptorSetLayout(rv->dev, slot->dsl, NULL);
        memset(slot, 0, sizeof(*slot));
        return NULL;
    }
    slot->used = true;
    slot->key = *key;
    slot->stamp = ++rv->stamp;
    rv->n_pipes++;
    return slot;
}

void rv_draw_destroy(r600vk *rv)
{
    for (int i = 0; i < RV_MAX_PIPES; i++) {
        rv_pipe *p = &rv->pipes[i];

        if (p->used) {
            vkDestroyPipeline(rv->dev, p->pipe, NULL);
            vkDestroyPipelineLayout(rv->dev, p->layout, NULL);
            vkDestroyDescriptorSetLayout(rv->dev, p->dsl, NULL);
        }
    }
    memset(rv->pipes, 0, sizeof(rv->pipes));
    for (int i = 0; i < RV_MAX_SHADERS; i++) {
        shader_free(rv, &rv->shaders[i]);
    }
    for (int i = 0; i < RV_MAX_SAMPLERS; i++) {
        if (rv->samplers[i].used) {
            vkDestroySampler(rv->dev, rv->samplers[i].samp, NULL);
        }
    }
    memset(rv->samplers, 0, sizeof(rv->samplers));
    if (rv->rect_gs) {
        vkDestroyShaderModule(rv->dev, rv->rect_gs, NULL);
        rv->rect_gs = VK_NULL_HANDLE;
    }
}


/* ---- per-draw helpers ---- */

typedef struct tex_view { rv_surf *s; } tex_view;

static VkComponentSwizzle swz_map(uint32_t sel, VkComponentSwizzle ident)
{
    switch (sel) {
    case 0: return VK_COMPONENT_SWIZZLE_R;
    case 1: return VK_COMPONENT_SWIZZLE_G;
    case 2: return VK_COMPONENT_SWIZZLE_B;
    case 3: return VK_COMPONENT_SWIZZLE_A;
    case 4: return VK_COMPONENT_SWIZZLE_ZERO;
    case 5: return VK_COMPONENT_SWIZZLE_ONE;
    default: return ident;
    }
}

static r600isa_tex_dim tex_dim_of(const uint32_t *res)
{
    if (FLD(res[6], 30, 2) != 2) {
        return R600ISA_DIM_NONE;
    }
    switch (FLD(res[0], 0, 3)) {
    case 0: return R600ISA_DIM_1D;
    case 1: return R600ISA_DIM_2D;
    case 2: return R600ISA_DIM_3D;
    case 3: return R600ISA_DIM_CUBE;
    case 4: return R600ISA_DIM_1D_ARRAY;
    case 5: return R600ISA_DIM_2D_ARRAY;
    case 6:
    case 7:                 /* MSAA / reserved (Apple leaves junk in unused slots): sampled as plain 2D */
        return R600ISA_DIM_2D;
    default: return R600ISA_DIM_NONE;
    }
}

static void fill_tex_keys(r600isa_key *key, const r600_draw *d, uint32_t first)
{
    for (uint32_t i = 0; i < R600ISA_MAX_TEX; i++) {
        const uint32_t *res = r600_res_c(d, first + i);
        uint32_t nf = FLD(res[4], 8, 2), sgn = FLD(res[4], 0, 2);

        key->tex[i].dim = tex_dim_of(res);
        key->tex[i].type = nf == 1 ? (sgn == 1 ? R600ISA_TEXT_SINT : R600ISA_TEXT_UINT) : R600ISA_TEXT_FLOAT;
        key->tex[i].depth = false;
        if (FLD(res[6], 30, 2) == 3) {
            key->tex[i].dim = R600ISA_DIM_BUFFER;
            key->tex[i].buf_fmt = FLD(res[2], 20, 6) | FLD(res[2], 26, 2) << 6 | FLD(res[2], 28, 1) << 8 |
                                  FLD(res[2], 29, 1) << 9 | FLD(res[2], 30, 2) << 10;
        }
    }
}

/* Make a GPU-visible buffer address for [gpu_addr, +size): VRAM directly, otherwise an arena copy. */
static uint64_t resolve_buffer_ex(r600vk *rv, uint64_t gpu_addr, uint64_t size, uint64_t snap_max, uint32_t *eff_size)
{
    uint64_t off, contig;
    void *p;
    uint64_t a;

    if (rv_vram_off(rv, gpu_addr, &off, &contig)) {
        if (size > contig) {
            size = contig;
        }
        rv_cpu_sync(rv, off, size);
        rv_flush_range(rv, off, size);
        if (size > snap_max) {
            /* huge VRAM buffers are read in place when the (batched) draw executes (hazard: CPU rewrites) */
            *eff_size = size > UINT32_MAX ? UINT32_MAX : (uint32_t)size;
            return rv->vram_addr + off;
        }
        /* small buffers (constants, immediate vertex data): snapshot now, the guest may rewrite them */
        a = rv_up_alloc(rv, size, 256, &p);
        if (!a) {
            *eff_size = 0;
            return 0;
        }
        memcpy(p, (uint8_t *)rv->host.vram + off, size);
        *eff_size = (uint32_t)size;
        return a;
    }
    if (size > (48u << 20)) {
        rv_log(rv, 1, "GART buffer %#" PRIx64 " of %" PRIu64 " bytes truncated to 48 MiB", gpu_addr, size);
        size = 48u << 20;
    }
    a = rv_up_alloc(rv, size, 256, &p);
    if (!a || !rv->host.read_gpu_mem ||
        !rv->host.read_gpu_mem(rv->host.opaque, gpu_addr, p, size)) {
        *eff_size = 0;
        return 0;
    }
    *eff_size = size;
    return a;
}

static uint64_t resolve_buffer(r600vk *rv, uint64_t gpu_addr, uint64_t size, uint32_t *eff_size)
{
    return resolve_buffer_ex(rv, gpu_addr, size, 16u << 10, eff_size);
}

/* Upper bound of the vertex ids a draw can fetch (+1), 0 = unknown.  Lets large dynamic vertex buffers be snapshotted
 * for just the bytes the draw uses: the guest rewrites such buffers right after the draw, but ours executes batched. */
static uint64_t draw_vertex_bound(r600vk *rv, const r600_draw *d)
{
    uint64_t maxi = 0, mini = UINT64_MAX;
    int64_t base = (int32_t)DCTX(d, R_VGT_INDX_OFFSET);
    uint32_t n = d->num_indices;

    rv->cur_vmin = 0;
    if (n > (1u << 22)) {
        return 0;
    }
    if (d->kind == R600_DRAW_AUTO) {
        maxi = n ? n - 1 : 0;
        mini = 0;
    } else if (d->kind == R600_DRAW_IMMD) {
        if (!d->imm_indices) {
            return 0;
        }
        for (uint32_t i = 0; i < n && i < d->num_imm_indices * (d->index_size == 16 ? 2u : 1u); i++) {
            uint64_t v = d->index_size == 16 ? ((const uint16_t *)d->imm_indices)[i] : d->imm_indices[i];

            maxi = v > maxi ? v : maxi;
            mini = v < mini ? v : mini;
        }
    } else {
        uint32_t isz = d->index_size == 16 ? 2 : 4;
        uint8_t *raw = malloc((uint64_t)(n ? n : 1) * isz);

        if (!raw || !rv_read_gpu(rv, d->index_gpu_addr, raw, (uint64_t)n * isz)) {
            free(raw);
            return 0;
        }
        for (uint32_t i = 0; i < n; i++) {
            uint64_t v = isz == 2 ? ((uint16_t *)raw)[i] : ((uint32_t *)raw)[i];

            maxi = v > maxi ? v : maxi;
            mini = v < mini ? v : mini;
        }
        free(raw);
    }
    if (d->num_instances > maxi + 1) {
        maxi = d->num_instances - 1;        /* per-instance streams are indexed by the instance id */
    }
    if (d->num_instances <= 1 && mini != UINT64_MAX && !RV_ENV("R600VK_NO_VMIN")) {
        /* only vertices [min, max] are fetched: the snapshot can skip the leading bytes (address is biased below) */
        rv->cur_vmin = (uint64_t)(base < 0 ? 0 : base) + mini;
    }
    return (uint64_t)(base < 0 ? 0 : base) + maxi + 1;
}

static void fill_stage_drawinfo(r600vk *rv, const r600_draw *d, r600_drawinfo_stage *st, int stage)
{
    uint32_t cache_reg = stage == R600_STAGE_PS ? R_SQ_ALU_CONST_CACHE_PS_0 :
                         stage == R600_STAGE_GS ? 0x289c0u : R_SQ_ALU_CONST_CACHE_VS_0;
    uint32_t size_reg = stage == R600_STAGE_PS ? R_SQ_ALU_CONST_BUFFER_SIZE_PS_0 :
                        stage == R600_STAGE_GS ? 0x281c0u : R_SQ_ALU_CONST_BUFFER_SIZE_VS_0;
    uint32_t first = stage == R600_STAGE_PS ? R600_RES_PS_FIRST :
                     stage == R600_STAGE_GS ? R600_RES_GS_FIRST : R600_RES_VS_FIRST;

    if (stage <= R600_STAGE_VS) {
        memcpy(st->cfile, d->alu_const[stage], sizeof(st->cfile));
    }
    for (int i = 0; i < R600_NUM_KCACHE_BUFS; i++) {
        uint64_t base = (uint64_t)DCTX(d, cache_reg + 4 * i) << 8;
        uint32_t sz16 = FLD(DCTX(d, size_reg + 4 * i), 0, 9);
        uint32_t eff;

        if (!sz16 || !base) {
            continue;
        }
        st->kcache[i].addr = resolve_buffer_ex(rv, base, (uint64_t)sz16 * 256, 1u << 20, &eff);   /* size reg is in 256-byte units */
        st->kcache[i].size = st->kcache[i].addr ? eff : 0;
    }
    for (int i = 0; i < 16; i++) {
        const uint32_t *res = r600_res_c(d, first + i);
        uint32_t eff;

        if (stage == R600_STAGE_VS) {
            /* Fetch-shader buffers live in the FS resource block (320+n); VS 160+n are constant-buffer views
             * (Mesa) - EXA-style inline VS fetches use 160+n directly. */
            const uint32_t *fs = r600_res_c(d, R600_RES_FS_FIRST + i);

            if (FLD(fs[6], 30, 2) == 3) {
                res = fs;
            }
        }
        if (FLD(res[6], 30, 2) != 3) {
            continue;
        }
        uint64_t base = res[0] | ((uint64_t)FLD(res[2], 0, 8) << 32);
        uint64_t size = (uint64_t)res[1] + 1;

        {
            uint32_t stride = FLD(res[2], 8, 11);
            /* only attribute buffers fetched by the fetch shader (indexed by vertex/instance id) are bounded by the
             * draw's vertex range; everything else (pixel-shader / by-index fetches) can address the whole buffer */
            uint64_t need = (stage == R600_STAGE_VS && res != r600_res_c(d, first + i) ) && rv->cur_vbound && stride ?
                            rv->cur_vbound * stride : 0;
            uint64_t skip = need && rv->cur_vmin ? rv->cur_vmin * stride : 0;

            if (need && need < size) {
                size = need;
            }
            if (skip && skip + 16 < size) {
                /* snapshot [skip, need) only; the address is biased so that vertex v still lands at addr + v*stride */
                st->vtx[i].addr = resolve_buffer_ex(rv, base + skip, size - skip, need ? (4u << 20) : (16u << 10), &eff);
                if (st->vtx[i].addr) {
                    st->vtx[i].addr -= skip;
                    eff += (uint32_t)skip;
                }
            } else {
                st->vtx[i].addr = resolve_buffer_ex(rv, base, size, need ? (4u << 20) : (16u << 10), &eff);
            }
        }
        st->vtx[i].size = st->vtx[i].addr ? eff : 0;
        st->vtx[i].stride = FLD(res[2], 8, 11);
        st->vtx_fmt[i] = FLD(res[2], 20, 6) | FLD(res[2], 26, 2) << 6 | FLD(res[2], 28, 1) << 8 |
                         FLD(res[2], 29, 1) << 9 | FLD(res[2], 30, 2) << 10;
    }
    for (int u = 0; u < 16; u++) {
        const uint32_t *res = r600_res_c(d, first + 18 + u);
        uint32_t eff;

        if (FLD(res[6], 30, 2) != 3) {
            continue;
        }
        {
            uint64_t sz2 = (uint64_t)res[1] + 1;
            uint32_t stride2 = FLD(res[2], 8, 11);
            uint64_t need2 = 0;     /* texture-buffer style resources: unbounded */
            (void)stride2;

            if (need2 && need2 < sz2) {
                sz2 = need2;
            }
            st->vtx[16 + u].addr = resolve_buffer_ex(rv, res[0] | ((uint64_t)FLD(res[2], 0, 8) << 32), sz2,
                                                     need2 ? (4u << 20) : (16u << 10), &eff);
        }
        st->vtx[16 + u].size = st->vtx[16 + u].addr ? eff : 0;
        st->vtx[16 + u].stride = FLD(res[2], 8, 11);
        st->vtx_fmt[16 + u] = FLD(res[2], 20, 6) | FLD(res[2], 26, 2) << 6 | FLD(res[2], 28, 1) << 8 |
                              FLD(res[2], 29, 1) << 9 | FLD(res[2], 30, 2) << 10;
    }
    if (stage <= R600_STAGE_VS) {
        for (int i = 0; i < 32; i++) {
            /* loop const: SQ_LOOP_CONST: count[7:0], init[19:12]... as count, init, inc */
            uint32_t w = d->loop_const[stage][i];

            st->loop_const[i][0] = FLD(w, 0, 8);
            st->loop_const[i][1] = FLD(w, 8, 8);
            st->loop_const[i][2] = (int32_t)(FLD(w, 16, 8) << 24) >> 24;
        }
    }
    st->bool_const = d->bool_const[stage];
}

typedef struct rect { int32_t x0, y0, x1, y1; } rect;

static rect rect_isect(rect a, rect b)
{
    rect r = { a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0,
               a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1 };
    if (r.x1 < r.x0) {
        r.x1 = r.x0;
    }
    if (r.y1 < r.y0) {
        r.y1 = r.y0;
    }
    return r;
}

static int32_t s15(uint32_t v)
{
    return (int32_t)(v << 17) >> 17;
}

/* scissor register pair -> rect; unset (0,0,0,0) = unlimited */
static rect reg_rect(uint32_t tl, uint32_t br, int32_t wox, int32_t woy, bool use_offset)
{
    /* Apple writes e.g. TL=0xc0000000 / BR=0x2000e000 (bits above the 14-bit magnitude set): the top-left value
     * -16384 means "unclipped" and a negative bottom-right is really the low 14 bits (0x6000 -> 0x2000). */
    int32_t tx = s15(FLD(tl, 0, 15)), ty = s15(FLD(tl, 16, 15)), bx = s15(FLD(br, 0, 15)), by = s15(FLD(br, 16, 15));
    rect r;

    tx = tx <= -16384 ? -32768 : tx;
    ty = ty <= -16384 ? -32768 : ty;
    bx = bx < 0 ? (int32_t)(FLD(br, 0, 14)) : bx;
    by = by < 0 ? (int32_t)(FLD(br, 16, 14)) : by;
    r = (rect){ tx, ty, bx, by };

    if (!tl && !br) {
        return (rect){ -32768, -32768, 32767, 32767 };
    }
    if (use_offset) {
        r.x0 += wox; r.x1 += wox; r.y0 += woy; r.y1 += woy;
    }
    return r;
}

/* 1x1 transparent-black stand-in for an invalid/unsupported/unreadable texture descriptor, so the draw
 * still runs (Apple binds junk descriptors to slots a shader may declare but not meaningfully sample). */
static int dummy_texture(r600vk *rv, rv_surf **out)
{
    static const uint32_t zero[8];
    rv_surf_req rq;

    memset(&rq, 0, sizeof(rq));
    rq.key.off = rv->host.vram_size + (1ull << 44);
    rq.key.w = 1;
    rq.key.h = 1;
    rq.key.pitch_px = 8;
    rq.key.bpp = 4;
    rq.key.array_mode = R600_ARRAY_LINEAR_ALIGNED;
    rq.key.vkfmt = VK_FORMAT_R8G8B8A8_UNORM;
    rq.key.pack = RV_PACK_RAW;
    rq.key.swz[0] = VK_COMPONENT_SWIZZLE_R;
    rq.key.swz[1] = VK_COMPONENT_SWIZZLE_G;
    rq.key.swz[2] = VK_COMPONENT_SWIZZLE_B;
    rq.key.swz[3] = VK_COMPONENT_SWIZZLE_A;
    rq.src_override = (const uint8_t *)zero;
    *out = rv_surf_acquire(rv, &rq);
    return *out ? 0 : -1;
}

static int get_texture_real(r600vk *rv, const r600_draw *d, uint32_t res_id, rv_surf **out, bool *tmp);

static int get_texture(r600vk *rv, const r600_draw *d, uint32_t res_id, rv_surf **out, bool *tmp)
{
    if ((!RV_ENV("R600VK_TEXKILL") || !((strtoul(RV_ENV("R600VK_TEXKILL"), NULL, 0) >> (res_id % 16)) & 1)) && get_texture_real(rv, d, res_id, out, tmp) == 0) {
        return 0;
    }
    *tmp = false;
    rv_log(rv, 1, "texture resource %u (w0=%#x w1=%#x w2=%#x) unusable: binding a transparent dummy", res_id,
           r600_res_c(d, res_id)[0], r600_res_c(d, res_id)[1], r600_res_c(d, res_id)[2]);
    return dummy_texture(rv, out);
}


/* ---- S3TC / RGTC (BC1..BC5) textures: decoded to RGBA8 on the CPU (level 0 only), cached like any texture ---- */

static void bc_color_block(const uint8_t *b, uint8_t px[16][4], bool dxt1)
{
    uint16_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
    uint8_t col[4][4];
    uint32_t idx = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;

    for (int i = 0; i < 2; i++) {
        uint16_t c = i ? c1 : c0;
        uint8_t r5 = (c >> 11) & 31, g6 = (c >> 5) & 63, b5 = c & 31;

        col[i][0] = r5 << 3 | r5 >> 2; col[i][1] = g6 << 2 | g6 >> 4; col[i][2] = b5 << 3 | b5 >> 2; col[i][3] = 255;
    }
    if (c0 > c1 || !dxt1) {
        for (int k = 0; k < 3; k++) {
            col[2][k] = (2 * col[0][k] + col[1][k]) / 3;
            col[3][k] = (col[0][k] + 2 * col[1][k]) / 3;
        }
        col[2][3] = col[3][3] = 255;
    } else {
        for (int k = 0; k < 3; k++) {
            col[2][k] = (col[0][k] + col[1][k]) / 2;
        }
        col[2][3] = 255;
        col[3][0] = col[3][1] = col[3][2] = col[3][3] = 0;
    }
    for (int i = 0; i < 16; i++) {
        memcpy(px[i], col[(idx >> (2 * i)) & 3], 4);
    }
}

static void bc_alpha_block(const uint8_t *b, uint8_t out[16])
{
    uint8_t a[8];
    uint64_t bits = 0;

    for (int i = 0; i < 6; i++) {
        bits |= (uint64_t)b[2 + i] << (8 * i);
    }
    a[0] = b[0]; a[1] = b[1];
    if (a[0] > a[1]) {
        for (int i = 1; i < 7; i++) {
            a[1 + i] = ((7 - i) * a[0] + i * a[1]) / 7;
        }
    } else {
        for (int i = 1; i < 5; i++) {
            a[1 + i] = ((5 - i) * a[0] + i * a[1]) / 5;
        }
        a[6] = 0; a[7] = 255;
    }
    for (int i = 0; i < 16; i++) {
        out[i] = a[(bits >> (3 * i)) & 7];
    }
}

static void bc_decode_level(r600vk *rv, uint32_t hw, const uint8_t *vbase, const r600vk_surface *sd, uint32_t w, uint32_t h,
                            uint8_t *dst, uint32_t dpitch)
{
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;

    for (uint32_t by = 0; by < bh; by++) {
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t *blk = vbase + r600_surface_offset(&rv->cfg, sd, bx, by);
            uint8_t px[16][4];

            memset(px, 0, sizeof(px));
            switch (hw) {
            case 49:
                bc_color_block(blk, px, true);
                break;
            case 50:
                bc_color_block(blk + 8, px, false);
                for (int i = 0; i < 16; i++) {
                    uint8_t a4 = (blk[i >> 1] >> ((i & 1) * 4)) & 15;

                    px[i][3] = a4 << 4 | a4;
                }
                break;
            case 51: {
                uint8_t al[16];

                bc_color_block(blk + 8, px, false);
                bc_alpha_block(blk, al);
                for (int i = 0; i < 16; i++) {
                    px[i][3] = al[i];
                }
                break;
            }
            case 52: {
                uint8_t al[16];

                bc_alpha_block(blk, al);
                for (int i = 0; i < 16; i++) {
                    px[i][0] = al[i]; px[i][3] = 255;
                }
                break;
            }
            default: {
                uint8_t r_[16], g_[16];

                bc_alpha_block(blk, r_);
                bc_alpha_block(blk + 8, g_);
                for (int i = 0; i < 16; i++) {
                    px[i][0] = r_[i]; px[i][1] = g_[i]; px[i][3] = 255;
                }
                break;
            }
            }
            for (int i = 0; i < 16; i++) {
                uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);

                if (x < w && y < h) {
                    memcpy(dst + (uint64_t)y * dpitch * 4 + (uint64_t)x * 4, px[i], 4);
                }
            }
        }
    }
}

static int get_texture_bc(r600vk *rv, const r600_draw *d, const uint32_t *res, uint32_t hw, rv_surf **out)
{
    uint32_t w = FLD(res[0], 19, 13) + 1, h = FLD(res[1], 0, 13) + 1;
    uint32_t pitch = (FLD(res[0], 8, 11) + 1) * 8, mode = FLD(res[0], 3, 4), dim = FLD(res[0], 0, 3);
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, pb = pitch / 4 < bw ? bw : pitch / 4;
    uint32_t bs = (hw == 49 || hw == 52) ? 8 : 16;
    uint32_t layers = dim == 3 ? 6 : 1, opitch = (w + 63) & ~63u, nlev = 1;
    uint64_t base = (uint64_t)res[2] << 8, off, bytes = 0;
    rv_surf_req rq;
    uint8_t *rgba = NULL;
    rv_level lve[RV_MAX_LEVELS], lvr[RV_MAX_LEVELS];
    rv_surf_key ek, rk;
    uint64_t rgba_bytes;
    uint32_t mip_delta_e = 0;
    bool native = false;

    (void)d;
    if ((dim != 1 && dim != 3) || mode > 4 || w * (uint64_t)h > (16u << 20) || !rv_vram_off(rv, base, &off, NULL)) {
        return -1;
    }
    if (dim == 1) {
        uint32_t base_lvl = FLD(res[4], 28, 4), last_lvl = FLD(res[5], 0, 4), maxdim = w > h ? w : h, nmax = 1;

        while ((maxdim >> nmax) && nmax < 15) {
            nmax++;
        }
        if (last_lvl > base_lvl && res[3] && res[3] != res[2]) {
            nlev = last_lvl - base_lvl + 1 < nmax ? last_lvl - base_lvl + 1 : nmax;
            mip_delta_e = (uint32_t)(((uint64_t)res[3] << 8) - base);
        }
    }
    memset(&ek, 0, sizeof(ek));
    ek.w = bw; ek.h = bh; ek.pitch_px = pb; ek.bpp = bs; ek.array_mode = mode; ek.layers = layers > 1 ? layers : 0;
    ek.levels = nlev; ek.vtype = layers > 1 ? 4 : 0; ek.mip_delta = mip_delta_e;
    if (rv_mip_layout(rv, &ek, lve) < (int)nlev) {
        return -1;
    }
    for (uint32_t l = 0; l < nlev; l++) {
        uint64_t e = (l == 0 ? 0 : (uint64_t)mip_delta_e + lve[l].off - lve[1].off) + lve[l].size;

        bytes = e > bytes ? e : bytes;
    }
    if (off + bytes > rv->host.vram_size) {
        return -1;
    }
    memset(&rk, 0, sizeof(rk));
    rk.w = w; rk.h = h; rk.pitch_px = opitch; rk.bpp = 4; rk.layers = layers > 1 ? layers : 0; rk.vtype = layers > 1 ? 4 : 0;
    rk.levels = nlev;
    if (nlev > 1) {
        rv_level tmp[RV_MAX_LEVELS];

        if (rv_mip_layout(rv, &rk, tmp) < (int)nlev) {
            return -1;
        }
        rk.mip_delta = (uint32_t)tmp[1].off;        /* level l then sits at lvr[l].off in the decoded buffer */
    }
    if (rv_mip_layout(rv, &rk, lvr) < (int)nlev) {
        return -1;
    }
    rgba_bytes = 0;
    for (uint32_t l = 0; l < nlev; l++) {
        rgba_bytes = lvr[l].off + lvr[l].size > rgba_bytes ? lvr[l].off + lvr[l].size : rgba_bytes;
    }
    memset(&rq, 0, sizeof(rq));
    rq.key = rk;
    rq.key.off = off;
    rq.key.vkfmt = FLD(res[4], 11, 1) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    rq.key.flags = RV_SURF_BCDEC | (hw << 10);
    rq.key.src_bytes = bytes;
    if (!RV_ENV("R600VK_BC_CPU")) {
        static const VkFormat bcu[5] = { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK,
                                         VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_BC5_UNORM_BLOCK };
        static const VkFormat bcs[5] = { VK_FORMAT_BC1_RGBA_SRGB_BLOCK, VK_FORMAT_BC2_SRGB_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK,
                                         VK_FORMAT_BC4_UNORM_BLOCK, VK_FORMAT_BC5_UNORM_BLOCK };
        VkFormat bf = FLD(res[4], 11, 1) ? bcs[hw - 49] : bcu[hw - 49];
        VkFormatProperties fp;

        vkGetPhysicalDeviceFormatProperties(rv->phys, bf, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) {
            native = true;
            rq.key.vkfmt = bf;
            rq.key.flags = RV_SURF_BCNATIVE | (hw << 10);
            rq.key.w = w; rq.key.h = h; rq.key.bpp = bs; rq.key.pitch_px = (w + 3) & ~3u;
        }
    }
    for (int c = 0; c < 4; c++) {
        static const VkComponentSwizzle ident[4] = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                                                     VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A };
        rq.key.swz[c] = swz_map(FLD(res[4], 16 + 3 * c, 3), ident[c]);
    }
    rv_cpu_sync(rv, off, bytes);
    rv_flush_range(rv, off, bytes);
    {
        /* content fingerprint (sampled): textures replaced in place without a dirty notification get a new key */
        uint64_t hsh = 0x9e3779b97f4a7c15ull;
        const uint8_t *vb = (const uint8_t *)rv->host.vram + off;
        uint64_t step = bytes / 512 & ~7ull;

        step = step ? step : 8;
        for (uint64_t o = 0; o + 8 <= bytes; o += step) {
            uint64_t v;

            memcpy(&v, vb + o, 8);
            hsh = (hsh ^ v) * 0xff51afd7ed558ccdull;
            hsh ^= hsh >> 29;
        }
        rq.key.tag = hsh;
    }
    if (rv_surf_cached_valid(rv, &rq.key)) {
        static const uint8_t none[4] = { 0 };

        rq.src_override = none;
        *out = rv_surf_acquire(rv, &rq);
        return *out ? 0 : -1;
    }
    if (RV_ENV("R600VK_BCLOG")) {
        static unsigned nlog;

        if (nlog++ < 3000) {
            rv_log(rv, 0, "BCDECODE off=%#" PRIx64 " %ux%u f%u l%u layers %u tag=%#" PRIx64 " nsurf-valid=%d", off, w, h, hw, nlev, layers, rq.key.tag, 0);
        }
    }
    if (native) {
        uint64_t tot = 0, po = 0;
        uint8_t *pk;

        for (uint32_t l = 0; l < nlev; l++) {
            uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;

            tot += (uint64_t)((lw + 3) / 4) * ((lh + 3) / 4) * bs * layers;
        }
        pk = malloc(tot);
        if (!pk) {
            return -1;
        }
        for (uint32_t l = 0; l < nlev; l++) {
            uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1, nbx = (lw + 3) / 4, nby = (lh + 3) / 4;
            r600vk_surface sd;

            memset(&sd, 0, sizeof(sd));
            sd.width = lve[l].pitch_px; sd.height = lve[l].nblk_y; sd.pitch_px = lve[l].pitch_px; sd.bpp = bs;
            sd.array_mode = lve[l].mode;
            for (uint32_t f = 0; f < layers; f++) {
                uint64_t soff = (l == 0 ? 0 : (uint64_t)mip_delta_e + lve[l].off - lve[1].off) + (uint64_t)f * lve[0].slice_size;
                const uint8_t *vb = (const uint8_t *)rv->host.vram + off + soff;

                for (uint32_t by = 0; by < nby; by++) {
                    for (uint32_t bx = 0; bx < nbx; bx++) {
                        memcpy(pk + po, vb + r600_surface_offset(&rv->cfg, &sd, bx, by), bs);
                        po += bs;
                    }
                }
            }
        }
        rq.src_override = pk;
        *out = rv_surf_acquire(rv, &rq);
        free(pk);
        return *out ? 0 : -1;
    }
    rgba = calloc(1, rgba_bytes);
    if (!rgba) {
        return -1;
    }
    for (uint32_t f = 0; f < layers; f++) {
        for (uint32_t l = 0; l < nlev; l++) {
            uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
            uint64_t soff = (l == 0 ? 0 : (uint64_t)mip_delta_e + lve[l].off - lve[1].off) + (uint64_t)f * lve[0].slice_size;
            r600vk_surface sd;

            memset(&sd, 0, sizeof(sd));
            sd.width = lve[l].pitch_px; sd.height = lve[l].nblk_y; sd.pitch_px = lve[l].pitch_px; sd.bpp = bs;
            sd.array_mode = lve[l].mode;
            bc_decode_level(rv, hw, (const uint8_t *)rv->host.vram + off + soff, &sd, lw, lh,
                            rgba + lvr[l].off + (uint64_t)f * lvr[l].slice_size, lvr[l].pitch_px);
        }
    }
    if (RV_ENV("R600VK_DUMP_BC")) {
        static unsigned nbc;

        if (nbc < 60 && (layers > 1 || !RV_ENV("R600VK_DUMP_BC_CUBE"))) {
            char pth[512];
            FILE *pf;

            snprintf(pth, sizeof(pth), "%s/bc%02u_%ux%u_f%u_m%u_p%u_l%u.ppm", RV_ENV("R600VK_DUMP_BC"), nbc++, w, h, hw, mode, pitch, nlev);
            pf = fopen(pth, "wb");
            if (pf) {
                fprintf(pf, "P6\n%u %u\n255\n", w, h * layers);
                for (uint32_t fc = 0; fc < layers; fc++) {
                    for (uint32_t y = 0; y < h; y++) {
                        for (uint32_t x = 0; x < w; x++) {
                            fwrite(rgba + (uint64_t)fc * lvr[0].slice_size + ((uint64_t)y * lvr[0].pitch_px + x) * 4, 1, 3, pf);
                        }
                    }
                }
                fclose(pf);
            }
        }
    }
    rq.src_override = rgba;
    *out = rv_surf_acquire(rv, &rq);
    free(rgba);
    return *out ? 0 : -1;
}

static int get_texture_real(r600vk *rv, const r600_draw *d, uint32_t res_id, rv_surf **out, bool *tmp)
{
    const uint32_t *res = r600_res_c(d, res_id);
    rv_surf_req rq;
    rv_fmt f;
    uint64_t off, base = (uint64_t)res[2] << 8;
    uint32_t w = FLD(res[0], 19, 13) + 1, h = FLD(res[1], 0, 13) + 1;
    uint32_t pitch = (FLD(res[0], 8, 11) + 1) * 8;
    uint32_t dim = FLD(res[0], 0, 3);

    *tmp = false;
    rv->cur_tex_vscale = 1.0f;
    if (dim == 6 || dim == 7) {
        dim = 1;                        /* 2D MSAA / reserved: sampled as plain single-sample 2D (LD/resolve copies) */
    }
    if (FLD(res[6], 30, 2) != 2 || dim > 5) {
        return -1;                      /* MSAA / reserved: caller substitutes a dummy */
    }
    if (FLD(res[1], 26, 6) >= 49 && FLD(res[1], 26, 6) <= 53) {
        return get_texture_bc(rv, d, res, FLD(res[1], 26, 6), out);
    }
    if (!rv_tex_format(FLD(res[1], 26, 6), FLD(res[4], 8, 2), FLD(res[4], 0, 2) == 1,
                       FLD(res[4], 11, 1), &f)) {
        rv_log(rv, 1, "unsupported texture format %u (num %u)", FLD(res[1], 26, 6), FLD(res[4], 8, 2));
        return -1;
    }
    memset(&rq, 0, sizeof(rq));
    rq.key.w = w;
    rq.key.h = h;
    rq.key.pitch_px = pitch < w ? w : pitch;
    rq.key.bpp = f.bpp;
    if (FLD(res[0], 3, 4) <= 1 && rv->cur_fbh && (uint64_t)rq.key.pitch_px * rq.key.h * f.bpp > (64u << 20)) {
        /* a gigantic linear 'texture' used as a data array (LD with small coordinates): only the rows the draw can
         * address matter - bound them by the render target's extent */
        if (rq.key.h > rv->cur_fbh) {
            rv->cur_tex_vscale = (float)rq.key.h / (float)rv->cur_fbh;   /* normalized t must still span the declared height */
            rq.key.h = rv->cur_fbh;
        }
    }
    rq.key.array_mode = FLD(res[0], 3, 4);
    rq.key.vkfmt = f.vk;
    rq.key.pack = f.pack;
    rq.key.vtype = dim == 1 ? 0 : dim + 1;
    if (dim == 3) {
        rq.key.layers = 6;
    } else if (dim == 2 || dim == 4 || dim == 5) {
        rq.key.layers = FLD(res[1], 13, 13) + 1;
    }
    if (dim == 0 || dim == 4) {
        rq.key.h = 1;
    }
    if (rq.key.array_mode > 4) {
        return -1;
    }
    {
        uint32_t base_lvl = FLD(res[4], 28, 4), last_lvl = FLD(res[5], 0, 4);

        if (last_lvl > base_lvl && res[3] && res[3] != res[2]) {
            uint32_t maxdim = w > h ? w : h, nlv = 1;

            while ((maxdim >> nlv) && nlv < 15) {
                nlv++;
            }
            rq.key.levels = last_lvl - base_lvl + 1 < nlv ? last_lvl - base_lvl + 1 : nlv;
            rq.key.mip_delta = (uint32_t)(((uint64_t)res[3] << 8) - ((uint64_t)res[2] << 8));
        }
    }
    for (int c = 0; c < 4; c++) {
        static const VkComponentSwizzle ident[4] = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                                                     VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A };
        rq.key.swz[c] = swz_map(FLD(res[4], 16 + 3 * c, 3), ident[c]);
    }
    if (rv_vram_off(rv, base, &off, NULL)) {
        rq.key.off = off;
    } else {
        if (!rv->host.read_gpu_mem) {
            return -1;
        }
        rq.key.off = rv->host.vram_size + base;
        rq.gart_addr = base;
        *tmp = true;
        *out = rv_surf_acquire(rv, &rq);
        if (*out && !(*out)->gpu_dirty) {
            (*out)->valid = false;      /* guest memory can change unseen: re-read on next use */
        }
        return *out ? 0 : -1;
    }
    *out = rv_surf_acquire(rv, &rq);
    return *out ? 0 : -1;
}


static bool peek_dev(r600vk *rv, uint64_t a, void *out, uint32_t n)
{
    if (a >= rv->vram_addr && a + n <= rv->vram_addr + rv->host.vram_size) {
        memcpy(out, (uint8_t *)rv->host.vram + (a - rv->vram_addr), n);
        return true;
    }
    if (a >= rv->up_addr && a + n <= rv->up_addr + RV_UPLOAD_SIZE) {
        memcpy(out, rv->up_ptr + (a - rv->up_addr), n);
        return true;
    }
    return false;
}

static void trace_geometry(r600vk *rv, const r600_drawinfo *di, bool indexed, VkDeviceSize idx_off, uint32_t nidx, int lvl)
{
    static int budget = 14;
    float kc[40] = { 0 }, vb[16] = { 0 };
    uint32_t ix[12] = { 0 };
    char buf[4000];
    int n = 0;

    if (budget-- <= 0) {
        return;
    }
    peek_dev(rv, di->stage[R600_STAGE_VS].kcache[0].addr, kc, sizeof(kc));
    peek_dev(rv, di->stage[R600_STAGE_VS].vtx[0].addr, vb, sizeof(vb));
    if (indexed && nidx) {
        memcpy(ix, rv->up_ptr + idx_off, sizeof(ix));
    }
    n += snprintf(buf + n, sizeof(buf) - n, "  geom: kc0=");
    for (int i = 0; i < 40; i++) {
        n += snprintf(buf + n, sizeof(buf) - n, "%g%s", kc[i], (i & 3) == 3 ? " | " : " ");
    }
    n += snprintf(buf + n, sizeof(buf) - n, "\n  kc0.addr=%#" PRIx64 " vb0.addr=%#" PRIx64 " vram_addr=%#" PRIx64 " vb0[stride %u size %u]=",
                  di->stage[R600_STAGE_VS].kcache[0].addr, di->stage[R600_STAGE_VS].vtx[0].addr, rv->vram_addr,
                  di->stage[R600_STAGE_VS].vtx[0].stride, di->stage[R600_STAGE_VS].vtx[0].size);
    for (int i = 0; i < 16; i++) {
        n += snprintf(buf + n, sizeof(buf) - n, "%g ", vb[i]);
    }
    n += snprintf(buf + n, sizeof(buf) - n, "\n  idx=");
    for (int i = 0; i < 12; i++) {
        n += snprintf(buf + n, sizeof(buf) - n, "%u ", ix[i]);
    }
    for (int s_ = 0; s_ < 32; s_++) {
        uint8_t raw[32];

        if (!di->stage[R600_STAGE_VS].vtx[s_].addr || !peek_dev(rv, di->stage[R600_STAGE_VS].vtx[s_].addr, raw, 32)) {
            continue;
        }
        n += snprintf(buf + n, sizeof(buf) - n, "\n  vtx%d: stride=%u size=%u fmt=%#x raw=", s_, di->stage[R600_STAGE_VS].vtx[s_].stride,
                      di->stage[R600_STAGE_VS].vtx[s_].size, di->stage[R600_STAGE_VS].vtx_fmt[s_]);
        for (int b_ = 0; b_ < 32; b_++) {
            n += snprintf(buf + n, sizeof(buf) - n, "%02x", raw[b_]);
        }
    }
    rv_log(rv, lvl, "%s", buf);
}

static void capture_draw(r600vk *rv, const r600_draw *d);

/* remember which pixel rows a draw touched, so a writeback can move only those */
static void rv_mark_rows(rv_surf *s, const VkRect2D *sc)
{
    uint32_t y0 = sc->offset.y < 0 ? 0 : sc->offset.y, y1 = y0 + sc->extent.height;

    if (s->dy1 == s->dy0) {
        s->dy0 = y0;
        s->dy1 = y1;
    } else {
        s->dy0 = y0 < s->dy0 ? y0 : s->dy0;
        s->dy1 = y1 > s->dy1 ? y1 : s->dy1;
    }
}

/* Apple's copy shaders take the quad corners from the first vertex-shader constants (C0..C3 = x,y,0,1). */
static bool vtx_bbox_consts(const r600_draw *d, uint32_t *mx, uint32_t *my)
{
    const float *c = (const float *)d->alu_const[1];
    float fx = 0, fy = 0;

    for (int v = 0; v < 4; v++) {
        float x = c[v * 4], y = c[v * 4 + 1];

        if (!(x >= 0.0f && x < 16384.0f && y >= 0.0f && y < 16384.0f)) {
            return false;
        }
        fx = x > fx ? x : fx;
        fy = y > fy ? y : fy;
    }
    *mx = (uint32_t)ceilf(fx);
    *my = (uint32_t)ceilf(fy);
    return *mx && *my;
}

/* Bounding box (max x, max y in pixels, rounded up) of the first position attribute of the draw's vertices, for draws
 * whose vertex shader passes window-space coordinates straight through.  false if implausible. */
static bool vtx_bbox(r600vk *rv, const r600_draw *d, uint32_t *mx, uint32_t *my)
{
    const uint32_t *res = r600_res_c(d, R600_RES_FS_FIRST);
    uint64_t base, bound = draw_vertex_bound(rv, d);
    uint32_t stride = FLD(res[2], 8, 11), n, first;
    float fx = 0, fy = 0;

    if (FLD(res[6], 30, 2) != 3 || stride < 8 || !bound || !DCTX(d, R_SQ_PGM_START_FS)) {
        /* no fetch shader: the VS takes its corners from constants indexed by vertex id (any vertex resource is stale) */
        return vtx_bbox_consts(d, mx, my);
    }
    base = res[0] | ((uint64_t)FLD(res[2], 0, 8) << 32);
    {
        int64_t b0 = (int32_t)DCTX(d, R_VGT_INDX_OFFSET);

        first = b0 < 0 ? 0 : (uint32_t)b0;
    }
    if (first >= bound) {
        return vtx_bbox_consts(d, mx, my);
    }
    n = bound - first > 64 ? first + 64 : (uint32_t)bound;
    for (uint32_t v = first; v < n; v++) {
        float xy[2];

        if (!rv_read_gpu(rv, base + (uint64_t)v * stride, xy, 8) ||
            !(xy[0] > -16384.0f && xy[0] < 16384.0f && xy[1] > -16384.0f && xy[1] < 16384.0f)) {
            return vtx_bbox_consts(d, mx, my);
        }
        fx = xy[0] > fx ? xy[0] : fx;
        fy = xy[1] > fy ? xy[1] : fy;
    }
    *mx = (uint32_t)ceilf(fx);
    *my = (uint32_t)ceilf(fy);
    return (*mx && *my) || vtx_bbox_consts(d, mx, my);
}

static uint64_t now_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
}

#define PM(i) do { if (rv->stats) { uint64_t n_ = now_ns(); rv->prof_ns[i] += n_ - rv->prof_t; rv->prof_t = n_; } } while (0)

/*
 * Apple clears 32bpp colour surfaces through the depth path: DB_DEPTH_BASE = the colour surface, DEPTH_32_FLOAT, CB targets disabled,
 * depth write on / func ALWAYS, RECTLIST whose VS takes the corner positions from constants (VTE xy/z already window space), so the
 * z that reaches the DB is the (packed RGBA8) clear dword written bit-exactly.  A real depth attachment cannot reproduce that (clamp,
 * NaN patterns, separate image), so: if the depth surface aliases a cached colour surface, fill the covered pixels of the VRAM bytes
 * directly (tiled addressing) and invalidate the cached images over them.  Returns true when handled.
 */
static bool try_depth_alias_fill(r600vk *rv, const r600_draw *d)
{
    uint32_t dinfo = DCTX(d, 0x28010u), dsize = DCTX(d, 0x28000u), dctl = DCTX(d, 0x28800u);
    uint64_t base = (uint64_t)DCTX(d, 0x2800cu) << 8, off, contig;
    uint32_t pitch, h, x0 = 0, y0 = 0, x1, y1, val;     /* val: bit pattern */
    bool alias = false;
    r600vk_surface su;

    if (DCTX(d, R_CB_TARGET_MASK) != 0 || FLD(dinfo, 0, 3) != 6 || !(dctl & 2) || d->prim_type != R600_PT_RECTLIST) {
        return false;                   /* needs: no colour targets, 32-bit float depth, depth writes, rect */
    }
    if (!rv_vram_off(rv, base, &off, &contig)) {
        return false;
    }
    pitch = (FLD(dsize, 0, 10) + 1) * 8;
    h = ((FLD(dsize, 10, 20) + 1) * 64) / pitch;
    for (int i = 0; i < RV_MAX_SURFS && !alias; i++) {
        const rv_surf *s = &rv->surfs[i];

        if (s->used && !s->gart_addr && !(s->key.flags & R600VK_SURF_DEPTH) && s->key.bpp == 4 && s->key.off == off &&
            s->key.array_mode == FLD(dinfo, 15, 4) && s->key.pitch_px == pitch) {
            alias = true;
        }
    }
    if (!alias) {
        return false;
    }
    {
        static const uint32_t tl[3] = { 0x28204u, 0x28240u, 0x28030u }, br[3] = { 0x28208u, 0x28244u, 0x28034u };
        float fx0 = 1e30f, fy0 = 1e30f, fx1 = -1e30f, fy1 = -1e30f;

        x1 = pitch;
        y1 = h;
        for (int q = 0; q < 3; q++) {
            uint32_t t = DCTX(d, tl[q]), b = DCTX(d, br[q]);
            int32_t tx = (int32_t)((t & 0x7fffu) << 17) >> 17, ty = (int32_t)(((t >> 16) & 0x7fffu) << 17) >> 17;     /* signed 15-bit */
            uint32_t bx = b & 0x7fff, by = (b >> 16) & 0x7fff;

            if (tx > (int32_t)x0) x0 = (uint32_t)tx;
            if (ty > (int32_t)y0) y0 = (uint32_t)ty;
            if (bx && bx < x1) x1 = bx;
            if (by && by < y1) y1 = by;
        }
        for (int c = 0; c < 4; c++) {           /* the VS emits the rect corners from constants C0..C3 (window coordinates, VTE xy off) */
            float cx = u2f(d->alu_const[1][c * 4]), cy = u2f(d->alu_const[1][c * 4 + 1]);

            fx0 = cx < fx0 ? cx : fx0; fy0 = cy < fy0 ? cy : fy0;
            fx1 = cx > fx1 ? cx : fx1; fy1 = cy > fy1 ? cy : fy1;
        }
        if (fx1 > fx0 && fy1 > fy0) {
            if (fx0 > (float)x0) x0 = fx0 < 65535.f ? (uint32_t)fx0 : 65535u;
            if (fy0 > (float)y0) y0 = fy0 < 65535.f ? (uint32_t)fy0 : 65535u;
            if (fx1 < (float)x1) x1 = fx1 > 0 ? (uint32_t)fx1 : 0;
            if (fy1 < (float)y1) y1 = fy1 > 0 ? (uint32_t)fy1 : 0;
        }
    }
    if (x0 >= x1 || y0 >= y1 || x0 >= pitch || y0 >= h) {
        return true;                    /* empty rect: nothing to write */
    }
    val = d->alu_const[1][2];           /* VS constant C0.z = z of the first corner = the clear dword (all corners carry the same z) */
    rv_flush_range(rv, off, (uint64_t)pitch * h * 4);   /* GPU-resident colour data under the clear must reach VRAM first (partial clears) */
    memset(&su, 0, sizeof(su));
    su.width = pitch; su.height = h; su.pitch_px = pitch; su.bpp = 4; su.array_mode = FLD(dinfo, 15, 4);
    for (uint32_t y = y0; y < y1 && y < h; y++) {
        for (uint32_t x = x0; x < x1 && x < pitch; x++) {
            memcpy((uint8_t *)rv->host.vram + off + r600_surface_offset(&rv->cfg, &su, x, y), &val, 4);
        }
    }
    rv_invalidate_range(rv, off, (uint64_t)pitch * h * 4);
    rv_log(rv, 2, "depth-path colour clear: base %#" PRIx64 " %ux%u rect (%u,%u)-(%u,%u) value %#x", base, pitch, h, x0, y0, x1, y1, val);
    return true;
}

static int draw_inner(r600vk *rv, const r600_draw *d)
{
    if (rv->stats) {
        rv->prof_t = now_ns();
    }
    prim_info pi;
    rv_surf *rt[8] = { 0 }, *zs = NULL;
    rv_fmt rtf[8];
    uint32_t nrt = 0, tmask = DCTX(d, R_CB_TARGET_MASK);
    uint32_t ccc = DCTX(d, R_CB_COLOR_CONTROL);
    uint32_t fbw = UINT32_MAX, fbh = UINT32_MAX;

    if (tmask == 0 && RV_ENV("R600VK_SPECIALLOG")) {
        static unsigned nzc;

        if (nzc++ < 200) {
            rv_log(rv, 0, "ZCLEAR? c0 %#x %#x %#x %#x c1 %#x %#x %#x %#x scis win %#x %#x gen %#x %#x scr %#x %#x draw %" PRIu64 " (dev %" PRIu64 ") prim %u n %u DB_DEPTH_BASE %#x INFO %#x SIZE %#x CLEAR %#x(%g) RENDER_CTL %#x OVERRIDE %#x DEPTH_CTL %#x cb0 %#x/%#x vp z %g %g ps %#x vs %#x", d->alu_const[1][0], d->alu_const[1][1], d->alu_const[1][2], d->alu_const[1][3], d->alu_const[1][4], d->alu_const[1][5], d->alu_const[1][6], d->alu_const[1][7],
                   DCTX(d, 0x28204u), DCTX(d, 0x28208u), DCTX(d, 0x28240u), DCTX(d, 0x28244u), DCTX(d, 0x28030u), DCTX(d, 0x28034u), rv->draw_seq, d->draw_serial,
                   d->prim_type, d->num_indices, DCTX(d, 0x2800cu), DCTX(d, 0x28010u), DCTX(d, 0x28000u), DCTX(d, 0x2802cu), u2f(DCTX(d, 0x2802cu)), DCTX(d, 0x28d0cu), DCTX(d, 0x28d10u),
                   DCTX(d, 0x28800u), DCTX(d, R_CB_COLOR0_BASE) << 8, DCTX(d, R_CB_COLOR0_INFO), u2f(DCTX(d, 0x28444u + 8)), u2f(DCTX(d, 0x28444u + 12)),
                   DCTX(d, R_SQ_PGM_START_PS) << 8, DCTX(d, R_SQ_PGM_START_VS) << 8);
        }
    }
    if (tmask == 0 && !RV_ENV("R600VK_NO_ZALIAS") && try_depth_alias_fill(rv, d)) {
        return 0;
    }
    if (FLD(ccc, 4, 3) == 4 || FLD(ccc, 4, 3) == 5) {
        /* CB EXPAND_COLORS / EXPAND_TEXTURE: materialise fast-clear (CMASK) data; we never keep compressed tiles, so nothing to do */
        rv_log(rv, 2, "CB special op %u (expand): skipped", FLD(ccc, 4, 3));
        return 0;
    }
    if (FLD(ccc, 4, 3) != 0 && RV_ENV("R600VK_SPECIALLOG")) {
        static unsigned nsp;

        if (nsp++ < 400) {
            rv_log(rv, 0, "SPECIAL_OP %u draw %" PRIu64 " (dev %" PRIu64 ") prim %u n %u cb0 %#x info %#x size %#x tmask %#x clear %#x %#x %#x %#x ps %#x", FLD(ccc, 4, 3), rv->draw_seq, d->draw_serial,
                   d->prim_type, d->num_indices, DCTX(d, R_CB_COLOR0_BASE) << 8, DCTX(d, R_CB_COLOR0_INFO), DCTX(d, R_CB_COLOR0_SIZE), tmask,
                   DCTX(d, 0x28120u), DCTX(d, 0x28124u), DCTX(d, 0x28128u), DCTX(d, 0x2812cu), DCTX(d, R_SQ_PGM_START_PS) << 8);
        }
    }
    r600isa_key vk_key, ps_key;
    rv_shader *vs, *ps, *gs = NULL;
    rv_pipe_key pk;
    rv_pipe *pipe;
    r600_drawinfo *di;
    uint64_t di_addr;
    uint32_t spi_ctl;
    int ret = -1;
    uint32_t dctl = DCTX(d, R_DB_DEPTH_CONTROL);
    uint32_t drc = DCTX(d, 0x28d0cu);               /* DB_RENDER_CONTROL */
    bool zclear = drc & 1, sclear = drc & 2;
    uint32_t vte = DCTX(d, R_PA_CL_VTE_CNTL);
    uint32_t clipc = DCTX(d, R_PA_CL_CLIP_CNTL);
    uint32_t sc_mode = DCTX(d, R_PA_SU_SC_MODE_CNTL);
    int32_t wox = (int32_t)(FLD(DCTX(d, R_PA_SC_WINDOW_OFFSET), 0, 16) << 16) >> 16;
    int32_t woy = (int32_t)(FLD(DCTX(d, R_PA_SC_WINDOW_OFFSET), 16, 16) << 16) >> 16;
    VkImageView depth_view = VK_NULL_HANDLE;
    bool so_vram[4] = { 0 };
    uint8_t *so_host[4] = { 0 };
    uint64_t so_gpu[4] = { 0 }, so_len[4] = { 0 };

    if (d->struct_size != sizeof(*d)) {
        rv_log(rv, 0, "r600_draw struct size mismatch (%u != %zu)", d->struct_size, sizeof(*d));
        return -1;
    }
    if (d->num_instances > (1u << 20) || d->num_indices > (1u << 26)) {
        rv_log(rv, 0, "draw refused: %u indices x %u instances", d->num_indices, d->num_instances);
        return -9;
    }
    if (!d->num_indices || !d->num_instances) {
        rv_log(rv, 2, "draw skipped: empty");
        return 0;
    }
    bool resolve = false;

    if (!prim_decode(d->prim_type, &pi)) {
        if (d->prim_type == 0 && FLD(ccc, 4, 3) == 7) {
            /* DI_PT_NONE with CB special op RESOLVE_BOX: MSAA resolve, CB_COLOR0 (source samples) -> CB_COLOR1.
             * Surfaces are single-sampled here, so it is a plain copy, done below once the targets are acquired. */
            resolve = true;
            prim_decode(R600_PT_TRILIST, &pi);
        } else if (d->prim_type == 0) {
            rv_log(rv, 2, "draw with primitive type NONE (special op %u): skipped", FLD(ccc, 4, 3));
            if (rv->cap_fail && rv->capture_dir && rv->capture_count < rv->capture_max) {
                capture_draw(rv, d);
            }
            return 0;
        } else {
            rv_log(rv, 1, "unsupported primitive type %u", d->prim_type);
            return -2;
        }
    }
    if (zclear || sclear) {
        /* Hardware depth/stencil clear: emulate by forcing "always pass, write clear value". */
        dctl = (sclear ? 1u : 0u) | (zclear ? (2u | 4u | (7u << 4)) : 0u) |
               (sclear ? ((7u << 8) | (2u << 11) | (2u << 14) | (2u << 17)) : 0u);
    }
    if (!rv->rect_gs) {
        VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                        .codeSize = sizeof(r600vk_rect_gs_spv), .pCode = r600vk_rect_gs_spv };
        if (CK_VK(rv, vkCreateShaderModule(rv->dev, &ci, NULL, &rv->rect_gs))) {
            return -1;
        }
    }

    PM(0);
    /* ---- render targets ---- */
    memset(&pk, 0, sizeof(pk));
    for (int i = 0; i < 8; i++) {
        uint32_t info = DCTX(d, R_CB_COLOR0_INFO + 4 * i);
        uint32_t size = DCTX(d, R_CB_COLOR0_SIZE + 4 * i);
        uint64_t base = (uint64_t)DCTX(d, R_CB_COLOR0_BASE + 4 * i) << 8;
        rv_surf_req rq;
        uint64_t off;
        uint32_t pitch, slice, h;

        pk.rt_fmt[i] = VK_FORMAT_UNDEFINED;
        if (!FLD(tmask, 4 * i, 4) || !FLD(info, 2, 6)) {
            continue;
        }
        if (!rv_color_format(FLD(info, 2, 6), FLD(info, 12, 3), FLD(info, 16, 2), &rtf[i])) {
            rv_log(rv, 1, "unsupported CB format %u/num %u/swap %u", FLD(info, 2, 6), FLD(info, 12, 3),
                   FLD(info, 16, 2));
            return -3;
        }
        uint64_t gart = 0;

        if (!rv_vram_off(rv, base, &off, NULL)) {
            if (!rv->host.read_gpu_mem || !rv->host.write_gpu_mem) {
                rv_log(rv, 1, "render target %d at %#" PRIx64 " not in VRAM", i, base);
                return -3;
            }
            off = rv->host.vram_size + base;
            gart = base;
        }
        bool unbounded = false;

        pitch = (FLD(size, 0, 10) + 1) * 8;
        slice = (FLD(size, 10, 20) + 1) * 64;
        h = slice / pitch;
        if (FLD(size, 0, 10) == 0x3ff && FLD(size, 10, 20) >= 0xffff0) {
            /* Apple declares 'unbounded' CB_COLOR_SIZE for linear render targets in system memory (small targets
             * placed back to back).  The real extent is whatever the scissors/viewport allow. */
            uint32_t w2 = 8192, h2 = 8192;
            static const uint32_t br[3] = { R_PA_SC_WIN_SCISSOR_BR, R_PA_SC_GEN_SCISSOR_BR, R_PA_SC_SCREEN_BR };
            const float *vpf = (const float *)&DCTX(d, R_PA_CL_VPORT_XSCALE);
            uint32_t vtec = DCTX(d, R_PA_CL_VTE_CNTL);

            for (int q = 0; q < 3; q++) {
                uint32_t v = DCTX(d, br[q]);
                uint32_t bx = v & 0x7fff, by = (v >> 16) & 0x7fff;

                if (bx && bx < w2) w2 = bx;
                if (by && by < h2) h2 = by;
            }
            if (w2 >= 8192 && (vtec & 3) == 3) {
                w2 = (uint32_t)(fabsf(vpf[1]) + fabsf(vpf[0]) + 0.5f);
            }
            if (h2 >= 8192 && (vtec & 12) == 12) {
                h2 = (uint32_t)(fabsf(vpf[3]) + fabsf(vpf[2]) + 0.5f);
            }
            if (w2 < 1 || w2 >= 8192 || h2 < 1 || h2 >= 8192) {
                /* no scissor/viewport bound: the vertices are in window coordinates (VTE scale disabled), so the
                 * rows the draw can touch follow from their bounding box; the row pitch is the declared maximum. */
                uint32_t bx, by;

                if (!(vtec & 1) && vtx_bbox(rv, d, &bx, &by) && by < 4096) {
                    pitch = pitch ? pitch : 8192;
                    h = by;
                    unbounded = true;
                    if (rv->trace) {
                        rv_log(rv, 2, "render target %d: unbounded size -> pitch %u rows %u from vertex bbox (%u,%u)", i,
                               pitch, h, bx, by);
                    }
                    goto have_extent;
                }
                rv_log(rv, 1, "render target %d: unbounded size and no usable scissor/viewport/vertices (%ux%u)", i, w2, h2);
                return -3;
            }
            pitch = (w2 + 7) & ~7u;
            h = h2;
            unbounded = true;
have_extent:;
            if (rv->trace) {
                rv_log(rv, 2, "render target %d: unbounded CB_COLOR_SIZE -> %ux%u from scissor/viewport", i, pitch, h);
            }
        }
        memset(&rq, 0, sizeof(rq));
        rq.key = (rv_surf_key){ .off = off, .w = pitch, .h = h, .pitch_px = pitch, .bpp = rtf[i].bpp,
                                .array_mode = FLD(info, 8, 4), .vkfmt = rtf[i].vk, .pack = RV_PACK_RAW, .perm = rtf[i].perm,
                                .slice = FLD(info, 8, 4) <= 1 ? 0 : FLD(DCTX(d, 0x28080u + 4 * i), 0, 11),   /* linear: no slices */
                                .swz = { 0, 0, 0, 0 } };
        if (unbounded && gart) {
            rq.key.flags |= RV_SURF_UNBOUNDED;
        }
        rq.for_write = true;
        rq.gart_addr = gart;
        rt[i] = rv_surf_acquire(rv, &rq);
        if (!rt[i]) {
            return -3;
        }
        nrt = i + 1;
        pk.rt_fmt[i] = rtf[i].vk;
        pk.rt_mask[i] = FLD(tmask, 4 * i, 4);
        if (pitch < fbw) {
            fbw = pitch;
        }
        if (h < fbh) {
            fbh = h;
        }
    }
    if (FLD(ccc, 4, 3) == 1) {          /* SPECIAL_DISABLE: CB writes nothing */
        for (uint32_t i = 0; i < nrt; i++) {
            pk.rt_mask[i] = 0;
        }
    }
    pk.nrt = nrt;

    PM(1);
    /* ---- depth/stencil ---- */
    {
        uint32_t dinfo = DCTX(d, R_DB_DEPTH_INFO);
        uint32_t dsize = DCTX(d, R_DB_DEPTH_SIZE);
        uint64_t dbase = (uint64_t)DCTX(d, R_DB_DEPTH_BASE) << 8;
        rv_fmt df;
        uint64_t off;

        uint64_t dgart = 0;
        bool dok = (dctl & 7) && FLD(dinfo, 0, 3) && rv_depth_format(rv, FLD(dinfo, 0, 3), &df);

        if (dok && !rv_vram_off(rv, dbase, &off, NULL)) {
            off = rv->host.vram_size + dbase;
            dgart = rv->host.read_gpu_mem ? dbase : 0;
            dok = dgart != 0;
        }
        if (dok) {
            uint32_t pitch = (FLD(dsize, 0, 10) + 1) * 8;
            uint32_t h = (FLD(dsize, 10, 20) + 1) * 64 / pitch;
            rv_surf_req rq;

            memset(&rq, 0, sizeof(rq));
            rq.key = (rv_surf_key){ .off = off, .w = pitch, .h = h, .pitch_px = pitch, .bpp = df.bpp,
                                    .array_mode = FLD(dinfo, 15, 4), .flags = R600VK_SURF_DEPTH, .slice = FLD(DCTX(d, R_DB_DEPTH_VIEW), 0, 11),
                                    .vkfmt = df.vk, .pack = df.pack };
            rq.for_write = true;
            rq.gart_addr = dgart;
            zs = rv_surf_acquire(rv, &rq);
            if (zs) {
                pk.depth_fmt = df.vk;
                depth_view = zs->view;
                if (pitch < fbw) {
                    fbw = pitch;
                }
                if (h < fbh) {
                    fbh = h;
                }
            }
        }
    }
    rv->cur_fbh = fbh == UINT32_MAX ? 0 : fbh;
    if (resolve) {
        if (nrt >= 2 && rt[0] && rt[1] && rt[0]->key.w == rt[1]->key.w && rt[0]->key.h == rt[1]->key.h &&
            rt[0]->key.vkfmt == rt[1]->key.vkfmt && rt[0] != rt[1] && !rv_cmd_begin(rv)) {
            VkImageCopy ic = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .extent = { rt[0]->key.w, rt[0]->key.h, 1 },
            };

            rv_barrier_all(rv);
            vkCmdCopyImage(rv->cb, rt[0]->image, VK_IMAGE_LAYOUT_GENERAL, rt[1]->image, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
            rv_barrier_all(rv);
            rv_surf_set_dirty(rv, rt[1], true);
            rt[1]->valid = true;
            rt[1]->wstamp = ++rv->wseq;
            rt[1]->dy0 = 0;
            rt[1]->dy1 = rt[1]->key.h;
            rv_log(rv, 2, "MSAA resolve %#" PRIx64 " -> %#" PRIx64 " (%ux%u)", rt[0]->key.off, rt[1]->key.off, rt[0]->key.w,
                   rt[0]->key.h);
        } else {
            rv_log(rv, 1, "MSAA resolve: unsupported target pair (nrt %u)", nrt);
        }
        return 0;
    }
    uint32_t so_en = (DCTX(d, R_VGT_STRMOUT_EN) & 1) ? FLD(DCTX(d, R_VGT_STRMOUT_BUFFER_EN), 0, 4) : 0;
    bool discard = !nrt && !zs;

    if (discard && !so_en) {
        rv_log(rv, 2, "draw skipped: no render target / depth bound (nrt=%d)", nrt);
        return 0;
    }
    if (discard) {
        fbw = fbh = 1;
    }

    PM(2);
    /* ---- shaders ---- */
    memset(&vk_key, 0, sizeof(vk_key));
    vk_key.chip = d->chip;
    vk_key.stage = R600ISA_STAGE_VS;
    vk_key.pa_cl_vs_out_cntl = DCTX(d, R_PA_CL_VS_OUT_CNTL);
    vk_key.pa_cl_clip_cntl = clipc;
    vk_key.pa_cl_vte_cntl = vte;
    vk_key.use_spi_vs_out_id = true;
    for (int i = 0; i < 10; i++) {
        vk_key.spi_vs_out_id[i] = DCTX(d, R_SPI_VS_OUT_ID_0 + 4 * i);
    }
    memset(vk_key.vs_param_loc, 0xff, sizeof(vk_key.vs_param_loc));
    for (int i = 0; i < 32; i++) {
        vk_key.vtx_semantic[i] = DCTX(d, 0x28380u + 4 * i);
    }
    vk_key.flush_denorms = rv->denorm_ftz;
    vk_key.first_binding = 0;
    vk_key.robust_buffers = true;
    fill_tex_keys(&vk_key, d, R600_RES_VS_FIRST);
    for (int i = 0; i < 16; i++) {
        const uint32_t *res = r600_res_c(d, R600_RES_FS_FIRST + i);

        if (FLD(res[6], 30, 2) != 3) {
            res = r600_res_c(d, R600_RES_VS_FIRST + i);
        }
        if (FLD(res[6], 30, 2) == 3) {
            vk_key.vtx_fmt[i] = FLD(res[2], 20, 6) | FLD(res[2], 26, 2) << 6 | FLD(res[2], 28, 1) << 8 |
                                FLD(res[2], 29, 1) << 9 | FLD(res[2], 30, 2) << 10;
        }
    }
    ps_key = vk_key;
    memset(ps_key.vtx_fmt, 0, sizeof(ps_key.vtx_fmt));
    memset(ps_key.vtx_semantic, 0, sizeof(ps_key.vtx_semantic));
    for (int i = 0; i < 16; i++) {          /* pixel-shader VFETCH (Apple's CPU->surface upload path): resources 0..15 */
        const uint32_t *res = r600_res_c(d, R600_RES_PS_FIRST + i);

        if (FLD(res[6], 30, 2) == 3) {
            ps_key.vtx_fmt[i] = FLD(res[2], 20, 6) | FLD(res[2], 26, 2) << 6 | FLD(res[2], 28, 1) << 8 |
                                FLD(res[2], 29, 1) << 9 | FLD(res[2], 30, 2) << 10;
        }
    }
    ps_key.stage = R600ISA_STAGE_PS;
    ps_key.first_binding = 32;
    spi_ctl = DCTX(d, R_SPI_PS_IN_CONTROL_0);
    ps_key.spi_ps_in_control_0 = spi_ctl;
    ps_key.spi_ps_in_control_1 = DCTX(d, R_SPI_PS_IN_CONTROL_1);
    for (int i = 0; i < R600ISA_MAX_PS_IN; i++) {
        ps_key.spi_ps_input_cntl[i] = DCTX(d, R_SPI_PS_INPUT_CNTL_0 + 4 * i);
    }
    ps_key.sx_alpha_test_control = DCTX(d, R_SX_ALPHA_TEST_CTL);
    ps_key.cb_shader_mask = DCTX(d, R_CB_SHADER_MASK);
    for (int i = 0; i < 8; i++) {
        uint32_t nt = FLD(DCTX(d, R_CB_COLOR0_INFO + 4 * i), 12, 3);

        ps_key.color_export_type[i] = nt == 5 ? 1 : nt == 4 ? 2 : 0;
    }
#ifdef R600ISA_HAS_GUARD_BAND
    vk_key.guard_band = ps_key.guard_band = true;
#endif
    ps_key.ps_depth_export_allowed = zs != NULL;
    fill_tex_keys(&ps_key, d, R600_RES_PS_FIRST);
    (void)ps_key.sx_alpha_test_control;

    {
        bool gs_on = FLD(DCTX(d, R_VGT_GS_MODE), 0, 2) != 0;

        if (gs_on) {
            r600isa_key gk = vk_key;
            uint32_t outp = FLD(DCTX(d, R_VGT_GS_OUT_PRIM_TYPE), 0, 6);

            vk_key.stage = R600ISA_STAGE_ES;
            gk.stage = R600ISA_STAGE_GS;
            gk.gs_in_prim = pi.gs_in;
            gk.gs_out_prim = outp == 0 ? 0 : outp == 1 ? 1 : 2;
            gk.gs_max_vertices = FLD(DCTX(d, R_VGT_GS_MAX_VERT_OUT), 0, 11);
            if (!gk.gs_max_vertices) {
                /* R6xx has no MAX_VERT_OUT register: only VGT_GS_MODE.CUT_MODE (128/256/512/1024).  The Vulkan
                 * limit on total GS output components makes the full count unusable; the real number of emitted
                 * vertices is dynamic anyway. */
                gk.gs_max_vertices = 64;
            }
            gs = shader_get(rv, &gk, (uint64_t)DCTX(d, R_SQ_PGM_START_GS) << 8, 0,
                            (uint64_t)DCTX(d, R_SQ_PGM_START_VS) << 8);
            vs = shader_get(rv, &vk_key, (uint64_t)DCTX(d, R_SQ_PGM_START_ES) << 8,
                            (uint64_t)DCTX(d, R_SQ_PGM_START_FS) << 8, 0);
            if (!gs) {
                return -4;
            }
        } else {
            if (pi.adj) {
                rv_log(rv, 1, "adjacency primitive %u without a GS", d->prim_type);
                return -2;
            }
            vs = shader_get(rv, &vk_key, (uint64_t)DCTX(d, R_SQ_PGM_START_VS) << 8,
                            (uint64_t)DCTX(d, R_SQ_PGM_START_FS) << 8, 0);
        }
    }
    ps = discard ? NULL : shader_get(rv, &ps_key, (uint64_t)DCTX(d, R_SQ_PGM_START_PS) << 8, 0, 0);
    if (!vs || (!ps && !discard)) {
        return -4;
    }

    PM(3);
    /* ---- pipeline key ---- */
    {
        bool per_mrt = ccc & (1u << 7);
        uint32_t rop = FLD(ccc, 16, 8);
        uint32_t cull = (sc_mode & 1 ? VK_CULL_MODE_FRONT_BIT : 0) | (sc_mode & 2 ? VK_CULL_MODE_BACK_BIT : 0);
        uint32_t pmode = FLD(sc_mode, 3, 2) == 1 ? FLD(sc_mode, 5, 3) : 2;

        pk.topology = pi.topo;
        pk.use_gs = pi.rect;
        pk.vs_id = vs->id;
        pk.gs_id = gs ? gs->id : 0;
        pk.ps_id = ps ? ps->id : 0;
        pk.discard = discard;
        for (uint32_t i = 0; i < nrt; i++) {
            /* PER_MRT_BLEND=0: the single CB_BLEND_CONTROL applies to every target.  Apple leaves it 0 and programs
             * CB_BLEND0..7_CONTROL (identical values) while the real hardware still blends: when the global register is
             * unprogrammed fall back to the per-target one (a blend of ZERO,ZERO would just produce black). */
            uint32_t bw = per_mrt ? DCTX(d, R_CB_BLEND0_CONTROL + 4 * i) :
                          DCTX(d, R_CB_BLEND_CONTROL) ? DCTX(d, R_CB_BLEND_CONTROL) : DCTX(d, R_CB_BLEND0_CONTROL + 4 * i);

            pk.blend_en[i] = (FLD(ccc, 8, 8) >> i) & 1;
            pk.blend[i][0] = bw;
            pk.blend[i][1] = (bw & (1u << 29)) ? bw : ((bw & 0x1fff) << 16 | ((bw >> 5) & 7) << 21 |
                                                          ((bw >> 8) & 0x1f) << 24);
        }
        pk.logic_op = (rop != 0xcc && rop != 0) ? rop_lut[rop & 0xf] : 0xff;
        pk.cull = pi.rect ? 0 : cull;
        pk.prov_last = (DCTX(d, 0x28814u) >> 19) & 1;
        pk.front_cw = (sc_mode >> 2) & 1;
        pk.poly_mode = pmode == 0 ? VK_POLYGON_MODE_POINT : pmode == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
        pk.depth_ctl = dctl;
        pk.depth_clamp = zclear || ((clipc & (1u << 26)) && (clipc & (1u << 27)));
        pk.depth_bias_en = (sc_mode & (3u << 11)) != 0;
        {
            static int dbg = -1;

            if (dbg < 0) {
                dbg = RV_ENV("R600VK_DBG") ? (int)strtol(RV_ENV("R600VK_DBG"), NULL, 0) : 0;
            }
            if (dbg & 1) pk.cull = 0;               /* experiments: 1 no cull, 2 no depth test, 4 no depth bias, 8 flip front */
            if (dbg & 2) pk.depth_ctl &= ~2u;
            if (dbg & 4) pk.depth_bias_en = 0;
            if (dbg & 8) pk.front_cw = !pk.front_cw;
            if (dbg & 16) pk.depth_clamp = 1;
            if (dbg & 32) pk.depth_ctl &= ~1u;      /* no stencil test */
        }
    }
    pipe = pipe_get(rv, &pk, vs, ps, gs, false);
    if (!pipe) {
        return -5;
    }

    PM(4);
    float tex_vscale[2][16];

    for (int q_ = 0; q_ < 32; q_++) {
        tex_vscale[q_ / 16][q_ % 16] = 1.0f;
    }
    /* ---- textures ---- */
    rv_surf *tex_s[2][R600ISA_MAX_BINDINGS] = { { 0 } };
    VkSampler samp_s[2][R600ISA_MAX_BINDINGS] = { { 0 } };
    rv_shader *shs[2] = { vs, ps };
    for (int s = 0; s < 2; s++) {
        if (!shs[s]) {
            continue;
        }
        for (uint32_t i = 0; i < shs[s]->out.nbindings; i++) {
            const r600isa_binding *b = &shs[s]->out.bindings[i];
            uint32_t first = s == 0 ? R600_RES_VS_FIRST : R600_RES_PS_FIRST;
            uint32_t stg = s == 0 ? 1 : 0;
            bool tmp;

            if (b->kind == R600ISA_BIND_TEXTURE) {
                if (b->hw_slot < 16) {
                    rv->cur_tex_vscale = 1.0f;
                }
                if (get_texture(rv, d, first + b->hw_slot, &tex_s[s][i], &tmp)) {
                    rv_log(rv, 1, "texture resource %u unsupported/invalid", first + b->hw_slot);
                    return -6;
                }
                if (b->hw_slot < 16) {
                    tex_vscale[s][b->hw_slot] = rv->cur_tex_vscale;
                }
            } else {
                samp_s[s][i] = sampler_get(rv, d->sampler[stg][b->hw_slot % R600_SAMPLERS_PER_STAGE],
                                           b->compare);
                if (!samp_s[s][i]) {
                    return -6;
                }
            }
        }
    }

    PM(5);
    /* ---- draw info + indices ---- */
    {
        void *p;
        const float *vp = (const float *)&DCTX(d, R_PA_CL_VPORT_XSCALE);

        di_addr = rv_up_alloc(rv, sizeof(*di), 256, &p);
        if (!di_addr) {
            return -7;
        }
        di = p;
        memset(di, 0, sizeof(*di));
        di->version = R600_DRAWINFO_VERSION;
        di->base_vertex = DCTX(d, R_VGT_INDX_OFFSET);
        di->start_instance = d->start_instance;
        di->alpha_ref = u2f(DCTX(d, R_SX_ALPHA_REF));
        for (int q_ = 0; q_ < 16; q_++) {
            di->tex_vscale_m1[R600_STAGE_VS][q_] = tex_vscale[0][q_] - 1.0f;
            di->tex_vscale_m1[R600_STAGE_PS][q_] = tex_vscale[1][q_] - 1.0f;
            di->tex_vscale_m1[R600_STAGE_GS][q_] = 0.0f;
        }
        /* viewport_xform = {xscale, xoff, yscale, yoff, zscale, zoff}; disabled axes: scale=1, off=0
         * (window-space VS output, see viewport setup below). */
        {
            float xs = (vte & 1) ? vp[0] : 1.0f, xo = (vte & 2) ? vp[1] : 0.0f;
            float ys = (vte & 4) ? vp[2] : 1.0f, yo = (vte & 8) ? vp[3] : 0.0f;
            float zs_ = (vte & 16) ? vp[4] : 1.0f, zo = (vte & 32) ? vp[5] : 0.0f;

            if (!(vte & 1)) { xs = fbw / 2.0f; xo = fbw / 2.0f; }
            if (!(vte & 4)) { ys = fbh / 2.0f; yo = fbh / 2.0f; }
            di->viewport_xform[0] = xs; di->viewport_xform[1] = xo;
            di->viewport_xform[2] = ys; di->viewport_xform[3] = yo;
            di->viewport_xform[4] = zs_; di->viewport_xform[5] = zo;
        }
        rv->cur_vs_hash = vs->dump_hash;
        rv->cur_ps_hash = ps ? ps->dump_hash : 0;
        rv->cur_vbound = RV_ENV("R600VK_NO_VBOUND") ? 0 : draw_vertex_bound(rv, d);
        if (RV_ENV("R600VK_VTXFMTLOG")) {
            static uint32_t seen[64];
            static int nseen;

            for (int s_ = 0; s_ < 16; s_++) {
                const uint32_t *r_ = r600_res_c(d, R600_RES_FS_FIRST + s_);

                if (FLD(r_[6], 30, 2) == 3) {
                    uint32_t k_ = (FLD(r_[2], 20, 6) | FLD(r_[2], 26, 2) << 6 | FLD(r_[2], 28, 1) << 8 | FLD(r_[2], 29, 1) << 9 | FLD(r_[2], 30, 2) << 10) | FLD(r_[2], 8, 11) << 12;
                    int q_;

                    for (q_ = 0; q_ < nseen && seen[q_] != k_; q_++) {
                    }
                    if (q_ == nseen && nseen < 64) {
                        seen[nseen++] = k_;
                        rv_log(rv, 0, "VTXFMT slot %d fmt=%#x stride=%u word2=%#x", s_, k_ & 0xfff, k_ >> 12, r_[2]);
                    }
                }
            }
        }
        fill_stage_drawinfo(rv, d, &di->stage[R600_STAGE_PS], R600_STAGE_PS);
        fill_stage_drawinfo(rv, d, &di->stage[R600_STAGE_VS], R600_STAGE_VS);
        if (gs) {
            fill_stage_drawinfo(rv, d, &di->stage[R600_STAGE_GS], R600_STAGE_GS);
        }
        for (int i = 0; i < 4; i++) {
            uint32_t rb = R_VGT_STRMOUT_SIZE_0 + 16 * i;
            uint64_t soff = (uint64_t)DCTX(d, rb + 12) * 4;       /* VGT_STRMOUT_BUFFER_OFFSET (dwords): resume point */
            uint64_t base = ((uint64_t)DCTX(d, rb + 8) << 8) + soff;
            uint64_t sz = (uint64_t)DCTX(d, rb) * 4;
            uint32_t eff;

            sz = sz > soff ? sz - soff : 0;
            uint64_t off, contig;

            if (!(so_en & (1u << i)) || !base || !sz) {
                continue;
            }
            if (rv_vram_off(rv, base, &off, &contig)) {
                rv_flush_range(rv, off, sz > contig ? contig : sz);
                di->so_buf[i].addr = rv->vram_addr + off;
                di->so_buf[i].size = sz > contig ? contig : sz;
                so_vram[i] = true;
            } else {
                di->so_buf[i].addr = resolve_buffer(rv, base, sz, &eff);
                di->so_buf[i].size = di->so_buf[i].addr ? eff : 0;
                so_host[i] = rv->up_ptr + (di->so_buf[i].addr - rv->up_addr);
            }
            di->so_buf[i].stride = DCTX(d, rb + 4) * 4;
            so_gpu[i] = base;
            so_len[i] = di->so_buf[i].size;
            if (RV_ENV("R600VK_SOLOG")) {
                static unsigned nso;

                if (nso++ < 200) {
                    rv_log(rv, 0, "SOLOG draw %" PRIu64 " buf%d base %#" PRIx64 " size %#" PRIx64 " stride %u prim %u n %u vram=%d", rv->draw_seq, i, base, sz,
                           DCTX(d, rb + 4) * 4, d->prim_type, d->num_indices, so_vram[i]);
                }
            }
        }
    }
    uint32_t nidx = 0;
    VkDeviceSize idx_off = 0;
    bool indexed = d->kind != R600_DRAW_AUTO || pi.expand;

    if (indexed) {
        nidx = build_indices(rv, d, &pi, NULL, &idx_off);
        if (!nidx) {
            return -8;
        }
    }

    PM(6);
    /* ---- viewport / scissor ---- */
    float guard_kx = 1.0f, guard_ky = 1.0f;
#ifdef R600ISA_HAS_GUARD_BAND
    {
        const float *gv = (const float *)&DCTX(d, R_PA_CL_VPORT_XSCALE);
        float sx = (vte & 1) ? fabsf(gv[0]) : fbw / 2.0f, sy = (vte & 4) ? fabsf(gv[2]) : fbh / 2.0f;

        guard_kx = sx > 0.0f ? fmaxf(1.0f, 8192.0f / sx) : 1.0f;
        guard_ky = sy > 0.0f ? fmaxf(1.0f, 8192.0f / sy) : 1.0f;
        di->clip_inv[0] = 1.0f / guard_kx;
        di->clip_inv[1] = 1.0f / guard_ky;
    }
#else
    di->clip_inv[0] = di->clip_inv[1] = 1.0f;
#endif
    VkViewport vpt;
    VkRect2D sc;
    {
        const float *vp = (const float *)&DCTX(d, R_PA_CL_VPORT_XSCALE);
        bool dx = clipc & (1u << 19);
        float xo = (vte & 2) ? vp[1] : fbw / 2.0f, xs = (vte & 1) ? vp[0] : fbw / 2.0f;
        float yo = (vte & 8) ? vp[3] : fbh / 2.0f, ys = (vte & 4) ? vp[2] : fbh / 2.0f;
        float zsc = (vte & 16) ? vp[4] : 0.5f, zof = (vte & 32) ? vp[5] : 0.5f;
        float zmin, zmax;
        rect r, win;
        uint32_t scm = DCTX(d, R_PA_SC_MODE_CNTL);

        if (sc_mode & (1u << 16)) {
            xo += wox;
            yo += woy;
        }
        vpt.x = xo - xs * guard_kx;
        vpt.y = yo - ys * guard_ky;
        vpt.width = 2 * xs * guard_kx;
        vpt.height = 2 * ys * guard_ky;
        if (!(vte & 16) && !(vte & 32)) {
            zmin = 0.0f;
            zmax = 1.0f;
        } else if (dx) {
            zmin = zof;
            zmax = zof + zsc;
        } else {
            zmin = zof - zsc;
            zmax = zof + zsc;
        }
        if (zmin > zmax) {
            float t = zmin; zmin = zmax; zmax = t;
        }
        vpt.minDepth = zmin < 0 ? 0 : zmin > 1 ? 1 : zmin;
        vpt.maxDepth = zmax < 0 ? 0 : zmax > 1 ? 1 : zmax;
        if (zclear) {
            float cz = u2f(DCTX(d, 0x2802cu));

            vpt.minDepth = vpt.maxDepth = cz < 0 ? 0 : cz > 1 ? 1 : cz;
        }

        uint32_t wtl = DCTX(d, R_PA_SC_WIN_SCISSOR_TL);
        win = reg_rect(wtl, DCTX(d, R_PA_SC_WIN_SCISSOR_BR), wox, woy, !(wtl & (1u << 31)));
        r = reg_rect(DCTX(d, R_PA_SC_SCREEN_TL), DCTX(d, R_PA_SC_SCREEN_BR), 0, 0, false);
        r = rect_isect(r, win);
        {
            uint32_t gtl = DCTX(d, R_PA_SC_GEN_SCISSOR_TL);

            r = rect_isect(r, reg_rect(gtl, DCTX(d, R_PA_SC_GEN_SCISSOR_BR), wox, woy, !(gtl & (1u << 31))));
        }
        if (scm & (1u << 16)) {
            r = rect_isect(r, reg_rect(DCTX(d, R_PA_SC_VPORT_SCISSOR_TL), DCTX(d, R_PA_SC_VPORT_SCISSOR_BR), 0, 0, false));
        }
        r = rect_isect(r, (rect){ 0, 0, (int32_t)fbw, (int32_t)fbh });
        sc.offset.x = r.x0;
        sc.offset.y = r.y0;
        sc.extent.width = r.x1 - r.x0;
        sc.extent.height = r.y1 - r.y0;
        if (!sc.extent.width || !sc.extent.height) {
            rv_log(rv, 2, "draw skipped: fully scissored out");
            return 0;       /* fully scissored out */
        }
        if (rv->capture_dir && rv->cap_sc_w && sc.extent.width == rv->cap_sc_w && sc.extent.height == rv->cap_sc_h &&
            rv->capture_count < rv->capture_max) {
            capture_draw(rv, d);
        }
    }

    PM(7);
    /* ---- PA_SC_CLIPRECT_n / PA_SC_CLIPRECT_RULE: up to 4 rectangles; the 16-bit rule is indexed by the 4-bit
     * "inside rect n" mask of a pixel (bit set = draw).  Decompose the scissor into disjoint cells that share a mask. */
    VkRect2D cells[128];
    uint32_t ncell = 0;
    {
        uint32_t rule = DCTX(d, 0x2820cu) & 0xffff;
        int32_t rx0[4], ry0[4], rx1[4], ry1[4];
        int32_t xs[10], ys[10];
        uint32_t nx = 0, ny = 0;
        int32_t cx0 = sc.offset.x, cy0 = sc.offset.y, cx1 = sc.offset.x + (int32_t)sc.extent.width,
                cy1 = sc.offset.y + (int32_t)sc.extent.height;

        if (rule == 0xffff || rule == 0 || so_en || rv->occlusion_on || rv->no_cliprect) {   /* 0 = never programmed */
            cells[ncell++] = sc;
        } else {
            xs[nx++] = cx0; xs[nx++] = cx1; ys[ny++] = cy0; ys[ny++] = cy1;
            for (int i = 0; i < 4; i++) {
                uint32_t tl = DCTX(d, 0x28210u + 8 * i), br = DCTX(d, 0x28214u + 8 * i);

                /* Apple's rects carry junk in bit 14 of some fields (758 shows up as 17142 = 758 + 0x4000): the
                 * hardware coordinates are 14 bits. */
                rx0[i] = tl & 0x3fff; ry0[i] = (tl >> 16) & 0x3fff;
                rx1[i] = br & 0x3fff; ry1[i] = (br >> 16) & 0x3fff;
                if (rv->clip_winoff) {
                    rx0[i] += wox; rx1[i] += wox; ry0[i] += woy; ry1[i] += woy;
                }
                if (rx1[i] > rx0[i] && ry1[i] > ry0[i]) {
                    int32_t v;

                    v = rx0[i]; if (v > cx0 && v < cx1) xs[nx++] = v;
                    v = rx1[i]; if (v > cx0 && v < cx1) xs[nx++] = v;
                    v = ry0[i]; if (v > cy0 && v < cy1) ys[ny++] = v;
                    v = ry1[i]; if (v > cy0 && v < cy1) ys[ny++] = v;
                }
            }
            for (uint32_t a = 1; a < nx; a++) { int32_t t = xs[a]; int b = a - 1; while (b >= 0 && xs[b] > t) { xs[b + 1] = xs[b]; b--; } xs[b + 1] = t; }
            for (uint32_t a = 1; a < ny; a++) { int32_t t = ys[a]; int b = a - 1; while (b >= 0 && ys[b] > t) { ys[b + 1] = ys[b]; b--; } ys[b + 1] = t; }
            for (uint32_t yi = 0; yi + 1 < ny; yi++) {
                int32_t run0 = 0;
                bool in_run = false;

                if (ys[yi + 1] <= ys[yi]) {
                    continue;
                }
                for (uint32_t xi = 0; xi + 1 <= nx; xi++) {
                    bool pass = false;

                    if (xi + 1 < nx && xs[xi + 1] > xs[xi]) {
                        uint32_t m = 0;

                        for (int i = 0; i < 4; i++) {
                            if (xs[xi] >= rx0[i] && xs[xi] < rx1[i] && ys[yi] >= ry0[i] && ys[yi] < ry1[i]) {
                                m |= 1u << i;
                            }
                        }
                        pass = (rule >> m) & 1;
                    }
                    if (pass && !in_run) {
                        run0 = xs[xi];
                        in_run = true;
                    }
                    if (!pass && in_run) {
                        if (ncell < 128) {
                            cells[ncell++] = (VkRect2D){ { run0, ys[yi] }, { (uint32_t)(xs[xi] - run0), (uint32_t)(ys[yi + 1] - ys[yi]) } };
                        }
                        in_run = false;
                    }
                }
            }
            if (rv->trace) {
                rv_log(rv, 2, "cliprect rule %#x -> %u cells (scissor %d,%d..%d,%d) rects (%d,%d..%d,%d) (%d,%d..%d,%d) (%d,%d..%d,%d) (%d,%d..%d,%d) winoff %d,%d", rule, ncell, cx0, cy0, cx1, cy1,
                       rx0[0], ry0[0], rx1[0], ry1[0], rx0[1], ry0[1], rx1[1], ry1[1], rx0[2], ry0[2], rx1[2], ry1[2], rx0[3], ry0[3], rx1[3], ry1[3], wox, woy);
            }
        }
    }

    if (rv->capture_dir && RV_ENV("R600VK_CAPTURE_REGION") && rv->capture_count < rv->capture_max && d->struct_size == sizeof(*d)) {
        static int rg[4] = { -1 };

        if (rg[0] == -1) {
            sscanf(RV_ENV("R600VK_CAPTURE_REGION"), "%d,%d,%d,%d", &rg[0], &rg[1], &rg[2], &rg[3]);
        }
        if (fbw == 1280 && fbh == 800) {
            bool hit = false;

            if (ncell) {
                for (uint32_t c_ = 0; c_ < ncell; c_++) {
                    hit |= cells[c_].offset.x < rg[2] && cells[c_].offset.x + (int)cells[c_].extent.width > rg[0] &&
                           cells[c_].offset.y < rg[3] && cells[c_].offset.y + (int)cells[c_].extent.height > rg[1];
                }
            } else {
                hit = sc.offset.x < rg[2] && sc.offset.x + (int)sc.extent.width > rg[0] &&
                      sc.offset.y < rg[3] && sc.offset.y + (int)sc.extent.height > rg[1];
            }
            if (hit && rv->cap_match++ >= rv->cap_skip) {
                capture_draw(rv, d);
            }
        }
    }

    PM(8);
    /* ---- descriptors ---- */
    VkDescriptorSet dset = VK_NULL_HANDLE;
    {
        VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                           .descriptorPool = rv->dpool, .descriptorSetCount = 1,
                                           .pSetLayouts = &pipe->dsl };
        VkWriteDescriptorSet wr[2 * R600ISA_MAX_BINDINGS];
        VkDescriptorImageInfo ii[2 * R600ISA_MAX_BINDINGS];
        uint32_t nw = 0;

        if (CK_VK(rv, vkAllocateDescriptorSets(rv->dev, &ai, &dset))) {
            return -9;
        }
        for (int s = 0; s < 2; s++) {
            if (!shs[s]) {
                continue;
            }
            for (uint32_t i = 0; i < shs[s]->out.nbindings; i++) {
                const r600isa_binding *b = &shs[s]->out.bindings[i];

                ii[nw] = (VkDescriptorImageInfo){ 0 };
                wr[nw] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dset, .dstBinding = b->binding,
                    .descriptorCount = 1, .pImageInfo = &ii[nw],
                };
                if (b->kind == R600ISA_BIND_TEXTURE) {
                    ii[nw].imageView = tex_s[s][i]->view;
                    ii[nw].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                    wr[nw].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                } else {
                    ii[nw].sampler = samp_s[s][i];
                    wr[nw].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
                }
                nw++;
            }
        }
        if (nw) {
            vkUpdateDescriptorSets(rv->dev, nw, wr, 0, NULL);
        }
    }

    if (!rv->trace && nidx >= 300 && RV_ENV("R600VK_GEOLOG")) {
            trace_geometry(rv, di, indexed, idx_off, nidx, 1);
        }
        if (rv->trace) {
        const float *c0v = di->stage[R600_STAGE_VS].kcache[0].addr ? NULL : NULL;
        float vcb[8] = { 0 }, pcb[4] = { 0 };

        (void)c0v;
        for (int st = 0; st < 2; st++) {
            const r600_drawinfo_buffer *kb = &di->stage[st == 0 ? R600_STAGE_PS : R600_STAGE_VS].kcache[0];
            uint64_t off;

            if (kb->addr >= rv->vram_addr && kb->addr < rv->vram_addr + rv->host.vram_size) {
                off = kb->addr - rv->vram_addr;
                memcpy(st ? vcb : pcb, (uint8_t *)rv->host.vram + off, st ? 32 : 16);
            } else if (kb->addr >= rv->up_addr && kb->addr < rv->up_addr + RV_UPLOAD_SIZE) {
                memcpy(st ? vcb : pcb, rv->up_ptr + (kb->addr - rv->up_addr), st ? 32 : 16);
            }
        }
        rv_log(rv, 2, "  [vs id %" PRIu64 " ps id %" PRIu64 "] detail: vp=(%.1f,%.1f %.1fx%.1f z %.3f-%.3f) sc=(%d,%d %ux%u) nidx=%u fb=%ux%u nrt=%u zs=%d | "
               "vs kc0 addr=%#" PRIx64 " sz=%u [%g %g %g %g | %g %g %g %g] | ps kc0 sz=%u [%g %g %g %g] | vs vtx0 sz=%u stride=%u | "
               "binds vs=%u ps=%u | blend=%u/%#x cull=%u",
               vs->id, ps ? ps->id : 0, vpt.x, vpt.y, vpt.width, vpt.height, vpt.minDepth, vpt.maxDepth, sc.offset.x, sc.offset.y,
               sc.extent.width, sc.extent.height, nidx, fbw, fbh, nrt, zs != NULL,
               di->stage[R600_STAGE_VS].kcache[0].addr, di->stage[R600_STAGE_VS].kcache[0].size,
               vcb[0], vcb[1], vcb[2], vcb[3], vcb[4], vcb[5], vcb[6], vcb[7],
               di->stage[R600_STAGE_PS].kcache[0].size, pcb[0], pcb[1], pcb[2], pcb[3],
               di->stage[R600_STAGE_VS].vtx[0].size, di->stage[R600_STAGE_VS].vtx[0].stride,
               vs->out.nbindings, ps ? ps->out.nbindings : 0, pk.blend_en[0], pk.blend[0][0], pk.cull);
    }

    if (rv->trace) {
        char buf[400] = "";
        int n = 0;

        for (uint32_t r = 0; r < R600_NUM_RESOURCES && n < 360; r++) {
            uint32_t ty = FLD(r600_res_c(d, r)[6], 30, 2);

            if (ty) {
                n += snprintf(buf + n, sizeof(buf) - n, " %u:t%u/%#x/%#x", r, ty, r600_res_c(d, r)[0], r600_res_c(d, r)[1]);
            }
        }
        rv_log(rv, 2, "  resources:%s", buf);
        rv_log(rv, 2, "  ps vtx0: addr=%#" PRIx64 " size=%u stride=%u fmt=%#x", di->stage[R600_STAGE_PS].vtx[0].addr,
               di->stage[R600_STAGE_PS].vtx[0].size, di->stage[R600_STAGE_PS].vtx[0].stride, ps ? ps_key.tex[0].buf_fmt : 0);
        rv_log(rv, 2, "  io: vs_param_mask=%#x ps_input_mask=%#x ps_color_mask=%#x ps uses_frag_coord=%d vs uses_vertex_id=%d",
               vs->out.vs_param_mask, ps ? ps->out.ps_input_mask : 0, ps ? ps->out.ps_color_mask : 0,
               ps ? ps->out.uses_frag_coord : 0, vs->out.uses_vertex_id);
        rv_log(rv, 2, "  gs: mode=%#x outprim=%#x maxvert=%u es=%#x gs=%#x copy(vs)=%#x gs_in=%d gs_obj=%s", DCTX(d, R_VGT_GS_MODE), DCTX(d, R_VGT_GS_OUT_PRIM_TYPE), DCTX(d, R_VGT_GS_MAX_VERT_OUT), DCTX(d, R_SQ_PGM_START_ES) << 8, DCTX(d, R_SQ_PGM_START_GS) << 8, DCTX(d, R_SQ_PGM_START_VS) << 8, pi.gs_in, gs ? "yes" : "no");
        if (nidx >= 100) {
            trace_geometry(rv, di, indexed, idx_off, nidx, 2);
        }
        rv_log(rv, 2, "  spi: ps_in_ctl0=%#x ctl1=%#x cntl[0..3]=%#x %#x %#x %#x vs_out_id[0..3]=%#x %#x %#x %#x shader_mask=%#x clip=%#x vte=%#x vsout=%#x",
               ps_key.spi_ps_in_control_0, ps_key.spi_ps_in_control_1, ps_key.spi_ps_input_cntl[0], ps_key.spi_ps_input_cntl[1],
               ps_key.spi_ps_input_cntl[2], ps_key.spi_ps_input_cntl[3], ps_key.spi_vs_out_id[0], ps_key.spi_vs_out_id[1],
               ps_key.spi_vs_out_id[2], ps_key.spi_vs_out_id[3], ps_key.cb_shader_mask, clipc, vte, ps_key.pa_cl_vs_out_cntl);
    }

    PM(9);
    /* ---- record + submit ---- */
    if (rv_cmd_begin(rv)) {
        return -10;
    }
    rv_barrier_all(rv);
    {
        VkRenderingAttachmentInfo ca[8], da = { 0 };
        VkRenderingInfo ri = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { fbw, fbh } },
            .layerCount = 1, .colorAttachmentCount = nrt, .pColorAttachments = ca,
        };
        const float *bc = (const float *)&DCTX(d, R_CB_BLEND_RED);
        uint32_t sr = DCTX(d, R_DB_STENCILREFMASK), sb = DCTX(d, R_DB_STENCILREFMASK_BF);

        if (sclear) {
            sr = sb = (DCTX(d, 0x28028u) & 0xff) | 0xff00u | 0xff0000u;
        }
        float line_w = FLD(DCTX(d, R_PA_SU_LINE_CNTL), 0, 16) / 8.0f;

        for (uint32_t i = 0; i < nrt; i++) {
            ca[i] = (VkRenderingAttachmentInfo){
                .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                .imageView = rt[i] ? rt[i]->view : VK_NULL_HANDLE, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            };
        }
        if (zs) {
            da = (VkRenderingAttachmentInfo){
                .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = depth_view,
                .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            };
            ri.pDepthAttachment = &da;
            if (pk.depth_fmt == VK_FORMAT_D24_UNORM_S8_UINT) {
                ri.pStencilAttachment = &da;
            }
        }
        if (rv->occlusion_on) {
            if (!rv->occ_pool) {
                VkQueryPoolCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                             .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 1 };
                vkCreateQueryPool(rv->dev, &qi, NULL, &rv->occ_pool);
            }
            vkCmdResetQueryPool(rv->cb, rv->occ_pool, 0, 1);
        }
        vkCmdBeginRendering(rv->cb, &ri);
        if (rv->occlusion_on && rv->occ_pool) {
            vkCmdBeginQuery(rv->cb, rv->occ_pool, 0, VK_QUERY_CONTROL_PRECISE_BIT);
        }
        vkCmdBindPipeline(rv->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->pipe);
        vkCmdSetViewport(rv->cb, 0, 1, &vpt);
        vkCmdSetBlendConstants(rv->cb, bc);
        vkCmdSetStencilCompareMask(rv->cb, VK_STENCIL_FACE_FRONT_BIT, FLD(sr, 8, 8));
        vkCmdSetStencilWriteMask(rv->cb, VK_STENCIL_FACE_FRONT_BIT, FLD(sr, 16, 8));
        vkCmdSetStencilReference(rv->cb, VK_STENCIL_FACE_FRONT_BIT, FLD(sr, 0, 8));
        vkCmdSetStencilCompareMask(rv->cb, VK_STENCIL_FACE_BACK_BIT, FLD(sb, 8, 8));
        vkCmdSetStencilWriteMask(rv->cb, VK_STENCIL_FACE_BACK_BIT, FLD(sb, 16, 8));
        vkCmdSetStencilReference(rv->cb, VK_STENCIL_FACE_BACK_BIT, FLD(sb, 0, 8));
        vkCmdSetDepthBias(rv->cb, CTXF(d, R_PA_SU_POLY_OFFSET_FRONT_OFFSET), 0.0f,
                          CTXF(d, R_PA_SU_POLY_OFFSET_FRONT_SCALE));
        vkCmdSetLineWidth(rv->cb, line_w < 1.0f ? 1.0f : line_w);
        vkCmdBindDescriptorSets(rv->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->layout, 0, 1, &dset, 0, NULL);
        vkCmdPushConstants(rv->cb, pipe->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
                           VK_SHADER_STAGE_GEOMETRY_BIT, 0, 8, &di_addr);
        if (indexed) {
            vkCmdBindIndexBuffer(rv->cb, rv->up_buf, idx_off, VK_INDEX_TYPE_UINT32);
        }
        for (uint32_t ci = 0; ci < ncell; ci++) {
            vkCmdSetScissor(rv->cb, 0, 1, &cells[ci]);
            if (indexed) {
                vkCmdDrawIndexed(rv->cb, nidx, d->num_instances, 0,
                                 (int32_t)DCTX(d, R_VGT_INDX_OFFSET), d->start_instance);
            } else {
                vkCmdDraw(rv->cb, d->num_indices, d->num_instances, 0, d->start_instance);
            }
        }
        if (rv->occlusion_on && rv->occ_pool) {
            vkCmdEndQuery(rv->cb, rv->occ_pool, 0);
        }
        vkCmdEndRendering(rv->cb);
    }
    rv_barrier_all(rv);
    ret = 0;
    rv->batch_draws++;
    if (so_en || rv->nobatch || (rv->occlusion_on && rv->occ_pool)) {
        ret = rv_cmd_submit_keep(rv) ? -11 : 0;
        if (!ret && rv->occlusion_on && rv->occ_pool) {
            uint64_t n = 0;

            if (vkGetQueryPoolResults(rv->dev, rv->occ_pool, 0, 1, sizeof(n), &n, sizeof(n),
                                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
                rv->samples_passed += n;
            }
        }     /* stream-out counts are written by the GPU: read them back now */
    }
    if (ret == 0) {
        for (int i = 0; i < 4; i++) {
            rv->last_so_count[i] = gs ? di->so_count[i] : (so_en & (1u << i)) ? d->num_indices * d->num_instances : 0;
        }
        for (int i = 0; i < 4; i++) {
            if (so_len[i] && rv->trace) {
                uint32_t w0 = 0;

                if (so_host[i]) {
                    memcpy(&w0, so_host[i], 4);
                }
                rv_log(rv, 2, "streamout buf%d gpu=%#" PRIx64 " len=%" PRIu64 " stride=%u emitted=%u first_dword=%#x vram=%d", i, so_gpu[i],
                       so_len[i], di->so_buf[i].stride, rv->last_so_count[i], w0, so_vram[i]);
            }
            if (so_vram[i]) {
                uint64_t off;

                if (rv_vram_off(rv, so_gpu[i], &off, NULL)) {
                    rv_invalidate_range(rv, off, so_len[i]);
                }
            } else if (so_host[i] && rv->host.write_gpu_mem) {
                rv->host.write_gpu_mem(rv->host.opaque, so_gpu[i], so_host[i], so_len[i]);
            }
        }
        for (uint32_t i = 0; i < nrt; i++) {
            if (rt[i]) {
                rv_surf_set_dirty(rv, rt[i], true);
                rt[i]->valid = true;
                rt[i]->wstamp = ++rv->wseq;
                rv_mark_rows(rt[i], &sc);
            }
        }
        if (zs) {
            rv_surf_set_dirty(rv, zs, true);
            zs->valid = true;
            zs->wstamp = ++rv->wseq;
        }
        rv->n_draws++;
    }
    return ret;
}

static int draw_impl(r600vk *rv, const r600_draw *d)
{
    int rc;

    if (rv->up_off > RV_UPLOAD_SIZE / 2 || rv->batch_draws >= 1500) {
        rv_cmd_submit(rv);
    }
    rv_trim_buffers(rv);
    rv->in_draw = true;
    rc = draw_inner(rv, d);
    rv->in_draw = false;
    return rc;
}

/* ---- draw capture for offline replay (tests/vk/replay.c) ---- */

#define R6CAP_MAGIC 0x50414352u      /* "RCAP" */

static void cap_blob(r600vk *rv, FILE *f, uint64_t addr, uint64_t len)
{
    uint8_t *buf;

    if (!len || len > (64u << 20)) {
        return;
    }
    buf = malloc(len);
    if (buf && rv_read_gpu(rv, addr, buf, len)) {
        uint64_t hdr[2] = { addr, len };

        fwrite(hdr, sizeof(hdr), 1, f);
        fwrite(buf, 1, len, f);
    } else if (buf) {
        for (uint64_t l2 = len / 2; l2 >= 4096; l2 /= 2) {      /* guest mapping may be shorter than estimated */
            if (rv_read_gpu(rv, addr, buf, l2)) {
                uint64_t hdr[2] = { addr, l2 };

                fwrite(hdr, sizeof(hdr), 1, f);
                fwrite(buf, 1, l2, f);
                break;
            }
        }
    }
    free(buf);
}

static void capture_draw(r600vk *rv, const r600_draw *d)
{
    char path[512];
    FILE *f;
    uint32_t np, nb, gsz;
    r600_cfg_geometry(&rv->cfg, &np, &nb, &gsz);
    uint32_t hdr[4] = { R6CAP_MAGIC, 1, sizeof(*d), np | nb << 8 | (gsz / 256) << 16 };

    snprintf(path, sizeof(path), "%s/cap%03u.r6cap", rv->capture_dir, rv->capture_count++);
    rv_log(rv, 0, "CAPTURE %s device_draw=%" PRIu64 " prim=%u n=%u vs=%#x ps=%#x fs=%#x cb0=%#x vte=%#x", path, d->draw_serial, d->prim_type, d->num_indices,
           DCTX(d, R_SQ_PGM_START_VS) << 8, DCTX(d, R_SQ_PGM_START_PS) << 8, DCTX(d, R_SQ_PGM_START_FS) << 8, DCTX(d, R_CB_COLOR0_BASE) << 8, DCTX(d, R_PA_CL_VTE_CNTL));
    f = fopen(path, "wb");
    if (!f) {
        return;
    }
    fwrite(hdr, sizeof(hdr), 1, f);
    fwrite(d, sizeof(*d), 1, f);
    /* programs */
    static const uint32_t pgm[] = { R_SQ_PGM_START_PS, R_SQ_PGM_START_VS, R_SQ_PGM_START_FS,
                                    R_SQ_PGM_START_ES, R_SQ_PGM_START_GS };
    for (unsigned i = 0; i < sizeof(pgm) / sizeof(pgm[0]); i++) {
        uint64_t a = (uint64_t)DCTX(d, pgm[i]) << 8;

        if (a) {
            cap_blob(rv, f, a, 8192);
        }
    }
    /* constant buffers */
    for (int st = 0; st < 3; st++) {
        uint32_t cache = st == 0 ? R_SQ_ALU_CONST_CACHE_PS_0 : st == 1 ? R_SQ_ALU_CONST_CACHE_VS_0 : 0x289c0u;
        uint32_t size = st == 0 ? R_SQ_ALU_CONST_BUFFER_SIZE_PS_0 : st == 1 ? R_SQ_ALU_CONST_BUFFER_SIZE_VS_0 : 0x281c0u;

        for (int i = 0; i < 16; i++) {
            uint64_t a = (uint64_t)DCTX(d, cache + 4 * i) << 8;
            uint32_t sz = FLD(DCTX(d, size + 4 * i), 0, 9) * 256;

            if (a && sz) {
                cap_blob(rv, f, a, sz);
            }
        }
    }
    /* buffer and texture resources */
    for (uint32_t r = 0; r < R600_NUM_RESOURCES; r++) {
        const uint32_t *res = r600_res_c(d, r);
        uint32_t ty = FLD(res[6], 30, 2);

        if (ty == 3) {
            cap_blob(rv, f, res[0] | ((uint64_t)FLD(res[2], 0, 8) << 32), (uint64_t)res[1] + 1);
        } else if (ty == 2) {
            uint64_t pitch = (FLD(res[0], 8, 11) + 1) * 8, h = FLD(res[1], 0, 13) + 1, bytes;
            rv_fmt tf;
            uint32_t tbpp = rv_tex_format(FLD(res[1], 26, 6), FLD(res[4], 8, 2), FLD(res[4], 0, 2) == 1, FLD(res[4], 11, 1), &tf) ? tf.bpp : 4;

            bytes = pitch * ((h + 31) & ~31ull) * tbpp;
            if (bytes > (64u << 20)) {
                bytes = 64u << 20;          /* huge 'unbounded' linear data textures: the first 64 MiB (rows the draw can address) */
            }
            cap_blob(rv, f, (uint64_t)res[2] << 8, bytes);
        }
    }
    if (d->kind == R600_DRAW_INDEXED) {
        cap_blob(rv, f, d->index_gpu_addr, (uint64_t)d->num_indices * (d->index_size == 16 ? 2 : 4));
    }
    if (d->kind == R600_DRAW_IMMD && d->num_imm_indices) {
        uint64_t hdr2[2] = { 0xF000000000000000ull, (uint64_t)d->num_imm_indices * 4 };

        fwrite(hdr2, sizeof(hdr2), 1, f);       /* replay.c points imm_indices at this blob */
        fwrite(d->imm_indices, 4, d->num_imm_indices, f);
    }
    /* render targets and depth (current contents) */
    for (int i = 0; i < 8; i++) {
        uint32_t size = DCTX(d, R_CB_COLOR0_SIZE + 4 * i);
        uint64_t a = (uint64_t)DCTX(d, R_CB_COLOR0_BASE + 4 * i) << 8;

        if (a && FLD(DCTX(d, R_CB_COLOR0_INFO + 4 * i), 2, 6)) {
            cap_blob(rv, f, a, (uint64_t)(FLD(size, 10, 20) + 1) * 64 * 16);
        }
    }
    if (FLD(DCTX(d, R_DB_DEPTH_INFO), 0, 3)) {
        cap_blob(rv, f, (uint64_t)DCTX(d, R_DB_DEPTH_BASE) << 8,
                 (uint64_t)(FLD(DCTX(d, R_DB_DEPTH_SIZE), 10, 20) + 1) * 64 * 4);
    }
    fclose(f);
    rv_log(rv, 2, "captured draw to %s", path);
}


static int r600vk_draw_inner2(r600vk *rv, const r600_draw *d);

int r600vk_draw(r600vk *rv, const r600_draw *d)
{
    uint64_t t0 = rv->stats ? now_ns() : 0;
    int rc = r600vk_draw_inner2(rv, d);

    if (rv->stats) {
        rv->st_draw_ns += now_ns() - t0;
        if (++rv->st_draws % 2000 == 0) {
            rv_log(rv, 0, "PROF us/draw: setup %.1f rt %.1f ds %.1f shaders %.1f pipekey %.1f textures %.1f drawinfo+idx+vbuf %.1f vp %.1f cliprect %.1f desc %.1f (rest = record etc.)",
                   rv->prof_ns[0] / 1e3 / rv->st_draws, rv->prof_ns[1] / 1e3 / rv->st_draws, rv->prof_ns[2] / 1e3 / rv->st_draws, rv->prof_ns[3] / 1e3 / rv->st_draws,
                   rv->prof_ns[4] / 1e3 / rv->st_draws, rv->prof_ns[5] / 1e3 / rv->st_draws, rv->prof_ns[6] / 1e3 / rv->st_draws, rv->prof_ns[7] / 1e3 / rv->st_draws,
                   rv->prof_ns[8] / 1e3 / rv->st_draws, rv->prof_ns[9] / 1e3 / rv->st_draws);
            rv_log(rv, 0, "STATS %" PRIu64 " draws: %.1f us/draw total, cpu_sync %.1f us/draw (%" PRIu64 " calls), writebacks %" PRIu64
                   " (%.1f us each), uploads %" PRIu64 " (%.1f us each)", rv->st_draws, rv->st_draw_ns / 1e3 / rv->st_draws,
                   rv->st_sync_ns / 1e3 / rv->st_draws, rv->st_sync_n, rv->st_wb_n, rv->st_wb_n ? rv->st_wb_ns / 1e3 / rv->st_wb_n : 0.0,
                   rv->st_up_n, rv->st_up_n ? rv->st_up_ns / 1e3 / rv->st_up_n : 0.0);
             rv_log(rv, 0, "STATS gpu: submits %" PRIu64 " (%.1f draws/submit) queueSubmit %.1f us wait %.1f ms each | translate %" PRIu64 " (%.1f ms each) pipelines %" PRIu64 " (%.1f ms each)", rv->st_sub_n, rv->st_sub_n ? (double)rv->st_sub_draws / rv->st_sub_n : 0.0,
                    rv->st_sub_n ? rv->st_sub_ns / 1e3 / rv->st_sub_n : 0.0, rv->st_sub_n ? rv->st_wait_ns / 1e6 / rv->st_sub_n : 0.0, rv->st_xl_n, rv->st_xl_n ? rv->st_xl_ns / 1e6 / rv->st_xl_n : 0.0, rv->st_pipe_n, rv->st_pipe_n ? rv->st_pipe_ns / 1e6 / rv->st_pipe_n : 0.0);
             rv_log(rv, 0, "STATS wb gpu-path %" PRIu64 " (%.1f us each) cpu-path %" PRIu64 " (%.1f us each, %" PRIu64 " gart)", rv->st_wbg_n, rv->st_wbg_n ? rv->st_wbg_ns / 1e3 / rv->st_wbg_n : 0.0, rv->st_wbc_n, rv->st_wbc_n ? rv->st_wbc_ns / 1e3 / rv->st_wbc_n : 0.0, rv->st_wbgart_n);
        }
    }
    return rc;
}

static int r600vk_draw_inner2(r600vk *rv, const r600_draw *d)
{
    int rc;

    rv->draw_seq++;
    if (rv->capture_dir && rv->capture_count < rv->capture_max && d->struct_size == sizeof(*d)) {
        bool want;

        if (RV_ENV("R600VK_CAPTURE_TEXADDR")) {
            static uint64_t ta;
            uint32_t k_;

            if (!ta) {
                ta = strtoull(RV_ENV("R600VK_CAPTURE_TEXADDR"), NULL, 0);
            }
            want = false;
            for (k_ = 0; k_ < 2 && !want; k_++) {
                const uint32_t *t0 = r600_res_c(d, R600_RES_PS_FIRST + k_);

                want = FLD(t0[6], 30, 2) == 2 && ((uint64_t)t0[2] << 8) == ta;
            }
        } else if (rv->cap_tex_w) {
            const uint32_t *t0 = r600_res_c(d, R600_RES_PS_FIRST);

            want = FLD(t0[6], 30, 2) == 2 && FLD(t0[0], 19, 13) + 1 == rv->cap_tex_w && FLD(t0[1], 0, 13) + 1 == rv->cap_tex_h;
        } else if (rv->cap_cb_w) {
            uint32_t sz = DCTX(d, R_CB_COLOR0_SIZE), cp = (FLD(sz, 0, 10) + 1) * 8, ch = (FLD(sz, 10, 20) + 1) * 64 / cp;

            want = cp == rv->cap_cb_w && (rv->cap_cb_h == 0 || ch == rv->cap_cb_h) && FLD(DCTX(d, R_CB_COLOR0_INFO), 2, 6) != 0 &&
                   (!RV_ENV("R600VK_CAPTURE_MINIDX") || d->num_indices >= strtoul(RV_ENV("R600VK_CAPTURE_MINIDX"), NULL, 0)) &&
                   rv->cap_match++ >= rv->cap_skip;
        } else if (rv->cap_fail) {
            want = false;                       /* only failing draws, captured after the attempt */
        } else if (rv->cap_clip) {
            uint32_t ru = DCTX(d, 0x2820cu) & 0xffff;

            want = ru && ru != 0xffff && rv->cap_match++ >= rv->cap_skip;
        } else if (rv->cap_sc_w) {
            want = false;                       /* captured from draw_inner once the scissor is known */
        } else if (RV_ENV("R600VK_CAPTURE_RECT")) {
            unsigned rx0, ry0, rx1, ry1;
            const float *cq = (const float *)d->alu_const[1];
            float mnx = 1e9f, mny = 1e9f, mxx = -1e9f, mxy = -1e9f;

            sscanf(RV_ENV("R600VK_CAPTURE_RECT"), "%u,%u,%u,%u", &rx0, &ry0, &rx1, &ry1);
            for (int q = 0; q < 4; q++) {
                mnx = cq[q * 4] < mnx ? cq[q * 4] : mnx;
                mny = cq[q * 4 + 1] < mny ? cq[q * 4 + 1] : mny;
                mxx = cq[q * 4] > mxx ? cq[q * 4] : mxx;
                mxy = cq[q * 4 + 1] > mxy ? cq[q * 4 + 1] : mxy;
            }
            want = d->prim_type == R600_PT_RECTLIST && mnx < rx1 && mxx > rx0 && mny < ry1 && mxy > ry0 && mxx - mnx < 1000;
            if (want && RV_ENV("R600VK_CAPTURE_TEXMAXW")) {
                const uint32_t *t0 = r600_res_c(d, R600_RES_PS_FIRST);

                want = FLD(t0[6], 30, 2) == 2 && FLD(t0[0], 19, 13) + 1 <= strtoul(RV_ENV("R600VK_CAPTURE_TEXMAXW"), NULL, 0);
            }
            if (want && RV_ENV("R600VK_CAPTURE_TEXFMT")) {
                want = FLD(r600_res_c(d, R600_RES_PS_FIRST)[1], 26, 6) == strtoul(RV_ENV("R600VK_CAPTURE_TEXFMT"), NULL, 0);
            }
            want = want && rv->cap_match++ >= rv->cap_skip;
        } else if (RV_ENV("R600VK_CAPTURE_BLEND")) {
            want = DCTX(d, R_CB_BLEND0_CONTROL) == strtoul(RV_ENV("R600VK_CAPTURE_BLEND"), NULL, 0);
            if (want && RV_ENV("R600VK_CAPTURE_TEXMAXW")) {
                const uint32_t *t0 = r600_res_c(d, R600_RES_PS_FIRST);

                want = FLD(t0[6], 30, 2) == 2 && FLD(t0[0], 19, 13) + 1 <= strtoul(RV_ENV("R600VK_CAPTURE_TEXMAXW"), NULL, 0);
            }
            if (want && RV_ENV("R600VK_CAPTURE_TEXFMT")) {
                want = FLD(r600_res_c(d, R600_RES_PS_FIRST)[1], 26, 6) == strtoul(RV_ENV("R600VK_CAPTURE_TEXFMT"), NULL, 0);
            }
            want = want && rv->cap_match++ >= rv->cap_skip;
        } else if (RV_ENV("R600VK_CAPTURE_ZCLEAR")) {
            want = DCTX(d, R_CB_TARGET_MASK) == 0 && FLD(DCTX(d, 0x28010u), 0, 6) == 6 && d->prim_type == R600_PT_RECTLIST && rv->cap_match++ >= rv->cap_skip;
        } else if (RV_ENV("R600VK_CAPTURE_KC15")) {
            /* draws whose VS constant buffer 15 starts with KC0.x == <value> (e.g. 640 = the Core Image 'identity' layout) */
            float kc[8] = { 0 };
            uint64_t kb = (uint64_t)DCTX(d, 0x28980u + 4 * 15) << 8;

            static uint64_t watch_base;

            want = kb && rv_read_gpu(rv, kb, kc, sizeof(kc)) && kc[0] == strtof(RV_ENV("R600VK_CAPTURE_KC15"), NULL) && kc[4] == 1.0f && rv->cap_match++ >= rv->cap_skip;
            if (want) {
                watch_base = (uint64_t)DCTX(d, R_CB_COLOR0_BASE) << 8;     /* also capture the draws that read this target */
            } else if (watch_base && ((uint64_t)r600_res_c(d, R600_RES_PS_FIRST)[2] << 8) == watch_base) {
                want = true;
            }
        } else if (RV_ENV("R600VK_CAPTURE_PSMIN")) {
            /* draws whose pixel shader lives at/above this address (e.g. runtime-generated GART programs) */
            want = ((uint64_t)DCTX(d, R_SQ_PGM_START_PS) << 8) >= strtoull(RV_ENV("R600VK_CAPTURE_PSMIN"), NULL, 16) && rv->cap_match++ >= rv->cap_skip;
        } else if (rv->cap_ps) {
            want = ((uint64_t)DCTX(d, R_SQ_PGM_START_PS) << 8) == rv->cap_ps;
        } else if (rv->capture_lo) {
            want = rv->draw_seq >= rv->capture_lo && rv->draw_seq <= rv->capture_hi;
        } else {
            want = RV_ENV("R600VK_CAPTURE_MINIDX") ? (d->num_indices >= strtoul(RV_ENV("R600VK_CAPTURE_MINIDX"), NULL, 0) && rv->cap_match++ >= rv->cap_skip) :
                   (d->num_indices >= 100 || rv->capture_count < 2);
        }
        if (want) {
            capture_draw(rv, d);
        }
    }
    if (d->struct_size == sizeof(*d) && RV_ENV("R600VK_BIGLOG")) {
        static unsigned nbig, ncnt, hist[32][8];
        uint32_t sz_ = DCTX(d, R_CB_COLOR0_SIZE);
        {
            uint32_t w_ = ((sz_ & 0x3ff) + 1) * 8, h_ = (((sz_ >> 10) & 0xfffff) + 1) * 64 / w_;
            static uint32_t seen[64][2];
            static int nseen;

            if (h_ >= 18 && h_ <= 28 && w_ >= 64 && w_ <= 1300 && nseen < 64) {
                int k_;

                for (k_ = 0; k_ < nseen && !(seen[k_][0] == w_ && seen[k_][1] == h_); k_++) {
                }
                if (k_ == nseen) {
                    seen[nseen][0] = w_; seen[nseen][1] = h_; nseen++;
                    rv_log(rv, 1, "MENURT %ux%u cb0 %#x info %#x prim %u n %u", w_, h_, DCTX(d, R_CB_COLOR0_BASE) << 8, DCTX(d, R_CB_COLOR0_INFO), d->prim_type, d->num_indices);
                }
            }
        }

        if (sz_ == 0x5efc4f || sz_ == 0x5ffc4f || (((sz_ & 0x3ff) + 1) * 8 == 640)) {
            uint32_t b_ = d->num_indices < 5 ? 0 : d->num_indices < 20 ? 1 : d->num_indices < 100 ? 2 : d->num_indices < 500 ? 3 : 4;

            hist[d->prim_type & 31][b_]++;
            if (++ncnt % 300 == 0) {
                for (int p_ = 0; p_ < 32; p_++) {
                    if (hist[p_][0] + hist[p_][1] + hist[p_][2] + hist[p_][3] + hist[p_][4]) {
                        rv_log(rv, 1, "HIST prim %d: <5:%u <20:%u <100:%u <500:%u big:%u (kind %u)", p_, hist[p_][0], hist[p_][1], hist[p_][2], hist[p_][3], hist[p_][4], d->kind);
                    }
                }
            }
        }

        if (d->num_indices >= 150 && nbig++ < 40) {
            rv_log(rv, 1, "BIG draw prim %u n %u kind %u inst %u cb0 %#x size %#x z %#x ctl %#x ps %#x", d->prim_type, d->num_indices,
                   d->kind, d->num_instances, DCTX(d, R_CB_COLOR0_BASE) << 8, DCTX(d, R_CB_COLOR0_SIZE), DCTX(d, 0x28010u), DCTX(d, 0x28800u),
                   DCTX(d, R_SQ_PGM_START_PS) << 8);
        }
    }
    if (d->struct_size == sizeof(*d)) {
        static unsigned nucp;
        uint32_t cc_ = DCTX(d, 0x28810u);

        if ((cc_ & 0x3f) && nucp++ < 12) {
            rv_log(rv, 1, "UCP in use: clip_cntl=%#x planes: %g %g %g %g | %g %g %g %g (prim %u n %u)", cc_,
                   u2f(DCTX(d, 0x28e20u)), u2f(DCTX(d, 0x28e24u)), u2f(DCTX(d, 0x28e28u)), u2f(DCTX(d, 0x28e2cu)),
                   u2f(DCTX(d, 0x28e30u)), u2f(DCTX(d, 0x28e34u)), u2f(DCTX(d, 0x28e38u)), u2f(DCTX(d, 0x28e3cu)),
                   d->prim_type, d->num_indices);
        }
    }
    rc = draw_impl(rv, d);
    if (RV_ENV("R600VK_DUMPCB") && d->struct_size == sizeof(*d) && rc >= 0) {
        uint32_t sz2 = DCTX(d, R_CB_COLOR0_SIZE);
        static unsigned seq, ndump;
        unsigned skip2 = RV_ENV("R600VK_DUMPCB_SKIP") ? (unsigned)strtoul(RV_ENV("R600VK_DUMPCB_SKIP"), NULL, 0) : 0;

        unsigned dw_ = 1024, dh_ = 640;

        if (RV_ENV("R600VK_DUMPCB_DIM")) {
            sscanf(RV_ENV("R600VK_DUMPCB_DIM"), "%ux%u", &dw_, &dh_);
        }
        if (((sz2 & 0x3ff) + 1) * 8 == dw_ && ((((sz2 >> 10) & 0xfffff) + 1) * 64 / dw_) == dh_ && FLD(DCTX(d, R_CB_COLOR0_INFO), 2, 6) &&
            DCTX(d, 0x28238u) && seq++ >= skip2 && ndump < (RV_ENV("R600VK_DUMPCB_CROP") ? 3000u : 400u)) {
            r600vk_surface su = { .gpu_addr = (uint64_t)DCTX(d, R_CB_COLOR0_BASE) << 8, .width = dw_, .height = dh_, .pitch_px = dw_,
                                  .bpp = 4, .array_mode = FLD(DCTX(d, R_CB_COLOR0_INFO), 8, 4) };
            char pth[512];

            snprintf(pth, sizeof(pth), "%s/cb_%04u.ppm", RV_ENV("R600VK_DUMPCB"), ndump);
            rv_log(rv, 0, "DUMPCB %u prim=%u n=%u kind=%u pshash=%016llx vshash=%016llx ps=%#x vs=%#x blend=%#x zctl=%#x tmask=%#x", ndump, d->prim_type, d->num_indices, d->kind,
                   (unsigned long long)rv->cur_ps_hash, (unsigned long long)rv->cur_vs_hash, DCTX(d, R_SQ_PGM_START_PS) << 8, DCTX(d, R_SQ_PGM_START_VS) << 8, DCTX(d, R_CB_BLEND0_CONTROL), DCTX(d, 0x28800u), DCTX(d, 0x28238u));
            if (RV_ENV("R600VK_DUMPCB_CROP")) {
                /* dump only a window of the target, and only when it changed since the previous dump */
                static uint8_t *last;
                static uint32_t lastn;
                unsigned cx = 0, cy = 0, cw = 64, ch = 64;
                uint8_t *px = malloc((uint64_t)dw_ * dh_ * 4);

                sscanf(RV_ENV("R600VK_DUMPCB_CROP"), "%u,%u,%u,%u", &cx, &cy, &cw, &ch);
                if (px && !r600vk_scanout(rv, &su, 32, px, dw_ * 4) && cx + cw <= dw_ && cy + ch <= dh_) {
                    uint8_t *cur = malloc((uint64_t)cw * ch * 4);

                    for (unsigned y = 0; cur && y < ch; y++) {
                        memcpy(cur + (uint64_t)y * cw * 4, px + ((uint64_t)(cy + y) * dw_ + cx) * 4, cw * 4);
                    }
                    if (cur && (!last || lastn != cw * ch || memcmp(last, cur, (uint64_t)cw * ch * 4))) {
                        FILE *cf = fopen(pth, "wb");

                        if (cf) {
                            fprintf(cf, "P6\n%u %u\n255\n", cw, ch);
                            for (uint64_t k = 0; k < (uint64_t)cw * ch; k++) {
                                uint8_t rgb[3] = { cur[k * 4 + 2], cur[k * 4 + 1], cur[k * 4] };

                                fwrite(rgb, 1, 3, cf);
                            }
                            fclose(cf);
                        }
                        rv_log(rv, 0, "DUMPCB %u CHANGED crop", ndump);
                        free(last);
                        last = cur;
                        lastn = cw * ch;
                    } else {
                        free(cur);
                        ndump--;            /* unchanged: reuse the slot */
                    }
                }
                free(px);
            } else {
                r600vk_dump_ppm(rv, pth, &su, 32);
            }
            if (rv->capture_dir && RV_ENV("R600VK_CAPTURE_WITH_DUMP") && d->num_indices >= (unsigned)atoi(RV_ENV("R600VK_CAPTURE_WITH_DUMP")) &&
                (RV_ENV("R600VK_CAPTURE_PSHASH") ? (rv->cur_ps_hash == strtoull(RV_ENV("R600VK_CAPTURE_PSHASH"), NULL, 16)) : true) &&
                (!RV_ENV("R600VK_CAPTURE_AT") || (ndump >= (unsigned)atoi(RV_ENV("R600VK_CAPTURE_AT")) && ndump < (unsigned)atoi(RV_ENV("R600VK_CAPTURE_AT")) + (RV_ENV("R600VK_CAPTURE_LEN") ? (unsigned)atoi(RV_ENV("R600VK_CAPTURE_LEN")) : 8u))) && rv->capture_count < rv->capture_max) {
                rv_log(rv, 0, "DUMPCB %u captured as cap%03u", ndump, rv->capture_count);
                capture_draw(rv, d);
            }
            ndump++;
        }
    }
    if (rv->dump_present && RV_ENV("R600VK_DUMP_TEX36") && d->struct_size == sizeof(*d)) {
        const uint32_t *tq = r600_res_c(d, R600_RES_PS_FIRST);

        if (FLD(tq[6], 30, 2) == 2 && FLD(tq[0], 19, 13) + 1 == 256 && FLD(tq[1], 0, 13) + 1 == 36) {
            static uint32_t nq;
            r600vk_surface sq = { .gpu_addr = (uint64_t)tq[2] << 8, .width = 256, .height = 36, .pitch_px = (FLD(tq[0], 8, 11) + 1) * 8,
                                  .bpp = 4, .array_mode = FLD(tq[0], 3, 4) };
            char pq[512];

            snprintf(pq, sizeof(pq), "%s/tex36_%02u.ppm", rv->dump_present, nq++ % 16);
            r600vk_dump_ppm(rv, pq, &sq, 32);
        }
    }
    if (rv->dump_present && d->struct_size == sizeof(*d) && rv->n_present_dumps < 100000) {
        uint32_t sz_ = DCTX(d, R_CB_COLOR0_SIZE);

        static uint32_t seen_;

        const uint32_t *tt_ = r600_res_c(d, R600_RES_PS_FIRST);

        if (FLD(tt_[6], 30, 2) == 2 && FLD(tt_[0], 19, 13) + 1 == 1280 && FLD(tt_[1], 0, 13) + 1 == 800 &&
            ((sz_ & 0x3ff) + 1) * 8 == 1280 && ((((sz_ >> 10) & 0xfffff) + 1) * 64 / 1280) == 800 &&
            seen_++ >= (RV_ENV("R600VK_DUMP_SKIP") ? (uint32_t)strtoul(RV_ENV("R600VK_DUMP_SKIP"), NULL, 0) : 0)) {
            r600vk_surface su = { .gpu_addr = (uint64_t)DCTX(d, R_CB_COLOR0_BASE) << 8, .width = 1280, .height = 800, .pitch_px = 1280,
                                  .bpp = 4, .array_mode = FLD(DCTX(d, R_CB_COLOR0_INFO), 8, 4) };
            char pth[512];

            snprintf(pth, sizeof(pth), "%s/present_%04u.ppm", rv->dump_present, rv->n_present_dumps++ % rv->dump_present_max);
            r600vk_dump_ppm(rv, pth, &su, 32);
            {
                const uint32_t *t0_ = r600_res_c(d, R600_RES_PS_FIRST);

                if (FLD(t0_[6], 30, 2) == 2 && FLD(t0_[0], 19, 13) + 1 == 1280 && FLD(t0_[1], 0, 13) + 1 == 800) {
                    r600vk_surface st = { .gpu_addr = (uint64_t)t0_[2] << 8, .width = 1280, .height = 800, .pitch_px = (FLD(t0_[0], 8, 11) + 1) * 8,
                                          .bpp = 4, .array_mode = FLD(t0_[0], 3, 4) };

                    snprintf(pth, sizeof(pth), "%s/present_%04u_t0.ppm", rv->dump_present, (rv->n_present_dumps - 1) % rv->dump_present_max);
                    r600vk_dump_ppm(rv, pth, &st, 32);
                }
            }
        }
    }
    if (rc < 0 && rv->capture_dir && rv->cap_fail && rv->capture_count < rv->capture_max && d->struct_size == sizeof(*d)) {
        rv_log(rv, 1, "draw failed rc=%d prim=%u kind=%u n=%u inst=%u ps=%#x vs=%#x: capturing", rc, d->prim_type, d->kind,
               d->num_indices, d->num_instances, DCTX(d, R_SQ_PGM_START_PS), DCTX(d, 0x28858u));
        capture_draw(rv, d);
    }

    if (rv->trace && d->struct_size == sizeof(*d)) {
        uint32_t info = DCTX(d, R_CB_COLOR0_INFO), size = DCTX(d, R_CB_COLOR0_SIZE);
        uint64_t base = (uint64_t)DCTX(d, R_CB_COLOR0_BASE) << 8;
        uint64_t off = 0;
        bool vr = rv_vram_off(rv, base, &off, NULL);

        rv_log(rv, 2, "draw #%" PRIu64 " rc=%d prim=%u n=%u kind=%u inst=%u | cb0 gpu=%#" PRIx64 " %s=%#" PRIx64
               " fmt=%u nt=%u swap=%u mode=%u pitch=%u h=%u mask=%#x | ps=%#x vs=%#x fs=%#x | z=%#x ctl=%#x zbase=%#x rc=%#x zclr=%g",
               rv->n_draws, rc, d->prim_type, d->num_indices, d->kind, d->num_instances, base,
               vr ? "vram" : "gart", vr ? off : base, FLD(info, 2, 6), FLD(info, 12, 3), FLD(info, 16, 2),
               FLD(info, 8, 4), (FLD(size, 0, 10) + 1) * 8, (FLD(size, 10, 20) + 1) * 64 / ((FLD(size, 0, 10) + 1) * 8),
               DCTX(d, R_CB_TARGET_MASK), DCTX(d, R_SQ_PGM_START_PS) << 8, DCTX(d, R_SQ_PGM_START_VS) << 8,
               DCTX(d, R_SQ_PGM_START_FS) << 8, DCTX(d, R_DB_DEPTH_INFO), DCTX(d, R_DB_DEPTH_CONTROL),
               DCTX(d, R_DB_DEPTH_BASE) << 8, DCTX(d, 0x28d0cu), u2f(DCTX(d, 0x2802cu)));
    }
    if (rc == 0 && rv->dump_dir && rv->dump_count < rv->dump_max && d->struct_size == sizeof(*d)) {
        uint32_t info = DCTX(d, R_CB_COLOR0_INFO), size = DCTX(d, R_CB_COLOR0_SIZE);
        uint32_t pitch = (FLD(size, 0, 10) + 1) * 8;
        r600vk_surface s = {
            .gpu_addr = (uint64_t)DCTX(d, R_CB_COLOR0_BASE) << 8, .width = pitch,
            .height = (FLD(size, 10, 20) + 1) * 64 / pitch, .pitch_px = pitch, .bpp = 4,
            .array_mode = FLD(info, 8, 4),
        };
        char path[512];

        const char *fa = RV_ENV("R600VK_DUMP_ADDR"), *fe = RV_ENV("R600VK_DUMP_EVERY");
        uint64_t want = fa ? strtoull(fa, NULL, 16) : 0;
        uint32_t every = fe ? (uint32_t)atoi(fe) : 1;

        if (FLD(info, 2, 6) == 26 && FLD(info, 12, 3) == 0 && (!want || want == s.gpu_addr) &&
            (every <= 1 || rv->draw_seq % every == 0)) {
            snprintf(path, sizeof(path), "%s/draw%04u_%x.ppm", rv->dump_dir, rv->dump_count, (unsigned)s.gpu_addr);
            r600vk_dump_ppm(rv, path, &s, 32);
            rv->dump_count++;
        }
    }
    return rc;
}
