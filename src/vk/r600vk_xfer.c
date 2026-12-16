/*
 * r600vk coherency / DMA / blit / scanout helpers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "r600vk_internal.h"

void r600vk_dirty(r600vk *rv, uint64_t gpu_addr, uint64_t len)
{
    uint64_t off, contig;

    if (!len) {
        return;
    }
    if (rv_vram_off(rv, gpu_addr, &off, &contig)) {
        if (len > contig) {
            len = contig;
        }
        rv_invalidate_range(rv, off, len);
    } else {
        rv_invalidate_range(rv, rv->host.vram_size + gpu_addr, len);   /* GART-backed surfaces */
    }
}

static void sync_log(r600vk *rv, const char *what, uint64_t lo, uint64_t len)
{
    static unsigned n;
    int nd = 0, ng = 0;

    if (!getenv("R600VK_SYNCLOG") || n++ > 3000) {
        return;
    }
    for (int i = 0; i < RV_MAX_SURFS; i++) {
        const rv_surf *s = &rv->surfs[i];

        if (s->used && s->gpu_dirty) {
            nd += !s->gart_addr;
            ng += !!s->gart_addr;
        }
    }
    rv_log(rv, 0, "SYNC %s draw_seq %" PRIu64 " batch_draws %u range %#" PRIx64 "+%#" PRIx64 " dirty_vram %d dirty_gart %d gwb_pending %u gread_pending %d", what,
           rv->draw_seq, rv->batch_draws, lo, len, nd, ng, (unsigned)rv->gwb_n, (int)rv->gread_pending);
}

int r600vk_sync(r600vk *rv, uint64_t gpu_addr, uint64_t len)
{
    uint64_t off, contig;

    sync_log(rv, "vram", gpu_addr, len);

    if (rv_vram_off(rv, gpu_addr, &off, &contig)) {
        rv_flush_range(rv, off, len > contig ? contig : len);
    } else {
        rv_flush_range(rv, rv->host.vram_size + gpu_addr, len);
    }
    return 0;
}

int r600vk_flush(r600vk *rv)
{
    return rv_cmd_submit(rv);
}

int r600vk_flush_nowb(r600vk *rv)
{
    int ret = rv_cmd_submit(rv);

    if (rv->gwb_n) {
        ret |= rv_cmd_submit(rv);       /* recorded GPU writebacks (from earlier syncs) have completed: publish them */
    }
    return ret;
}

int r600vk_wait_idle(r600vk *rv)
{
    uint64_t t0 = rv->stats ? rv_now_ns() : 0, t1, t2;
    int ret = rv_cmd_submit(rv);

    t1 = rv->stats ? rv_now_ns() : 0;
    rv_flush_range(rv, 0, UINT64_MAX / 2);       /* VRAM and GART-backed surfaces */
    if (rv->stats) {
        static uint64_t n, ns_sub, ns_flush, n_slow;
        static uint64_t last;

        t2 = rv_now_ns();
        n++;
        ns_sub += t1 - t0;
        ns_flush += t2 - t1;
        n_slow += (t2 - t0) > 5000000ull;
        if ((t2 - t0) > 5000000ull) {
            rv_log(rv, 0, "STATS slow wait_idle %.1f ms (submit %.1f flush %.1f) draw_seq %" PRIu64, (t2 - t0) / 1e6, (t1 - t0) / 1e6, (t2 - t1) / 1e6, rv->draw_seq);
        }
        if (n % 500 == 0) {
            rv_log(rv, 0, "STATS wait_idle %" PRIu64 " calls: submit %.2f ms avg, flush(writeback) %.2f ms avg, %" PRIu64 " calls >5ms (last %" PRIu64 ")", n, ns_sub / 1e6 / n, ns_flush / 1e6 / n, n_slow, last++);
        }
    }
    return ret;
}

/* ---- DMA copy / fill (CPU based; handles VRAM and GART ends) ---- */

int r600vk_copy(r600vk *rv, uint64_t dst, uint64_t src, uint64_t len)
{
    rv_cmd_submit(rv);      /* pending draws may still read the bytes we are about to change */
    uint8_t *tmp;
    uint64_t soff, doff, sc, dc;
    bool sv = rv_vram_off(rv, src, &soff, &sc), dv = rv_vram_off(rv, dst, &doff, &dc);

    if (!len) {
        return 0;
    }
    if (sv && sc >= len) {
        rv_flush_range(rv, soff, len);
    }
    if (sv && dv && sc >= len && dc >= len) {
        rv_invalidate_range(rv, doff, len);
        memmove((uint8_t *)rv->host.vram + doff, (uint8_t *)rv->host.vram + soff, len);
        return 0;
    }
    if (len > (256ull << 20)) {
        rv_log(rv, 0, "copy of %" PRIu64 " bytes refused", len);
        return -1;
    }
    tmp = malloc(len);
    if (!tmp) {
        return -1;
    }
    if (!rv_read_gpu(rv, src, tmp, len)) {
        free(tmp);
        return -1;
    }
    if (dv && dc >= len) {
        rv_invalidate_range(rv, doff, len);
        memcpy((uint8_t *)rv->host.vram + doff, tmp, len);
    } else if (!rv->host.write_gpu_mem || !rv->host.write_gpu_mem(rv->host.opaque, dst, tmp, len)) {
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

int r600vk_fill(r600vk *rv, uint64_t dst, uint32_t value, uint64_t len)
{
    rv_cmd_submit(rv);
    uint64_t doff, dc;

    if (rv_vram_off(rv, dst, &doff, &dc) && dc >= len) {
        uint32_t *p = (uint32_t *)((uint8_t *)rv->host.vram + doff);

        rv_invalidate_range(rv, doff, len);
        for (uint64_t i = 0; i + 4 <= len; i += 4) {
            *p++ = value;
        }
        return 0;
    }
    {
        uint32_t *tmp = len > (256ull << 20) ? NULL : malloc(len + 4);

        if (!tmp) {
            return -1;
        }
        for (uint64_t i = 0; i < len / 4 + 1; i++) {
            tmp[i] = value;
        }
        bool ok = rv->host.write_gpu_mem && rv->host.write_gpu_mem(rv->host.opaque, dst, tmp, len);

        free(tmp);
        return ok ? 0 : -1;
    }
}

/* ---- blit: CPU de-tile -> re-tile ---- */

int r600vk_blit(r600vk *rv, const r600vk_surface *dst, int32_t dx, int32_t dy,
                const r600vk_surface *src, int32_t sx, int32_t sy, uint32_t w, uint32_t h)
{
    uint64_t soff, doff;
    uint8_t *sp, *dp;
    uint32_t bpp = src->bpp;

    rv_cmd_submit(rv);

    if (src->bpp != dst->bpp || !rv_vram_off(rv, src->gpu_addr, &soff, NULL) ||
        !rv_vram_off(rv, dst->gpu_addr, &doff, NULL)) {
        return -1;
    }
    rv_flush_range(rv, soff, r600_surface_size(&rv->cfg, src));
    sp = (uint8_t *)rv->host.vram + soff;
    dp = (uint8_t *)rv->host.vram + doff;
    rv_invalidate_range(rv, doff, r600_surface_size(&rv->cfg, dst));
    /* gather first to be safe for overlapping surfaces */
    uint8_t *tmp = (uint64_t)w * h * bpp > (256ull << 20) ? NULL : malloc((uint64_t)w * h * bpp);

    if (!tmp) {
        return -1;
    }
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            int32_t X = sx + x, Y = sy + y;

            if (X < 0 || Y < 0 || (uint32_t)X >= src->width || (uint32_t)Y >= src->height) {
                memset(tmp + ((uint64_t)y * w + x) * bpp, 0, bpp);
                continue;
            }
            memcpy(tmp + ((uint64_t)y * w + x) * bpp, sp + r600_surface_offset(&rv->cfg, src, X, Y), bpp);
        }
    }
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            int32_t X = dx + x, Y = dy + y;

            if (X < 0 || Y < 0 || (uint32_t)X >= dst->width || (uint32_t)Y >= dst->height) {
                continue;
            }
            memcpy(dp + r600_surface_offset(&rv->cfg, dst, X, Y), tmp + ((uint64_t)y * w + x) * bpp, bpp);
        }
    }
    free(tmp);
    return 0;
}

/* ---- scanout ---- */

int r600vk_scanout(r600vk *rv, const r600vk_surface *s, uint32_t fmt_bpp_bits, uint8_t *out,
                   uint32_t out_pitch)
{
    uint64_t off;
    const uint8_t *base;

    if (!rv_vram_off(rv, s->gpu_addr, &off, NULL)) {
        return -1;
    }
    rv_flush_range(rv, off, r600_surface_size(&rv->cfg, s));
    base = (const uint8_t *)rv->host.vram + off;
    for (uint32_t y = 0; y < s->height; y++) {
        uint8_t *o = out + (uint64_t)y * out_pitch;

        for (uint32_t x = 0; x < s->width; x++) {
            const uint8_t *p = base + r600_surface_offset(&rv->cfg, s, x, y);

            if (fmt_bpp_bits == 16 || s->bpp == 2) {
                uint16_t v = p[0] | p[1] << 8;
                uint8_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;

                o[0] = b << 3 | b >> 2;
                o[1] = g << 2 | g >> 4;
                o[2] = r << 3 | r >> 2;
                o[3] = 0xff;
            } else {
                o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = 0xff;
            }
            o += 4;
        }
    }
    return 0;
}

int r600vk_sync_gart(r600vk *rv)
{
    sync_log(rv, "gart", 0, 0);
    if (rv->gread_pending) {
        rv_cmd_submit(rv);      /* batched GPU uploads read guest VRAM at execution: consume it before the fence is visible */
    }
    for (int i = 0; i < RV_MAX_SURFS; i++) {
        rv_surf *s = &rv->surfs[i];

        if (s->used && s->gart_addr && s->gpu_dirty) {
            rv_surf_writeback(rv, s);
        }
    }
    return 0;
}

int r600vk_dump_ppm(r600vk *rv, const char *path, const r600vk_surface *s, uint32_t fmt_bpp_bits)
{
    uint32_t pitch = s->width * 4;
    uint8_t *px = (uint64_t)pitch * s->height > (256ull << 20) ? NULL : malloc((uint64_t)pitch * s->height);
    FILE *f;
    int ret;

    if (!px) {
        return -1;
    }
    ret = r600vk_scanout(rv, s, fmt_bpp_bits, px, pitch);
    f = ret ? NULL : fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%u %u\n255\n", s->width, s->height);
        for (uint64_t i = 0; i < (uint64_t)s->width * s->height; i++) {
            uint8_t rgb[3] = { px[i * 4 + 2], px[i * 4 + 1], px[i * 4] };

            fwrite(rgb, 1, 3, f);
        }
        fclose(f);
    } else if (!ret) {
        ret = -1;
    }
    free(px);
    return ret;
}

uint64_t r600vk_submit_point(r600vk *rv)
{
    rv_cmd_submit(rv);
    return __atomic_add_fetch(&rv->point, 1, __ATOMIC_SEQ_CST);
}

uint64_t r600vk_completed_point(r600vk *rv)
{
    return __atomic_load_n(&rv->point, __ATOMIC_SEQ_CST);
}

int r600vk_wait_point(r600vk *rv, uint64_t p, uint64_t timeout_ns)
{
    (void)timeout_ns;
    return r600vk_completed_point(rv) >= p ? 0 : -1;
}

int r600vk_sync_gart_upto(r600vk *rv, uint64_t p)
{
    if (rv->gread_pending) {
        rv_cmd_submit(rv);
    }
    (void)p;
    return r600vk_sync_gart(rv);
}

void r600vk_get_streamout_counts(const r600vk *rv, uint32_t counts[4])
{
    memcpy(counts, rv->last_so_count, sizeof(rv->last_so_count));
}
