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

static void host_vram_written(void *opaque, uint64_t vram_off, uint64_t len)
{
    r600_hdp_vram_written(opaque, vram_off, len);
}

static void host_log(void *opaque, int level, const char *msg)
{
    qemu_log("r600vk: %s\n", msg);
}

/* Create the renderer on first use (GB_TILING_CONFIG must be programmed). */
r600vk *r600_rv_get(R600State *s)
{
    if (!s->accel || s->rv_failed) {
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

void r600_draw_init(R600State *s)
{
    uint64_t pages = s->vram_size >> 12;

    s->draws = 0;
    s->draws_synced = 0;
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
    if (s->rv) {
        r600vk_wait_idle(s->rv);
        r600vk_destroy(s->rv);
        s->rv = NULL;
    }
    g_free(s->draw_snap);
    g_free(s->dirty_rv);
    g_free(s->dirty_disp);
}

/* Push CPU-side VRAM writes to the renderer's caches. */
static void rv_push_dirty(R600State *s)
{
    uint64_t pages = s->vram_size >> 12;
    uint64_t fb = r600_fb_start(s);
    uint64_t p = 0;

    r600_vram_dirty_collect(s, false);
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
    if (!s->rv) {
        return;
    }
    qemu_mutex_lock(&s->rv_lock);
    R600_DPRINTF(s, R600_DBG_RV, "rv wait_idle begin\n");
    r600vk_wait_idle(s->rv);
    s->draws_synced = s->draws;
    s->draws_submitted = s->draws;
    qatomic_inc(&s->flush_serial);
    qemu_mutex_unlock(&s->rv_lock);
    r600_fence_drain(s);
    r600_hdp_sync_from_vram(s);
}

void r600_draw_flush(R600State *s)
{
    r600_draw_flush_full(s);
}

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

    rv_push_dirty(s);
    qemu_mutex_lock(&s->rv_lock);
    R600_DPRINTF(s, R600_DBG_RV, "rv draw begin prim=%u n=%u\n", d->prim_type, count);
    if (r600vk_draw(s->rv, d) < 0) {
        s->draws_rejected++;
        R600_DPRINTF(s, R600_DBG_CP, "renderer rejected draw (prim %u, %u idx)\n",
                     d->prim_type, count);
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
