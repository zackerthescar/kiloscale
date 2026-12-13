#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "vkrun.h"

struct vkrun {
    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue q;
    uint32_t qf;
    VkCommandPool pool;
    VkPhysicalDeviceMemoryProperties mp;
    char name[256];
    struct { VkBuffer b; VkDeviceMemory m; } allocs[4096];
    unsigned nallocs;
};

#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "vkrun: %s failed: %d (%s:%d)\n", #x, r_, __FILE__, __LINE__); return 0; } } while (0)
#define CKI(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "vkrun: %s failed: %d (%s:%d)\n", #x, r_, __FILE__, __LINE__); return -1; } } while (0)

const char *vkrun_device_name(vkrun *v) { return v->name; }

static int find_mem(vkrun *v, uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;
    for (i = 0; i < v->mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (v->mp.memoryTypes[i].propertyFlags & want) == want) return i;
    }
    return -1;
}

vkrun *vkrun_create(void)
{
    vkrun *v = calloc(1, sizeof(*v));
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "r600isa-test", 1, "none", 1, VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai };
    uint32_t n = 0, i, nq;
    VkPhysicalDevice pds[8];
    int best = -1;
    VkQueueFamilyProperties qp[16];
    float prio = 1.0f;

    if (vkCreateInstance(&ici, NULL, &v->inst) != VK_SUCCESS) { free(v); return NULL; }
    vkEnumeratePhysicalDevices(v->inst, &n, NULL);
    if (n > 8) n = 8;
    if (!n) { free(v); return NULL; }
    vkEnumeratePhysicalDevices(v->inst, &n, pds);
    for (i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pds[i], &p);
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        if (best < 0 || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            best = i;
            snprintf(v->name, sizeof(v->name), "%s", p.deviceName);
        }
    }
    if (best < 0) { free(v); return NULL; }
    v->pd = pds[best];
    vkGetPhysicalDeviceMemoryProperties(v->pd, &v->mp);
    nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(v->pd, &nq, qp);
    for (i = 0; i < nq; i++) if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { v->qf = i; break; }
    {
        VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
        VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13 };
        VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12 };
        VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, v->qf, 1, &prio };
        VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci };
        VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                        VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0 };

        vkGetPhysicalDeviceFeatures2(v->pd, &f2);
        if (!f12.bufferDeviceAddress || !f13.dynamicRendering || !f13.synchronization2 || !f2.features.shaderInt64 ||
            !f13.shaderDemoteToHelperInvocation) {
            fprintf(stderr, "vkrun: missing features on %s\n", v->name);
            free(v);
            return NULL;
        }
        { VkBool32 vps = f2.features.vertexPipelineStoresAndAtomics, gsf = f2.features.geometryShader;
          memset(&f2.features, 0, sizeof(f2.features));
          f2.features.vertexPipelineStoresAndAtomics = vps;
          f2.features.geometryShader = gsf; }
        f2.features.shaderInt64 = VK_TRUE;
        memset(&f12, 0, sizeof(f12));
        f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        f12.pNext = &f13;
        f12.bufferDeviceAddress = VK_TRUE;
        f2.pNext = &f12;
        memset(&f13, 0, sizeof(f13));
        f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        f13.dynamicRendering = f13.synchronization2 = f13.shaderDemoteToHelperInvocation = VK_TRUE;
        if (vkCreateDevice(v->pd, &dci, NULL, &v->dev) != VK_SUCCESS) { free(v); return NULL; }
        vkGetDeviceQueue(v->dev, v->qf, 0, &v->q);
        cpi.queueFamilyIndex = v->qf;
        if (vkCreateCommandPool(v->dev, &cpi, NULL, &v->pool) != VK_SUCCESS) { free(v); return NULL; }
    }
    return v;
}

void vkrun_destroy(vkrun *v)
{
    unsigned i;
    if (!v) return;
    vkDeviceWaitIdle(v->dev);
    for (i = 0; i < v->nallocs; i++) { vkDestroyBuffer(v->dev, v->allocs[i].b, NULL); vkFreeMemory(v->dev, v->allocs[i].m, NULL); }
    vkDestroyCommandPool(v->dev, v->pool, NULL);
    vkDestroyDevice(v->dev, NULL);
    vkDestroyInstance(v->inst, NULL);
    free(v);
}

static int make_buffer(vkrun *v, size_t size, VkBufferUsageFlags usage, VkBuffer *b, VkDeviceMemory *m, void **ptr)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE };
    VkMemoryRequirements mr;
    VkMemoryAllocateFlagsInfo fi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
    VkMemoryAllocateInfo mi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi };
    int mt;

    CKI(vkCreateBuffer(v->dev, &bi, NULL, b));
    vkGetBufferMemoryRequirements(v->dev, *b, &mr);
    mt = find_mem(v, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0) return -1;
    mi.allocationSize = mr.size;
    mi.memoryTypeIndex = mt;
    CKI(vkAllocateMemory(v->dev, &mi, NULL, m));
    CKI(vkBindBufferMemory(v->dev, *b, *m, 0));
    CKI(vkMapMemory(v->dev, *m, 0, VK_WHOLE_SIZE, 0, ptr));
    return 0;
}

uint64_t vkrun_alloc(vkrun *v, size_t size, void **ptr)
{
    VkBufferDeviceAddressInfo ai = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };

    if (v->nallocs >= 4096) return 0;
    if (make_buffer(v, size, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                    &v->allocs[v->nallocs].b, &v->allocs[v->nallocs].m, ptr)) return 0;
    memset(*ptr, 0, size);
    ai.buffer = v->allocs[v->nallocs].b;
    return vkGetBufferDeviceAddress(v->dev, &ai) + 0 * v->nallocs++;
}

static void barrier_img_ex(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 s0,
                           VkAccessFlags2 a0, VkPipelineStageFlags2 s1, VkAccessFlags2 a1, unsigned levels, unsigned layers,
                           VkImageAspectFlags aspect)
{
    VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, s0, a0, s1, a1, from, to,
                                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                                { aspect, 0, levels, 0, layers } };
    VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 0, NULL, 0, NULL, 1, &b };
    vkCmdPipelineBarrier2(cb, &di);
}

static void barrier_img(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 s0,
                        VkAccessFlags2 a0, VkPipelineStageFlags2 s1, VkAccessFlags2 a1)
{
    barrier_img_ex(cb, img, from, to, s0, a0, s1, a1, 1, 1, VK_IMAGE_ASPECT_COLOR_BIT);
}

static unsigned tex_layers(const vkrun_tex *t)
{
    return t->kind == VKT_CUBE ? 6 : (t->kind == VKT_2D_ARRAY || t->kind == VKT_1D_ARRAY) ? t->depth : 1;
}
static unsigned tex_slices(const vkrun_tex *t)    /* slices per level in the data layout */
{
    return t->kind == VKT_3D ? 0 : tex_layers(t);
}

static int make_tex_image(vkrun *v, const vkrun_tex *t, VkImage *img, VkDeviceMemory *mem, VkImageView *view)
{
    unsigned layers = tex_layers(t), levels = t->levels ? t->levels : 1;
    bool one_d = t->kind == VKT_1D || t->kind == VKT_1D_ARRAY;
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL,
                             t->kind == VKT_CUBE ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                             t->kind == VKT_3D ? VK_IMAGE_TYPE_3D : one_d ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
                             t->is_depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT, { t->w, one_d ? 1 : t->h, t->kind == VKT_3D ? t->depth : 1 },
                             levels, layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
                             VK_IMAGE_LAYOUT_UNDEFINED };
    static const VkImageViewType vt[] = { VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_3D, VK_IMAGE_VIEW_TYPE_CUBE,
                                          VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D_ARRAY };
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo mi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, 0, vt[t->kind],
                                 t->is_depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT, { 0 },
                                 { t->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers } };
    int mt;

    CKI(vkCreateImage(v->dev, &ii, NULL, img));
    vkGetImageMemoryRequirements(v->dev, *img, &mr);
    mt = find_mem(v, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    mi.allocationSize = mr.size;
    mi.memoryTypeIndex = mt < 0 ? 0 : mt;
    CKI(vkAllocateMemory(v->dev, &mi, NULL, mem));
    CKI(vkBindImageMemory(v->dev, *img, *mem, 0));
    vi.image = *img;
    CKI(vkCreateImageView(v->dev, &vi, NULL, view));
    return 0;
}

static size_t tex_bytes(const vkrun_tex *t)
{
    unsigned l, levels = t->levels ? t->levels : 1;
    size_t total = 0;
    bool one_d = t->kind == VKT_1D || t->kind == VKT_1D_ARRAY;
    for (l = 0; l < levels; l++) {
        unsigned w = t->w >> l ? t->w >> l : 1, h = one_d ? 1 : (t->h >> l ? t->h >> l : 1);
        unsigned d = t->kind == VKT_3D ? (t->depth >> l ? t->depth >> l : 1) : tex_layers(t);
        total += (size_t)w * h * d * (t->is_depth ? 4 : 16);
    }
    return total;
}

static int make_image(vkrun *v, unsigned w, unsigned h, VkImageUsageFlags usage, VkImage *img, VkDeviceMemory *mem,
                      VkImageView *view)
{
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R32G32B32A32_SFLOAT,
                             { w, h, 1 }, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, usage,
                             VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo mi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, 0, VK_IMAGE_VIEW_TYPE_2D,
                                 VK_FORMAT_R32G32B32A32_SFLOAT, { 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    int mt;

    CKI(vkCreateImage(v->dev, &ii, NULL, img));
    vkGetImageMemoryRequirements(v->dev, *img, &mr);
    mt = find_mem(v, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    mi.allocationSize = mr.size;
    mi.memoryTypeIndex = mt < 0 ? 0 : mt;
    CKI(vkAllocateMemory(v->dev, &mi, NULL, mem));
    CKI(vkBindImageMemory(v->dev, *img, *mem, 0));
    vi.image = *img;
    CKI(vkCreateImageView(v->dev, &vi, NULL, view));
    return 0;
}

int vkrun_draw(vkrun *v, vkrun_job *d)
{
    VkDevice dev = v->dev;
    VkShaderModule vsm, psm, gsm = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkDescriptorPool dpool;
    VkDescriptorSet dset;
    VkSampler samp;
    VkImage rt[4], timg[8];
    VkDeviceMemory rtm[4], timgm[8];
    VkImageView rtv[4], tv[8];
    VkBuffer rbuf, stage;
    VkDeviceMemory rbufm, stagem;
    void *rptr, *sptr;
    VkCommandBuffer cb;
    VkFence fence;
    VkDescriptorSetLayoutBinding lb[64];
    VkWriteDescriptorSet wr[64];
    VkDescriptorImageInfo dii[64];
    unsigned i, nrt = d->nrt ? d->nrt : 1, w = d->width, h = d->height, nb = d->nbinds;
    uint64_t di_addr;
    void *dip;
    size_t rt_bytes = (size_t)w * h * 16;
    unsigned ntex = d->ntex > 8 ? 8 : d->ntex;

    {
        VkShaderModuleCreateInfo si = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, d->nvs * 4, d->vs };
        CKI(vkCreateShaderModule(dev, &si, NULL, &vsm));
        si.codeSize = d->nps * 4;
        si.pCode = d->ps;
        CKI(vkCreateShaderModule(dev, &si, NULL, &psm));
        if (d->gs) {
            si.codeSize = d->ngs * 4;
            si.pCode = d->gs;
            CKI(vkCreateShaderModule(dev, &si, NULL, &gsm));
        }
    }
    di_addr = vkrun_alloc(v, sizeof(r600_drawinfo), &dip);
    if (!di_addr) return -1;
    memcpy(dip, d->di, sizeof(r600_drawinfo));

    for (i = 0; i < nb; i++) {
        lb[i].binding = d->binds[i].binding;
        lb[i].descriptorType = d->binds[i].kind == R600ISA_BIND_TEXTURE ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
        lb[i].descriptorCount = 1;
        lb[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_GEOMETRY_BIT;
        lb[i].pImmutableSamplers = NULL;
    }
    {
        VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, nb, lb };
        VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_GEOMETRY_BIT, 0, 8 };
        VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr };
        CKI(vkCreateDescriptorSetLayout(dev, &li, NULL, &dsl));
        CKI(vkCreatePipelineLayout(dev, &pli, NULL, &pl));
    }
    {
        VkPipelineShaderStageCreateInfo st[3] = {
            { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vsm, "main" },
            { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, psm, "main" },
            { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_GEOMETRY_BIT, gsm, "main" } };
        VkPipelineVertexInputStateCreateInfo vin = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
        VkViewport vp = { 0, 0, w, h, 0, 1 };
        VkRect2D sc = { { 0, 0 }, { w, h } };
        VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc };
        VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0,
                                                      0, 0, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, 0, 0, 0, 0, 1.0f };
        VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT };
        VkPipelineColorBlendAttachmentState cba[4];
        VkPipelineColorBlendStateCreateInfo cbs = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, nrt, cba };
        VkFormat fmts[4] = { VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT };
        VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, nrt, fmts };
        VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri, 0, d->gs ? 3 : 2, st, &vin, &ia, NULL, &vps, &rs, &ms,
                                            NULL, &cbs, NULL, pl };
        for (i = 0; i < 4; i++) { memset(&cba[i], 0, sizeof(cba[i])); cba[i].colorWriteMask = 0xf; }
        CKI(vkCreateGraphicsPipelines(dev, NULL, 1, &gp, NULL, &pipe));
    }
    {
        VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, NULL, 0, VK_FILTER_NEAREST, VK_FILTER_NEAREST,
                                   VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                   VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
        VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64 }, { VK_DESCRIPTOR_TYPE_SAMPLER, 64 } };
        VkDescriptorPoolCreateInfo pi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 2, ps };
        VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, 0, 1, &dsl };
        si.maxLod = 8;
        si.compareEnable = d->compare_sampler;
        si.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        CKI(vkCreateSampler(dev, &si, NULL, &samp));
        CKI(vkCreateDescriptorPool(dev, &pi, NULL, &dpool));
        ai.descriptorPool = dpool;
        CKI(vkAllocateDescriptorSets(dev, &ai, &dset));
    }
    for (i = 0; i < nrt; i++) {
        if (make_image(v, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &rt[i], &rtm[i], &rtv[i])) return -1;
    }
    CKI(make_buffer(v, rt_bytes * nrt, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &rbuf, &rbufm, &rptr));
    for (i = 0; i < ntex; i++) {
        if (make_tex_image(v, &d->tex[i], &timg[i], &timgm[i], &tv[i])) return -1;
    }
    {
        size_t total = 0, off = 0;
        for (i = 0; i < ntex; i++) total += tex_bytes(&d->tex[i]);
        CKI(make_buffer(v, total ? total : 16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &stage, &stagem, &sptr));
        for (i = 0; i < ntex; i++) {
            size_t sz = tex_bytes(&d->tex[i]);
            memcpy((char *)sptr + off, d->tex[i].rgba, sz);
            off += sz;
        }
    }
    for (i = 0; i < nb; i++) {
        memset(&wr[i], 0, sizeof(wr[i]));
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = dset;
        wr[i].dstBinding = d->binds[i].binding;
        wr[i].descriptorCount = 1;
        memset(&dii[i], 0, sizeof(dii[i]));
        if (d->binds[i].kind == R600ISA_BIND_TEXTURE) {
            unsigned slot = d->binds[i].hw_slot;
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            if (slot >= ntex) { fprintf(stderr, "vkrun: no texture for slot %u\n", slot); return -1; }
            dii[i].imageView = tv[slot];
            dii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        } else {
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            dii[i].sampler = samp;
        }
        wr[i].pImageInfo = &dii[i];
    }
    if (nb) vkUpdateDescriptorSets(dev, nb, wr, 0, NULL);
    {
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, v->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkRenderingAttachmentInfo ca[4];
        VkRenderingInfo rinfo = { VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, { { 0, 0 }, { w, h } }, 1, 0, nrt, ca };
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        VkViewport vp = { 0, 0, w, h, 0, 1 };
        VkRect2D sc = { { 0, 0 }, { w, h } };
        size_t off = 0;

        CKI(vkAllocateCommandBuffers(dev, &ai, &cb));
        CKI(vkBeginCommandBuffer(cb, &bi));
        for (i = 0; i < ntex; i++) {
            const vkrun_tex *t = &d->tex[i];
            unsigned l, levels = t->levels ? t->levels : 1, layers = tex_layers(t);
            bool one_d = t->kind == VKT_1D || t->kind == VKT_1D_ARRAY;
            VkBufferImageCopy bcs[16];

            barrier_img_ex(cb, timg[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           levels, layers, t->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
            for (l = 0; l < levels && l < 16; l++) {
                unsigned lw = t->w >> l ? t->w >> l : 1, lh = one_d ? 1 : (t->h >> l ? t->h >> l : 1);
                unsigned ld = t->kind == VKT_3D ? (t->depth >> l ? t->depth >> l : 1) : 1;
                VkBufferImageCopy bc = { off, 0, 0, { t->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, l, 0, layers }, { 0, 0, 0 }, { lw, lh, ld } };
                bcs[l] = bc;
                off += (size_t)lw * lh * (t->kind == VKT_3D ? ld : layers) * (t->is_depth ? 4 : 16);
            }
            vkCmdCopyBufferToImage(cb, stage, timg[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels, bcs);
            barrier_img_ex(cb, timg[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                           VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, levels, layers,
                           t->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
        }
        for (i = 0; i < nrt; i++) {
            barrier_img(cb, rt[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            memset(&ca[i], 0, sizeof(ca[i]));
            ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            ca[i].imageView = rtv[i];
            ca[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        }
        vkCmdBeginRendering(cb, &rinfo);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        (void)vp; (void)sc;
        if (nb) vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &dset, 0, NULL);
        vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_GEOMETRY_BIT, 0, 8, &di_addr);
        vkCmdDraw(cb, d->nvertices ? d->nvertices : 3, 1, 0, 0);
        vkCmdEndRendering(cb);
        for (i = 0; i < nrt; i++) {
            VkBufferImageCopy bc = { rt_bytes * i, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 }, { w, h, 1 } };
            barrier_img(cb, rt[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            vkCmdCopyImageToBuffer(cb, rt[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &bc);
        }
        CKI(vkEndCommandBuffer(cb));
        CKI(vkCreateFence(dev, &fi, NULL, &fence));
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        CKI(vkQueueSubmit(v->q, 1, &si, fence));
        CKI(vkWaitForFences(dev, 1, &fence, VK_TRUE, 20ull * 1000000000ull));
    }
    memcpy(d->out, rptr, rt_bytes * nrt);
    vkDeviceWaitIdle(dev);
    vkDestroyFence(dev, fence, NULL);
    vkDestroyPipeline(dev, pipe, NULL);
    vkDestroyPipelineLayout(dev, pl, NULL);
    vkDestroyDescriptorPool(dev, dpool, NULL);
    vkDestroyDescriptorSetLayout(dev, dsl, NULL);
    vkDestroySampler(dev, samp, NULL);
    vkDestroyShaderModule(dev, vsm, NULL);
    vkDestroyShaderModule(dev, psm, NULL);
    if (gsm) vkDestroyShaderModule(dev, gsm, NULL);
    return 0;
}
