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
static int surf_upload(r600vk *rv, rv_surf *s, const uint8_t *src_override, bool no_upload)
{
    const rv_surf_key *k = &s->key;
    uint64_t npx = (uint64_t)k->pitch_px * k->h;
    uint64_t lin = npx * k->bpp;
    r600vk_surface d = key_desc(k);
    VkImageLayout from = s->valid ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t nl = k->layers ? k->layers : 1;
    uint8_t *gbuf = NULL;
    const uint8_t *src = NULL;

    d.width = k->pitch_px;
    if (!no_upload) {
        src = src_override ? src_override : (const uint8_t *)rv->host.vram + k->off;
        if (s->gart_addr) {
            gbuf = calloc(1, s->size);
            if (!gbuf) {
                return -1;
            }
            if (!rv->host.read_gpu_mem || !rv_read_gpu_partial(rv, s->gart_addr, gbuf, s->size)) {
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
    s->gpu_dirty = false;
    s->src_hash = 0;
    s->hashed = false;
    if (!no_upload && !src_override && !s->gart_addr && s->size <= (64u << 20)) {
        s->src_hash = hash_bytes((const uint8_t *)rv->host.vram + k->off, s->size);
        s->hashed = true;
    }
    return 0;
}

static int wb_one(r600vk *rv, rv_surf *s, bool force)
{
    const rv_surf_key *k = &s->key;
    uint64_t npx = (uint64_t)k->pitch_px * k->h;
    uint64_t lin = npx * k->bpp;
    r600vk_surface d = key_desc(k);

    if (!s->gpu_dirty) {
        return 0;
    }
    d.width = k->pitch_px;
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
        apply_perm(rb, npx, k->perm, false);
        if (s->gart_addr) {
            uint8_t *gbuf = calloc(1, s->size);

            if (!gbuf) {
                return -1;
            }
            if (rv->trace) {
                rv_log(rv, 2, "writeback GART surf %#" PRIx64 " %ux%u mode %u (%" PRIu64 " bytes)", s->gart_addr,
                       k->pitch_px, k->h, k->array_mode, s->size);
            }
            if (rv->host.read_gpu_mem) {
                rv->host.read_gpu_mem(rv->host.opaque, s->gart_addr, gbuf, s->size);    /* keep padding bytes */
            }
            if (s->snap) {
                /* Merge: only bytes the GPU actually changed since the baseline go to guest memory; the CPU may have
                 * rewritten the rest (it draws text/buttons into the same bitmap) and must not be overwritten with
                 * stale image content. */
                uint8_t *tmp = malloc(s->size);

                if (!tmp) {
                    free(gbuf);
                    return -1;
                }
                memcpy(tmp, s->snap, s->size);
                r600_surface_tile_slice(&rv->cfg, &d, tmp, rb, k->pitch_px * k->bpp, k->slice);
                for (uint64_t blk = 0; blk < s->size; blk += 4096) {
                    uint64_t n = s->size - blk < 4096 ? s->size - blk : 4096;

                    if (!memcmp(tmp + blk, s->snap + blk, n)) {
                        continue;
                    }
                    for (uint64_t b = blk; b < blk + n; b++) {
                        if (tmp[b] != s->snap[b]) {
                            gbuf[b] = tmp[b];
                        }
                    }
                }
                free(tmp);
            } else {
                r600_surface_tile_slice(&rv->cfg, &d, gbuf, rb, k->pitch_px * k->bpp, k->slice);
            }
            if (rv->host.write_gpu_mem) {
                rv->host.write_gpu_mem(rv->host.opaque, s->gart_addr, gbuf, s->size);
            }
            if (s->snap) {
                memcpy(s->snap, gbuf, s->size);
            }
            free(gbuf);
            s->valid = false;           /* guest memory may be modified behind our back: re-read next use */
        } else if (s->snap) {
            /* Three-way merge: bytes the GPU changed (image != snapshot taken at upload) go to VRAM, bytes it did not
             * touch keep whatever VRAM holds now (CPU stores / other surfaces written since the upload). */
            uint8_t *tmp = malloc(s->size);
            uint8_t *vr = (uint8_t *)rv->host.vram + k->off;
            bool vram_moved = false;

            if (!tmp) {
                return -1;
            }
            memcpy(tmp, s->snap, s->size);
            r600_surface_tile_slice(&rv->cfg, &d, tmp, rb, k->pitch_px * k->bpp, k->slice);
            for (uint64_t blk = 0; blk < s->size; blk += 4096) {
                uint64_t n = s->size - blk < 4096 ? s->size - blk : 4096;

                if (!memcmp(tmp + blk, s->snap + blk, n)) {
                    if (memcmp(vr + blk, tmp + blk, n)) {
                        vram_moved = true;      /* VRAM changed under a block the GPU left alone */
                    }
                    continue;
                }
                for (uint64_t b = blk; b < blk + n; b++) {
                    if (tmp[b] != s->snap[b]) {
                        if (force || vr[b] == s->snap[b]) {
                            vr[b] = tmp[b];     /* GPU-written byte (a conflicting CPU store, if any, is newer) */
                        }
                    } else if (vr[b] != tmp[b]) {
                        vram_moved = true;
                    }
                }
            }
            memcpy(s->snap, vr, s->size);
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

        if (o != s && o->used && !o->gpu_dirty && overlaps(o, s->key.off, s->size)) {
            o->valid = false;
        }
    }
    s->gpu_dirty = false;
    if (!s->gart_addr && s->hashed) {
        s->src_hash = hash_bytes((const uint8_t *)rv->host.vram + k->off, s->size);   /* our own writeback is not 'stale' */
    }
    if (!s->gart_addr && rv->host.vram_written) {
        rv->host.vram_written(rv->host.opaque, k->off, r600_surface_size(&rv->cfg, &d) * (k->layers ? k->layers : (uint64_t)k->slice + 1));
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
    for (int i = 0; i < RV_MAX_SURFS; i++) {
        rv_surf *s = &rv->surfs[i];

        if (s->used && s->gpu_dirty && overlaps(s, off, len)) {
            rv_surf_writeback(rv, s);
        }
    }
}

void rv_invalidate_range(r600vk *rv, uint64_t off, uint64_t len)
{
    for (int i = 0; i < RV_MAX_SURFS; i++) {
        rv_surf *s = &rv->surfs[i];

        if (s->used && overlaps(s, off, len)) {
            if (s->gpu_dirty && s->snap && !s->gart_addr) {
                /* CPU wrote VRAM under a surface holding unwritten GPU data: keep both (merge, see writeback) */
                rv_surf_writeback(rv, s);
                s->valid = false;
                continue;
            }
            if (rv->trace && (s->gpu_dirty || s->valid)) {
                rv_log(rv, 2, "dirty [%#" PRIx64 "+%#" PRIx64 "] invalidates surf %#" PRIx64 " %ux%u mode %u%s",
                       off, len, s->key.off, s->key.pitch_px, s->key.h, s->key.array_mode,
                       s->gpu_dirty ? " (DROPS unwritten GPU data)" : "");
            }
            s->valid = false;
            s->gpu_dirty = false;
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
    for (int i = 0; i < RV_MAX_SURFS; i++) {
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
        if (s->snap && !s->gart_addr) {
            memcpy(s->snap, (const uint8_t *)rv->host.vram + s->key.off, s->size);   /* refresh the baseline */
        } else if (s->snap && s->gart_addr && rv->host.read_gpu_mem) {
            rv->host.read_gpu_mem(rv->host.opaque, s->gart_addr, s->snap, s->size);
        }
    }
    if (rv->nomerge) {
        /* debug: no baseline snapshots -> writeback overwrites the whole surface */
    } else if (req->for_write && !s->snap && s->gart_addr && !req->src_override && s->size <= (128u << 20) &&
        rv->host.read_gpu_mem) {
        s->snap = calloc(1, s->size);   /* baseline of the guest bytes the image was loaded from (GART writeback merge) */
        if (s->snap) {
            rv->host.read_gpu_mem(rv->host.opaque, s->gart_addr, s->snap, s->size);
        }
    }
    if (!rv->nomerge && req->for_write && !s->snap && !s->gart_addr && !req->src_override && s->size <= (128u << 20)) {
        s->snap = malloc(s->size);      /* baseline for the three-way writeback merge (image == VRAM right now) */
        if (s->snap) {
            memcpy(s->snap, (const uint8_t *)rv->host.vram + s->key.off, s->size);
        }
    }
    return s;
}
