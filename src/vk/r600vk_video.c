/*
 * KiloScale R600: host-side UVD H.264 decode on Vulkan Video (VK_KHR_video_decode_h264).
 *
 * Implements the "renderer-side API" of src/common/r600_uvd.h.  The video decoder owns a private
 * VkDevice on the same physical device as the renderer (a decode queue family is needed and the
 * renderer's device only has graphics/compute queues); results go through host memory into the
 * guest surfaces using the shared tiler.  No QEMU dependencies.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <vulkan/vulkan.h>
#include <vk_video/vulkan_video_codec_h264std.h>
#include <vk_video/vulkan_video_codec_h264std_decode.h>
#include "r600vk_internal.h"
#include "r600_uvd.h"

#define VID_MAX_SLOTS 17

static inline uint32_t max_u32(uint32_t a, uint32_t b)
{
    return a > b ? a : b;
}

struct r600vk_video {
    r600vk *rv;
    VkDevice dev;
    uint32_t qfam;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    uint32_t req_w, req_h, req_refs;

    /* function pointers (video entry points are not statically linked) */
    PFN_vkCreateVideoSessionKHR CreateVideoSession;
    PFN_vkDestroyVideoSessionKHR DestroyVideoSession;
    PFN_vkGetVideoSessionMemoryRequirementsKHR GetVideoSessionMemoryRequirements;
    PFN_vkBindVideoSessionMemoryKHR BindVideoSessionMemory;
    PFN_vkCreateVideoSessionParametersKHR CreateVideoSessionParameters;
    PFN_vkDestroyVideoSessionParametersKHR DestroyVideoSessionParameters;
    PFN_vkCmdBeginVideoCodingKHR CmdBeginVideoCoding;
    PFN_vkCmdEndVideoCodingKHR CmdEndVideoCoding;
    PFN_vkCmdControlVideoCodingKHR CmdControlVideoCoding;
    PFN_vkCmdDecodeVideoKHR CmdDecodeVideo;

    /* session (created lazily on the first picture: the profile is only known then) */
    VkVideoSessionKHR session;
    VkDeviceMemory *sess_mem;
    uint32_t n_sess_mem;
    VkVideoSessionParametersKHR params;
    bool session_reset;
    uint32_t prof_idc;
    bool prof_interlaced;
    uint32_t coded_w, coded_h;
    uint32_t nslots;
    VkVideoCapabilitiesKHR caps;
    VkVideoDecodeCapabilitiesKHR dcaps;
    VkVideoDecodeH264CapabilitiesKHR h264caps;

    /* DPB pool: one array image, layer = dpb_idx */
    VkImage img;
    VkDeviceMemory img_mem;
    VkImageView views[VID_MAX_SLOTS];
    VkFormat format;
    bool img_init;
    bool slot_active[VID_MAX_SLOTS];

    /* bitstream (host visible) and read-back buffers */
    VkBuffer bs_buf;
    VkDeviceMemory bs_mem;
    uint8_t *bs_ptr;
    uint64_t bs_size;
    VkBuffer rb_buf;
    VkDeviceMemory rb_mem;
    uint8_t *rb_ptr;
    uint64_t rb_size;
    uint8_t *lin;                   /* linear NV12 scratch (frame sized) */

    /* last parameter-set content */
    r600_uvd_h264_seq last_seq;
    r600_uvd_h264_pps last_pps;
    bool have_params;
};

/* ---------------------------------------------------------------------------------------- */

static void vlog(r600vk *rv, int lvl, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void vlog(r600vk *rv, int lvl, const char *fmt, ...)
{
    char buf[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    rv_log(rv, lvl, "video: %s", buf);
}

static void fill_profile(VkVideoProfileInfoKHR *p, VkVideoDecodeH264ProfileInfoKHR *h,
                         uint32_t idc, bool interlaced)
{
    *h = (VkVideoDecodeH264ProfileInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR,
        .stdProfileIdc = (StdVideoH264ProfileIdc)idc,
        .pictureLayout = interlaced ? VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_INTERLACED_INTERLEAVED_LINES_BIT_KHR
                                    : VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR,
    };
    *p = (VkVideoProfileInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, .pNext = h,
        .videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR,
        .chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
        .lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
        .chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
    };
}

static uint32_t find_decode_family(VkPhysicalDevice phys)
{
    uint32_t n = 0;
    VkQueueFamilyProperties2 *q;
    VkQueueFamilyVideoPropertiesKHR *vp;
    uint32_t ret = UINT32_MAX;

    vkGetPhysicalDeviceQueueFamilyProperties2(phys, &n, NULL);
    q = calloc(n, sizeof(*q));
    vp = calloc(n, sizeof(*vp));
    for (uint32_t i = 0; i < n; i++) {
        vp[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
        q[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
        q[i].pNext = &vp[i];
    }
    vkGetPhysicalDeviceQueueFamilyProperties2(phys, &n, q);
    for (uint32_t i = 0; i < n; i++) {
        if ((q[i].queueFamilyProperties.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) &&
            (vp[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR)) {
            ret = i;
            break;
        }
    }
    free(q);
    free(vp);
    return ret;
}

static bool dev_has_ext(VkPhysicalDevice phys, const char *name)
{
    uint32_t n = 0;
    VkExtensionProperties *e;
    bool found = false;

    vkEnumerateDeviceExtensionProperties(phys, NULL, &n, NULL);
    e = calloc(n, sizeof(*e));
    vkEnumerateDeviceExtensionProperties(phys, NULL, &n, e);
    for (uint32_t i = 0; i < n; i++) {
        if (!strcmp(e[i].extensionName, name)) {
            found = true;
        }
    }
    free(e);
    return found;
}

static bool query_caps(r600vk *rv, uint32_t idc, bool interlaced, VkVideoCapabilitiesKHR *caps,
                       VkVideoDecodeCapabilitiesKHR *dcaps, VkVideoDecodeH264CapabilitiesKHR *h264)
{
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR fn = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)
        vkGetInstanceProcAddr(rv->inst, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    VkVideoProfileInfoKHR prof;
    VkVideoDecodeH264ProfileInfoKHR h;

    if (!fn || !dev_has_ext(rv->phys, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME) ||
        !dev_has_ext(rv->phys, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME) ||
        find_decode_family(rv->phys) == UINT32_MAX) {
        return false;
    }
    fill_profile(&prof, &h, idc, interlaced);
    *h264 = (VkVideoDecodeH264CapabilitiesKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR };
    *dcaps = (VkVideoDecodeCapabilitiesKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR,
                                             .pNext = h264 };
    *caps = (VkVideoCapabilitiesKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, .pNext = dcaps };
    return fn(rv->phys, &prof, caps) == VK_SUCCESS;
}

bool r600vk_video_get_caps(r600vk *rv, r600vk_video_caps *out)
{
    VkVideoCapabilitiesKHR caps;
    VkVideoDecodeCapabilitiesKHR dcaps;
    VkVideoDecodeH264CapabilitiesKHR h264;

    memset(out, 0, sizeof(*out));
    if (!rv || !query_caps(rv, STD_VIDEO_H264_PROFILE_IDC_HIGH, false, &caps, &dcaps, &h264)) {
        return false;
    }
    out->h264_decode = true;
    out->max_width = caps.maxCodedExtent.width;
    out->max_height = caps.maxCodedExtent.height;
    out->max_dpb_slots = caps.maxDpbSlots;
    out->max_active_refs = caps.maxActiveReferencePictures;
    return true;
}

/* ---------------------------------------------------------------------------------------- */

static int find_mem(r600vk *rv, uint32_t bits, VkMemoryPropertyFlags want)
{
    return rv_find_memtype(rv, bits, want);
}

static int make_host_buf(r600vk_video *v, uint64_t size, VkBufferUsageFlags usage,
                         const VkVideoProfileListInfoKHR *pl, VkBuffer *b, VkDeviceMemory *m, uint8_t **ptr)
{
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = pl, .size = size, .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkMemoryRequirements mr;
    int mt;

    if (vkCreateBuffer(v->dev, &bi, NULL, b) != VK_SUCCESS) {
        return -ENOMEM;
    }
    vkGetBufferMemoryRequirements(v->dev, *b, &mr);
    /* cached+coherent where possible so read-back is fast; fall back to any host visible type */
    mt = find_mem(v->rv, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (mt < 0) {
        mt = find_mem(v->rv, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (mt < 0) {
        return -ENOMEM;
    }
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = mt };
    if (vkAllocateMemory(v->dev, &ai, NULL, m) != VK_SUCCESS ||
        vkBindBufferMemory(v->dev, *b, *m, 0) != VK_SUCCESS ||
        vkMapMemory(v->dev, *m, 0, VK_WHOLE_SIZE, 0, (void **)ptr) != VK_SUCCESS) {
        return -ENOMEM;
    }
    return 0;
}

static void free_host_buf(r600vk_video *v, VkBuffer *b, VkDeviceMemory *m, uint8_t **p)
{
    if (*m) {
        vkUnmapMemory(v->dev, *m);
        vkFreeMemory(v->dev, *m, NULL);
    }
    if (*b) {
        vkDestroyBuffer(v->dev, *b, NULL);
    }
    *b = VK_NULL_HANDLE;
    *m = VK_NULL_HANDLE;
    *p = NULL;
}

static void drop_session(r600vk_video *v)
{
    if (!v->dev) {
        return;
    }
    vkDeviceWaitIdle(v->dev);
    if (v->params) {
        v->DestroyVideoSessionParameters(v->dev, v->params, NULL);
    }
    v->params = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < VID_MAX_SLOTS; i++) {
        if (v->views[i]) {
            vkDestroyImageView(v->dev, v->views[i], NULL);
        }
        v->views[i] = VK_NULL_HANDLE;
        v->slot_active[i] = false;
    }
    if (v->img) {
        vkDestroyImage(v->dev, v->img, NULL);
    }
    if (v->img_mem) {
        vkFreeMemory(v->dev, v->img_mem, NULL);
    }
    v->img = VK_NULL_HANDLE;
    v->img_mem = VK_NULL_HANDLE;
    v->img_init = false;
    if (v->session) {
        v->DestroyVideoSession(v->dev, v->session, NULL);
    }
    v->session = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < v->n_sess_mem; i++) {
        vkFreeMemory(v->dev, v->sess_mem[i], NULL);
    }
    free(v->sess_mem);
    v->sess_mem = NULL;
    v->n_sess_mem = 0;
    v->have_params = false;
    v->session_reset = false;
}

r600vk_video *r600vk_video_create(r600vk *rv, r600_uvd_codec codec, uint32_t width, uint32_t height,
                                  uint32_t max_refs)
{
    r600vk_video *v;
    r600vk_video_caps c;
    const char *exts[] = { VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
                           VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME };
    float prio = 1.0f;

    if (!rv || codec != R600_UVD_CODEC_H264 || !r600vk_video_get_caps(rv, &c) ||
        width > c.max_width || height > c.max_height) {
        return NULL;
    }
    v = calloc(1, sizeof(*v));
    v->rv = rv;
    v->req_w = width;
    v->req_h = height;
    v->req_refs = max_refs;
    v->qfam = find_decode_family(rv->phys);

    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .synchronization2 = VK_TRUE };
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = v->qfam,
        .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci, .enabledExtensionCount = 3, .ppEnabledExtensionNames = exts };
    if (vkCreateDevice(rv->phys, &dci, NULL, &v->dev) != VK_SUCCESS) {
        vlog(rv, 0, "vkCreateDevice (decode queue) failed");
        free(v);
        return NULL;
    }
    vkGetDeviceQueue(v->dev, v->qfam, 0, &v->queue);

#define LOAD(n) v->n = (PFN_vk##n##KHR)vkGetDeviceProcAddr(v->dev, "vk" #n "KHR")
    LOAD(CreateVideoSession); LOAD(DestroyVideoSession); LOAD(GetVideoSessionMemoryRequirements);
    LOAD(BindVideoSessionMemory); LOAD(CreateVideoSessionParameters); LOAD(DestroyVideoSessionParameters);
    LOAD(CmdBeginVideoCoding); LOAD(CmdEndVideoCoding); LOAD(CmdControlVideoCoding); LOAD(CmdDecodeVideo);
#undef LOAD

    VkCommandPoolCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = v->qfam };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    if (vkCreateCommandPool(v->dev, &cpi, NULL, &v->pool) != VK_SUCCESS) {
        goto err;
    }
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = v->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    if (vkAllocateCommandBuffers(v->dev, &cai, &v->cb) != VK_SUCCESS ||
        vkCreateFence(v->dev, &fci, NULL, &v->fence) != VK_SUCCESS) {
        goto err;
    }
    return v;
err:
    r600vk_video_destroy(v);
    return NULL;
}

void r600vk_video_destroy(r600vk_video *v)
{
    if (!v) {
        return;
    }
    if (v->dev) {
        drop_session(v);
        free_host_buf(v, &v->bs_buf, &v->bs_mem, &v->bs_ptr);
        free_host_buf(v, &v->rb_buf, &v->rb_mem, &v->rb_ptr);
        if (v->fence) {
            vkDestroyFence(v->dev, v->fence, NULL);
        }
        if (v->pool) {
            vkDestroyCommandPool(v->dev, v->pool, NULL);
        }
        vkDestroyDevice(v->dev, NULL);
    }
    free(v->lin);
    free(v);
}

void r600vk_video_reset(r600vk_video *v)
{
    if (!v) {
        return;
    }
    for (uint32_t i = 0; i < VID_MAX_SLOTS; i++) {
        v->slot_active[i] = false;
    }
    v->session_reset = false;       /* re-issue RESET on the next picture */
}

/* ---------------------------------------------------------------------------------------- */

static uint32_t align_up(uint32_t v, uint32_t a)
{
    return a ? (v + a - 1) / a * a : v;
}

static StdVideoH264LevelIdc map_level(uint32_t l)
{
    switch (l) {
    case 10: return STD_VIDEO_H264_LEVEL_IDC_1_0;
    case 11: return STD_VIDEO_H264_LEVEL_IDC_1_1;
    case 12: return STD_VIDEO_H264_LEVEL_IDC_1_2;
    case 13: return STD_VIDEO_H264_LEVEL_IDC_1_3;
    case 20: return STD_VIDEO_H264_LEVEL_IDC_2_0;
    case 21: return STD_VIDEO_H264_LEVEL_IDC_2_1;
    case 22: return STD_VIDEO_H264_LEVEL_IDC_2_2;
    case 30: return STD_VIDEO_H264_LEVEL_IDC_3_0;
    case 31: return STD_VIDEO_H264_LEVEL_IDC_3_1;
    case 32: return STD_VIDEO_H264_LEVEL_IDC_3_2;
    case 40: return STD_VIDEO_H264_LEVEL_IDC_4_0;
    case 41: return STD_VIDEO_H264_LEVEL_IDC_4_1;
    case 42: return STD_VIDEO_H264_LEVEL_IDC_4_2;
    case 50: return STD_VIDEO_H264_LEVEL_IDC_5_0;
    case 51: return STD_VIDEO_H264_LEVEL_IDC_5_1;
    case 52: return STD_VIDEO_H264_LEVEL_IDC_5_2;
    default: return STD_VIDEO_H264_LEVEL_IDC_5_1;
    }
}

static int create_session(r600vk_video *v, const r600_uvd_h264_pic *pic)
{
    uint32_t idc = pic->seq.profile_idc;
    bool interlaced = !pic->seq.frame_mbs_only_flag;
    VkVideoProfileInfoKHR prof;
    VkVideoDecodeH264ProfileInfoKHR h;
    VkVideoProfileListInfoKHR pl;
    uint32_t w = pic->seq.width ? pic->seq.width : v->req_w;
    uint32_t hgt = pic->seq.height ? pic->seq.height : v->req_h;
    uint32_t nfmt = 0;

    /* baseline/extended decode as main (the std profile enum has no entry below main support) */
    if (idc != 66 && idc != 77 && idc != 100 && idc != 44 && idc != 110 && idc != 122 && idc != 244) {
        idc = 100;
    }
    if (idc == 66 || idc == 44 || idc == 110 || idc == 122 || idc == 244) {
        idc = idc == 66 ? 77 : 100;
    }
    if (!query_caps(v->rv, idc, interlaced, &v->caps, &v->dcaps, &v->h264caps)) {
        if (interlaced && query_caps(v->rv, idc, false, &v->caps, &v->dcaps, &v->h264caps)) {
            vlog(v->rv, 1, "interlaced H.264 layout unsupported by driver; decoding as progressive");
            interlaced = false;
        } else {
            return -ENOTSUP;
        }
    }
    if (w > v->caps.maxCodedExtent.width || hgt > v->caps.maxCodedExtent.height) {
        return -ENOTSUP;
    }
    if (!(v->dcaps.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR)) {
        vlog(v->rv, 0, "driver requires distinct DPB/output images (unsupported by this implementation)");
        return -ENOTSUP;
    }
    fill_profile(&prof, &h, idc, interlaced);
    pl = (VkVideoProfileListInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR,
                                      .profileCount = 1, .pProfiles = &prof };

    /* picture format */
    PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR gfp = (PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR)
        vkGetInstanceProcAddr(v->rv->inst, "vkGetPhysicalDeviceVideoFormatPropertiesKHR");
    VkPhysicalDeviceVideoFormatInfoKHR fi = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, .pNext = &pl,
        .imageUsage = VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
    VkVideoFormatPropertiesKHR fp[8];
    for (int i = 0; i < 8; i++) {
        fp[i] = (VkVideoFormatPropertiesKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR };
    }
    nfmt = 8;
    if (!gfp || gfp(v->rv->phys, &fi, &nfmt, fp) != VK_SUCCESS || nfmt == 0) {
        vlog(v->rv, 0, "no video format for DPB|DST|TRANSFER_SRC");
        return -ENOTSUP;
    }
    int fsel = -1;
    for (uint32_t i = 0; i < nfmt; i++) {
        if (fp[i].format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) {
            fsel = i;
            break;
        }
    }
    if (fsel < 0) {
        vlog(v->rv, 0, "driver offers no NV12 decode format");
        return -ENOTSUP;
    }
    v->format = fp[fsel].format;

    v->coded_w = w;
    v->coded_h = hgt;
    uint32_t ext_w = align_up(w, v->caps.pictureAccessGranularity.width);
    uint32_t ext_h = align_up(hgt, v->caps.pictureAccessGranularity.height);
    uint32_t dpb = max_u32(v->req_refs + 1, pic->seq.num_ref_frames + 1);
    for (uint32_t i = 0; i < pic->num_refs; i++) {
        dpb = max_u32(dpb, pic->refs[i].dpb_idx + 1u);
    }
    dpb = max_u32(dpb, pic->curr_dpb_idx + 1u);
    dpb = max_u32(dpb, 17);
    if (dpb > VID_MAX_SLOTS) {
        dpb = VID_MAX_SLOTS;
    }
    if (dpb > v->caps.maxDpbSlots) {
        dpb = v->caps.maxDpbSlots;
    }
    v->nslots = dpb;
    v->prof_idc = idc;
    v->prof_interlaced = interlaced;

    VkExtensionProperties std_ver = { .specVersion = v->caps.stdHeaderVersion.specVersion };
    snprintf(std_ver.extensionName, sizeof(std_ver.extensionName), "%s",
             VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_EXTENSION_NAME);
    uint32_t nref = v->nslots - 1;
    if (nref > v->caps.maxActiveReferencePictures) {
        nref = v->caps.maxActiveReferencePictures;
    }
    VkVideoSessionCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR, .queueFamilyIndex = v->qfam,
        .pVideoProfile = &prof, .pictureFormat = v->format,
        .maxCodedExtent = { ext_w, ext_h }, .referencePictureFormat = v->format,
        .maxDpbSlots = v->nslots, .maxActiveReferencePictures = nref, .pStdHeaderVersion = &std_ver,
    };
    if (v->CreateVideoSession(v->dev, &sci, NULL, &v->session) != VK_SUCCESS) {
        vlog(v->rv, 0, "vkCreateVideoSessionKHR failed");
        return -ENOTSUP;
    }
    uint32_t nm = 0;
    v->GetVideoSessionMemoryRequirements(v->dev, v->session, &nm, NULL);
    VkVideoSessionMemoryRequirementsKHR *mr = calloc(nm, sizeof(*mr));
    VkBindVideoSessionMemoryInfoKHR *bi = calloc(nm, sizeof(*bi));
    v->sess_mem = calloc(nm, sizeof(*v->sess_mem));
    for (uint32_t i = 0; i < nm; i++) {
        mr[i].sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR;
    }
    v->GetVideoSessionMemoryRequirements(v->dev, v->session, &nm, mr);
    for (uint32_t i = 0; i < nm; i++) {
        int mt = find_mem(v->rv, mr[i].memoryRequirements.memoryTypeBits, 0);
        VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = mr[i].memoryRequirements.size, .memoryTypeIndex = mt < 0 ? 0 : mt };
        if (vkAllocateMemory(v->dev, &ai, NULL, &v->sess_mem[i]) != VK_SUCCESS) {
            free(mr); free(bi);
            return -ENOMEM;
        }
        v->n_sess_mem++;
        bi[i] = (VkBindVideoSessionMemoryInfoKHR){ .sType = VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR,
            .memoryBindIndex = mr[i].memoryBindIndex, .memory = v->sess_mem[i], .memorySize = ai.allocationSize };
    }
    VkResult r = v->BindVideoSessionMemory(v->dev, v->session, nm, bi);
    free(mr);
    free(bi);
    if (r != VK_SUCCESS) {
        return -ENOMEM;
    }

    /* DPB array image */
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &pl, .flags = fp[fsel].imageCreateFlags,
        .imageType = fp[fsel].imageType, .format = v->format, .extent = { ext_w, ext_h, 1 },
        .mipLevels = 1, .arrayLayers = v->nslots, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = fp[fsel].imageTiling, .usage = fp[fsel].imageUsageFlags &
                 (VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vkCreateImage(v->dev, &ici, NULL, &v->img) != VK_SUCCESS) {
        vlog(v->rv, 0, "DPB image create failed");
        return -ENOMEM;
    }
    VkMemoryRequirements imr;
    vkGetImageMemoryRequirements(v->dev, v->img, &imr);
    int mt = find_mem(v->rv, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) {
        mt = find_mem(v->rv, imr.memoryTypeBits, 0);
    }
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = imr.size,
                                .memoryTypeIndex = mt < 0 ? 0 : mt };
    if (vkAllocateMemory(v->dev, &ai, NULL, &v->img_mem) != VK_SUCCESS ||
        vkBindImageMemory(v->dev, v->img, v->img_mem, 0) != VK_SUCCESS) {
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < v->nslots; i++) {
        VkImageViewUsageCreateInfo vu = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
            .usage = VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR };
        VkImageViewCreateInfo vi = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &vu, .image = v->img,
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = v->format,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, i, 1 },
        };
        if (vkCreateImageView(v->dev, &vi, NULL, &v->views[i]) != VK_SUCCESS) {
            vlog(v->rv, 0, "DPB view create failed");
            return -ENOMEM;
        }
    }
    /* host buffers */
    free_host_buf(v, &v->rb_buf, &v->rb_mem, &v->rb_ptr);
    v->rb_size = (uint64_t)ext_w * ext_h * 3 / 2;
    if (make_host_buf(v, v->rb_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, NULL, &v->rb_buf, &v->rb_mem,
                      &v->rb_ptr) < 0) {
        return -ENOMEM;
    }
    free(v->lin);
    v->lin = calloc(1, (size_t)w * hgt * 3 / 2 + 64);
    vlog(v->rv, 1, "session %ux%u profile %u %s slots=%u refs=%u", w, hgt, idc,
         interlaced ? "interlaced" : "progressive", v->nslots, nref);
    return 0;
}

/* ---------------------------------------------------------------------------------------- */

static int build_params(r600vk_video *v, const r600_uvd_h264_pic *pic)
{
    const r600_uvd_h264_seq *s = &pic->seq;
    const r600_uvd_h264_pps *p = &pic->pps;
    StdVideoH264SequenceParameterSet sps;
    StdVideoH264PictureParameterSet pps;
    StdVideoH264ScalingLists pl;
    int32_t ofs_ref[1] = { 0 };

    memset(&sps, 0, sizeof(sps));
    memset(&pps, 0, sizeof(pps));
    memset(&pl, 0, sizeof(pl));
    sps.profile_idc = (StdVideoH264ProfileIdc)v->prof_idc;
    sps.level_idc = map_level(s->level_idc);
    sps.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
    sps.seq_parameter_set_id = 0;
    sps.log2_max_frame_num_minus4 = s->log2_max_frame_num_minus4;
    sps.pic_order_cnt_type = (StdVideoH264PocType)s->pic_order_cnt_type;
    sps.log2_max_pic_order_cnt_lsb_minus4 = s->log2_max_pic_order_cnt_lsb_minus4;
    sps.max_num_ref_frames = s->num_ref_frames;
    sps.pic_width_in_mbs_minus1 = v->coded_w / 16 - 1;
    sps.pic_height_in_map_units_minus1 =
        (s->frame_mbs_only_flag ? v->coded_h / 16 : v->coded_h / 32) - 1;
    sps.flags.direct_8x8_inference_flag = s->direct_8x8_inference_flag;
    sps.flags.mb_adaptive_frame_field_flag = s->mb_adaptive_frame_field_flag;
    sps.flags.frame_mbs_only_flag = s->frame_mbs_only_flag;
    sps.flags.delta_pic_order_always_zero_flag = s->delta_pic_order_always_zero_flag;
    sps.pOffsetForRefFrame = ofs_ref;

    pps.seq_parameter_set_id = 0;
    pps.pic_parameter_set_id = 0;
    pps.num_ref_idx_l0_default_active_minus1 = p->num_ref_idx_l0_default_active_minus1;
    pps.num_ref_idx_l1_default_active_minus1 = p->num_ref_idx_l1_default_active_minus1;
    pps.weighted_bipred_idc = (StdVideoH264WeightedBipredIdc)p->weighted_bipred_idc;
    pps.pic_init_qp_minus26 = p->pic_init_qp_minus26;
    pps.pic_init_qs_minus26 = p->pic_init_qs_minus26;
    pps.chroma_qp_index_offset = p->chroma_qp_index_offset;
    pps.second_chroma_qp_index_offset = p->second_chroma_qp_index_offset;
    pps.flags.transform_8x8_mode_flag = p->transform_8x8_mode_flag;
    pps.flags.redundant_pic_cnt_present_flag = p->redundant_pic_cnt_present_flag;
    pps.flags.constrained_intra_pred_flag = p->constrained_intra_pred_flag;
    pps.flags.deblocking_filter_control_present_flag = p->deblocking_filter_control_present_flag;
    pps.flags.weighted_pred_flag = p->weighted_pred_flag;
    pps.flags.bottom_field_pic_order_in_frame_present_flag = p->bottom_field_pic_order_in_frame_present_flag;
    pps.flags.entropy_coding_mode_flag = p->entropy_coding_mode_flag;
    if (p->scaling_matrix_present) {
        pl.scaling_list_present_mask = 0x3f | (3u << 6);
        memcpy(pl.ScalingList4x4, p->scaling_list_4x4, sizeof(pl.ScalingList4x4));
        for (int i = 0; i < 6; i++) {
            memcpy(pl.ScalingList8x8[i], p->scaling_list_8x8[i & 1], 64);
        }
        pps.flags.pic_scaling_matrix_present_flag = 1;
        pps.pScalingLists = &pl;
    }

    VkVideoDecodeH264SessionParametersAddInfoKHR add = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR,
        .stdSPSCount = 1, .pStdSPSs = &sps, .stdPPSCount = 1, .pStdPPSs = &pps };
    VkVideoDecodeH264SessionParametersCreateInfoKHR h = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .maxStdSPSCount = 1, .maxStdPPSCount = 1, .pParametersAddInfo = &add };
    VkVideoSessionParametersCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, .pNext = &h,
        .videoSession = v->session };
    VkVideoSessionParametersKHR np;

    if (v->CreateVideoSessionParameters(v->dev, &ci, NULL, &np) != VK_SUCCESS) {
        vlog(v->rv, 0, "vkCreateVideoSessionParametersKHR failed");
        return -EINVAL;
    }
    if (v->params) {
        v->DestroyVideoSessionParameters(v->dev, v->params, NULL);   /* idle: decode is synchronous */
    }
    v->params = np;
    v->last_seq = pic->seq;
    v->last_pps = pic->pps;
    v->have_params = true;
    return 0;
}

/* slice_type of the slice NAL at data (after start code): all-intra detection */
static bool slice_is_intra(const uint8_t *d, uint32_t n)
{
    uint32_t i = 0, bit = 0, val[2];

    while (i + 3 < n && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) && i < 4) {
        i++;
    }
    i += 4;                                 /* start code (3 bytes) + NAL header */
    for (int k = 0; k < 2; k++) {
        uint32_t zeros = 0, x = 0;

        while (i + (bit >> 3) < n && !((d[i + (bit >> 3)] >> (7 - (bit & 7))) & 1)) {
            zeros++;
            bit++;
        }
        bit++;
        for (uint32_t b = 0; b < zeros; b++, bit++) {
            x = (x << 1) | ((d[i + (bit >> 3)] >> (7 - (bit & 7))) & 1);
        }
        val[k] = (1u << zeros) - 1 + x;
    }
    return val[1] % 5 == 2 || val[1] % 5 == 4;
}

static void barrier(VkCommandBuffer cb, VkImage img, uint32_t nslots, VkImageLayout from, VkImageLayout to,
                    VkPipelineStageFlags2 sst, VkAccessFlags2 sacc, VkPipelineStageFlags2 dst,
                    VkAccessFlags2 dacc)
{
    VkImageMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = sst, .srcAccessMask = sacc,
        .dstStageMask = dst, .dstAccessMask = dacc, .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, nslots },
    };
    VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                            .pImageMemoryBarriers = &b };
    vkCmdPipelineBarrier2(cb, &di);
}

/* write surface `s` (linear source `lin`) into guest memory */
static int store_surface(r600vk *rv, const r600vk_surface *s, const uint8_t *lin, uint32_t lin_pitch,
                         uint8_t field)
{
    uint64_t sz = r600_surface_size(&rv->cfg, s), vo, contig;
    bool tiled = s->array_mode == R600_ARRAY_1D_TILED_THIN1 || s->array_mode == R600_ARRAY_2D_TILED_THIN1;
    uint8_t *buf = calloc(1, sz + 64);
    uint8_t *tmp = NULL;
    int ret = 0;

    if (!buf) {
        return -ENOMEM;
    }
    if (field || tiled) {
        /* preserve whatever is already in the surface (other field, alignment padding) */
        if (!rv->host.read_gpu_mem || !rv->host.read_gpu_mem(rv->host.opaque, s->gpu_addr, buf, sz)) {
            memset(buf, 0, sz);
        }
    }
    if (field) {
        uint32_t bpp = s->bpp;

        tmp = malloc((size_t)lin_pitch * s->height + 64);
        if (!tmp) {
            free(buf);
            return -ENOMEM;
        }
        r600_surface_untile(&rv->cfg, s, buf, tmp, lin_pitch);
        for (uint32_t y = field == 2 ? 1 : 0; y < s->height; y += 2) {
            memcpy(tmp + (size_t)y * lin_pitch, lin + (size_t)y * lin_pitch, (size_t)s->width * bpp);
        }
        lin = tmp;
    }
    r600_surface_tile(&rv->cfg, s, buf, lin, lin_pitch);
    if (rv->host.gpu_to_vram && rv->host.vram &&
        rv->host.gpu_to_vram(rv->host.opaque, s->gpu_addr, &vo, &contig) && contig >= sz &&
        vo + sz <= rv->host.vram_size) {
        memcpy((uint8_t *)rv->host.vram + vo, buf, sz);
        r600vk_dirty(rv, s->gpu_addr, sz);
        if (rv->host.vram_written) {
            rv->host.vram_written(rv->host.opaque, vo, sz);
        }
    } else if (!rv->host.write_gpu_mem ||
               !rv->host.write_gpu_mem(rv->host.opaque, s->gpu_addr, buf, sz)) {
        ret = -EFAULT;
    } else {
        r600vk_dirty(rv, s->gpu_addr, sz);
    }
    free(tmp);
    free(buf);
    return ret;
}

int r600vk_video_decode_h264(r600vk_video *v, const r600_uvd_h264_pic *pic, r600_uvd_feedback *fb)
{
    r600vk *rv;
    int ret;

    memset(fb, 0, sizeof(*fb));
    if (!v || !pic) {
        fb->status = R600_UVD_ERR_UNSUPPORTED;
        return -EINVAL;
    }
    rv = v->rv;
    if (pic->seq.chroma_format_idc != 1 || pic->seq.bit_depth_luma_minus8 ||
        pic->seq.bit_depth_chroma_minus8 || pic->pps.num_slice_groups_minus1) {
        fb->status = R600_UVD_ERR_UNSUPPORTED;
        return -ENOTSUP;
    }
    if (!pic->num_slices || !pic->bitstream || !pic->bitstream_size ||
        pic->num_slices > R600_UVD_MAX_SLICES) {
        fb->status = R600_UVD_ERR_BITSTREAM;
        return -EINVAL;
    }
    if (pic->curr_dpb_idx >= VID_MAX_SLOTS || pic->num_refs > R600_UVD_MAX_REFS) {
        fb->status = R600_UVD_ERR_UNSUPPORTED;
        return -EINVAL;
    }

    /* (re)create the session when the stream geometry/profile changed */
    if (v->session && (pic->seq.width != v->coded_w || pic->seq.height != v->coded_h ||
                       (!pic->seq.frame_mbs_only_flag) != v->prof_interlaced ||
                       pic->seq.profile_idc == 0)) {
        if (!(pic->seq.width == v->coded_w && pic->seq.height == v->coded_h)) {
            drop_session(v);
        }
    }
    if (!v->session) {
        ret = create_session(v, pic);
        if (ret < 0) {
            drop_session(v);
            fb->status = ret == -ENOMEM ? R600_UVD_ERR_RESOURCE : R600_UVD_ERR_UNSUPPORTED;
            return ret;
        }
    }
    if (!v->have_params || memcmp(&v->last_seq, &pic->seq, sizeof(pic->seq)) ||
        memcmp(&v->last_pps, &pic->pps, sizeof(pic->pps))) {
        ret = build_params(v, pic);
        if (ret < 0) {
            fb->status = R600_UVD_ERR_UNSUPPORTED;
            return ret;
        }
    }
    uint32_t w = v->coded_w, h = v->coded_h;

    /* bitstream buffer */
    uint32_t bs_align = (uint32_t)v->caps.minBitstreamBufferSizeAlignment;
    uint64_t bs_need = align_up(pic->bitstream_size, bs_align ? bs_align : 1);
    if (bs_need > v->bs_size) {
        VkVideoProfileInfoKHR prof;
        VkVideoDecodeH264ProfileInfoKHR hp;
        VkVideoProfileListInfoKHR pl = { .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR,
                                         .profileCount = 1, .pProfiles = &prof };
        uint64_t ns = max_u32(bs_need, 1u << 20) * 2ull;

        fill_profile(&prof, &hp, v->prof_idc, v->prof_interlaced);
        free_host_buf(v, &v->bs_buf, &v->bs_mem, &v->bs_ptr);
        if (make_host_buf(v, ns, VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR, &pl, &v->bs_buf, &v->bs_mem,
                          &v->bs_ptr) < 0) {
            v->bs_size = 0;
            fb->status = R600_UVD_ERR_RESOURCE;
            return -ENOMEM;
        }
        v->bs_size = ns;
    }
    memcpy(v->bs_ptr, pic->bitstream, pic->bitstream_size);
    memset(v->bs_ptr + pic->bitstream_size, 0, bs_need - pic->bitstream_size);

    uint32_t offs[R600_UVD_MAX_SLICES];
    bool intra = true;
    for (uint32_t i = 0; i < pic->num_slices; i++) {
        if (pic->slices[i].offset >= pic->bitstream_size) {
            fb->status = R600_UVD_ERR_BITSTREAM;
            return -EINVAL;
        }
        offs[i] = pic->slices[i].offset;
        if (!slice_is_intra(pic->bitstream + offs[i], pic->bitstream_size - offs[i])) {
            intra = false;
        }
    }

    /* picture / reference descriptions */
    VkExtent2D ext = { w, h };
    StdVideoDecodeH264PictureInfo std_pic = {
        .flags = { .field_pic_flag = pic->field_pic, .is_intra = intra, .IdrPicFlag = pic->idr,
                   .bottom_field_flag = pic->bottom_field, .is_reference = pic->is_reference },
        .frame_num = pic->frame_num, .PicOrderCnt = { pic->curr_poc[0], pic->curr_poc[1] },
    };
    VkVideoDecodeH264PictureInfoKHR hpi = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR, .pStdPictureInfo = &std_pic,
        .sliceCount = pic->num_slices, .pSliceOffsets = offs };

    StdVideoDecodeH264ReferenceInfo std_ref[R600_UVD_MAX_REFS + 1];
    VkVideoDecodeH264DpbSlotInfoKHR dpb_info[R600_UVD_MAX_REFS + 1];
    VkVideoPictureResourceInfoKHR res[R600_UVD_MAX_REFS + 1];
    VkVideoReferenceSlotInfoKHR slots[R600_UVD_MAX_REFS + 1], begin_slots[R600_UVD_MAX_REFS + 2];
    uint32_t nref = 0, nbegin = 0;
    bool curr_is_ref = false;

    for (uint32_t i = 0; i < pic->num_refs; i++) {
        const r600_uvd_h264_ref *r = &pic->refs[i];

        if (!r->valid || r->dpb_idx >= v->nslots || !v->slot_active[r->dpb_idx]) {
            continue;
        }
        bool top = r->top_field_ref, bot = r->bottom_field_ref;
        if (!top && !bot) {
            top = bot = true;
        }
        std_ref[nref] = (StdVideoDecodeH264ReferenceInfo){
            .flags = { .top_field_flag = top && !bot, .bottom_field_flag = bot && !top,
                       .used_for_long_term_reference = r->long_term },
            .FrameNum = r->frame_num, .PicOrderCnt = { r->poc[0], r->poc[1] } };
        dpb_info[nref] = (VkVideoDecodeH264DpbSlotInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR, .pStdReferenceInfo = &std_ref[nref] };
        res[nref] = (VkVideoPictureResourceInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = ext,
            .baseArrayLayer = 0, .imageViewBinding = v->views[r->dpb_idx] };
        slots[nref] = (VkVideoReferenceSlotInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, .pNext = &dpb_info[nref],
            .slotIndex = r->dpb_idx, .pPictureResource = &res[nref] };
        if (r->dpb_idx == pic->curr_dpb_idx) {
            curr_is_ref = true;
        }
        nref++;
    }
    for (uint32_t i = 0; i < nref; i++) {
        begin_slots[nbegin++] = slots[i];
    }

    /* setup (current) slot */
    StdVideoDecodeH264ReferenceInfo cur_ref = {
        .flags = { .top_field_flag = pic->field_pic && !pic->bottom_field,
                   .bottom_field_flag = pic->field_pic && pic->bottom_field },
        .FrameNum = pic->frame_num, .PicOrderCnt = { pic->curr_poc[0], pic->curr_poc[1] } };
    VkVideoDecodeH264DpbSlotInfoKHR cur_dpb = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR, .pStdReferenceInfo = &cur_ref };
    VkVideoPictureResourceInfoKHR cur_res = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = ext,
        .imageViewBinding = v->views[pic->curr_dpb_idx] };
    VkVideoReferenceSlotInfoKHR setup = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, .pNext = &cur_dpb,
        .slotIndex = pic->curr_dpb_idx, .pPictureResource = &cur_res };
    if (!curr_is_ref) {
        begin_slots[nbegin] = setup;
        begin_slots[nbegin].slotIndex = -1;
        nbegin++;
    }

    VkVideoBeginCodingInfoKHR bci = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR, .videoSession = v->session,
        .videoSessionParameters = v->params, .referenceSlotCount = nbegin, .pReferenceSlots = begin_slots };
    VkVideoDecodeInfoKHR di = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, .pNext = &hpi, .srcBuffer = v->bs_buf,
        .srcBufferOffset = 0, .srcBufferRange = bs_need,
        .dstPictureResource = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
                                .codedExtent = ext, .imageViewBinding = v->views[pic->curr_dpb_idx] },
        .pSetupReferenceSlot = &setup, .referenceSlotCount = nref, .pReferenceSlots = nref ? slots : NULL };
    VkVideoEndCodingInfoKHR eci = { .sType = VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR };
    VkVideoCodingControlInfoKHR ctl = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
                                        .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };

    VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                     .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkResetCommandBuffer(v->cb, 0);
    vkBeginCommandBuffer(v->cb, &cbi);
    if (!v->img_init) {
        barrier(v->cb, v->img, v->nslots, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR,
                VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
                VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
        v->img_init = true;
    }
    v->CmdBeginVideoCoding(v->cb, &bci);
    if (!v->session_reset) {
        v->CmdControlVideoCoding(v->cb, &ctl);
        v->session_reset = true;
    }
    v->CmdDecodeVideo(v->cb, &di);
    v->CmdEndVideoCoding(v->cb, &eci);

    /* copy the decoded layer out (both planes) */
    VkImageMemoryBarrier2 tb = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
        .srcAccessMask = VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR,
        .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = v->img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, pic->curr_dpb_idx, 1 } };
    VkDependencyInfo dep = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                             .pImageMemoryBarriers = &tb };
    vkCmdPipelineBarrier2(v->cb, &dep);
    VkBufferImageCopy cp[2] = {
        { .bufferOffset = 0, .bufferRowLength = w, .bufferImageHeight = h,
          .imageSubresource = { VK_IMAGE_ASPECT_PLANE_0_BIT, 0, pic->curr_dpb_idx, 1 },
          .imageExtent = { w, h, 1 } },
        { .bufferOffset = (uint64_t)w * h, .bufferRowLength = w / 2, .bufferImageHeight = h / 2,
          .imageSubresource = { VK_IMAGE_ASPECT_PLANE_1_BIT, 0, pic->curr_dpb_idx, 1 },
          .imageExtent = { w / 2, h / 2, 1 } },
    };
    vkCmdCopyImageToBuffer(v->cb, v->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v->rb_buf, 2, cp);
    tb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    tb.srcAccessMask = 0;
    tb.dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
    tb.dstAccessMask = VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
    tb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    tb.newLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
    vkCmdPipelineBarrier2(v->cb, &dep);
    VkMemoryBarrier2 hb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT };
    VkDependencyInfo hdep = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                              .pMemoryBarriers = &hb };
    vkCmdPipelineBarrier2(v->cb, &hdep);
    vkEndCommandBuffer(v->cb);

    VkCommandBufferSubmitInfo csi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                      .commandBuffer = v->cb };
    VkSubmitInfo2 si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1,
                         .pCommandBufferInfos = &csi };
    vkResetFences(v->dev, 1, &v->fence);
    VkResult vr = vkQueueSubmit2(v->queue, 1, &si, v->fence);
    if (vr == VK_SUCCESS) {
        vr = vkWaitForFences(v->dev, 1, &v->fence, VK_TRUE, 5000000000ull);
    }
    if (vr != VK_SUCCESS) {
        vlog(rv, 0, "decode submit/wait failed (%d)", vr);
        fb->status = vr == VK_ERROR_DEVICE_LOST ? R600_UVD_ERR_RESOURCE : R600_UVD_ERR_BITSTREAM;
        return -EIO;
    }
    v->slot_active[pic->curr_dpb_idx] = true;

    /* NV12 -> guest */
    const r600_uvd_target *t = &pic->target;
    r600vk_surface sl = { .gpu_addr = t->gpu_addr_luma, .width = w, .height = h,
                          .pitch_px = t->pitch_luma ? t->pitch_luma : w, .bpp = 1,
                          .array_mode = t->array_mode };
    r600vk_surface sc = { .gpu_addr = t->gpu_addr_chroma, .width = w / 2, .height = h / 2,
                          .pitch_px = t->pitch_chroma ? t->pitch_chroma : w / 2, .bpp = 2,
                          .array_mode = t->array_mode };
    ret = store_surface(rv, &sl, v->rb_ptr, w, t->field);
    if (ret == 0) {
        ret = store_surface(rv, &sc, v->rb_ptr + (size_t)w * h, w, t->field);
    }
    if (ret < 0) {
        vlog(rv, 0, "writing decoded picture to guest memory failed (%d)", ret);
        fb->status = R600_UVD_ERR_RESOURCE;
        return ret;
    }
    fb->status = R600_UVD_OK;
    fb->decoded_mbs = (w / 16) * (h / 16);
    fb->bytes_consumed = pic->bitstream_size;
    return 0;
}
