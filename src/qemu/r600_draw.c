/*
 * KiloScale R600: 3D draw capture and Vulkan renderer glue.
 *
 * DRAW_* packets snapshot the shadowed register state (s->regs: context,
 * resource, sampler and ALU-constant ranges) into an r600_draw and hand it to
 * the renderer (src/vk/r600vk.h). Everything here runs on the GPU thread
 * without the BQL; the renderer is serialised by rv_lock (the display thread
 * only try-locks it).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bitops.h"
#include "r600_priv.h"

static bool host_read(void *opaque, uint64_t gpu_addr, void *dst, uint64_t len)
{
    return r600_gpu_read(opaque, gpu_addr, dst, len);
}

static bool host_write(void *opaque, uint64_t gpu_addr, const void *src,
                       uint64_t len)
{
    return r600_gpu_write(opaque, gpu_addr, src, len);
}

static bool host_gpu_to_vram(void *opaque, uint64_t gpu_addr, uint64_t *off,
                             uint64_t *contig)
{
    R600State *s = opaque;
    uint64_t o;
    bool is_vram;

    if (r600_vram_range(s, gpu_addr, &o)) {
        *off = o;
        if (contig) {
            *contig = s->vram_size - o;
        }
        return true;
    }
    if (r600_mc_xlate(s, gpu_addr, &o, &is_vram) && is_vram) {
        *off = o;
        if (contig) {
            *contig = 0x1000 - (gpu_addr & 0xfff);
        }
        return true;
    }
    return false;
}

static bool host_gpu_mapped(void *opaque, uint64_t gpu_addr)
{
    uint64_t a;
    bool v;

    return r600_mc_xlate(opaque, gpu_addr, &a, &v);
}

static void host_vram_written(void *opaque, uint64_t vram_off, uint64_t len)
{
    r600_watch_vram_written(vram_off, len);
    r600_hdp_vram_written(opaque, vram_off, len);
}

/* The renderer is about to read [off, off+len) of VRAM: fold in CPU writes that the (rate-limited) dirty
 * fan-out has not delivered yet, so textures/buffers uploaded by the CPU just before a draw are not stale. */
static void host_cpu_sync(void *opaque, uint64_t off, uint64_t len)
{
    R600State *s = opaque;
    DirtyBitmapSnapshot *snap;
    uint64_t first, last, fb = r600_fb_start(s);
    static int nosync = -1;

    if (nosync < 0) {
        nosync = getenv("R600_NO_CPU_SYNC") != NULL;
    }
    if (nosync || !len || off >= s->vram_size) {
        return;
    }
    len = MIN(len, s->vram_size - off);
    first = off >> 12;
    last = (off + len - 1) >> 12;
    snap = memory_region_snapshot_and_clear_dirty(&s->vram, first << 12, (last - first + 1) << 12,
                                                  DIRTY_MEMORY_VGA);
    qemu_mutex_lock(&s->dirty_lock);
    for (uint64_t p = first; p <= last; p++) {
        if (memory_region_snapshot_get_dirty(&s->vram, snap, p << 12, 4096)) {
            r600_watch_cpu_page(p << 12, "renderer point-of-use sync");
            set_bit(p, s->dirty_disp);
            clear_bit(p, s->dirty_rv);
            r600vk_dirty(s->rv, fb + (p << 12), 4096);
        }
    }
    qemu_mutex_unlock(&s->dirty_lock);
    g_free(snap);
    r600_watch_cpu_flush("point-of-use sync");
    {
        static bool wi, won;
        static uint64_t wo, wl;

        if (!wi) {
            const char *w = getenv("R600_WATCH");

            wi = true;
            won = w && sscanf(w, "%" SCNx64 ",%" SCNx64, &wo, &wl) == 2;
        }
        if (won && off < wo + wl && off + len > wo) {
            qemu_log("r600: WATCH renderer reads vram 0x%" PRIx64 "+0x%" PRIx64 "\n", off, len);
        }
    }
}

static void host_log(void *opaque, int level, const char *msg)
{
    qemu_log("r600vk: %s\n", msg);
}

/* Create the renderer on first use (GB_TILING_CONFIG must be programmed). */
r600vk *r600_rv_get(R600State *s)
{
    if (!s->accel || s->rv_failed || s->shut_down) {
        return NULL;
    }
    if (!s->rv) {
        r600vk_host_iface host = {
            .opaque = s,
            .vram = s->vram_ptr,
            .vram_size = s->vram_size,
            .read_gpu_mem = host_read,
            .write_gpu_mem = host_write,
            .gpu_to_vram = host_gpu_to_vram,
            .vram_written = host_vram_written,
            .cpu_sync = host_cpu_sync,
            .gpu_mapped = host_gpu_mapped,
            .log = host_log,
        };
        r600vk_config cfg;
        r600vk_info info;

        r600_tiling_config(s, &cfg);
        s->rv = r600vk_create(&host, &cfg);
        if (!s->rv) {
            s->rv_failed = true;
            qemu_log_mask(LOG_GUEST_ERROR,
                          "r600: Vulkan renderer unavailable, 3D disabled\n");
            return NULL;
        }
        r600vk_get_info(s->rv, &info);
        qemu_log("r600: renderer on '%s' (%s VRAM)\n", info.device_name,
                 info.vram_imported ? "imported" : "mirrored");
    }
    return s->rv;
}

/* Drop the renderer (device reset / state load): everything is rebuilt on first use. */
void r600_rv_reset(R600State *s)
{
    r600_uvd_drop_sessions(s);
    qemu_mutex_lock(&s->rv_lock);
    if (s->rv) {
        r600vk_wait_idle(s->rv);
        r600vk_destroy(s->rv);
        s->rv = NULL;
    }
    s->rv_failed = false;
    s->occlusion_valid = false;
    s->draws = s->draws_synced = s->draws_submitted = s->draws_wb = 0;
    s->last_point = 0;
    qemu_mutex_unlock(&s->rv_lock);
}

void r600_draw_init(R600State *s)
{
    uint64_t pages = s->vram_size >> 12;

    s->draws = 0;
    s->draws_synced = 0;
    s->draws_wb = 0;
    s->cp_num_instances = 1;
    qemu_mutex_init(&s->rv_lock);
    qemu_mutex_init(&s->dirty_lock);
    s->dirty_rv = bitmap_new(pages);
    s->dirty_disp = bitmap_new(pages);
    bitmap_fill(s->dirty_disp, pages);
    s->draw_snap = s->accel ? g_malloc0(sizeof(r600_draw)) : NULL;
}

void r600_draw_exit(R600State *s)
{
    r600_uvd_drop_sessions(s);
    if (s->rv) {
        r600vk_wait_idle(s->rv);
        r600vk_destroy(s->rv);
        s->rv = NULL;
    }
    g_free(s->draw_snap);
    g_free(s->dirty_rv);
    g_free(s->dirty_disp);
}

/*
 * Write GPU-rendered data back into guest memory ([gpu_addr, +len), rv_lock held).  Guest CPU writes to
 * the range since the last draw have not been fanned out to the renderer yet (that normally happens
 * right before the next draw): if the renderer wrote its stale render-target image back first it
 * would clobber data the CPU stored AFTER that draw (Xonotic: VBO uploaded over a buffer that Apple
 * had just cleared with a fill draw came out as the fill colour).  So fan the CPU-dirty pages out first.
 */
int r600_rv_sync(R600State *s, uint64_t gpu_addr, uint64_t len)
{
    uint64_t fb = r600_fb_start(s);

    if (gpu_addr >= fb && gpu_addr - fb < s->vram_size) {
        uint64_t off = gpu_addr - fb;

        host_cpu_sync(s, off, MIN(len, s->vram_size - off));
    }
    return r600vk_sync(s->rv, gpu_addr, len);
}

/* Push CPU-side VRAM writes to the renderer's caches. */
static void rv_push_dirty(R600State *s)
{
    uint64_t pages = s->vram_size >> 12;
    uint64_t fb = r600_fb_start(s);
    uint64_t p = 0;

    if (getenv("R600_SYNC_EVERY_DRAW")) {
        r600_hdp_sync_to_vram(s);           /* experiment: CPU-written HDP rows -> VRAM before every draw */
        r600_vram_dirty_collect(s, true);
    } else {
        r600_vram_dirty_collect(s, false);
    }
    qemu_mutex_lock(&s->dirty_lock);
    while (p < pages) {
        uint64_t start = find_next_bit(s->dirty_rv, pages, p);
        uint64_t end;

        if (start >= pages) {
            break;
        }
        end = find_next_zero_bit(s->dirty_rv, pages, start);
        bitmap_clear(s->dirty_rv, start, end - start);
        r600vk_dirty(s->rv, fb + (start << 12), (end - start) << 12);
        p = end;
    }
    qemu_mutex_unlock(&s->dirty_lock);
}

/*
 * Fence flush: GART-backed render targets must reach guest memory before the
 * fence is visible; VRAM render targets stay lazy and are written back by
 * r600_draw_flush_full() or by the display's scanout sync.
 */
void r600_draw_flush_fence(R600State *s)
{
    if (!s->rv || s->draws == s->draws_synced) {
        return;
    }
    qemu_mutex_lock(&s->rv_lock);
    R600_DPRINTF(s, R600_DBG_RV, "rv fence sync begin\n");
    r600vk_sync_gart(s->rv);
    R600_DPRINTF(s, R600_DBG_RV, "rv fence sync end\n");
    s->draws_synced = s->draws;
    qatomic_inc(&s->flush_serial);
    qemu_mutex_unlock(&s->rv_lock);
}

/* Everything rendered so far is in VRAM/guest memory (CP_DMA, DMA copies). */
void r600_draw_flush_full(R600State *s)
{
    int64_t pt0 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

    if (!s->rv) {
        return;
    }
    qemu_mutex_lock(&s->rv_lock);
    R600_DPRINTF(s, R600_DBG_RV, "rv wait_idle begin\n");
    int64_t pa = qemu_clock_get_ns(QEMU_CLOCK_REALTIME), pb, pc, pd, pe;

    r600vk_wait_idle(s->rv);
    pb = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    r600vk_sync_gart(s->rv);        /* GART render targets (readback blits, staging) must reach guest memory too */
    pc = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    s->draws_synced = s->draws;
    s->draws_submitted = s->draws;
    qatomic_inc(&s->flush_serial);
    qemu_mutex_unlock(&s->rv_lock);
    r600_fence_drain(s);
    pd = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    r600_hdp_sync_from_vram(s);
    pe = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    r600_prof_flush_n++;
    r600_prof_flush_ns += pe - pt0;
    r600_prof_ff[0] += pb - pa;     /* wait_idle */
    r600_prof_ff[1] += pc - pb;     /* sync_gart */
    r600_prof_ff[2] += pd - pc;     /* fence_drain */
    r600_prof_ff[3] += pe - pd;     /* hdp */
}

/* GPU-rendered data of [gpu_addr, +len) must be in guest memory (before the CPU/DMA reads it) */
void r600_draw_sync_range(R600State *s, uint64_t gpu_addr, uint64_t len)
{
    if (!s->rv || !len) {
        return;
    }
    qemu_mutex_lock(&s->rv_lock);
    r600_rv_sync(s, gpu_addr, len);
    qemu_mutex_unlock(&s->rv_lock);
}

/* EVENT_WRITE CACHE_FLUSH: wait for the renderer to complete, but do not write render targets back (that happens at
 * fences / CPU access / scanout).  R600_EVFLUSH_NOWB=1 enables it (no measurable gain on CI: 6.6 vs 6.5 fps). */
void r600_draw_flush_event(R600State *s)
{
    static int wb = -1;

    if (wb < 0) {
        wb = getenv("R600_EVFLUSH_NOWB") == NULL;
    }
    if (wb || !s->rv) {
        r600_draw_flush_full(s);
        return;
    }
    qemu_mutex_lock(&s->rv_lock);
    r600vk_flush_nowb(s->rv);
    s->draws_submitted = s->draws;
    qatomic_inc(&s->flush_serial);
    qemu_mutex_unlock(&s->rv_lock);
}

void r600_draw_flush(R600State *s)
{
    r600_draw_flush_full(s);
}

extern uint64_t r600_dbg_draws;
static void snapshot_state(R600State *s, r600_draw *d, uint32_t kind,
                           uint32_t count)
{
    uint32_t i;

    memset(d, 0, sizeof(*d));
    d->struct_size = sizeof(*d);
    d->chip = s->chip_family;
    d->kind = kind;
    d->prim_type = r600_rd(s, R6_VGT_PRIMITIVE_TYPE) & 0x3f;
    d->num_indices = count;
    d->num_instances = s->cp_num_instances ? s->cp_num_instances : 1;
    d->index_size = (s->cp_set_index_type & 3) == 1 ? 32 : 16;
    d->index_swap = (s->cp_set_index_type >> 2) & 3;

    memcpy(d->config, &s->regs[R600_CONFIG_REG_BASE / 4], sizeof(d->config));
    memcpy(d->context, &s->regs[R600_CONTEXT_REG_BASE / 4], sizeof(d->context));
    for (i = 0; i < 2; i++) {
        memcpy(d->alu_const[i], &s->regs[(R600_ALU_CONST_BASE + i * 0x1000) / 4],
               sizeof(d->alu_const[i]));
    }
    /* resources are 7 dwords (0x1c bytes) apart in register space */
    for (i = 0; i < R600_NUM_RESOURCES; i++) {
        memcpy(d->resource[i], &s->regs[(R600_RESOURCE_BASE + i * 0x1c) / 4],
               7 * sizeof(uint32_t));
    }
    d->draw_serial = s->draws;
    r600_dbg_draws = s->draws;
    d->base_vtx_loc = r600_rd(s, 0x3cff0);
    d->start_instance = r600_rd(s, 0x3cff4);
    for (i = 0; i < 3; i++) {
        memcpy(d->sampler[i], &s->regs[(R600_SAMPLER_BASE + i * 18 * 12) / 4],
               sizeof(d->sampler[i]));
        memcpy(d->loop_const[i], &s->regs[(R600_LOOP_CONST_BASE + i * 0x80) / 4],
               sizeof(d->loop_const[i]));
        d->bool_const[i] = r600_rd(s, R600_BOOL_CONST_BASE + i * 4);
    }
}

/* primitives produced by n vertices of a VGT primitive type */
static uint64_t prim_count(uint32_t type, uint64_t n)
{
    switch (type) {
    case 1: return n;                               /* point list */
    case 2: return n / 2;                           /* line list */
    case 3: return n >= 2 ? n - 1 : 0;              /* line strip */
    case 18: return n >= 2 ? n : 0;                 /* line loop */
    case 4: return n / 3;                           /* triangle list */
    case 5: case 6: case 21: return n >= 3 ? n - 2 : 0;   /* fan / strip / polygon */
    case 10: return n / 4;                          /* line list adj */
    case 11: return n >= 4 ? n - 3 : 0;             /* line strip adj */
    case 12: return n / 6;                          /* triangle list adj */
    case 13: return n >= 6 ? (n - 4) / 2 : 0;       /* triangle strip adj */
    case 17: return n / 3;                          /* rect list */
    case 19: return n / 4;                          /* quad list */
    case 20: return n >= 4 ? (n - 2) / 2 : 0;       /* quad strip */
    default: return 0;
    }
}

/*
 * Pipeline / stream-out statistics for the draw that just ran (rv_lock held): counts for
 * SAMPLE_PIPELINESTAT / SAMPLE_STREAMOUTSTATS and the stream-out buffer offsets (hardware
 * advances VGT_STRMOUT_BUFFER_OFFSET_n by the dwords written).
 */
static void account_draw(R600State *s, const r600_draw *d, uint32_t count)
{
    uint32_t gsmode = r600_rd(s, 0x28a40) & 3;
    uint64_t inst = d->num_instances ? d->num_instances : 1;
    uint64_t in_prims = prim_count(d->prim_type, count) * inst;
    uint64_t out_prims = in_prims;
    uint32_t sc[4] = { 0 };

    s->pstat[0] += (uint64_t)count * inst;          /* IA vertices */
    s->pstat[1] += in_prims;                        /* IA primitives */
    s->pstat[2] += (uint64_t)count * inst;          /* VS invocations */
    if (r600_rd(s, R6_VGT_STRMOUT_EN) & 1) {
        r600vk_get_streamout_counts(s->rv, sc);
    }
    if (gsmode) {
        uint32_t opt = r600_rd(s, 0x28a6c) & 3;
        uint32_t vpp = opt == 0 ? 1 : opt == 1 ? 2 : 3;
        uint64_t verts = sc[0];

        /* GS output primitives: assume one strip per invocation */
        out_prims = 0;
        if (in_prims && verts) {
            uint64_t per = verts / in_prims;

            out_prims = per >= vpp ? in_prims * (per - vpp + 1) : 0;
        } else if (!(r600_rd(s, R6_VGT_STRMOUT_EN) & 1)) {
            out_prims = in_prims;           /* unknown without stream-out: 1:1 */
        }
        s->pstat[3] += in_prims;                    /* GS invocations */
        s->pstat[4] += out_prims;                   /* GS primitives */
    }
    R600_DPRINTF(s, R600_DBG_CP, "account: prim=%u n=%u inst=%u gs=%u in=%" PRIu64 " out=%" PRIu64
                 " so=%u sc=%u,%u,%u,%u\n", d->prim_type, count, (uint32_t)inst, gsmode, in_prims,
                 out_prims, r600_rd(s, R6_VGT_STRMOUT_EN) & 1, sc[0], sc[1], sc[2], sc[3]);
    s->pstat[5] += gsmode ? out_prims : in_prims;   /* clipper invocations */
    s->pstat[6] += gsmode ? out_prims : in_prims;   /* clipper primitives */
    if (r600_rd(s, R6_VGT_STRMOUT_EN) & 1) {
        uint32_t en = r600_rd(s, R6_R_028B20_VGT_STRMOUT_BUFFER_EN);

        for (int i = 0; i < 4; i++) {
            uint32_t rb = 0x28ad0 + 16 * i;

            if (en & (1u << i)) {
                r600_wr(s, rb + 12, r600_rd(s, rb + 12) + sc[i] * r600_rd(s, rb + 4));
            }
        }
        s->so_generated += out_prims;
        s->so_written += out_prims;
    }
}

static void do_draw(R600State *s, uint32_t opcode, const uint32_t *p,
                    uint32_t ndw)
{
    r600_draw *d = s->draw_snap;
    uint32_t kind = R600_DRAW_AUTO, count = 0, nimm = 0;
    const uint32_t *imm = NULL;
    uint64_t base = 0;

    switch (opcode) {
    case R6_PACKET3_DRAW_INDEX_AUTO:
        if (ndw < 2) {
            return;
        }
        count = p[0];
        break;
    case R6_PACKET3_DRAW_INDEX_2:
        if (ndw < 5) {
            return;
        }
        kind = R600_DRAW_INDEXED;
        base = ((uint64_t)(p[2] & 0xff) << 32) | (p[1] & ~1u);
        count = p[3];
        break;
    case R6_PACKET3_DRAW_INDEX:
        if (ndw < 4) {
            return;
        }
        kind = R600_DRAW_INDEXED;
        base = ((uint64_t)(p[1] & 0xff) << 32) | (p[0] & ~1u);
        count = p[2];
        break;
    case R6_PACKET3_DRAW_INDEX_IMMD:
    case R6_PACKET3_DRAW_INDEX_IMMD_BE:
        if (ndw < 2) {
            return;
        }
        kind = R600_DRAW_IMMD;
        count = p[0];
        imm = p + 2;
        nimm = MIN(count, ndw - 2);
        break;
    default:
        return;
    }

    if (!r600_rv_get(s)) {
        return;
    }
    snapshot_state(s, d, kind, count);
    d->index_gpu_addr = base;
    d->num_imm_indices = nimm;
    d->imm_indices = imm;

    {
        static unsigned dbgn;
        const char *w = getenv("R600_DRAWLOG");      /* debug: R600_DRAWLOG=<hex vram off>,<hex len>: log CB/vertex bases of draws touching it */
        uint64_t lo, ln;

        if (w && sscanf(w, "%" SCNx64 ",%" SCNx64, &lo, &ln) == 2 && dbgn < 200) {
            uint64_t cb0 = (uint64_t)r600_rd(s, 0x28040) << 8;
            uint64_t fbs = r600_fb_start(s);
            bool hit = !getenv("R600_DRAWLOG_VTX") && cb0 >= fbs + lo && cb0 < fbs + lo + ln;

            for (int r = getenv("R600_DRAWLOG_VTX") ? 322 : 320; r < 328 && !hit; r++) {
                uint64_t vb = r600_rd(s, R600_RESOURCE_BASE + r * 0x1c);

                hit |= vb >= fbs + lo && vb < fbs + lo + ln;
            }
            if (hit) {
                dbgn++;
                qemu_log("r600: DRAWLOG #%" PRIu64 " prim=%u n=%u CB0 base=0x%x size=0x%x view=0x%x info=0x%x tile=0x%x frag=0x%x cmask=0x%x "
                         "TARGET_MASK=0x%x scissor_tl=0x%x br=0x%x fb_start=0x%" PRIx64 " vtx[320..325]=%x,%x,%x,%x,%x,%x\n", s->draws, d->prim_type, count,
                         r600_rd(s, 0x28040), r600_rd(s, 0x28060), r600_rd(s, 0x28080), r600_rd(s, 0x280a0), r600_rd(s, 0x280c0), r600_rd(s, 0x280e0),
                         r600_rd(s, 0x28100), r600_rd(s, 0x28238), r600_rd(s, 0x28030), r600_rd(s, 0x28034), fbs,
                         r600_rd(s, R600_RESOURCE_BASE + 320 * 0x1c), r600_rd(s, R600_RESOURCE_BASE + 321 * 0x1c),
                         r600_rd(s, R600_RESOURCE_BASE + 322 * 0x1c), r600_rd(s, R600_RESOURCE_BASE + 323 * 0x1c),
                         r600_rd(s, R600_RESOURCE_BASE + 324 * 0x1c), r600_rd(s, R600_RESOURCE_BASE + 325 * 0x1c));
            }
        }
    }
    if (getenv("R600_WIDELOG") && (r600_rd(s, 0x28060) & 0x3ff) == 0x3ff) {
        static unsigned wn;

        if (wn++ < 40) {
            qemu_log("r600: WIDELOG draw #%" PRIu64 " prim=%u n=%u CB0 base=0x%x size=0x%x info=0x%x view=0x%x tmask=0x%x clip_tl=0x%x br=0x%x "
                     "res0=%08x %08x %08x %08x %08x %08x %08x samp0=%08x %08x %08x vp=%08x,%08x,%08x,%08x\n", s->draws, d->prim_type, count,
                     r600_rd(s, 0x28040), r600_rd(s, 0x28060), r600_rd(s, 0x280a0), r600_rd(s, 0x28080), r600_rd(s, 0x28238),
                     r600_rd(s, 0x28030), r600_rd(s, 0x28034),
                     r600_rd(s, R600_RESOURCE_BASE), r600_rd(s, R600_RESOURCE_BASE + 4), r600_rd(s, R600_RESOURCE_BASE + 8),
                     r600_rd(s, R600_RESOURCE_BASE + 12), r600_rd(s, R600_RESOURCE_BASE + 16), r600_rd(s, R600_RESOURCE_BASE + 20),
                     r600_rd(s, R600_RESOURCE_BASE + 24), r600_rd(s, R600_SAMPLER_BASE), r600_rd(s, R600_SAMPLER_BASE + 4),
                     r600_rd(s, R600_SAMPLER_BASE + 8), r600_rd(s, 0x2843c), r600_rd(s, 0x28440), r600_rd(s, 0x28444), r600_rd(s, 0x28448));
        }
    }
    {
        static int delay_us = -1;

        if (delay_us < 0) {
            const char *e = getenv("R600_DRAW_DELAY_US");

            delay_us = e ? atoi(e) : 0;
        }
        if (delay_us) {
            g_usleep(delay_us);         /* experiment: give a guest that is still writing constants time to finish */
        }
    }
    {
        static FILE *csv;
        static bool csv_init;

        if (!csv_init) {
            const char *p = getenv("R600_DRAWCSV");

            csv_init = true;
            if (p) {
                csv = fopen(p, "w");
                if (csv) {
                    fprintf(csv, "draw,prim,n,vte,vpx_s,vpx_o,vpy_s,vpy_o,pgm_vs,pgm_ps,pgm_fs,kc_vs0,kc_ps0,cb0_base,cb0_size,cb0_info,res0_base,vgt_prim_reg,kc_vs15_addr,kc_vs15_dw0_4_8_12_16,cb_color_control,special_op,clear_rgba,cb_target_mask,ps_c0,\n");
                }
            }
        }
        if (csv) {
            static uint32_t pvb, pvsz, pvw[64], pvdraw;
            uint32_t vb = r600_rd(s, R600_RESOURCE_BASE + 320 * 0x1c), vsz = r600_rd(s, R600_RESOURCE_BASE + 320 * 0x1c + 4) + 1;
            uint32_t vw[64] = { 0 };

            if (pvb) {
                uint32_t nw[64] = { 0 };

                r600_gpu_read(s, pvb, nw, MIN(pvsz, 256u));
                if (memcmp(nw, pvw, MIN(pvsz, 256u))) {
                    qemu_log("r600: VCHANGED draw#%u vb 0x%x changed after draw: old %08x %08x %08x %08x new %08x %08x %08x %08x (seen draw#%" PRIu64 ")\n",
                             pvdraw, pvb, pvw[0], pvw[1], pvw[2], pvw[3], nw[0], nw[1], nw[2], nw[3], s->draws);
                }
            }
            if (vb && vsz <= 256) {
                r600_gpu_read(s, vb, vw, vsz);
                qemu_log("r600: VBDUMP draw#%" PRIu64 " res320 base 0x%x size %u: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x %08x %08x %08x\n", s->draws, vb, vsz,
                         vw[0], vw[1], vw[2], vw[3], vw[4], vw[5], vw[6], vw[7], vw[8], vw[9], vw[10], vw[11], vw[12], vw[13], vw[14], vw[15]);
                pvb = vb; pvsz = vsz; pvdraw = s->draws; memcpy(pvw, vw, sizeof(vw));
            } else {
                pvb = 0;
            }
            fprintf(csv, "%" PRIu64 ",%u,%u,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,%u\n", s->draws, d->prim_type, count,
                    r600_rd(s, 0x28818), r600_rd(s, 0x2843c), r600_rd(s, 0x28444), r600_rd(s, 0x28440), r600_rd(s, 0x28448),
                    r600_rd(s, 0x28858), r600_rd(s, 0x28840), r600_rd(s, 0x28894), r600_rd(s, 0x28980), r600_rd(s, 0x28940),
                    r600_rd(s, 0x28040), r600_rd(s, 0x28060), r600_rd(s, 0x280a0), r600_rd(s, R600_RESOURCE_BASE + 8), r600_rd(s, 0x8958));
            {
                static uint32_t pkc, pw[16], pdraw;
                uint32_t kc = r600_rd(s, 0x289bc), w[5] = { 0 };

                if (pkc) {
                    uint32_t nw[16] = { 0 };

                    r600_gpu_read(s, (uint64_t)pkc << 8, nw, 64);
                    if (memcmp(nw, pw, 64)) {
                        qemu_log("r600: KCHANGED draw#%u kc 0x%x changed after the draw: old %08x %08x %08x %08x %08x.. new %08x %08x %08x %08x %08x.. (seen at draw#%" PRIu64 ")\n",
                                 pdraw, pkc << 8, pw[0], pw[1], pw[2], pw[3], pw[4], nw[0], nw[1], nw[2], nw[3], nw[4], s->draws);
                    }
                }

                if (kc) {
                    r600_gpu_read(s, (uint64_t)kc << 8, w, 20);
                    pkc = kc; pdraw = s->draws; r600_gpu_read(s, (uint64_t)kc << 8, pw, 64);
                } else {
                    pkc = 0;
                }
                fseek(csv, -1, SEEK_CUR);
                fprintf(csv, ",0x%x,%08x:%08x:%08x:%08x:%08x,0x%x,%u,%08x:%08x:%08x:%08x,0x%x\n", kc, w[0], w[1], w[2], w[3], w[4],
                        r600_rd(s, 0x28808), (r600_rd(s, 0x28808) >> 4) & 7, r600_rd(s, 0x28120), r600_rd(s, 0x28124), r600_rd(s, 0x28128), r600_rd(s, 0x2812c),
                        r600_rd(s, 0x28238));
                fseek(csv, -1, SEEK_CUR);
                fprintf(csv, ",%08x:%08x:%08x:%08x\n", r600_rd(s, 0x30000), r600_rd(s, 0x30004), r600_rd(s, 0x30008), r600_rd(s, 0x3000c));
            }
            fflush(csv);
        }
    }
    if (getenv("R600_REGWATCH")) {
        static uint32_t last_vte = ~0u;
        uint32_t vte = r600_rd(s, 0x28818);

        if (vte != last_vte || getenv("R600_REGWATCH_ALLDRAWS") || (s->draws % 500) == 0 || (d->prim_type == 17 && (vte & 0x3c0) != 0x300 && getenv("R600_REGWATCH_ALL17"))) {
            qemu_log("r600: REGWATCH draw #%" PRIu64 " prim=%u n=%u VTE=0x%x vp x=%08x/%08x y=%08x/%08x cb0=0x%x\n", s->draws, d->prim_type, count,
                     vte, r600_rd(s, 0x2843c), r600_rd(s, 0x28440), r600_rd(s, 0x28444), r600_rd(s, 0x28448), r600_rd(s, 0x28040));
            last_vte = vte;
        }
    }
    {
        int64_t a = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

        rv_push_dirty(s);
        r600_prof_dirty_ns += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - a;
    }
    qemu_mutex_lock(&s->rv_lock);
    R600_DPRINTF(s, R600_DBG_RV, "rv draw begin prim=%u n=%u\n", d->prim_type, count);
    int64_t pd0 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    int pdr = r600vk_draw(s->rv, d);
    r600_prof_draw_ns += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - pd0;
    r600_prof_draw_n++;
    if (pdr < 0) {
        s->draws_rejected++;
        R600_DPRINTF(s, R600_DBG_CP, "renderer rejected draw (prim %u, %u idx)\n",
                     d->prim_type, count);
    }
    else {
        account_draw(s, d, count);
    }
    R600_DPRINTF(s, R600_DBG_RV, "rv draw end\n");
    qemu_mutex_unlock(&s->rv_lock);
}

void r600_draw_submit(R600State *s, uint32_t opcode, const uint32_t *p,
                      uint32_t ndw)
{
    switch (opcode) {
    case R6_PACKET3_INDEX_TYPE:
        if (ndw >= 1) {
            s->cp_set_index_type = p[0];
        }
        break;
    case R6_PACKET3_NUM_INSTANCES:
        if (ndw >= 1) {
            s->cp_num_instances = p[0];
        }
        break;
    case R6_PACKET3_DRAW_INDEX_AUTO:
    case R6_PACKET3_DRAW_INDEX_2:
    case R6_PACKET3_DRAW_INDEX:
    case R6_PACKET3_DRAW_INDEX_IMMD:
    case R6_PACKET3_DRAW_INDEX_IMMD_BE:
        s->draws++;
        if ((s->draws & 0xff) == 1) {
            qemu_log("r600: draw #%" PRIu64 " (rejected %" PRIu64 ") prim=%u cnt=%u\n",
                     s->draws, s->draws_rejected, r600_rd(s, R6_VGT_PRIMITIVE_TYPE) & 0x3f, ndw);
        }
        R600_DPRINTF(s, R600_DBG_CP, "draw op=0x%x ndw=%u total=%" PRIu64 "\n",
                     opcode, ndw, s->draws);
        if (s->accel) {
            do_draw(s, opcode, p, ndw);
        }
        break;
    default:
        break;
    }
}
