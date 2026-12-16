/*
 * Render-target / texture image cache kept coherent with guest VRAM bytes.
 *
 * Model: an rv_surf is a VkImage that mirrors a surface living in VRAM.  It is filled from VRAM
 * (CPU de-tiling through a staging buffer) when first used or after r600vk_dirty(); GPU rendering
 * marks it gpu_dirty; r600vk_sync()/flush/scanout/DMA write it back (CPU tiling) before anybody
 * reads the VRAM bytes.  Images stay in VK_IMAGE_LAYOUT_GENERAL.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "r600vk_internal.h"
#include "r600vk_tile.h"

/* in-place 8888 byte permutation; to_canonical: memory order -> RGBA, else RGBA -> memory order */
static void apply_perm(uint8_t *p, uint64_t npx, uint32_t perm, bool to_canonical)
{
    if (perm == RV_PERM_NONE) {
        return;
    }
    for (uint64_t i = 0; i < npx; i++, p += 4) {
        uint8_t a = p[0], b = p[1], c = p[2], d = p[3];

        if (perm == RV_PERM_ABGR) {        /* memory A,B,G,R <-> R,G,B,A is a full reversal (involution) */
            p[0] = d; p[1] = c; p[2] = b; p[3] = a;
        } else if (to_canonical) {         /* memory A,R,G,B -> R,G,B,A */
            p[0] = b; p[1] = c; p[2] = d; p[3] = a;
        } else {                           /* R,G,B,A -> memory A,R,G,B */
            p[0] = d; p[1] = a; p[2] = b; p[3] = c;
        }
    }
}


/* ---- mip chain layout, after libdrm radeon_surface.c (r6_surface_init_*) ---- */

static uint32_t next_pow2(uint32_t x)
{
    uint32_t r = 1;

    while (r < x) {
        r <<= 1;
    }
    return r;
}

static uint32_t mip_minify(uint32_t size, uint32_t level)
{
    uint32_t v = size >> level;

    v = v ? v : 1;
    return level ? next_pow2(v) : v;
}

#define ALIGN_UP(v, a) (((v) + (a) - 1) / (a) * (a))

/* Fills lv[0..levels-1] relative to the level-0 base; returns the number of levels (0 on error). */
int rv_mip_layout(const r600vk *rv, const rv_surf_key *k, rv_level *lv)
{
    uint32_t np, nb, gs, bpe = k->bpp, n = k->levels ? k->levels : 1;
    uint32_t layers = k->layers ? k->layers : 1, mode = k->array_mode;
    bool is3d = k->vtype == 3;
    uint64_t offset = 0, bo_size = 0, bo_align = 256;
    uint32_t i;

    r600_cfg_geometry(&rv->cfg, &np, &nb, &gs);
    if (n > RV_MAX_LEVELS) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        uint32_t xalign, yalign, tilew = 8;
        uint32_t px = mip_minify(k->w ? k->w : k->pitch_px, i);
        uint32_t py = (k->vtype == 1 || k->vtype == 5) ? 1 : mip_minify(k->h, i);
        uint32_t pz = is3d ? mip_minify(layers, i) : 1;

        for (;;) {
            if (mode == R600_ARRAY_LINEAR_GENERAL) {
                xalign = gs / bpe > 1 ? gs / bpe : 1;
                yalign = 1;
                bo_align = gs > 256 ? gs : 256;
            } else if (mode == R600_ARRAY_LINEAR_ALIGNED) {
                xalign = gs / bpe > 64 ? gs / bpe : 64;
                yalign = 1;
                bo_align = gs > 256 ? gs : 256;
            } else if (mode == R600_ARRAY_1D_TILED_THIN1) {
                xalign = gs / (tilew * bpe);
                xalign = xalign > tilew ? xalign : tilew;
                yalign = tilew;
                bo_align = gs > 256 ? gs : 256;
            } else if (mode == R600_ARRAY_2D_TILED_THIN1) {
                xalign = (gs * nb) / (tilew * bpe);
                xalign = xalign > tilew * nb ? xalign : tilew * nb;
                yalign = tilew * np;
                bo_align = (uint64_t)np * nb * bpe * 64;
                if (bo_align < (uint64_t)xalign * yalign * bpe) {
                    bo_align = (uint64_t)xalign * yalign * bpe;
                }
            } else {
                return 0;
            }
            if (mode == R600_ARRAY_2D_TILED_THIN1 && (px < xalign || py < yalign)) {
                mode = R600_ARRAY_1D_TILED_THIN1;       /* small levels fall back to 1D tiling */
                continue;
            }
            break;
        }
        lv[i].mode = mode;
        lv[i].w = (k->w ? k->w : k->pitch_px) >> i ? (k->w ? k->w : k->pitch_px) >> i : 1;
        lv[i].h = py == 1 && (k->vtype == 1 || k->vtype == 5) ? 1 : (k->h >> i ? k->h >> i : 1);
        lv[i].d = is3d ? (layers >> i ? layers >> i : 1) : layers;
        lv[i].pitch_px = i == 0 && k->pitch_px > ALIGN_UP(px, xalign) ? k->pitch_px : ALIGN_UP(px, xalign);
        lv[i].nblk_y = ALIGN_UP(py, yalign);
        lv[i].slice_size = (uint64_t)lv[i].pitch_px * bpe * lv[i].nblk_y;
        lv[i].off = offset;
        lv[i].size = lv[i].slice_size * (is3d ? ALIGN_UP(pz, 1) : layers);
        bo_size = offset + lv[i].size;
        offset = bo_size;
        if (i == 0) {
            offset = ALIGN_UP(offset, bo_align);
        }
    }
    return (int)n;
}

/* Cheap 64-bit content hash of guest bytes (8 bytes per step). */
static uint64_t hash_bytes(const uint8_t *p, uint64_t n)
{
    uint64_t h = 0x9e3779b97f4a7c15ull ^ n, w;
    uint64_t i;

    for (i = 0; i + 8 <= n; i += 8) {
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdull;
        h ^= h >> 32;
    }
    return h;
}

static bool key_equal(const rv_surf_key *a, const rv_surf_key *b)
{
    return !memcmp(a, b, sizeof(*a));
}

static r600vk_surface key_desc(const rv_surf_key *k)
{
    r600vk_surface d = { .width = k->w, .height = k->h, .pitch_px = k->pitch_px, .bpp = k->bpp,
                         .array_mode = k->array_mode, .flags = k->flags };
    return d;
}

static uint64_t level_src_off(const rv_surf_key *k, const rv_level *lv, uint32_t l)
{
    return l == 0 ? 0 : (uint64_t)k->mip_delta + lv[l].off - lv[1].off;
}

uint64_t rv_surf_bytes(const r600vk *rv, const rv_surf_key *k)
{
    r600vk_surface d = key_desc(k);

    if ((k->flags & (RV_SURF_BCDEC | RV_SURF_BCNATIVE)) && k->src_bytes) {
        return k->src_bytes;            /* compressed source extent, not the decoded image size */
    }

    if (k->levels > 1) {
        rv_level lv[RV_MAX_LEVELS];
        int n = rv_mip_layout(rv, k, lv);
        uint64_t end = 0;

        for (int l = 0; l < n; l++) {
            uint64_t e = level_src_off(k, lv, l) + lv[l].size;

            end = e > end ? e : end;
        }
        if (n > 0) {
            return end;
        }
    }

    return r600_surface_size(&rv->cfg, &d) * (k->layers ? k->layers : (uint64_t)k->slice + 1);
}

static bool overlaps(const rv_surf *s, uint64_t off, uint64_t len)
{
    return s->key.off < off + len && off < s->key.off + s->size;
}

void rv_surf_free(r600vk *rv, rv_surf *s)
{
    if (!s->used) {
        return;
    }
    rv_cmd_submit_keep(rv);          /* the open batch may still reference this image */
    vkDeviceWaitIdle(rv->dev);
    if (s->view) {
        vkDestroyImageView(rv->dev, s->view, NULL);
    }
    if (s->image) {
        vkDestroyImage(rv->dev, s->image, NULL);
    }
    if (s->mem) {
        vkFreeMemory(rv->dev, s->mem, NULL);
    }
    if (s->snap_buf) {
        vkDestroyBuffer(rv->dev, s->snap_buf, NULL);
        vkFreeMemory(rv->dev, s->snap_mem, NULL);
    }
    free(s->snap);
    memset(s, 0, sizeof(*s));
}

void rv_surfs_destroy(r600vk *rv)
{
    for (int i = 0; i < RV_MAX_SURFS; i++) {
        rv_surf_free(rv, &rv->surfs[i]);
    }
}

static bool is_depth_fmt(uint32_t f)
{
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D24_UNORM_S8_UINT;
}

static int create_image(r600vk *rv, rv_surf *s)
{
    const rv_surf_key *k = &s->key;
    bool depth = is_depth_fmt(k->vkfmt);
    uint32_t layers = k->layers ? k->layers : 1;
    bool is3d = k->vtype == 3, iscube = k->vtype == 4, is1d = k->vtype == 1 || k->vtype == 5;
    VkImageCreateInfo ii = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = is3d ? VK_IMAGE_TYPE_3D : is1d ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
        .flags = iscube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
        .format = k->vkfmt, .extent = { k->w ? k->w : k->pitch_px, is1d ? 1 : k->h, is3d ? layers : 1 },
        .mipLevels = k->levels ? k->levels : 1,
        .arrayLayers = is3d ? 1 : layers,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkMemoryRequirements req;
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkImageViewCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .viewType = is3d ? VK_IMAGE_VIEW_TYPE_3D : iscube ? VK_IMAGE_VIEW_TYPE_CUBE :
                    k->vtype == 5 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : k->vtype == 6 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY :
                    k->vtype == 1 ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D,
        .format = k->vkfmt,
        .components = { k->swz[0], k->swz[1], k->swz[2], k->swz[3] },
    };
    VkFormatProperties fp;
    int mt;

    vkGetPhysicalDeviceFormatProperties(rv->phys, k->vkfmt, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
        !(fp.optimalTilingFeatures & (depth ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT :
                                      VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))) {
        /* sampled-only formats (e.g. unusual texture formats) lose the attachment usage */
        ii.usage &= ~(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
            ii.usage &= ~VK_IMAGE_USAGE_SAMPLED_BIT;
        }
    }
    if (CK_VK(rv, vkCreateImage(rv->dev, &ii, NULL, &s->image))) {
        return -1;
    }
    vkGetImageMemoryRequirements(rv->dev, s->image, &req);
    mt = rv_find_memtype(rv, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) {
        mt = rv_find_memtype(rv, req.memoryTypeBits, 0);
    }
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = mt;
    if (CK_VK(rv, vkAllocateMemory(rv->dev, &mi, NULL, &s->mem)) ||
        CK_VK(rv, vkBindImageMemory(rv->dev, s->image, s->mem, 0))) {
        return -1;
    }
    s->aspect = depth ? (k->vkfmt == VK_FORMAT_D24_UNORM_S8_UINT ?
                         VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT) :
                        VK_IMAGE_ASPECT_COLOR_BIT;
    vi.image = s->image;
    vi.subresourceRange = (VkImageSubresourceRange){ s->aspect, 0, k->levels ? k->levels : 1, 0, is3d ? 1 : layers };
    if (CK_VK(rv, vkCreateImageView(rv->dev, &vi, NULL, &s->view))) {
        return -1;
    }
    return 0;
}

static void image_barrier(r600vk *rv, rv_surf *s, VkImageLayout from)
{
    VkImageMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s->image, .subresourceRange = { s->aspect, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS },
    };
    VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                            .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b };

    vkCmdPipelineBarrier2(rv->cb, &di);
}

/* Fill the image from VRAM (or a guest-memory copy).  Records into the open command buffer (batched). */

/* ---- GPU tiling: compute shader de-tiles VRAM into a linear scratch buffer (upload) and tiles + merges a render
 * target back into the imported VRAM buffer (writeback), so neither needs the CPU per-pixel loops, the read-back
 * round trip or a blocking submit.  Eligible: plain 2D images of 4/8/16-byte pixels in VRAM (not depth). ---- */

typedef struct tile_pc {
    uint64_t vram, snap, lin, slice_off;
    uint32_t pitch, w, y0, y1, npd, mode, np, nb, gs, slice, dir, force;
} tile_pc;

static int gbuf_make(r600vk *rv, uint64_t size, VkBuffer *b, VkDeviceMemory *m, VkDeviceAddress *a)
{
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkMemoryRequirements req;
    VkMemoryAllocateFlagsInfo fl = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                     .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &fl };
    VkBufferDeviceAddressInfo ai = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
    int mt;

    *b = VK_NULL_HANDLE;
    *m = VK_NULL_HANDLE;
    if (vkCreateBuffer(rv->dev, &bi, NULL, b) != VK_SUCCESS) {
        return -1;
    }
    vkGetBufferMemoryRequirements(rv->dev, *b, &req);
    mt = rv_find_memtype(rv, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) {
        mt = rv_find_memtype(rv, req.memoryTypeBits, 0);
    }
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = mt < 0 ? 0 : mt;
    if (vkAllocateMemory(rv->dev, &mi, NULL, m) != VK_SUCCESS || vkBindBufferMemory(rv->dev, *b, *m, 0) != VK_SUCCESS) {
        if (*m) {
            vkFreeMemory(rv->dev, *m, NULL);
        }
        vkDestroyBuffer(rv->dev, *b, NULL);
        *b = VK_NULL_HANDLE;
        *m = VK_NULL_HANDLE;
        return -1;
    }
    ai.buffer = *b;
    *a = vkGetBufferDeviceAddress(rv->dev, &ai);
    return 0;
}

static int tile_init(r600vk *rv)
{
    VkPushConstantRange pr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(tile_pc) };
    VkPipelineLayoutCreateInfo li = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                      .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
    VkShaderModuleCreateInfo mi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = sizeof(r600vk_tile_spv), .pCode = r600vk_tile_spv };
    VkComputePipelineCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };

    if (rv->tile_state) {
        return rv->tile_state > 0 ? 0 : -1;
    }
    rv->tile_state = -1;
    if (!rv->vram_imported || getenv("R600VK_NO_GPU_TILE")) {
        return -1;
    }
    if (vkCreateShaderModule(rv->dev, &mi, NULL, &rv->tile_mod) != VK_SUCCESS ||
        vkCreatePipelineLayout(rv->dev, &li, NULL, &rv->tile_layout) != VK_SUCCESS) {
        return -1;
    }
    pi.stage = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = rv->tile_mod,
                                                  .pName = "main" };
    pi.layout = rv->tile_layout;
    if (vkCreateComputePipelines(rv->dev, VK_NULL_HANDLE, 1, &pi, NULL, &rv->tile_pipe) != VK_SUCCESS) {
        return -1;
    }
    rv->tile_state = 1;
    rv_log(rv, 1, "GPU surface tiling enabled");
    return 0;
}

static bool gpu_tile_ok(r600vk *rv, const rv_surf_key *k, bool gart)
{
    if (gart || k->pack != RV_PACK_RAW || (k->flags & R600VK_SURF_DEPTH) || k->layers > 1 || k->levels > 1 ||
        k->vtype != 0 || k->perm != 0 || k->bpp < 4 || k->bpp > 16 || (k->bpp & 3) || (k->pitch_px & 7)) {
        return false;
    }
    if (k->array_mode != 0 && k->array_mode != 1 && k->array_mode != R600_ARRAY_1D_TILED_THIN1 &&
        k->array_mode != R600_ARRAY_2D_TILED_THIN1) {
        return false;
    }
    if (k->array_mode == R600_ARRAY_2D_TILED_THIN1) {
        uint32_t np, nb, gs;

        r600_cfg_geometry(&rv->cfg, &np, &nb, &gs);
        if (k->pitch_px % (8 * nb)) {
            return false;
        }
    }
    return tile_init(rv) == 0;
}

static int gscratch_reserve(r600vk *rv, uint64_t size)
{
    if (size <= rv->gscr_size) {
        return 0;
    }
    rv_cmd_submit(rv);
    vkDeviceWaitIdle(rv->dev);
    if (rv->gscr_buf) {
        vkDestroyBuffer(rv->dev, rv->gscr_buf, NULL);
        vkFreeMemory(rv->dev, rv->gscr_mem, NULL);
        rv->gscr_buf = VK_NULL_HANDLE;
        rv->gscr_size = 0;
    }
    size = (size + (8u << 20) - 1) & ~((uint64_t)(8u << 20) - 1);
    if (gbuf_make(rv, size, &rv->gscr_buf, &rv->gscr_mem, &rv->gscr_addr)) {
        return -1;
    }
    rv->gscr_size = size;
    return 0;
}

static int gtile_reserve(r600vk *rv, uint64_t size)
{
    if (size <= rv->gtile_size) {
        return 0;
    }
    rv_cmd_submit(rv);
    vkDeviceWaitIdle(rv->dev);
    if (rv->gtile_buf) {
        vkDestroyBuffer(rv->dev, rv->gtile_buf, NULL);
        vkFreeMemory(rv->dev, rv->gtile_mem, NULL);
        rv->gtile_buf = VK_NULL_HANDLE;
        rv->gtile_size = 0;
    }
    size = (size + (16u << 20) - 1) & ~((uint64_t)(16u << 20) - 1);
    if (gbuf_make(rv, size, &rv->gtile_buf, &rv->gtile_mem, &rv->gtile_addr)) {
        return -1;
    }
    rv->gtile_size = size;
    return 0;
}

static void tile_dispatch_src(r600vk *rv, const rv_surf *s, uint32_t dir, uint32_t y0, uint32_t y1, bool force,
                              uint32_t width, uint64_t src_addr)
{
    const rv_surf_key *k = &s->key;
    tile_pc pc;
    r600vk_surface d = key_desc(k);

    d.width = k->pitch_px;
    memset(&pc, 0, sizeof(pc));
    pc.vram = src_addr ? src_addr : rv->vram_addr + k->off;
    pc.snap = s->snap_addr;
    pc.lin = rv->gscr_addr;
    pc.slice_off = (uint64_t)k->slice * r600_surface_size(&rv->cfg, &d);
    pc.pitch = k->pitch_px;
    pc.w = width;
    pc.y0 = y0;
    pc.y1 = y1;
    pc.npd = k->bpp / 4;
    pc.mode = k->array_mode;
    r600_cfg_geometry(&rv->cfg, &pc.np, &pc.nb, &pc.gs);
    pc.slice = k->slice;
    pc.dir = dir;
    pc.force = force;
    vkCmdBindPipeline(rv->cb, VK_PIPELINE_BIND_POINT_COMPUTE, rv->tile_pipe);
    vkCmdPushConstants(rv->cb, rv->tile_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(rv->cb, (pc.w + 7) / 8, (y1 - y0 + 7) / 8, 1);
}

static void tile_dispatch(r600vk *rv, const rv_surf *s, uint32_t dir, uint32_t y0, uint32_t y1, bool force, uint32_t width)
{
    tile_dispatch_src(rv, s, dir, y0, y1, force, width, 0);
}

/* baseline copy of the surface's VRAM bytes (device to device) */
static int gsnap_refresh(r600vk *rv, rv_surf *s, uint64_t span0, uint64_t len)
{
    VkBufferCopy bc = { .srcOffset = s->key.off + span0, .dstOffset = span0, .size = len };

    if (rv_cmd_begin(rv)) {
        return -1;
    }
    rv_barrier_all(rv);
    vkCmdCopyBuffer(rv->cb, rv->vram_buf, s->snap_buf, 1, &bc);
    rv_barrier_all(rv);
    return 0;
}

static void gwb_note(r600vk *rv, uint64_t off, uint64_t len)
{
    if (rv->gwb_n >= 32) {
        rv_cmd_submit(rv);                  /* also reports the pending ranges */
    }
    rv->gwb[rv->gwb_n][0] = off;
    rv->gwb[rv->gwb_n][1] = len;
    rv->gwb_n++;
}

/* every recorded GPU writeback has executed (a submit completed): tell the device the VRAM bytes changed */
void rv_gwb_done(r600vk *rv)
{
    uint32_t n = rv->gwb_n;

    rv->gwb_n = 0;
    rv->gread_pending = false;
    for (uint32_t i = 0; i < n; i++) {
        if (rv->host.vram_written) {
            rv->host.vram_written(rv->host.opaque, rv->gwb[i][0], rv->gwb[i][1]);
        }
    }
}

static bool gwb_pending_overlaps(const r600vk *rv, uint64_t off, uint64_t len)
{
    for (uint32_t i = 0; i < rv->gwb_n; i++) {
        if (rv->gwb[i][0] < off + len && off < rv->gwb[i][0] + rv->gwb[i][1]) {
            return true;
        }
    }
    return false;
}

/* Read guest memory page by page: mapped pages from the guest, unmapped ones as zero, silently. */
static void gart_read_quiet(r600vk *rv, uint64_t gaddr, uint8_t *dst, uint64_t len)
{
    uint64_t done = 0;

    memset(dst, 0, len);
    while (done < len) {
        uint64_t chunk = 4096 - ((gaddr + done) & 4095);

        chunk = chunk > len - done ? len - done : chunk;
        if ((!rv->host.gpu_mapped || rv->host.gpu_mapped(rv->host.opaque, gaddr + done)) && rv->host.read_gpu_mem) {
            rv->host.read_gpu_mem(rv->host.opaque, gaddr + done, dst + done, chunk);
        }
        done += chunk;
    }
}

static bool gart_range_mapped(r600vk *rv, uint64_t gaddr, uint64_t len)
{
    return !rv->host.gpu_mapped || (rv->host.gpu_mapped(rv->host.opaque, gaddr) &&
                                    rv->host.gpu_mapped(rv->host.opaque, gaddr + len - 1));
}


/* Native S3TC/RGTC upload: `src` holds the level/face block data already de-tiled and tightly packed:
 * for each level l: for each layer f: nby(l) rows of nbx(l)*bs bytes (nbx = ceil(w_l/4), bs = key.bpp). */
static int bc_native_upload(r600vk *rv, rv_surf *s, const uint8_t *src)
{
    const rv_surf_key *k = &s->key;
    uint32_t nl = k->layers ? k->layers : 1, nlev = k->levels ? k->levels : 1, bs = k->bpp;
    VkBufferImageCopy rgs[RV_MAX_LEVELS];
    uint64_t total = 0, soff, so = 0;
    VkImageLayout from = s->valid ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;

    for (uint32_t l = 0; l < nlev; l++) {
        uint32_t lw = (k->w >> l) ? k->w >> l : 1, lh = (k->h >> l) ? k->h >> l : 1;

        total += (uint64_t)((lw + 3) / 4) * ((lh + 3) / 4) * bs * nl;
    }
    soff = rv_staging_alloc(rv, total + 256);
    if (soff == UINT64_MAX) {
        return -1;
    }
    memcpy(rv->st_ptr + soff, src, total);
    if (rv_cmd_begin(rv)) {
        return -1;
    }
    image_barrier(rv, s, from);
    for (uint32_t l = 0; l < nlev; l++) {
        uint32_t lw = (k->w >> l) ? k->w >> l : 1, lh = (k->h >> l) ? k->h >> l : 1;
        uint32_t nbx = (lw + 3) / 4, nby = (lh + 3) / 4;

        rgs[l] = (VkBufferImageCopy){
            .bufferOffset = soff + so, .bufferRowLength = nbx * 4, .bufferImageHeight = nby * 4,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, 0, nl },
            .imageExtent = { lw, lh, 1 },
        };
        /* all layers of a level are consecutive in the packed buffer: the copy region steps by bufferImageHeight rows */
        so += (uint64_t)nbx * nby * bs * nl;
    }
    vkCmdCopyBufferToImage(rv->cb, rv->st_buf, s->image, VK_IMAGE_LAYOUT_GENERAL, nlev, rgs);
    rv->n_uploads++;
    rv_barrier_all(rv);
    s->valid = true;
    rv_surf_set_dirty(rv, s, false);
    s->dy0 = s->dy1 = 0;
    s->src_hash = 0;
    s->hashed = false;
    return 0;
}

static int surf_upload(r600vk *rv, rv_surf *s, const uint8_t *src_override, bool no_upload)
{
    if ((s->key.flags & RV_SURF_BCNATIVE) && src_override && !no_upload) {
        return bc_native_upload(rv, s, src_override);
    }
    const rv_surf_key *k = &s->key;
    uint64_t npx = (uint64_t)k->pitch_px * k->h;
    uint64_t lin = npx * k->bpp;
    r600vk_surface d = key_desc(k);
    VkImageLayout from = s->valid ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t nl = k->layers ? k->layers : 1;
    uint8_t *gbuf = NULL;
    const uint8_t *src = NULL;

    d.width = k->pitch_px;
    if (!no_upload && !src_override && gpu_tile_ok(rv, k, s->gart_addr != 0) && !gscratch_reserve(rv, lin)) {
        VkBufferImageCopy grg = {
            .bufferRowLength = k->pitch_px, .imageSubresource = { s->aspect, 0, 0, 1 },
            .imageExtent = { k->w ? k->w : k->pitch_px, k->h, 1 },
        };

        /* snapshot the tiled source bytes NOW (the guest rewrites dynamic texture buffers right after the draw, the
         * batch executes later); GPU writebacks recorded earlier that cover this range must have landed first */
        void *sp;
        uint64_t sa;

        if (gwb_pending_overlaps(rv, k->off, s->size)) {
            rv_cmd_submit(rv);
        }
        sa = rv_up_alloc(rv, s->size, 256, &sp);
        if (!sa) {
            goto cpu_upload;
        }
        memcpy(sp, (const uint8_t *)rv->host.vram + k->off, s->size);
        if (rv_cmd_begin(rv)) {
            return -1;
        }
        image_barrier(rv, s, from);
        rv_barrier_all(rv);
        tile_dispatch_src(rv, s, 0, 0, k->h, false, k->pitch_px, sa);
        rv_barrier_all(rv);
        vkCmdCopyBufferToImage(rv->cb, rv->gscr_buf, s->image, VK_IMAGE_LAYOUT_GENERAL, 1, &grg);
        rv_barrier_all(rv);
        rv->n_uploads++;
        s->valid = true;
        rv_surf_set_dirty(rv, s, false);
        s->dy0 = s->dy1 = 0;
        s->src_hash = 0;
        s->hashed = false;
        return 0;
    }
cpu_upload:
    if (!no_upload && !s->gart_addr && rv->gwb_n) {
        rv_cmd_submit(rv);              /* CPU path reads VRAM: GPU writebacks recorded earlier must have landed */
    }
    if (!no_upload) {
        src = src_override ? src_override : (const uint8_t *)rv->host.vram + k->off;
        if (s->gart_addr) {
            gbuf = calloc(1, s->size);
            if (!gbuf) {
                return -1;
            }
            if ((k->flags & RV_SURF_UNBOUNDED) && rv->host.read_gpu_mem) {
                gart_read_quiet(rv, s->gart_addr, gbuf, s->size);
            } else if (!rv->host.read_gpu_mem || !rv_read_gpu_partial(rv, s->gart_addr, gbuf, s->size)) {
                rv_log(rv, 1, "GART surface %#" PRIx64 " unreadable (+%" PRIu64 " bytes)", s->gart_addr, s->size);
                memset(gbuf, 0, s->size);
            }
            src = gbuf;
        }
    }
    if (rv->trace && src && !no_upload) {
        uint64_t nzc = 0, n = s->size < (4u << 20) ? s->size : (4u << 20);

        for (uint64_t i = 0; i < n; i += 64) {
            nzc += src[i] != 0;
        }
        rv_log(rv, 2, "upload surf %s%#" PRIx64 " %ux%u pitch %u mode %u fmt %u: %u%% of sampled bytes nonzero",
               s->gart_addr ? "gart " : "vram ", s->gart_addr ? s->gart_addr : k->off, k->w, k->h, k->pitch_px,
               k->array_mode, k->vkfmt, (unsigned)(n ? nzc * 100 / (n / 64) : 0));
    }
    /* reserve staging first: may submit the open command buffer */
    uint64_t need = lin * 3 + 4096, soff = 0;    /* lin*3: Z24S8 planes / float2 conversion */
    rv_level lv[RV_MAX_LEVELS];
    int nlv = 0;

    if (!no_upload && k->levels > 1) {
        nlv = rv_mip_layout(rv, k, lv);
        if (nlv <= 0) {
            free(gbuf);
            return -1;
        }
        need = 4096;
        for (int l = 0; l < nlv; l++) {
            need += lv[l].slice_size * (k->vtype == 3 ? lv[l].d : nl);
        }
    } else if (!no_upload && nl > 1) {
        need = lin * nl + 4096;
    }
    if (!no_upload) {
        soff = rv_staging_alloc(rv, need);
        if (soff == UINT64_MAX) {
            free(gbuf);
            return -1;
        }
    }
    if (rv_cmd_begin(rv)) {
        free(gbuf);
        return -1;
    }
    image_barrier(rv, s, from);
    if (!no_upload) {
        uint8_t *st = rv->st_ptr + soff;

        if (nlv > 0) {
            uint64_t stage_off = 0;
            VkBufferImageCopy rgs[RV_MAX_LEVELS];

            for (int l = 0; l < nlv; l++) {
                r600vk_surface ld = { .width = lv[l].pitch_px, .height = lv[l].nblk_y, .pitch_px = lv[l].pitch_px,
                                      .bpp = k->bpp, .array_mode = lv[l].mode, .flags = k->flags };
                uint32_t slices = k->vtype == 3 ? lv[l].d : nl;
                const uint8_t *lsrc = src + level_src_off(k, lv, l);

                for (uint32_t sl = 0; sl < slices; sl++) {
                    r600_surface_untile_slice(&rv->cfg, &ld, lsrc, st + stage_off + lv[l].slice_size * sl,
                                              lv[l].pitch_px * k->bpp, sl);
                }
                rgs[l] = (VkBufferImageCopy){
                    .bufferOffset = soff + stage_off, .bufferRowLength = lv[l].pitch_px,
                    .bufferImageHeight = lv[l].nblk_y,
                    .imageSubresource = { s->aspect, l, 0, k->vtype == 3 ? 1 : nl },
                    .imageExtent = { lv[l].w, k->vtype == 1 || k->vtype == 5 ? 1 : lv[l].h,
                                     k->vtype == 3 ? lv[l].d : 1 },
                };
                stage_off += lv[l].slice_size * slices;
            }
            vkCmdCopyBufferToImage(rv->cb, rv->st_buf, s->image, VK_IMAGE_LAYOUT_GENERAL, nlv, rgs);
        } else if (k->pack == RV_PACK_D24S8) {
            uint32_t *w = (uint32_t *)st;
            uint32_t *dp = (uint32_t *)(st + lin);
            uint8_t *sp = st + lin * 2;
            VkBufferImageCopy rg[2] = {
                { .bufferOffset = soff + lin, .bufferRowLength = k->pitch_px,
                  .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                  .imageExtent = { k->w ? k->w : k->pitch_px, k->h, 1 } },
                { .bufferOffset = soff + lin * 2, .bufferRowLength = k->pitch_px,
                  .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 },
                  .imageExtent = { k->w ? k->w : k->pitch_px, k->h, 1 } },
            };

            r600_surface_untile(&rv->cfg, &d, src, st, k->pitch_px * k->bpp);
            for (uint64_t i = 0; i < npx; i++) {
                dp[i] = w[i] & 0xffffffu;
                sp[i] = w[i] >> 24;
            }
            vkCmdCopyBufferToImage(rv->cb, rv->st_buf, s->image, VK_IMAGE_LAYOUT_GENERAL, 2, rg);
        } else {
            bool is3d = k->vtype == 3;
            VkBufferImageCopy rg = {
                .bufferOffset = soff, .bufferRowLength = k->pitch_px,
                .imageSubresource = { s->aspect, 0, 0, is3d ? 1 : nl },
                .imageExtent = { k->w ? k->w : k->pitch_px, k->vtype == 1 || k->vtype == 5 ? 1 : k->h,
                                 is3d ? nl : 1 },
            };

            if (k->pack == RV_PACK_Z24S8_TEX) {
                const uint32_t *w = (const uint32_t *)st;
                float *o = (float *)(st + lin);

                rg.bufferOffset = soff + lin;
                r600_surface_untile(&rv->cfg, &d, src, st, k->pitch_px * k->bpp);
                for (uint64_t i = 0; i < npx; i++) {
                    o[2 * i] = (w[i] & 0xffffffu) / 16777215.0f;
                    o[2 * i + 1] = (w[i] >> 24) / 255.0f;
                }
            } else if (nl > 1) {
                for (uint32_t sl = 0; sl < nl; sl++) {
                    r600_surface_untile_slice(&rv->cfg, &d, src, st + lin * sl, k->pitch_px * k->bpp, sl);
                }
            } else {
                r600_surface_untile_slice(&rv->cfg, &d, src, st, k->pitch_px * k->bpp, k->slice);
                apply_perm(st, npx, k->perm, true);
            }
            vkCmdCopyBufferToImage(rv->cb, rv->st_buf, s->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        }
        rv->n_uploads++;
    }
    free(gbuf);
    rv_barrier_all(rv);
    s->valid = true;
    rv_surf_set_dirty(rv, s, false);
    s->dy0 = s->dy1 = 0;
    s->src_hash = 0;
    s->hashed = false;
    if (!rv->nohash && !no_upload && !src_override && !s->gart_addr && s->size <= (64u << 20)) {
        s->src_hash = hash_bytes((const uint8_t *)rv->host.vram + k->off, s->size);
        s->hashed = true;
    }
    return 0;
}

static int wb_one_impl(r600vk *rv, rv_surf *s, bool force);

static int wb_one(r600vk *rv, rv_surf *s, bool force)
{
    struct timespec ta, tb;
    uint64_t before = rv->n_writebacks_gpu;
    int rc;

    if (!rv->stats) {
        return wb_one_impl(rv, s, force);
    }
    clock_gettime(CLOCK_MONOTONIC, &ta);
    rc = wb_one_impl(rv, s, force);
    clock_gettime(CLOCK_MONOTONIC, &tb);
    {
        uint64_t ns = (tb.tv_sec - ta.tv_sec) * 1000000000ull + (tb.tv_nsec - ta.tv_nsec);

        if (ns > 2000000ull) {
            rv_log(rv, 0, "STATS slow writeback %.1f ms: %s surf %#" PRIx64 " %ux%u pitch %u bpp %u mode %u vkfmt %u pack %d rows %u..%u snap %d snapbuf %d gart %d",
                   ns / 1e6, rv->n_writebacks_gpu != before ? "gpu-path" : "cpu-path", s->key.off, s->key.w, s->key.h, s->key.pitch_px, s->key.bpp, s->key.array_mode,
                   (unsigned)s->key.vkfmt, (int)s->key.pack, s->dy0, s->dy1, s->snap != NULL, s->snap_buf != NULL, s->gart_addr != 0);
        }
        if (rv->n_writebacks_gpu != before) {
            rv->st_wbg_n++; rv->st_wbg_ns += ns;
        } else {
            rv->st_wbc_n++; rv->st_wbc_ns += ns;
            if (s->gart_addr) rv->st_wbgart_n++;
            if (rv->st_wbc_n % 500 == 1) {
                rv_log(rv, 0, "STATS cpu-path writeback: vram %#" PRIx64 " %ux%u mode %u bpp %u pack %d snap %d snapbuf %d gart %d %.1f ms", s->key.off, s->key.pitch_px, s->key.h, s->key.array_mode, s->key.bpp, (int)s->key.pack, s->snap != NULL, s->snap_buf != NULL, s->gart_addr != 0, ns / 1e6);
            }
        }
    }
    return rc;
}

static int wb_one_impl(r600vk *rv, rv_surf *s, bool force)
{
    const rv_surf_key *k = &s->key;
    uint64_t npx = (uint64_t)k->pitch_px * k->h;
    uint64_t lin = npx * k->bpp;
    r600vk_surface d = key_desc(k);

    uint32_t ya = 0, yb = k->h, np_, nb_, gs_;
    uint64_t span0 = 0, span1 = s->size;
    bool partial = false;

    if (!s->gpu_dirty) {
        return 0;
    }
    if (getenv("R600VK_WBLOG")) {
        rv_log(rv, 0, "WBLOG surf vram %#" PRIx64 " %ux%u pitch %u bpp %u mode %u fmt %u flags %#x size %#" PRIx64 " draw %" PRIu64 " dy %u..%u gart=%d snap=%d",
               k->off, k->w, k->h, k->pitch_px, k->bpp, k->array_mode, k->vkfmt, k->flags, s->size, rv->draw_seq, s->dy0, s->dy1,
               s->gart_addr != 0, s->snap != NULL || s->snap_buf != NULL);
    }
    d.width = k->pitch_px;
    r600_cfg_geometry(&rv->cfg, &np_, &nb_, &gs_);
    if (!s->gart_addr && k->pack == RV_PACK_RAW && !(k->flags & R600VK_SURF_DEPTH) && k->layers <= 1 &&
        k->levels <= 1 && s->dy1 > s->dy0 && s->dy0 < k->h) {
        /* only the pixel rows the GPU drew into (whole macro-tile rows) need to travel */
        uint32_t mth = 1;
        uint64_t rowbytes = (uint64_t)k->pitch_px * k->bpp;
        bool ok = true;

        if (k->array_mode == R600_ARRAY_2D_TILED_THIN1) {
            mth = 8 * np_;
            ok = k->pitch_px % (8 * nb_) == 0 && k->slice == 0;
            rowbytes = (uint64_t)k->pitch_px * mth * k->bpp;
        } else if (k->array_mode == R600_ARRAY_1D_TILED_THIN1) {
            mth = 8;
            rowbytes = (uint64_t)k->pitch_px * 8 * k->bpp;
        }
        if (ok) {
            uint32_t y1 = s->dy1 < k->h ? s->dy1 : k->h;

            ya = s->dy0 / mth * mth;
            yb = (y1 + mth - 1) / mth * mth;
            if (yb > k->h) {
                yb = k->h;
            }
            span0 = (uint64_t)(ya / mth) * rowbytes;
            span1 = (uint64_t)((yb + mth - 1) / mth) * rowbytes;
            if (span1 > s->size) {
                span1 = s->size;
            }
            partial = ya > 0 || yb < k->h;
            if (!partial) {
                span0 = 0;
                span1 = s->size;
            }
        }
    }
    if (!rv->nomerge && s->snap_buf && gpu_tile_ok(rv, k, s->gart_addr != 0) && !gscratch_reserve(rv, lin) &&
        !rv_cmd_begin(rv)) {
        VkBufferImageCopy grg = {
            .bufferOffset = (uint64_t)ya * k->pitch_px * k->bpp, .bufferRowLength = k->pitch_px,
            .imageSubresource = { s->aspect, 0, 0, 1 }, .imageOffset = { 0, (int32_t)ya, 0 },
            .imageExtent = { k->w ? k->w : k->pitch_px, yb - ya, 1 },
        };

        bool wbprof = getenv("R600VK_WBPROF") != NULL;
        uint64_t tp0 = wbprof ? rv_now_ns() : 0, tp1 = 0, tp2 = 0, tp3 = 0;

        rv_barrier_all(rv);
        vkCmdCopyImageToBuffer(rv->cb, s->image, VK_IMAGE_LAYOUT_GENERAL, rv->gscr_buf, 1, &grg);
        rv_barrier_all(rv);
        if (wbprof) {
            rv_cmd_submit_keep(rv);
            tp1 = rv_now_ns();
            rv_cmd_begin(rv);
        }
        if (!getenv("R600VK_NO_WBSCRATCH") && !gtile_reserve(rv, s->size) && !rv_cmd_begin(rv)) {
            /* The tile shader stores scattered 4..16-byte pieces; into host-imported VRAM that is PCIe-write bound
             * (~100 MB/s: 90 ms for a 10 MB 16F target).  Work on a device-local copy and move it with two linear copies. */
            VkBufferCopy in = { .srcOffset = k->off + span0, .dstOffset = span0, .size = span1 - span0 };
            VkBufferCopy out = { .srcOffset = span0, .dstOffset = k->off + span0, .size = span1 - span0 };

            vkCmdCopyBuffer(rv->cb, rv->vram_buf, rv->gtile_buf, 1, &in);
            rv_barrier_all(rv);
            tile_dispatch_src(rv, s, 1, ya, yb, force, k->w ? k->w : k->pitch_px, rv->gtile_addr);
            rv_barrier_all(rv);
            vkCmdCopyBuffer(rv->cb, rv->gtile_buf, rv->vram_buf, 1, &out);
        } else {
            tile_dispatch(rv, s, 1, ya, yb, force, k->w ? k->w : k->pitch_px);
        }
        rv_barrier_all(rv);
        if (wbprof) {
            rv_cmd_submit_keep(rv);
            tp2 = rv_now_ns();
            rv_cmd_begin(rv);
        }
        gsnap_refresh(rv, s, span0, span1 - span0);
        if (wbprof) {
            rv_cmd_submit_keep(rv);
            tp3 = rv_now_ns();
            rv_cmd_begin(rv);
            rv_log(rv, 0, "WBPROF %ux%u bpp %u vkfmt %u: copy %.1f ms, tile %.1f ms, snap-refresh %.1f ms, bytes %" PRIu64 " KiB", k->pitch_px, k->h, k->bpp, (unsigned)k->vkfmt,
                   (tp1 - tp0) / 1e6, (tp2 - tp1) / 1e6, (tp3 - tp2) / 1e6, (span1 - span0) >> 10);
        }
        for (int i = 0; i < RV_MAX_SURFS; i++) {
            rv_surf *o = &rv->surfs[i];

            if (o != s && o->used && !o->gpu_dirty && overlaps(o, s->key.off + span0, span1 - span0)) {
                o->valid = false;
            }
        }
        rv_surf_set_dirty(rv, s, false);
        s->dy0 = s->dy1 = 0;
        gwb_note(rv, k->off + span0, span1 - span0);
        if (rv->trace) {
            rv_log(rv, 2, "writeback(gpu) vram %#" PRIx64 " %ux%u mode %u rows %u..%u of %u span %#" PRIx64 "+%#" PRIx64,
                   k->off, k->pitch_px, k->h, k->array_mode, ya, yb, k->h, span0, span1 - span0);
        }
        rv->n_writebacks++;
        rv->n_writebacks_gpu++;
        return 0;
    }
    if (rv_rb_reserve(rv, lin * 3 + 4096) || rv_cmd_begin(rv)) {
        return -1;
    }
    rv_barrier_all(rv);
    if (k->pack == RV_PACK_D24S8) {
        VkBufferImageCopy rg[2] = {
            { .bufferOffset = lin, .bufferRowLength = k->pitch_px,
              .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
              .imageExtent = { k->w ? k->w : k->pitch_px, k->h, 1 } },
            { .bufferOffset = lin * 2, .bufferRowLength = k->pitch_px,
              .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 },
              .imageExtent = { k->w ? k->w : k->pitch_px, k->h, 1 } },
        };

        vkCmdCopyImageToBuffer(rv->cb, s->image, VK_IMAGE_LAYOUT_GENERAL, rv->rb_buf, 2, rg);
    } else {
        VkBufferImageCopy rg = { .bufferRowLength = k->pitch_px, .imageSubresource = { s->aspect, 0, 0, 1 },
                                 .imageExtent = { k->w ? k->w : k->pitch_px, k->h, 1 } };

        if (partial) {
            rg.bufferOffset = (uint64_t)ya * k->pitch_px * k->bpp;
            rg.imageOffset.y = ya;
            rg.imageExtent.height = yb - ya;
        }
        vkCmdCopyImageToBuffer(rv->cb, s->image, VK_IMAGE_LAYOUT_GENERAL, rv->rb_buf, 1, &rg);
    }
    {
        VkMemoryBarrier2 mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
        };
        VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                .pMemoryBarriers = &mb };
        vkCmdPipelineBarrier2(rv->cb, &di);
    }
    if (rv_cmd_submit(rv)) {      /* executes any batched draws too */
        return -1;
    }
    rv_rb_invalidate(rv);
    {
        uint8_t *rb = rv->rb_ptr;

        if (k->pack == RV_PACK_D24S8) {
            uint32_t *w = (uint32_t *)rb;
            const uint32_t *dp = (const uint32_t *)(rb + lin);
            const uint8_t *sp = rb + lin * 2;

            for (uint64_t i = 0; i < npx; i++) {
                w[i] = (dp[i] & 0xffffffu) | ((uint32_t)sp[i] << 24);
            }
        }
        if (partial) {
            apply_perm(rb + (uint64_t)ya * k->pitch_px * k->bpp, (uint64_t)(yb - ya) * k->pitch_px, k->perm, false);
        } else {
            apply_perm(rb, npx, k->perm, false);
        }
        if (s->gart_addr) {
            if (rv->trace) {
                rv_log(rv, 2, "writeback GART surf %#" PRIx64 " %ux%u mode %u (%" PRIu64 " bytes)", s->gart_addr,
                       k->pitch_px, k->h, k->array_mode, s->size);
            }
            if (s->snap) {
                /* Merge, one 4 KiB block at a time: only blocks the GPU changed since the baseline are read, patched
                 * (only the bytes it changed: the CPU may have rewritten the rest, e.g. text drawn into the same bitmap)
                 * and written; blocks whose pages the guest has unmapped meanwhile are skipped instead of failing the
                 * whole surface. */
                uint8_t *tmp = malloc(s->size);
                uint8_t blkbuf[4096];

                if (!tmp) {
                    return -1;
                }
                memcpy(tmp, s->snap, s->size);
                r600_surface_tile_slice(&rv->cfg, &d, tmp, rb, k->pitch_px * k->bpp, k->slice);
                for (uint64_t blk = 0; blk < s->size; blk += 4096) {
                    uint64_t n = s->size - blk < 4096 ? s->size - blk : 4096;

                    if (!memcmp(tmp + blk, s->snap + blk, n)) {
                        continue;
                    }
                    if ((k->flags & RV_SURF_UNBOUNDED) && !gart_range_mapped(rv, s->gart_addr + blk, n)) {
                        continue;           /* guessed extent reaches unmapped memory: never write back there */
                    }
                    memcpy(blkbuf, s->snap + blk, n);       /* if the read fails the baseline stands in for it */
                    if (rv->host.read_gpu_mem) {
                        rv->host.read_gpu_mem(rv->host.opaque, s->gart_addr + blk, blkbuf, n);
                    }
                    for (uint64_t bb = 0; bb < n; bb++) {
                        if (tmp[blk + bb] != s->snap[blk + bb]) {
                            blkbuf[bb] = tmp[blk + bb];
                        }
                    }
                    if (rv->host.write_gpu_mem) {
                        rv->host.write_gpu_mem(rv->host.opaque, s->gart_addr + blk, blkbuf, n);
                    }
                    memcpy(s->snap + blk, blkbuf, n);
                }
                free(tmp);
            } else {
                uint8_t *gbuf = calloc(1, s->size);

                if (!gbuf) {
                    return -1;
                }
                if (rv->host.read_gpu_mem) {
                    rv->host.read_gpu_mem(rv->host.opaque, s->gart_addr, gbuf, s->size);    /* keep padding bytes */
                }
                r600_surface_tile_slice(&rv->cfg, &d, gbuf, rb, k->pitch_px * k->bpp, k->slice);
                if (rv->host.write_gpu_mem) {
                    rv->host.write_gpu_mem(rv->host.opaque, s->gart_addr, gbuf, s->size);
                }
                free(gbuf);
            }
            s->valid = false;           /* guest memory may be modified behind our back: re-read next use */
        } else if (s->snap) {
            /* Three-way merge: bytes the GPU changed (image != snapshot taken at upload) go to VRAM, bytes it did not
             * touch keep whatever VRAM holds now (CPU stores / other surfaces written since the upload). Only the byte
             * span of the rows the GPU drew into is processed. */
            uint64_t sl = span1 - span0;
            uint8_t *tmp = malloc(sl);
            uint8_t *vr = (uint8_t *)rv->host.vram + k->off + span0;
            uint8_t *sn = s->snap + span0;
            bool vram_moved = false;

            if (!tmp) {
                return -1;
            }
            memcpy(tmp, sn, sl);
            r600_surface_tile_rows(&rv->cfg, &d, tmp - span0, rb, k->pitch_px * k->bpp, k->slice, ya, yb);
            for (uint64_t blk = 0; blk < sl; blk += 4096) {
                uint64_t n = sl - blk < 4096 ? sl - blk : 4096;

                if (!memcmp(tmp + blk, sn + blk, n)) {
                    if (memcmp(vr + blk, tmp + blk, n)) {
                        vram_moved = true;      /* VRAM changed under a block the GPU left alone */
                    }
                    continue;
                }
                for (uint64_t bb = blk; bb < blk + n; bb++) {
                    if (tmp[bb] != sn[bb]) {
                        if (force || vr[bb] == sn[bb]) {
                            vr[bb] = tmp[bb];   /* GPU-written byte (a conflicting CPU store, if any, is newer) */
                        }
                    } else if (vr[bb] != tmp[bb]) {
                        vram_moved = true;
                    }
                }
            }
            memcpy(sn, vr, sl);
            free(tmp);
            if (vram_moved) {
                s->valid = false;               /* image is stale there: re-upload at next use */
            }
        } else {
            r600_surface_tile_slice(&rv->cfg, &d, (uint8_t *)rv->host.vram + k->off, rb, k->pitch_px * k->bpp, k->slice);
        }
    }
    /* Other cached images over the same bytes now hold stale data (e.g. a texture view of a render target that was
     * written back by a flush rather than by an acquire): force a re-upload on their next use. */
    for (int i = 0; i < RV_MAX_SURFS; i++) {
        rv_surf *o = &rv->surfs[i];

        if (o != s && o->used && !o->gpu_dirty && overlaps(o, s->key.off + span0, span1 - span0)) {
            o->valid = false;
        }
    }
    rv_surf_set_dirty(rv, s, false);
    s->dy0 = s->dy1 = 0;
    if (!s->gart_addr && s->hashed) {
        s->src_hash = hash_bytes((const uint8_t *)rv->host.vram + k->off, s->size);   /* our own writeback is not 'stale' */
    }
    if (!s->gart_addr && rv->host.vram_written) {
        {
            uint64_t full = r600_surface_size(&rv->cfg, &d) * (k->layers ? k->layers : (uint64_t)k->slice + 1);

            if (partial) {
                rv->host.vram_written(rv->host.opaque, k->off + span0, span1 - span0);
            } else {
                rv->host.vram_written(rv->host.opaque, k->off, full);
            }
        }
    }
    if (rv->trace) {
        rv_log(rv, 2, "writeback %s%#" PRIx64 " %ux%u mode %u rows %u..%u of %u (%s) span %#" PRIx64 "+%#" PRIx64,
               s->gart_addr ? "gart " : "vram ", s->gart_addr ? s->gart_addr : k->off, k->pitch_px, k->h, k->array_mode,
               ya, yb, k->h, partial ? "partial" : "full", span0, span1 - span0);
    }
    rv->n_writebacks++;
    return 0;
}

/*
 * Write a render target back to VRAM.  Other cached images over the same bytes that also hold unwritten GPU data are
 * written back too, oldest GPU write first, so the most recent writer wins where surfaces alias (Apple reuses one
 * VRAM region as a 1280x800 target, small tiles and texture sources in turn).  Afterwards every overlapping image is
 * re-read from VRAM at next use.
 */
void rv_surf_set_dirty(r600vk *rv, rv_surf *s, bool dirty)
{
    if (s->gpu_dirty == dirty) {
        return;
    }
    s->gpu_dirty = dirty;
    if (rv->host.vram_pending && !s->gart_addr) {
        rv->host.vram_pending(rv->host.opaque, s->key.off, s->size, dirty);
    }
}

int rv_surf_writeback(r600vk *rv, rv_surf *s)
{
    struct timespec ta, tb;
    rv_surf *grp[RV_MAX_SURFS];
    int n = 0, rc = 0;

    if (!s->gpu_dirty) {
        return 0;
    }
    if (rv->stats) {
        clock_gettime(CLOCK_MONOTONIC, &ta);
    }
    grp[n++] = s;
    if (!s->gart_addr) {
        for (int i = 0; i < RV_MAX_SURFS; i++) {
            rv_surf *o = &rv->surfs[i];

            if (o != s && o->used && o->gpu_dirty && !o->gart_addr && overlaps(o, s->key.off, s->size)) {
                grp[n++] = o;
            }
        }
    }
    for (int a = 1; a < n; a++) {           /* insertion sort by last GPU write */
        rv_surf *t = grp[a];
        int b = a - 1;

        while (b >= 0 && grp[b]->wstamp > t->wstamp) {
            grp[b + 1] = grp[b];
            b--;
        }
        grp[b + 1] = t;
    }
    for (int a = 0; a < n; a++) {
        rc |= wb_one(rv, grp[a], true);     /* later GPU writers win over earlier ones */
    }
    if (n > 1) {
        for (int a = 0; a < n; a++) {
            grp[a]->valid = false;          /* images hold stale parts of each other's bytes */
        }
    }
    if (rv->stats) {
        clock_gettime(CLOCK_MONOTONIC, &tb);
        rv->st_wb_ns += (tb.tv_sec - ta.tv_sec) * 1000000000ull + (tb.tv_nsec - ta.tv_nsec);
        rv->st_wb_n++;
    }
    return rc;
}

void rv_cpu_sync(r600vk *rv, uint64_t off, uint64_t len)
{
    if (rv->host.cpu_sync && len) {
        struct timespec a, b;

        /* once per draw is enough for any byte range: remember what this draw already synced */
        if (rv->sync_seq != rv->draw_seq) {
            rv->sync_seq = rv->draw_seq;
            rv->nsynced = 0;
        }
        for (uint32_t i = 0; i < rv->nsynced; i++) {
            if (off >= rv->synced[i][0] && off + len <= rv->synced[i][1]) {
                return;
            }
        }
        if (rv->nsynced < 16) {
            rv->synced[rv->nsynced][0] = off & ~0xfffull;
            rv->synced[rv->nsynced][1] = (off + len + 0xfff) & ~0xfffull;
            rv->nsynced++;
        }

        if (rv->stats) {
            clock_gettime(CLOCK_MONOTONIC, &a);
        }
        rv->host.cpu_sync(rv->host.opaque, off, len);
        if (rv->stats) {
            clock_gettime(CLOCK_MONOTONIC, &b);
            rv->st_sync_ns += (b.tv_sec - a.tv_sec) * 1000000000ull + (b.tv_nsec - a.tv_nsec);
            rv->st_sync_n++;
        }
    }
}

void rv_flush_range(r600vk *rv, uint64_t off, uint64_t len)
{
    /* A whole-VRAM sweep (fence write-back, wait_idle) leaves depth/stencil buffers alone: the CPU practically never reads
     * them, and writing one back goes through the slow CPU path (~18 ms for 1024x768).  A narrower range that overlaps a
     * depth buffer (CPU access, aliasing surface) still writes it back. */
    bool sweep = len >= rv->host.vram_size / 2;

    for (int i = 0; i < RV_MAX_SURFS; i++) {
        rv_surf *s = &rv->surfs[i];

        if (sweep && (s->key.flags & R600VK_SURF_DEPTH) && !s->gart_addr) {
            continue;
        }
        if (s->used && s->gpu_dirty && overlaps(s, off, len)) {
            rv_surf_writeback(rv, s);
        }
    }
    if (rv->gwb_n && gwb_pending_overlaps(rv, off, len)) {
        rv_cmd_submit(rv);          /* the CPU is about to read VRAM that a recorded GPU writeback has yet to produce */
    }
}

void rv_invalidate_range(r600vk *rv, uint64_t off, uint64_t len)
{
    for (int i = 0; i < RV_MAX_SURFS; i++) {
        rv_surf *s = &rv->surfs[i];

        if (s->used && overlaps(s, off, len)) {
            if (!s->gpu_dirty && s->valid && s->snap && !s->gart_addr) {
                /* our own writeback notifying itself (or a rewrite with identical bytes): nothing changed */
                uint64_t lo = off > s->key.off ? off : s->key.off;
                uint64_t hi = off + len < s->key.off + s->size ? off + len : s->key.off + s->size;

                if (hi > lo && !memcmp((const uint8_t *)rv->host.vram + lo, s->snap + (lo - s->key.off), hi - lo)) {
                    continue;
                }
            }
            if (s->gpu_dirty && (s->snap || s->snap_buf) && !s->gart_addr) {
                /* CPU wrote VRAM under a surface holding unwritten GPU data.  The GPU data is older than the CPU
                 * write (the guest only reuses the memory after it is done with the render target), so write the
                 * surface back but keep the CPU's bytes in the written range: a stale render target must not
                 * clobber e.g. a vertex buffer that the guest has since uploaded over it. */
                uint64_t lo = off > s->key.off ? off : s->key.off;
                uint64_t hi = off + len < s->key.off + s->size ? off + len : s->key.off + s->size;
                uint8_t *keep = NULL;

                if (hi > lo && !getenv("R600VK_WB_CLOBBER")) {
                    keep = malloc(hi - lo);
                    if (keep) {
                        memcpy(keep, (const uint8_t *)rv->host.vram + lo, hi - lo);
                    }
                }
                rv_surf_writeback(rv, s);
                if (keep) {
                    rv_cmd_submit_keep(rv);         /* GPU writebacks execute at submit: restore afterwards */
                    memcpy((uint8_t *)rv->host.vram + lo, keep, hi - lo);
                    free(keep);
                }
                s->valid = false;
                continue;
            }
            if (rv->trace && (s->gpu_dirty || s->valid)) {
                rv_log(rv, 2, "dirty [%#" PRIx64 "+%#" PRIx64 "] invalidates surf %#" PRIx64 " %ux%u mode %u%s",
                       off, len, s->key.off, s->key.pitch_px, s->key.h, s->key.array_mode,
                       s->gpu_dirty ? " (DROPS unwritten GPU data)" : "");
            }
            s->valid = false;
            rv_surf_set_dirty(rv, s, false);
            s->dy0 = s->dy1 = 0;
        }
    }
}

rv_surf *rv_surf_acquire(r600vk *rv, const rv_surf_req *req)
{
    rv_surf *s = NULL, *lru = NULL;
    uint64_t bytes = rv_surf_bytes(rv, &req->key);

    /* guest-controlled sizes: refuse absurd surfaces instead of allocating gigabytes of host memory */
    if (!bytes || bytes > RV_MAX_SURF_BYTES || req->key.pitch_px > 16384 || req->key.h > 16384 ||
        req->key.w > 16384 || req->key.layers > 2048 || req->key.levels > RV_MAX_LEVELS) {
        rv_log(rv, 1, "surface rejected: %ux%u pitch %u layers %u levels %u (%" PRIu64 " bytes)", req->key.w,
               req->key.h, req->key.pitch_px, req->key.layers, req->key.levels, bytes);
        return NULL;
    }

    if (!req->src_override && !req->gart_addr && req->key.off + bytes > rv->host.vram_size) {
        rv_log(rv, 0, "surface %#" PRIx64 "+%#" PRIx64 " exceeds VRAM", req->key.off, bytes);
        return NULL;
    }
    if (!req->src_override && !req->gart_addr) {
        rv_cpu_sync(rv, req->key.off, bytes);      /* make CPU writes to the source bytes visible first */
    }
    unsigned hslot = (unsigned)(hash_bytes((const uint8_t *)&req->key, sizeof(req->key)) >> 20) & 4095;
    int hint = rv->surf_hash[hslot];

    if (hint > 0 && hint <= RV_MAX_SURFS && rv->surfs[hint - 1].used && key_equal(&rv->surfs[hint - 1].key, &req->key)) {
        s = &rv->surfs[hint - 1];
    }
    for (int i = 0; !s && i < RV_MAX_SURFS; i++) {
        rv_surf *c = &rv->surfs[i];

        if (c->used && key_equal(&c->key, &req->key)) {
            s = c;
            break;
        }
    }
    if (!s) {
        for (int i = 0; i < RV_MAX_SURFS; i++) {
            rv_surf *c = &rv->surfs[i];

            if (!c->used) {
                s = c;
                break;
            }
            if (!lru || c->stamp < lru->stamp) {
                lru = c;
            }
        }
        if (!s) {
            s = lru;
            rv_surf_writeback(rv, s);
            rv->img_bytes -= s->size;
            rv_surf_free(rv, s);
        }
        /* keep the total of cached image bytes bounded (LRU eviction) */
        while (rv->img_bytes + bytes > RV_MAX_IMG_BYTES) {
            rv_surf *ev = NULL;

            for (int i = 0; i < RV_MAX_SURFS; i++) {
                rv_surf *c = &rv->surfs[i];

                if (c->used && (!ev || c->stamp < ev->stamp)) {
                    ev = c;
                }
            }
            if (!ev) {
                break;
            }
            rv_surf_writeback(rv, ev);
            rv->img_bytes -= ev->size;
            rv_surf_free(rv, ev);
        }
        s->used = true;
        rv->img_bytes += bytes;
        s->key = req->key;
        s->size = bytes;
        s->gart_addr = req->gart_addr;
        if (create_image(rv, s)) {
            rv->img_bytes -= bytes;
            rv_surf_free(rv, s);
            return NULL;
        }
    }
    s->stamp = ++rv->stamp;
    rv->surf_hash[hslot] = (int16_t)(s - rv->surfs + 1);
    if (s->valid && s->hashed && !req->for_write && !s->gpu_dirty && !req->src_override && !rv->nohash &&
        hash_bytes((const uint8_t *)rv->host.vram + s->key.off, s->size) != s->src_hash) {
        /* the bytes changed behind the cache without a dirty notification (unseen writer): re-upload */
        rv->stale_hits++;
        if (rv->trace) {
            rv_log(rv, 2, "stale texture detected: vram %#" PRIx64 " %ux%u pitch %u mode %u (re-uploading)", s->key.off,
                   s->key.w, s->key.h, s->key.pitch_px, s->key.array_mode);
        }
        s->valid = false;
    }
    if (rv->nocache && !req->for_write && !s->gpu_dirty && !req->src_override) {
        s->valid = false;           /* debug: R600VK_NOCACHE=1 re-reads every texture from VRAM for each draw */
    }
    if (rv->alias_reload && s->valid && !req->for_write && !s->gpu_dirty && !req->src_override) {
        for (int i = 0; i < RV_MAX_SURFS; i++) {
            rv_surf *o = &rv->surfs[i];

            if (o != s && o->used && overlaps(o, s->key.off, s->size)) {
                if (rv->trace) {
                    rv_log(rv, 2, "alias reload: tex %#" PRIx64 " %ux%u p%u m%u vs surf %#" PRIx64 " %ux%u p%u m%u dirty=%d",
                           s->key.off, s->key.w, s->key.h, s->key.pitch_px, s->key.array_mode, o->key.off, o->key.w,
                           o->key.h, o->key.pitch_px, o->key.array_mode, o->gpu_dirty);
                }
                s->valid = false;
                break;
            }
        }
    }
    /* Coherency with other cache entries over the same bytes. */
    if (!req->src_override) {
        for (int i = 0; i < RV_MAX_SURFS; i++) {
            rv_surf *o = &rv->surfs[i];

            if (o == s || !o->used || !overlaps(o, s->key.off, s->size)) {
                continue;
            }
            if (getenv("R600VK_ALIASLOG") && req->for_write) {
                rv_log(rv, 0, "ALIAS draw %" PRIu64 ": RT %#" PRIx64 " %ux%u p%u bpp%u m%u fmt%u valid=%d | overlaps %#" PRIx64 " %ux%u p%u bpp%u m%u fmt%u dirty=%d valid=%d%s",
                       rv->draw_seq, s->key.off, s->key.w, s->key.h, s->key.pitch_px, s->key.bpp, s->key.array_mode, (unsigned)s->key.vkfmt, s->valid,
                       o->key.off, o->key.w, o->key.h, o->key.pitch_px, o->key.bpp, o->key.array_mode, (unsigned)o->key.vkfmt, o->gpu_dirty, o->valid, o->gart_addr ? " gart" : "");
            }
            if (o->gpu_dirty) {
                rv_surf_writeback(rv, o);
                s->valid = false;       /* VRAM changed under us */
            }
            if (req->for_write) {
                o->valid = false;
            }
        }
        /* A previously dirty VRAM range may have been rewritten by a writeback of a smaller surface. */
    }
    if (!s->valid) {
        struct timespec ua, ub;

        clock_gettime(CLOCK_MONOTONIC, &ua);
        if (surf_upload(rv, s, req->src_override, req->no_upload)) {
            return NULL;
        }
        clock_gettime(CLOCK_MONOTONIC, &ub);
        rv->st_up_ns += (ub.tv_sec - ua.tv_sec) * 1000000000ull + (ub.tv_nsec - ua.tv_nsec);
        rv->st_up_n++;
        if (s->snap_buf) {
            gsnap_refresh(rv, s, 0, s->size);
        } else if (s->snap && !s->gart_addr) {
            memcpy(s->snap, (const uint8_t *)rv->host.vram + s->key.off, s->size);   /* refresh the baseline */
        } else if (s->snap && s->gart_addr && rv->host.read_gpu_mem) {
            if (s->key.flags & RV_SURF_UNBOUNDED) {
                gart_read_quiet(rv, s->gart_addr, s->snap, s->size);
            } else {
                rv->host.read_gpu_mem(rv->host.opaque, s->gart_addr, s->snap, s->size);
            }
        }
    }
    if (!rv->nomerge && req->for_write && !s->snap_buf && !s->snap && !req->src_override &&
        gpu_tile_ok(rv, &s->key, s->gart_addr != 0)) {
        if (!gbuf_make(rv, s->size, &s->snap_buf, &s->snap_mem, &s->snap_addr)) {
            gsnap_refresh(rv, s, 0, s->size);
        }
    }
    if (rv->nomerge || s->snap_buf) {
        /* debug: no baseline snapshots (or the GPU baseline is in use) */
    } else if (0) {
        /* debug: no baseline snapshots -> writeback overwrites the whole surface */
    } else if (req->for_write && !s->snap && s->gart_addr && !req->src_override && s->size <= (128u << 20) &&
        rv->host.read_gpu_mem) {
        s->snap = calloc(1, s->size);   /* baseline of the guest bytes the image was loaded from (GART writeback merge) */
        if (s->snap) {
            if (s->key.flags & RV_SURF_UNBOUNDED) {
                gart_read_quiet(rv, s->gart_addr, s->snap, s->size);
            } else {
                rv->host.read_gpu_mem(rv->host.opaque, s->gart_addr, s->snap, s->size);
            }
        }
    }
    if (!rv->nomerge && req->for_write && !s->snap && !s->snap_buf && !s->gart_addr && !req->src_override &&
        s->size <= (128u << 20)) {
        s->snap = malloc(s->size);      /* baseline for the three-way writeback merge (image == VRAM right now) */
        if (s->snap) {
            memcpy(s->snap, (const uint8_t *)rv->host.vram + s->key.off, s->size);
        }
    }
    return s;
}


/* True if a surface with exactly this key is cached and still reflects its source (no upload needed). */
bool rv_surf_cached_valid(r600vk *rv, const rv_surf_key *k)
{
    for (int i = 0; i < RV_MAX_SURFS; i++) {
        const rv_surf *c = &rv->surfs[i];

        if (c->used && c->valid && !c->gpu_dirty && key_equal(&c->key, k)) {
            return true;
        }
    }
    return false;
}
