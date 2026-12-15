/*
 * HDP surface apertures.  R6xx scans out tiled framebuffers but lets the CPU see them
 * linearly through the HDP: the host programs HDP_SURFACEn_{LOWER,UPPER}_BOUND/OFFSET/INFO
 * (0x2c14 + 0x18*n) for a BAR0 window and CPU accesses inside it are swizzled to the tiled
 * layout.  We emulate it with a linear RAM shadow overlaid on BAR0 (native speed) and keep
 * VRAM canonical for the GPU and scanout:
 *   - CPU -> VRAM: shadow rows differing from the last synced copy are tiled into VRAM
 *     (r600_hdp_sync_to_vram: before the CP runs, before a scanout, before CP_DMA)
 *   - VRAM -> CPU: after the renderer wrote a covered surface the whole surface is untiled
 *     into the shadow (r600_hdp_sync_from_vram, fence time)
 * Only surfaces that match an enabled tiled scanout (same VRAM base) are emulated.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "system/memory.h"
#include "r600_priv.h"

#define HDP_SURF_BASE   0x2c14
#define HDP_SURF_STRIDE 0x18
#define HDP_SURF_COUNT  8

static void hdp_teardown(R600State *s, R600HdpSurface *h)
{
    if (!h->active) {
        return;
    }
    memory_region_del_subregion(&s->bar0, &h->mr);
    object_unparent(OBJECT(&h->mr));
    g_free(h->ref);
    h->ref = NULL;
    h->shadow = NULL;
    h->active = false;
}

/* Tile the CPU-modified rows of one surface into VRAM; returns true if anything changed. */
static bool hdp_tile_surface(R600State *s, R600HdpSurface *h)
{
    r600vk_config tc;
    uint32_t bpp = h->sf.bpp, stride = h->stride;
    uint8_t *surf = s->vram_ptr + h->vram_off;
    bool any = false;
    uint32_t y0 = 0;

    r600_tiling_config(s, &tc);
    for (uint32_t y = 0; y < h->rows; y++) {
        uint8_t *row = h->shadow + (size_t)y * stride;
        uint8_t *ref = h->ref + (size_t)y * stride;

        if (!memcmp(row, ref, stride)) {
            continue;
        }
        for (uint32_t x = 0; x < h->sf.width; x++) {
            uint64_t o = r600_surface_offset(&tc, &h->sf, x, y);

            memcpy(surf + o, row + (size_t)x * bpp, bpp);
        }
        memcpy(ref, row, stride);
        any = true;
        y0 = y;
    }
    (void)y0;
    if (any) {
        static unsigned logged;

        if (logged++ < 300 || (s->debug & R600_DBG_STAT)) {
            qemu_log("r600: HDP tile CPU rows into VRAM [0x%" PRIx64 "..0x%" PRIx64 "] (window lo=0x%" PRIx64 " %ux%u bpp %u mode %u)\n",
                     h->vram_off, h->vram_off + h->vram_len, h->lo, h->sf.width, h->rows, h->sf.bpp, h->sf.array_mode);
        }
        /* host-pointer writes bypass the dirty log: tell display/renderer */
        memory_region_set_dirty(&s->vram, h->vram_off, h->vram_len);
    }
    return any;
}

bool r600_hdp_sync_to_vram(R600State *s)
{
    bool any = false;

    if (!qatomic_read(&s->hdp_active)) {
        return false;
    }
    qemu_mutex_lock(&s->hdp_lock);
    for (int i = 0; i < R600_HDP_MAX; i++) {
        if (s->hdp[i].active) {
            any |= hdp_tile_surface(s, &s->hdp[i]);
        }
    }
    qemu_mutex_unlock(&s->hdp_lock);
    return any;
}

/* The renderer wrote into a covered surface: refresh the CPU's linear view. */
void r600_hdp_sync_from_vram(R600State *s)
{
    if (!qatomic_read(&s->hdp_active)) {
        return;
    }
    qemu_mutex_lock(&s->hdp_lock);
    for (int i = 0; i < R600_HDP_MAX; i++) {
        R600HdpSurface *h = &s->hdp[i];
        r600vk_config tc;

        if (!h->active || !qatomic_xchg(&h->gpu_dirty, false)) {
            continue;
        }
        hdp_tile_surface(s, h);         /* keep CPU writes made since the last sync */
        if (s->rv) {
            qemu_mutex_lock(&s->rv_lock);
            r600_rv_sync(s, r600_fb_start(s) + h->vram_off, h->vram_len);
            qemu_mutex_unlock(&s->rv_lock);
        }
        r600_tiling_config(s, &tc);
        r600_surface_untile(&tc, &h->sf, s->vram_ptr + h->vram_off, h->shadow, h->stride);
        memcpy(h->ref, h->shadow, (size_t)h->stride * h->rows);
    }
    qemu_mutex_unlock(&s->hdp_lock);
}

/* The renderer reports freshly tiled VRAM (any thread, rv_lock held by the caller). */
void r600_hdp_vram_written(R600State *s, uint64_t vram_off, uint64_t len)
{
    if (!qatomic_read(&s->hdp_active)) {
        return;
    }
    for (int i = 0; i < R600_HDP_MAX; i++) {
        R600HdpSurface *h = &s->hdp[i];

        if (h->active && vram_off < h->vram_off + h->vram_len &&
            vram_off + len > h->vram_off) {
            qatomic_set(&h->gpu_dirty, true);
        }
    }
}

/* Called for a draw whose colour targets might include a covered surface. */
void r600_hdp_note_draw(R600State *s, uint64_t cb_vram_off)
{
    if (!qatomic_read(&s->hdp_active)) {
        return;
    }
    for (int i = 0; i < R600_HDP_MAX; i++) {
        R600HdpSurface *h = &s->hdp[i];

        if (h->active && cb_vram_off >= h->vram_off &&
            cb_vram_off < h->vram_off + h->vram_len) {
            qatomic_set(&h->gpu_dirty, true);
        }
    }
}

/*
 * Re-evaluate the apertures (called, with the BQL held, after HDP or scanout register
 * writes).  Cheap when nothing changed.
 */
void r600_hdp_update(R600State *s)
{
    R600HdpSurface want[R600_HDP_MAX];
    int n = 0;
    bool changed = false;

    memset(want, 0, sizeof(want));
    if (getenv("R600_HDPDUMP")) {
        for (int i = 0; i < HDP_SURF_COUNT; i++) {
            uint32_t b = HDP_SURF_BASE + i * HDP_SURF_STRIDE;

            qemu_log("r600: HDPDUMP slot %d lo=0x%x hi=0x%x off=0x%x info=0x%x size=0x%x cpu_mask=%d\n", i, r600_rd(s, b), r600_rd(s, b + 4),
                     r600_rd(s, b + 8), r600_rd(s, b + 12), r600_rd(s, b + 16), !!(s->hdp_cpu_mask & (1u << i)));
        }
    }
    for (int i = 0; i < HDP_SURF_COUNT && n < R600_HDP_MAX; i++) {
        uint32_t b = HDP_SURF_BASE + i * HDP_SURF_STRIDE;
        uint64_t lo = (uint64_t)r600_rd(s, b) << 8;
        uint64_t hi = ((uint64_t)r600_rd(s, b + 4) << 8) | 0xff;
        uint64_t off = (uint64_t)r600_rd(s, b + 8) << 8;
        uint32_t info = r600_rd(s, b + 12), size = r600_rd(s, b + 16);
        uint32_t pitch_px, slice_px, rows, array, bpp;
        r600vk_surface sf;

        if (!(s->hdp_cpu_mask & (1u << i)) || !info || hi <= lo || hi >= s->vram_size || off + (hi - lo) >= s->vram_size) {
            continue;
        }
        /* INFO: bits 4:1 array mode, bits 9:7 log2(bytes per pixel) (Apple hwSetDisplaySurface) */
        array = (info >> 1) & 0xf;
        bpp = 1u << ((info >> 7) & 7);
        if (array != R600_ARRAY_2D_TILED_THIN1 && array != R600_ARRAY_1D_TILED_THIN1) {
            continue;                   /* linear window: nothing to swizzle */
        }
        /* size reg = CB_COLOR_SIZE-style: pitch tiles - 1 [9:0], slice tiles - 1 [29:10] */
        pitch_px = ((size & 0x3ff) + 1) * 8;
        slice_px = (((size >> 10) & 0xfffff) + 1) * 64;
        rows = slice_px / pitch_px;
        if (!rows || (uint64_t)pitch_px * bpp * rows > hi - lo + 1) {
            rows = (hi - lo + 1) / (pitch_px * bpp);      /* window smaller than the declared slice */
        }
        if (rows < 8) {
            continue;
        }
        memset(&sf, 0, sizeof(sf));
        sf.gpu_addr = r600_fb_start(s) + off;
        sf.width = pitch_px;
        sf.height = rows;
        sf.pitch_px = pitch_px;
        sf.bpp = bpp;
        sf.array_mode = array;
        want[n].active = true;
        want[n].lo = lo;
        want[n].vram_off = off;
        want[n].vram_len = hi - lo + 1;
        want[n].sf = sf;
        n++;
    }

    qemu_mutex_lock(&s->hdp_lock);
    for (int i = 0; i < R600_HDP_MAX; i++) {
        R600HdpSurface *h = &s->hdp[i];
        bool keep = false;

        if (!h->active) {
            continue;
        }
        for (int j = 0; j < n; j++) {
            if (want[j].active && want[j].lo == h->lo && want[j].vram_off == h->vram_off &&
                want[j].vram_len == h->vram_len &&
                want[j].sf.width == h->sf.width && want[j].sf.height == h->sf.height &&
                want[j].sf.pitch_px == h->sf.pitch_px && want[j].sf.bpp == h->sf.bpp &&
                want[j].sf.array_mode == h->sf.array_mode) {
                want[j].active = false;     /* already present */
                keep = true;
                break;
            }
        }
        if (!keep) {
            qemu_log("r600: HDP window removed [0x%" PRIx64 "..0x%" PRIx64 "]\n", h->vram_off, h->vram_off + h->vram_len);
            hdp_tile_surface(s, h);
            hdp_teardown(s, h);
            changed = true;
        }
    }
    for (int j = 0; j < n; j++) {
        R600HdpSurface *h = NULL;
        r600vk_config tc;
        char name[32];
        uint64_t size;

        if (!want[j].active) {
            continue;
        }
        for (int i = 0; i < R600_HDP_MAX; i++) {
            if (!s->hdp[i].active) {
                h = &s->hdp[i];
                break;
            }
        }
        if (!h) {
            break;
        }
        size = ROUND_UP(want[j].vram_len, 4096);
        qemu_log("r600: HDP window added [0x%" PRIx64 "..0x%" PRIx64 "] lo=0x%" PRIx64 " %ux%u bpp %u mode %u\n", want[j].vram_off,
                 want[j].vram_off + want[j].vram_len, want[j].lo, want[j].sf.width, want[j].sf.height, want[j].sf.bpp, want[j].sf.array_mode);
        *h = want[j];
        h->stride = h->sf.pitch_px * h->sf.bpp;
        h->rows = MIN(h->sf.height, h->vram_len / h->stride);
        snprintf(name, sizeof(name), "r600.hdp%d", (int)(h - s->hdp));
        memory_region_init_ram_flags_nomigrate(&h->mr, OBJECT(s), name, size, 0, &error_abort);
        h->shadow = memory_region_get_ram_ptr(&h->mr);
        h->ref = g_malloc((size_t)h->stride * h->rows);
        /* initial linear view = the current (tiled) VRAM contents */
        if (s->rv) {
            qemu_mutex_lock(&s->rv_lock);
            r600_rv_sync(s, r600_fb_start(s) + h->vram_off, h->vram_len);
            qemu_mutex_unlock(&s->rv_lock);
        }
        r600_tiling_config(s, &tc);
        r600_surface_untile(&tc, &h->sf, s->vram_ptr + h->vram_off, h->shadow, h->stride);
        memcpy(h->ref, h->shadow, (size_t)h->stride * h->rows);
        memory_region_add_subregion_overlap(&s->bar0, h->lo, &h->mr, 1);
        h->active = true;
        changed = true;
        R600_DPRINTF(s, R600_DBG_DISPLAY, "hdp surface %d: bar0 0x%" PRIx64 "+0x%" PRIx64
                     " vram 0x%" PRIx64 " %ux%u pitch %u bpp %u mode %u\n",
                     (int)(h - s->hdp), h->lo, h->vram_len, h->vram_off, h->sf.width,
                     h->sf.height, h->sf.pitch_px, h->sf.bpp, h->sf.array_mode);
    }
    {
        bool act = false;

        for (int i = 0; i < R600_HDP_MAX; i++) {
            act |= s->hdp[i].active;
        }
        qatomic_set(&s->hdp_active, act);
    }
    qemu_mutex_unlock(&s->hdp_lock);
    if (changed) {
        qemu_log("r600: HDP surface apertures updated\n");
    }
}

/* Debug (R600_HDP_DUMP=<prefix>): write the linear shadow and the untiled VRAM as PPMs. */
void r600_hdp_debug_dump(R600State *s)
{
    const char *pfx = getenv("R600_HDP_DUMP");

    if (!pfx || !s->hdp[0].active) {
        return;
    }
    qemu_mutex_lock(&s->hdp_lock);
    for (int pass = 0; pass < 2; pass++) {
        R600HdpSurface *h = &s->hdp[0];
        uint8_t *lin = g_malloc((size_t)h->stride * h->rows);
        char path[256];
        FILE *f;

        if (pass) {
            r600vk_config tc;

            r600_tiling_config(s, &tc);
            r600_surface_untile(&tc, &h->sf, s->vram_ptr + h->vram_off, lin, h->stride);
        } else {
            memcpy(lin, h->shadow, (size_t)h->stride * h->rows);
        }
        snprintf(path, sizeof(path), "%s-%s.ppm", pfx, pass ? "vram" : "shadow");
        f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", h->sf.width, h->rows);
            for (uint32_t y = 0; y < h->rows; y++) {
                for (uint32_t x = 0; x < h->sf.width; x++) {
                    const uint8_t *px = lin + (size_t)y * h->stride + x * 4;
                    uint8_t rgb[3] = { px[2], px[1], px[0] };

                    fwrite(rgb, 1, 3, f);
                }
            }
            fclose(f);
        }
        g_free(lin);
    }
    qemu_mutex_unlock(&s->hdp_lock);
}

/* Drop every aperture (device reset / state load); r600_hdp_update() rebuilds from the regs. */
void r600_hdp_reset(R600State *s)
{
    qemu_mutex_lock(&s->hdp_lock);
    for (int i = 0; i < R600_HDP_MAX; i++) {
        hdp_teardown(s, &s->hdp[i]);
    }
    qatomic_set(&s->hdp_active, false);
    qemu_mutex_unlock(&s->hdp_lock);
}
