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

uint64_t rv_surf_bytes(const r600vk *rv, const rv_surf_key *k)
{
    r600vk_surface d = key_desc(k);

    return r600_surface_size(&rv->cfg, &d);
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
    VkImageCreateInfo ii = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = k->vkfmt, .extent = { k->pitch_px, k->h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkMemoryRequirements req;
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkImageViewCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .viewType = VK_IMAGE_VIEW_TYPE_2D,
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
    vi.subresourceRange = (VkImageSubresourceRange){ s->aspect, 0, 1, 0, 1 };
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
        .image = s->image, .subresourceRange = { s->aspect, 0, 1, 0, 1 },
    };
    VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                            .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b };

    vkCmdPipelineBarrier2(rv->cb, &di);
}

/* Fill the image from VRAM (or a GART copy).  Self-contained: submits and waits. */
static int surf_upload(r600vk *rv, rv_surf *s, const uint8_t *src_override, bool no_upload)
{
    const rv_surf_key *k = &s->key;
    uint64_t npx = (uint64_t)k->pitch_px * k->h;
    uint64_t lin = npx * k->bpp;
    r600vk_surface d = key_desc(k);
    VkImageLayout from = s->valid ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;

    d.width = k->pitch_px;
    if (rv_cmd_begin(rv)) {
        return -1;
    }
    image_barrier(rv, s, from);
    if (!no_upload) {
        const uint8_t *src = src_override ? src_override : (const uint8_t *)rv->host.vram + k->off;
        uint8_t *gbuf = NULL;

        if (rv_staging_reserve(rv, lin * 3 + 4096)) {
            return -1;
        }
        if (s->gart_addr) {
            gbuf = calloc(1, s->size);
            if (!gbuf) {
                return -1;
            }
            if (!rv->host.read_gpu_mem ||
                !rv->host.read_gpu_mem(rv->host.opaque, s->gart_addr, gbuf, s->size)) {
                rv_log(rv, 1, "GART surface %#" PRIx64 " unreadable", s->gart_addr);
                memset(gbuf, 0, s->size);
            }
            src = gbuf;
        }
        r600_surface_untile(&rv->cfg, &d, src, rv->st_ptr, k->pitch_px * k->bpp);
        free(gbuf);
        if (k->pack == RV_PACK_D24S8) {
            uint32_t *w = (uint32_t *)rv->st_ptr;
            uint32_t *dp = (uint32_t *)(rv->st_ptr + lin);
            uint8_t *sp = rv->st_ptr + lin * 2;   /* stencil plane after depth plane */
            VkBufferImageCopy rg[2] = {
                { .bufferOffset = lin, .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                  .imageExtent = { k->pitch_px, k->h, 1 } },
                { .bufferOffset = lin * 2, .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 },
                  .imageExtent = { k->pitch_px, k->h, 1 } },
            };

            /* split in place into [stencil plane][depth plane] regions that do not alias */
            for (uint64_t i = 0; i < npx; i++) {
                dp[i] = w[i] & 0xffffffu;
                sp[i] = w[i] >> 24;
            }
            vkCmdCopyBufferToImage(rv->cb, rv->st_buf, s->image, VK_IMAGE_LAYOUT_GENERAL, 2, rg);
        } else {
            VkBufferImageCopy rg = { .imageSubresource = { s->aspect, 0, 0, 1 },
                                     .imageExtent = { k->pitch_px, k->h, 1 } };

            vkCmdCopyBufferToImage(rv->cb, rv->st_buf, s->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        }
        rv->n_uploads++;
    }
    rv_barrier_all(rv);
    rv_staging_flush(rv);
    if (rv_cmd_submit(rv)) {
        return -1;
    }
    s->valid = true;
    s->gpu_dirty = false;
    return 0;
}

int rv_surf_writeback(r600vk *rv, rv_surf *s)
{
    const rv_surf_key *k = &s->key;
    uint64_t npx = (uint64_t)k->pitch_px * k->h;
    uint64_t lin = npx * k->bpp;
    r600vk_surface d = key_desc(k);

    if (!s->gpu_dirty) {
        return 0;
    }
    d.width = k->pitch_px;
    if (rv_staging_reserve(rv, lin * 3 + 4096) || rv_cmd_begin(rv)) {
        return -1;
    }
    rv_barrier_all(rv);
    if (k->pack == RV_PACK_D24S8) {
        VkBufferImageCopy rg[2] = {
            { .bufferOffset = lin, .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
              .imageExtent = { k->pitch_px, k->h, 1 } },
            { .bufferOffset = lin * 2, .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 },
              .imageExtent = { k->pitch_px, k->h, 1 } },
        };

        vkCmdCopyImageToBuffer(rv->cb, s->image, VK_IMAGE_LAYOUT_GENERAL, rv->st_buf, 2, rg);
    } else {
        VkBufferImageCopy rg = { .imageSubresource = { s->aspect, 0, 0, 1 },
                                 .imageExtent = { k->pitch_px, k->h, 1 } };

        vkCmdCopyImageToBuffer(rv->cb, s->image, VK_IMAGE_LAYOUT_GENERAL, rv->st_buf, 1, &rg);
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
    if (rv_cmd_submit(rv)) {
        return -1;
    }
    rv_staging_invalidate(rv);
    if (k->pack == RV_PACK_D24S8) {
        uint32_t *w = (uint32_t *)rv->st_ptr;
        const uint32_t *dp = (const uint32_t *)(rv->st_ptr + lin);
        const uint8_t *sp = rv->st_ptr + lin * 2;

        for (uint64_t i = 0; i < npx; i++) {
            w[i] = (dp[i] & 0xffffffu) | ((uint32_t)sp[i] << 24);
        }
    }
    if (s->gart_addr) {
        uint8_t *gbuf = calloc(1, s->size);

        if (rv->trace) {
            rv_log(rv, 2, "writeback GART surf %#" PRIx64 " %ux%u mode %u (%" PRIu64 " bytes)", s->gart_addr, k->pitch_px, k->h,
                   k->array_mode, s->size);
        }
        if (!gbuf) {
            return -1;
        }
        if (rv->host.read_gpu_mem) {
            rv->host.read_gpu_mem(rv->host.opaque, s->gart_addr, gbuf, s->size);    /* keep padding bytes */
        }
        r600_surface_tile(&rv->cfg, &d, gbuf, rv->st_ptr, k->pitch_px * k->bpp);
        if (rv->host.write_gpu_mem) {
            rv->host.write_gpu_mem(rv->host.opaque, s->gart_addr, gbuf, s->size);
        }
        free(gbuf);
        s->valid = false;           /* guest memory may be modified behind our back: re-read next use */
    } else {
        r600_surface_tile(&rv->cfg, &d, (uint8_t *)rv->host.vram + k->off, rv->st_ptr, k->pitch_px * k->bpp);
    }
    s->gpu_dirty = false;
    rv->n_writebacks++;
    return 0;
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

    if (!req->src_override && !req->gart_addr && req->key.off + bytes > rv->host.vram_size) {
        rv_log(rv, 0, "surface %#" PRIx64 "+%#" PRIx64 " exceeds VRAM", req->key.off, bytes);
        return NULL;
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
            rv_surf_free(rv, s);
        }
        s->used = true;
        s->key = req->key;
        s->size = bytes;
        s->gart_addr = req->gart_addr;
        if (create_image(rv, s)) {
            rv_surf_free(rv, s);
            return NULL;
        }
    }
    s->stamp = ++rv->stamp;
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
        if (surf_upload(rv, s, req->src_override, req->no_upload)) {
            return NULL;
        }
    }
    return s;
}
