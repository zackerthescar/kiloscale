/*
 * r600vk core: Vulkan bring-up, VRAM import, submission helpers, public lifecycle API.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdarg.h>
#include <errno.h>
#include "r600vk_internal.h"

void rv_log(r600vk *rv, int level, const char *fmt, ...)
{
    char buf[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (rv->host.log) {
        rv->host.log(rv->host.opaque, level, buf);
    } else {
        fprintf(stderr, "r600vk: %s\n", buf);
    }
}

static VKAPI_ATTR VkBool32 VKAPI_CALL dbg_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
                                              VkDebugUtilsMessageTypeFlagsEXT type,
                                              const VkDebugUtilsMessengerCallbackDataEXT *cb, void *user)
{
    (void)sev;
    (void)type;
    if (strstr(cb->pMessage, "has no Output declared there") || strstr(cb->pMessage, "Mismatch in BuiltIn blocks")) {
        return VK_FALSE;        /* rect-list GS declares all 16 varying slots */
    }
    rv_log(user, 0, "VALIDATION: %s", cb->pMessage);
    return VK_FALSE;
}

static bool has_ext(const VkExtensionProperties *p, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++) {
        if (!strcmp(p[i].extensionName, name)) {
            return true;
        }
    }
    return false;
}

int rv_find_memtype(r600vk *rv, uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < rv->memprops.memoryTypeCount; i++) {
        if ((bits & (1u << i)) &&
            (rv->memprops.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    return -1;
}

int rv_make_host_buffer(r600vk *rv, uint64_t size, VkBufferUsageFlags usage, VkBuffer *b,
                        VkDeviceMemory *m, void **ptr, bool cached, bool *coherent)
{
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkMemoryRequirements req;
    VkMemoryAllocateFlagsInfo fi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) ?
                 VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0,
    };
    VkMemoryAllocateInfo mi = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &fi };
    int mt;

    if (CK_VK(rv, vkCreateBuffer(rv->dev, &bi, NULL, b))) {
        return -1;
    }
    vkGetBufferMemoryRequirements(rv->dev, *b, &req);
    mt = -1;
    if (cached) {
        /* CPU read-back through write-combined memory is ~50x slower: prefer cached memory */
        mt = rv_find_memtype(rv, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mt >= 0) {
            *coherent = true;
        } else {
            mt = rv_find_memtype(rv, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            *coherent = false;
        }
    }
    if (mt < 0) {
        mt = rv_find_memtype(rv, req.memoryTypeBits,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (coherent) {
            *coherent = true;
        }
    }
    if (mt < 0) {
        return -1;
    }
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = mt;
    if (CK_VK(rv, vkAllocateMemory(rv->dev, &mi, NULL, m)) ||
        CK_VK(rv, vkBindBufferMemory(rv->dev, *b, *m, 0)) ||
        CK_VK(rv, vkMapMemory(rv->dev, *m, 0, VK_WHOLE_SIZE, 0, ptr))) {
        return -1;
    }
    return 0;
}

/* ---- command submission: one command buffer, submit-and-wait ---- */

int rv_cmd_begin(r600vk *rv)
{
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    if (rv->cb_open) {
        return 0;
    }
    vkResetCommandBuffer(rv->cb, 0);
    if (CK_VK(rv, vkBeginCommandBuffer(rv->cb, &bi))) {
        return -1;
    }
    rv->cb_open = true;
    return 0;
}

static int cmd_submit(r600vk *rv, bool recycle)
{
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &rv->cb,
    };

    if (!rv->cb_open) {
        return 0;
    }
    rv->cb_open = false;
    if (CK_VK(rv, vkEndCommandBuffer(rv->cb))) {
        return -1;
    }
    vkResetFences(rv->dev, 1, &rv->fence);
    uint64_t t_a = rv->stats ? rv_now_ns() : 0, t_b;

    if (CK_VK(rv, vkQueueSubmit(rv->queue, 1, &si, rv->fence))) {
        return -1;
    }
    t_b = rv->stats ? rv_now_ns() : 0;
    if (CK_VK(rv, vkWaitForFences(rv->dev, 1, &rv->fence, VK_TRUE, 30ull * 1000000000ull))) {
        return -1;
    }
    if (rv->stats) {
        rv->st_sub_n++;
        rv->st_sub_ns += t_b - t_a;
        uint64_t w_ns = rv_now_ns() - t_b;

        rv->st_wait_ns += w_ns;
        rv->st_sub_draws += rv->batch_draws;
        if (w_ns > 5000000ull) {
            uint64_t gb = 0;

            for (uint32_t gi = 0; gi < rv->gwb_n; gi++) {
                gb += rv->gwb[gi][1];
            }
            rv_log(rv, 0, "STATS slow GPU wait %.1f ms: batch_draws %u pending writebacks %u (%" PRIu64 " KiB) up_off %" PRIu64 " KiB", w_ns / 1e6, rv->batch_draws, (unsigned)rv->gwb_n, gb >> 10, rv->up_off >> 10);
        }
    }
    /* everything recorded so far has executed: staging and descriptor sets can be recycled */
    rv->st_off = 0;
    rv_gwb_done(rv);
    vkResetDescriptorPool(rv->dev, rv->dpool, 0);
    if (recycle && !rv->in_draw) {
        rv->up_off = 0;
    }
    rv->batch_draws = 0;
    return 0;
}

/* Submit everything recorded so far and wait for it. */
int rv_cmd_submit(r600vk *rv)
{
    return cmd_submit(rv, true);
}

int rv_cmd_submit_keep(r600vk *rv)
{
    return cmd_submit(rv, false);
}

void rv_barrier_all(r600vk *rv)
{
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
    };
    VkDependencyInfo di = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb,
    };

    vkCmdPipelineBarrier2(rv->cb, &di);
}

bool rv_vram_off(r600vk *rv, uint64_t gpu_addr, uint64_t *off, uint64_t *contig)
{
    uint64_t o, c = 0;

    if (!rv->host.gpu_to_vram || !rv->host.gpu_to_vram(rv->host.opaque, gpu_addr, &o, &c)) {
        return false;
    }
    if (o >= rv->host.vram_size) {
        return false;
    }
    if (off) {
        *off = o;
    }
    if (contig) {
        *contig = c ? c : rv->host.vram_size - o;
    }
    return true;
}

uint64_t rv_up_alloc(r600vk *rv, uint64_t size, uint64_t align, void **ptr)
{
    uint64_t o = (rv->up_off + align - 1) & ~(align - 1);

    if (o + size > RV_UPLOAD_SIZE) {
        rv_log(rv, 0, "upload arena exhausted (%" PRIu64 " requested)", size);
        return 0;
    }
    rv->up_off = o + size;
    if (ptr) {
        *ptr = rv->up_ptr + o;
    }
    return rv->up_addr + o;
}

uint64_t rv_staging_alloc(r600vk *rv, uint64_t size)
{
    uint64_t o = (rv->st_off + 255) & ~255ull;
    void *p;

    if (size > RV_MAX_STAGING) {
        rv_log(rv, 1, "staging request of %" PRIu64 " bytes refused", size);
        return UINT64_MAX;
    }

    if (o + size > rv->st_size) {
        if (rv->st_off) {
            if (rv_cmd_submit_keep(rv)) {      /* executes pending copies, resets st_off */
                return UINT64_MAX;
            }
            o = 0;
        }
        if (size > rv->st_size) {
            if (rv->st_buf) {
                vkDeviceWaitIdle(rv->dev);
                vkUnmapMemory(rv->dev, rv->st_mem);
                vkDestroyBuffer(rv->dev, rv->st_buf, NULL);
                vkFreeMemory(rv->dev, rv->st_mem, NULL);
                rv->st_buf = VK_NULL_HANDLE;
            }
            uint64_t sz = (size + (32u << 20) - 1) & ~((uint64_t)(32u << 20) - 1);

            if (rv_make_host_buffer(rv, sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                    &rv->st_buf, &rv->st_mem, &p, false, NULL)) {
                rv->st_size = 0;
                return UINT64_MAX;
            }
            rv->st_ptr = p;
            rv->st_size = sz;
            rv->st_coherent = true;
        }
    }
    rv->st_off = o + size;
    return o;
}

int rv_rb_reserve(r600vk *rv, uint64_t size)
{
    void *p;

    if (size > RV_MAX_STAGING) {
        return -1;
    }
    if (size <= rv->rb_size) {
        return 0;
    }
    if (rv->rb_buf) {
        vkDeviceWaitIdle(rv->dev);
        vkUnmapMemory(rv->dev, rv->rb_mem);
        vkDestroyBuffer(rv->dev, rv->rb_buf, NULL);
        vkFreeMemory(rv->dev, rv->rb_mem, NULL);
        rv->rb_buf = VK_NULL_HANDLE;
    }
    size = (size + (4u << 20) - 1) & ~((uint64_t)(4u << 20) - 1);
    if (rv_make_host_buffer(rv, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            &rv->rb_buf, &rv->rb_mem, &p, true, &rv->rb_coherent)) {
        rv->rb_size = 0;
        return -1;
    }
    rv->rb_ptr = p;
    rv->rb_size = size;
    return 0;
}

void rv_rb_invalidate(r600vk *rv)
{
    if (!rv->rb_coherent && rv->rb_mem) {
        VkMappedMemoryRange r = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = rv->rb_mem,
                                  .size = VK_WHOLE_SIZE };
        vkInvalidateMappedMemoryRanges(rv->dev, 1, &r);
    }
}

void r600vk_set_occlusion(r600vk *rv, bool enable)
{
    rv->occlusion_on = enable;
}

uint64_t r600vk_samples_passed(r600vk *rv)
{
    rv_cmd_submit(rv);          /* every counted draw is already complete; this just drains the batch */
    return rv->samples_passed;
}

/* Drop oversized one-off staging buffers (call only at a draw boundary). */
void rv_trim_buffers(r600vk *rv)
{
    if ((rv->st_buf && rv->st_size > (96u << 20)) || (rv->rb_buf && rv->rb_size > (96u << 20))) {
        rv_cmd_submit_keep(rv);
        vkDeviceWaitIdle(rv->dev);
    }
    if (rv->st_buf && rv->st_size > (96u << 20)) {
        vkUnmapMemory(rv->dev, rv->st_mem);
        vkDestroyBuffer(rv->dev, rv->st_buf, NULL);
        vkFreeMemory(rv->dev, rv->st_mem, NULL);
        rv->st_buf = VK_NULL_HANDLE;
        rv->st_size = 0;
        rv->st_ptr = NULL;
    }
    if (rv->rb_buf && rv->rb_size > (96u << 20)) {
        vkUnmapMemory(rv->dev, rv->rb_mem);
        vkDestroyBuffer(rv->dev, rv->rb_buf, NULL);
        vkFreeMemory(rv->dev, rv->rb_mem, NULL);
        rv->rb_buf = VK_NULL_HANDLE;
        rv->rb_size = 0;
        rv->rb_ptr = NULL;
    }
}

void rv_staging_flush(r600vk *rv)
{
    (void)rv;      /* upload staging uses coherent write-combined memory */
}

static bool import_vram(r600vk *rv)
{
    PFN_vkGetMemoryHostPointerPropertiesEXT get_props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)
        vkGetDeviceProcAddr(rv->dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT hp = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
    VkExternalMemoryBufferCreateInfo ext = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ext,
        .size = rv->host.vram_size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkMemoryRequirements req;
    VkResult r;
    int mt;

    if (!rv->has_hostmem || (rv->cfg.flags & R600VK_CFG_NO_HOSTMEM) || !get_props) {
        return false;
    }
    if (((uintptr_t)rv->host.vram % rv->hostmem_align) ||
        (rv->host.vram_size % rv->hostmem_align)) {
        rv_log(rv, 1, "vram %p/%#" PRIx64 " not aligned to %#" PRIx64,
               rv->host.vram, rv->host.vram_size, rv->hostmem_align);
        return false;
    }
    r = get_props(rv->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                  rv->host.vram, &hp);
    if (r != VK_SUCCESS) {
        rv_log(rv, 1, "vkGetMemoryHostPointerPropertiesEXT failed: %d", r);
        return false;
    }
    if (vkCreateBuffer(rv->dev, &bci, NULL, &rv->vram_buf) != VK_SUCCESS) {
        return false;
    }
    vkGetBufferMemoryRequirements(rv->dev, rv->vram_buf, &req);
    mt = rv_find_memtype(rv, req.memoryTypeBits & hp.memoryTypeBits, 0);
    if (mt < 0) {
        goto fail;
    }
    VkImportMemoryHostPointerInfoEXT imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = rv->host.vram,
    };
    VkMemoryAllocateFlagsInfo fl = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = &imp,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &fl,
        .allocationSize = req.size > rv->host.vram_size ? req.size : rv->host.vram_size,
        .memoryTypeIndex = mt,
    };
    r = vkAllocateMemory(rv->dev, &mai, NULL, &rv->vram_mem);
    if (r != VK_SUCCESS) {
        rv_log(rv, 1, "vram import allocation failed: %d", r);
        goto fail;
    }
    if (vkBindBufferMemory(rv->dev, rv->vram_buf, rv->vram_mem, 0) != VK_SUCCESS) {
        goto fail;
    }
    VkBufferDeviceAddressInfo ai = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = rv->vram_buf,
    };
    rv->vram_addr = vkGetBufferDeviceAddress(rv->dev, &ai);
    rv->vram_imported = true;
    return true;
fail:
    if (rv->vram_mem) {
        vkFreeMemory(rv->dev, rv->vram_mem, NULL);
        rv->vram_mem = VK_NULL_HANDLE;
    }
    vkDestroyBuffer(rv->dev, rv->vram_buf, NULL);
    rv->vram_buf = VK_NULL_HANDLE;
    return false;
}

static bool pick_device(r600vk *rv)
{
    uint32_t n = 0;
    VkPhysicalDevice *devs;
    int best = -1, best_score = -1;

    vkEnumeratePhysicalDevices(rv->inst, &n, NULL);
    if (!n) {
        return false;
    }
    devs = calloc(n, sizeof(*devs));
    vkEnumeratePhysicalDevices(rv->inst, &n, devs);
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        int score;

        vkGetPhysicalDeviceProperties(devs[i], &p);
        if (p.apiVersion < VK_API_VERSION_1_3) {
            continue;
        }
        if (getenv("R600VK_DEVICE")) {
            /* R600VK_DEVICE=<index> or a substring of the device name (e.g. "4090") overrides the choice */
            const char *e = getenv("R600VK_DEVICE");
            char *end;
            long ix = strtol(e, &end, 0);

            if (*e && !*end) {
                score = (long)i == ix ? 100 : -1;
            } else {
                score = strstr(p.deviceName, e) ? 100 : -1;
            }
        } else if (rv->cfg.device_index >= 0) {
            score = (int)i == rv->cfg.device_index ? 100 : -1;
        } else {
            score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                    p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 :
                    p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
        }
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    if (best >= 0) {
        rv->phys = devs[best];
        vkGetPhysicalDeviceProperties(rv->phys, &rv->props);
        snprintf(rv->device_name, sizeof(rv->device_name), "%s", rv->props.deviceName);
        if (getenv("R600VK_TRACE") || getenv("R600VK_DEVICE")) {
            fprintf(stderr, "r600vk: using Vulkan device %d/%u '%s' (type %d)\n", best, n, rv->props.deviceName, (int)rv->props.deviceType);
        }
        rv->api_version = rv->props.apiVersion;
    }
    free(devs);
    return best >= 0;
}

r600vk *r600vk_create(const r600vk_host_iface *host, const r600vk_config *cfg)
{
    r600vk *rv = calloc(1, sizeof(*rv));
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "kiloscale",
        .apiVersion = VK_API_VERSION_1_3,
    };
    const char *layers[1] = { "VK_LAYER_KHRONOS_validation" };
    const char *inst_exts[1] = { VK_EXT_DEBUG_UTILS_EXTENSION_NAME };
    bool use_dbg = false;
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                 .pApplicationInfo = &app };
    uint32_t next = 0, nq = 0;
    VkExtensionProperties *exts = NULL;
    VkQueueFamilyProperties *qf = NULL;
    const char *dext[8];
    uint32_t ndext = 0;
    void *p;

    if (!rv) {
        return NULL;
    }
    rv->host = *host;
    rv->trace = getenv("R600VK_TRACE") != NULL;
    rv->nocache = getenv("R600VK_NOCACHE") != NULL;
    rv->alias_reload = getenv("R600VK_NO_ALIAS_RELOAD") == NULL;   /* default on: re-read textures that alias another cached surface */
    rv->stats = getenv("R600VK_STATS") != NULL;
    rv->nomerge = getenv("R600VK_NOMERGE") != NULL;
    rv->nobatch = getenv("R600VK_NOBATCH") != NULL;
    rv->no_cliprect = getenv("R600VK_NO_CLIPRECT") != NULL;
    rv->dump_present = getenv("R600VK_DUMP_PRESENT");
    rv->dump_present_max = getenv("R600VK_DUMP_MAX") ? (uint32_t)strtoul(getenv("R600VK_DUMP_MAX"), NULL, 0) : 30;
    if (getenv("R600VK_CAPTURE_SKIP")) {
        rv->cap_skip = (uint32_t)strtoul(getenv("R600VK_CAPTURE_SKIP"), NULL, 0);
    }
    rv->cap_fail = getenv("R600VK_CAPTURE_FAIL") != NULL;
    rv->clip_winoff = getenv("R600VK_CLIP_WINOFF") != NULL;
    rv->cap_clip = getenv("R600VK_CAPTURE_CLIP") != NULL;
    if (rv->cap_clip) {
        rv->cap_skip = (uint32_t)strtoul(getenv("R600VK_CAPTURE_CLIP"), NULL, 0);
    }
    rv->nohash = getenv("R600VK_HASH") == NULL;     /* content-hash staleness check: opt-in debug aid */
    rv->dump_dir = getenv("R600VK_DUMP_DIR");
    rv->capture_dir = getenv("R600VK_CAPTURE_DIR");
    if (getenv("R600VK_CAPTURE_SC")) {
        sscanf(getenv("R600VK_CAPTURE_SC"), "%ux%u", &rv->cap_sc_w, &rv->cap_sc_h);
    }
    if (getenv("R600VK_CAPTURE_CB")) {
        sscanf(getenv("R600VK_CAPTURE_CB"), "%ux%u,%u", &rv->cap_cb_w, &rv->cap_cb_h, &rv->cap_skip);
    }
    if (getenv("R600VK_CAPTURE_TEX")) {
        sscanf(getenv("R600VK_CAPTURE_TEX"), "%ux%u", &rv->cap_tex_w, &rv->cap_tex_h);
    }
    if (getenv("R600VK_CAPTURE_PS")) {
        rv->cap_ps = strtoull(getenv("R600VK_CAPTURE_PS"), NULL, 16);
    }
    if (getenv("R600VK_CAPTURE_RANGE")) {
        sscanf(getenv("R600VK_CAPTURE_RANGE"), "%u-%u", &rv->capture_lo, &rv->capture_hi);
    }
    rv->capture_max = getenv("R600VK_CAPTURE_MAX") ? (uint32_t)atoi(getenv("R600VK_CAPTURE_MAX")) : 6;
    rv->dump_max = getenv("R600VK_DUMP_MAX") ? (uint32_t)atoi(getenv("R600VK_DUMP_MAX")) : 40;
    if (cfg) {
        rv->cfg = *cfg;
    } else {
        rv->cfg.device_index = -1;
    }
    {
        uint32_t np, nb, gs;

        r600_cfg_geometry(&rv->cfg, &np, &nb, &gs);
        rv_log(rv, 1, "tiling config: %u pipes, %u banks, group %u (from the host's GB_TILING_CONFIG at first draw)", np, nb, gs);
    }
    if (getenv("R600VK_VALIDATION")) {
        rv->cfg.flags |= R600VK_CFG_VALIDATION;
    }
    if (rv->cfg.flags & R600VK_CFG_VALIDATION) {
        uint32_t nl = 0;
        VkLayerProperties *lp;
        bool found = false;

        vkEnumerateInstanceLayerProperties(&nl, NULL);
        lp = calloc(nl ? nl : 1, sizeof(*lp));
        vkEnumerateInstanceLayerProperties(&nl, lp);
        for (uint32_t i = 0; i < nl; i++) {
            found |= !strcmp(lp[i].layerName, layers[0]);
        }
        free(lp);
        if (found) {
            ici.enabledLayerCount = 1;
            ici.ppEnabledLayerNames = layers;
            ici.enabledExtensionCount = 1;
            ici.ppEnabledExtensionNames = inst_exts;
            use_dbg = true;
        }
    }
    if (vkCreateInstance(&ici, NULL, &rv->inst) != VK_SUCCESS) {
        rv_log(rv, 0, "vkCreateInstance failed");
        goto err;
    }
    if (use_dbg) {
        PFN_vkCreateDebugUtilsMessengerEXT cm = (PFN_vkCreateDebugUtilsMessengerEXT)
            vkGetInstanceProcAddr(rv->inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                               VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
            .pfnUserCallback = dbg_cb, .pUserData = rv,
        };
        if (cm) {
            cm(rv->inst, &mi, NULL, &rv->dbg);
        }
    }
    if (!pick_device(rv)) {
        rv_log(rv, 0, "no Vulkan 1.3 device");
        goto err;
    }
    vkGetPhysicalDeviceMemoryProperties(rv->phys, &rv->memprops);
    {
        VkPhysicalDeviceVulkan12Properties p12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES };
        VkPhysicalDeviceProperties2 pp = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12 };

        vkGetPhysicalDeviceProperties2(rv->phys, &pp);
        rv->denorm_ftz = p12.shaderDenormFlushToZeroFloat32;
        if (!p12.shaderSignedZeroInfNanPreserveFloat32) {
            rv_log(rv, 1, "device lacks shaderSignedZeroInfNanPreserveFloat32 (needed for IEEE MUL semantics)");
        }
    }
    vkEnumerateDeviceExtensionProperties(rv->phys, NULL, &next, NULL);
    exts = calloc(next, sizeof(*exts));
    vkEnumerateDeviceExtensionProperties(rv->phys, NULL, &next, exts);
    rv->has_hostmem = has_ext(exts, next, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    if (rv->has_hostmem) {
        dext[ndext++] = VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME;
        dext[ndext++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hpp = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                           .pNext = &hpp };
        vkGetPhysicalDeviceProperties2(rv->phys, &p2);
        rv->hostmem_align = hpp.minImportedHostPointerAlignment;
    }

    if (has_ext(exts, next, VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME)) {
        VkPhysicalDeviceProvokingVertexFeaturesEXT pvf = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT };
        VkPhysicalDeviceFeatures2 q2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &pvf };

        vkGetPhysicalDeviceFeatures2(rv->phys, &q2);
        if (pvf.provokingVertexLast) {
            dext[ndext++] = VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME;
            rv->has_provoking = true;
        }
    }
    vkGetPhysicalDeviceQueueFamilyProperties(rv->phys, &nq, NULL);
    qf = calloc(nq, sizeof(*qf));
    vkGetPhysicalDeviceQueueFamilyProperties(rv->phys, &nq, qf);
    rv->qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) {
        const VkQueueFlags need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        if ((qf[i].queueFlags & need) == need) {
            rv->qfam = i;
            break;
        }
    }
    if (rv->qfam == UINT32_MAX) {
        rv_log(rv, 0, "no graphics+compute queue");
        goto err;
    }

    /* Required features: query support, fail if the essentials are missing. */
    VkPhysicalDeviceVulkan12Features s12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan13Features s13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                             .pNext = &s12 };
    VkPhysicalDeviceFeatures2 sf = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &s13 };
    vkGetPhysicalDeviceFeatures2(rv->phys, &sf);
    if (!s12.bufferDeviceAddress || !s13.dynamicRendering || !s13.synchronization2 ||
        !sf.features.shaderInt64 || !s13.shaderDemoteToHelperInvocation) {
        rv_log(rv, 0, "device lacks required features (bda/dynrender/sync2/int64/demote)");
        goto err;
    }

    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .bufferDeviceAddress = VK_TRUE, .scalarBlockLayout = s12.scalarBlockLayout,
        .samplerMirrorClampToEdge = s12.samplerMirrorClampToEdge,
        .shaderInt8 = s12.shaderInt8, .storageBuffer8BitAccess = s12.storageBuffer8BitAccess,
        .descriptorIndexing = s12.descriptorIndexing, .timelineSemaphore = s12.timelineSemaphore,
    };
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &f12,
        .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE,
        .shaderDemoteToHelperInvocation = VK_TRUE, .maintenance4 = s13.maintenance4,
    };
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13,
        .features = { .shaderInt64 = VK_TRUE, .shaderInt16 = sf.features.shaderInt16,
                      .independentBlend = sf.features.independentBlend,
                      .fragmentStoresAndAtomics = sf.features.fragmentStoresAndAtomics,
                      .vertexPipelineStoresAndAtomics = sf.features.vertexPipelineStoresAndAtomics,
                      .geometryShader = sf.features.geometryShader,
                      .occlusionQueryPrecise = sf.features.occlusionQueryPrecise, .depthClamp = sf.features.depthClamp, .depthBiasClamp = sf.features.depthBiasClamp,
                      .fillModeNonSolid = sf.features.fillModeNonSolid,
                      .wideLines = sf.features.wideLines, .largePoints = sf.features.largePoints,
                      .dualSrcBlend = sf.features.dualSrcBlend, .logicOp = sf.features.logicOp,
                      .samplerAnisotropy = sf.features.samplerAnisotropy,
                      .shaderStorageImageWriteWithoutFormat = sf.features.shaderStorageImageWriteWithoutFormat,
                      .shaderStorageImageReadWithoutFormat = sf.features.shaderStorageImageReadWithoutFormat,
                      .shaderClipDistance = sf.features.shaderClipDistance,
                      .textureCompressionBC = sf.features.textureCompressionBC },
    };
    float prio = 1.0f;
    VkPhysicalDeviceProvokingVertexFeaturesEXT pvf_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT, .provokingVertexLast = VK_TRUE };
    if (rv->has_provoking) {
        pvf_on.pNext = f2.pNext;
        f2.pNext = &pvf_on;
    }
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = rv->qfam,
        .queueCount = 1, .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
        .enabledExtensionCount = ndext, .ppEnabledExtensionNames = dext,
    };
    VkResult r = vkCreateDevice(rv->phys, &dci, NULL, &rv->dev);
    if (r != VK_SUCCESS) {
        rv_log(rv, 0, "vkCreateDevice failed: %d", r);
        goto err;
    }
    vkGetDeviceQueue(rv->dev, rv->qfam, 0, &rv->queue);

    VkCommandPoolCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = rv->qfam,
    };
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    if (vkCreateCommandPool(rv->dev, &cpi, NULL, &rv->pool) != VK_SUCCESS) {
        goto err;
    }
    cai.commandPool = rv->pool;
    if (vkAllocateCommandBuffers(rv->dev, &cai, &rv->cb) != VK_SUCCESS ||
        vkCreateFence(rv->dev, &fci, NULL, &rv->fence) != VK_SUCCESS) {
        goto err;
    }
    {
        VkFormatProperties fp;

        vkGetPhysicalDeviceFormatProperties(rv->phys, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
        rv->has_d24s8 = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
                        (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) &&
                        (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT);
    }
    if (rv_make_host_buffer(rv, RV_UPLOAD_SIZE, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                            VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &rv->up_buf, &rv->up_mem, &p, false, NULL)) {
        rv_log(rv, 0, "upload arena creation failed");
        goto err;
    }
    rv->up_ptr = p;
    {
        VkBufferDeviceAddressInfo ai = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
                                         .buffer = rv->up_buf };
        rv->up_addr = vkGetBufferDeviceAddress(rv->dev, &ai);
    }
    {
        VkDescriptorPoolSize ps[2] = {
            { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16384 }, { VK_DESCRIPTOR_TYPE_SAMPLER, 16384 },
        };
        VkDescriptorPoolCreateInfo dpi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 2048,
            .poolSizeCount = 2, .pPoolSizes = ps,
        };
        if (vkCreateDescriptorPool(rv->dev, &dpi, NULL, &rv->dpool) != VK_SUCCESS) {
            goto err;
        }
    }

    if (!import_vram(rv)) {
        rv_log(rv, 0, "VRAM host-memory import unavailable; renderer needs it (no mirror path yet)");
        goto err;
    }
    free(exts);
    free(qf);
    return rv;
err:
    free(exts);
    free(qf);
    r600vk_destroy(rv);
    return NULL;
}

void r600vk_destroy(r600vk *rv)
{
    if (!rv) {
        return;
    }
    if (rv->dev) {
        vkDeviceWaitIdle(rv->dev);
        rv_draw_destroy(rv);
        rv_surfs_destroy(rv);
        if (rv->dpool) {
            vkDestroyDescriptorPool(rv->dev, rv->dpool, NULL);
        }
        if (rv->st_buf) {
            vkDestroyBuffer(rv->dev, rv->st_buf, NULL);
            vkFreeMemory(rv->dev, rv->st_mem, NULL);
        }
        if (rv->rb_buf) {
            vkDestroyBuffer(rv->dev, rv->rb_buf, NULL);
            vkFreeMemory(rv->dev, rv->rb_mem, NULL);
        }
        if (rv->up_buf) {
            vkDestroyBuffer(rv->dev, rv->up_buf, NULL);
            vkFreeMemory(rv->dev, rv->up_mem, NULL);
        }
        if (rv->fence) {
            vkDestroyFence(rv->dev, rv->fence, NULL);
        }
        if (rv->pool) {
            vkDestroyCommandPool(rv->dev, rv->pool, NULL);
        }
        if (rv->vram_buf) {
            vkDestroyBuffer(rv->dev, rv->vram_buf, NULL);
        }
        if (rv->vram_mem) {
            vkFreeMemory(rv->dev, rv->vram_mem, NULL);
        }
        if (rv->occ_pool) {
            vkDestroyQueryPool(rv->dev, rv->occ_pool, NULL);
        }
        vkDestroyDevice(rv->dev, NULL);
    }
    if (rv->inst) {
        if (rv->dbg) {
            ((PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(rv->inst, "vkDestroyDebugUtilsMessengerEXT"))(rv->inst, rv->dbg, NULL);
        }
        vkDestroyInstance(rv->inst, NULL);
    }
    free(rv);
}

void r600vk_get_info(const r600vk *rv, r600vk_info *out)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->device_name, sizeof(out->device_name), "%s", rv->device_name);
    out->vram_imported = rv->vram_imported;
    out->vram_device_address = rv->vram_addr;
    out->api_version = rv->api_version;
}
