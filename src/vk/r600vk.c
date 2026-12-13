/*
 * r600vk core: Vulkan instance/device bring-up and guest VRAM import.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <inttypes.h>
#include <vulkan/vulkan.h>
#include "r600vk.h"

struct r600vk {
    r600vk_host_iface host;
    r600vk_config cfg;
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    uint32_t qfam;
    VkQueue queue;
    char device_name[256];
    uint32_t api_version;
    bool has_hostmem;
    /* VRAM */
    bool vram_imported;
    VkBuffer vram_buf;
    VkDeviceMemory vram_mem;
    VkDeviceAddress vram_addr;
    uint64_t hostmem_align;
};

static void rv_log(r600vk *rv, int level, const char *fmt, ...)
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

static bool has_ext(const VkExtensionProperties *p, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++) {
        if (!strcmp(p[i].extensionName, name)) {
            return true;
        }
    }
    return false;
}

static int find_memtype(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits,
                        VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    return -1;
}

static bool import_vram(r600vk *rv)
{
    PFN_vkGetMemoryHostPointerPropertiesEXT get_props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)
        vkGetDeviceProcAddr(rv->dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkPhysicalDeviceMemoryProperties mp;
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
        rv_log(rv, 1, "vram %p/%#" PRIx64 " not aligned to %#" PRIx64 ", mirror path needed",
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
        rv_log(rv, 1, "vram buffer creation failed");
        return false;
    }
    vkGetBufferMemoryRequirements(rv->dev, rv->vram_buf, &req);
    vkGetPhysicalDeviceMemoryProperties(rv->phys, &mp);
    mt = find_memtype(&mp, req.memoryTypeBits & hp.memoryTypeBits, 0);
    if (mt < 0) {
        rv_log(rv, 1, "no memory type for imported vram");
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
        if (rv->cfg.device_index >= 0) {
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
        VkPhysicalDeviceProperties p;

        rv->phys = devs[best];
        vkGetPhysicalDeviceProperties(rv->phys, &p);
        snprintf(rv->device_name, sizeof(rv->device_name), "%s", p.deviceName);
        rv->api_version = p.apiVersion;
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
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                 .pApplicationInfo = &app };
    uint32_t next = 0, nq = 0;
    VkExtensionProperties *exts = NULL;
    VkQueueFamilyProperties *qf = NULL;
    const char *dext[8];
    uint32_t ndext = 0;

    if (!rv) {
        return NULL;
    }
    rv->host = *host;
    if (cfg) {
        rv->cfg = *cfg;
    } else {
        rv->cfg.device_index = -1;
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
        }
    }
    if (vkCreateInstance(&ici, NULL, &rv->inst) != VK_SUCCESS) {
        rv_log(rv, 0, "vkCreateInstance failed");
        goto err;
    }
    if (!pick_device(rv)) {
        rv_log(rv, 0, "no Vulkan 1.3 device");
        goto err;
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

    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .bufferDeviceAddress = VK_TRUE, .descriptorIndexing = VK_TRUE,
        .scalarBlockLayout = VK_TRUE, .shaderInt8 = VK_TRUE,
        .storageBuffer8BitAccess = VK_TRUE, .uniformAndStorageBuffer8BitAccess = VK_TRUE,
        .runtimeDescriptorArray = VK_TRUE, .samplerMirrorClampToEdge = VK_TRUE,
        .timelineSemaphore = VK_TRUE, .vulkanMemoryModel = VK_TRUE,
        .vulkanMemoryModelDeviceScope = VK_TRUE,
    };
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &f12,
        .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE, .maintenance4 = VK_TRUE,
    };
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13,
        .features = { .shaderInt64 = VK_TRUE, .shaderInt16 = VK_TRUE, .independentBlend = VK_TRUE,
                      .fragmentStoresAndAtomics = VK_TRUE, .geometryShader = VK_TRUE,
                      .depthClamp = VK_TRUE, .fillModeNonSolid = VK_TRUE,
                      .wideLines = VK_TRUE, .largePoints = VK_TRUE, .dualSrcBlend = VK_TRUE,
                      .logicOp = VK_TRUE, .samplerAnisotropy = VK_TRUE,
                      .shaderStorageImageWriteWithoutFormat = VK_TRUE,
                      .shaderStorageImageReadWithoutFormat = VK_TRUE,
                      .textureCompressionBC = VK_TRUE },
    };
    float prio = 1.0f;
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

    if (!import_vram(rv)) {
        rv_log(rv, 1, "VRAM not imported (mirror path)");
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
        if (rv->vram_buf) {
            vkDestroyBuffer(rv->dev, rv->vram_buf, NULL);
        }
        if (rv->vram_mem) {
            vkFreeMemory(rv->dev, rv->vram_mem, NULL);
        }
        vkDestroyDevice(rv->dev, NULL);
    }
    if (rv->inst) {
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
