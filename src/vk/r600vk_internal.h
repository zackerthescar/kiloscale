/*
 * r600vk internals.  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef R600VK_INTERNAL_H
#define R600VK_INTERNAL_H

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "r600vk.h"
#include "r600isa.h"
#include "r600_drawinfo.h"

#define RV_MAX_SURFS      192
#define RV_MAX_PIPES      256
#define RV_MAX_SHADERS    256
#define RV_MAX_SAMPLERS   128
#define RV_UPLOAD_SIZE    (32u << 20)

#define CK_VK(rv, x) ({ VkResult r__ = (x); \
        if (r__ != VK_SUCCESS) { \
            rv_log(rv, 0, "%s failed: %d (%s:%d)", #x, r__, __FILE__, __LINE__); \
        } \
        r__; })

/* Register access helpers on an r600_draw snapshot */
#define DCTX(d, reg)  ((d)->context[((reg) - R600_CONTEXT_REG_BASE) / 4])
#define DCFG(d, reg)  ((d)->config[((reg) - R600_CONFIG_REG_BASE) / 4])
#define FLD(v, shift, width) (((v) >> (shift)) & ((1u << (width)) - 1u))

typedef enum rv_pack {
    RV_PACK_RAW = 0,        /* image bytes == surface bytes */
    RV_PACK_D24S8,          /* hw 8_24 (S in top byte) <-> VK_FORMAT_D24_UNORM_S8_UINT, 2 planes */
} rv_pack;

typedef struct rv_surf_key {
    uint64_t off;           /* byte offset in VRAM */
    uint32_t w, h, pitch_px, bpp, array_mode, flags;
    uint32_t vkfmt, pack;
    uint32_t swz[4];        /* VkComponentSwizzle for the image view */
} rv_surf_key;

typedef struct rv_surf {
    bool used;
    rv_surf_key key;
    uint64_t size;          /* bytes of VRAM covered */
    uint64_t gart_addr;     /* != 0: backed by guest memory at this GPU VA (key.off is a pseudo offset) */
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    VkImageAspectFlags aspect;
    bool valid;             /* image reflects VRAM */
    bool gpu_dirty;         /* image newer than VRAM */
    uint64_t stamp;
} rv_surf;

typedef struct rv_shader {
    bool used;
    uint64_t id;
    int stage;
    uint64_t keyhash;
    r600isa_key key;
    uint64_t addr, fs_addr, copy_addr;
    /* everything the translator read, to validate the entry */
    struct rv_read { uint32_t prog; uint32_t off, ndw; uint32_t *data; } *reads;
    uint32_t nreads;
    VkShaderModule module;
    r600isa_output out;
    uint64_t stamp;
} rv_shader;

typedef struct rv_pipe_key {
    uint32_t topology;
    uint32_t use_gs;
    uint32_t discard;               /* rasterizer discard (stream-out only draw) */
    uint64_t vs_id, ps_id, gs_id;   /* unique shader ids */
    uint32_t nrt;
    uint32_t rt_fmt[8];
    uint32_t rt_mask[8];
    uint32_t depth_fmt;
    uint32_t blend[8][2];           /* [0]=enable|color words, [1]=alpha words */
    uint32_t blend_en[8];
    uint32_t logic_op;
    uint32_t cull, front_cw, poly_mode;
    uint32_t depth_ctl;             /* DB_DEPTH_CONTROL */
    uint32_t stencil_masks[2];
    uint32_t depth_clamp, depth_bias_en;
    uint32_t line_width_x16;
} rv_pipe_key;

typedef struct rv_pipe {
    bool used;
    rv_pipe_key key;
    VkPipeline pipe;
    VkPipelineLayout layout;
    VkDescriptorSetLayout dsl;
    uint64_t stamp;
} rv_pipe;

typedef struct rv_sampler {
    bool used;
    uint32_t words[3];
    uint32_t compare;
    VkSampler samp;
} rv_sampler;

struct r600vk {
    r600vk_host_iface host;
    r600vk_config cfg;
    VkInstance inst;
    VkDebugUtilsMessengerEXT dbg;
    VkPhysicalDevice phys;
    VkPhysicalDeviceMemoryProperties memprops;
    VkPhysicalDeviceProperties props;
    VkDevice dev;
    uint32_t qfam;
    VkQueue queue;
    char device_name[256];
    uint32_t api_version;
    bool has_hostmem;
    bool has_d24s8;
    bool denorm_ftz;        /* shaderDenormFlushToZeroFloat32 */
    uint64_t hostmem_align;
    /* VRAM */
    bool vram_imported;
    VkBuffer vram_buf;
    VkDeviceMemory vram_mem;
    VkDeviceAddress vram_addr;
    /* submission */
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    bool cb_open;
    /* host-visible arenas */
    VkBuffer up_buf;
    VkDeviceMemory up_mem;
    uint8_t *up_ptr;
    VkDeviceAddress up_addr;
    uint64_t up_off;
    VkBuffer st_buf;
    VkDeviceMemory st_mem;
    uint8_t *st_ptr;
    uint64_t st_size;
    bool st_coherent;
    /* descriptors */
    VkDescriptorPool dpool;
    /* caches */
    rv_surf surfs[RV_MAX_SURFS];
    rv_shader shaders[RV_MAX_SHADERS];
    rv_pipe pipes[RV_MAX_PIPES];
    rv_sampler samplers[RV_MAX_SAMPLERS];
    VkShaderModule rect_gs;
    uint64_t stamp;
    uint64_t gen;
    uint64_t point;
    bool trace;
    const char *dump_dir;
    const char *capture_dir;
    uint32_t capture_count, capture_max, capture_lo, capture_hi;
    uint64_t draw_seq;
    uint32_t dump_max, dump_count;
    /* stats */
    uint64_t n_draws, n_uploads, n_writebacks, n_pipes, n_shaders;
};

void rv_log(r600vk *rv, int level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int rv_find_memtype(r600vk *rv, uint32_t bits, VkMemoryPropertyFlags want);
int rv_make_host_buffer(r600vk *rv, uint64_t size, VkBufferUsageFlags usage, VkBuffer *b,
                        VkDeviceMemory *m, void **ptr, bool cached, bool *coherent);
void rv_staging_flush(r600vk *rv);       /* make CPU writes to staging visible to the GPU (non-coherent types) */
void rv_staging_invalidate(r600vk *rv);  /* make GPU writes visible to CPU reads */
int rv_cmd_begin(r600vk *rv);
int rv_cmd_submit(r600vk *rv);
bool rv_vram_off(r600vk *rv, uint64_t gpu_addr, uint64_t *off, uint64_t *contig);
void rv_barrier_all(r600vk *rv);

/* surfaces (r600vk_surf.c) */
typedef struct rv_surf_req {
    rv_surf_key key;
    bool for_write;
    bool no_upload;         /* contents will be fully overwritten */
    const uint8_t *src_override;  /* explicit backing bytes (tests), else NULL */
    uint64_t gart_addr;     /* surface lives in GART/system memory at this GPU VA (key.off = vram_size + addr) */
} rv_surf_req;
rv_surf *rv_surf_acquire(r600vk *rv, const rv_surf_req *req);
int rv_surf_writeback(r600vk *rv, rv_surf *s);
void rv_flush_range(r600vk *rv, uint64_t off, uint64_t len);
void rv_invalidate_range(r600vk *rv, uint64_t off, uint64_t len);
void rv_surf_free(r600vk *rv, rv_surf *s);
void rv_surfs_destroy(r600vk *rv);
uint64_t rv_surf_bytes(const r600vk *rv, const rv_surf_key *k);
int rv_staging_reserve(r600vk *rv, uint64_t size);

/* formats (r600vk_fmt.c) */
typedef struct rv_fmt { VkFormat vk; uint32_t bpp; uint32_t pack; } rv_fmt;
bool rv_color_format(uint32_t hw_fmt, uint32_t number_type, uint32_t comp_swap, rv_fmt *out);
bool rv_tex_format(uint32_t hw_fmt, uint32_t num_format, uint32_t comp_signed, bool srgb, rv_fmt *out);
bool rv_depth_format(r600vk *rv, uint32_t hw_fmt, rv_fmt *out);

/* upload ring */
bool rv_read_gpu(r600vk *rv, uint64_t gpu_addr, void *dst, uint64_t len);
uint64_t rv_up_alloc(r600vk *rv, uint64_t size, uint64_t align, void **ptr);

/* draw (r600vk_draw.c) */
void rv_draw_destroy(r600vk *rv);

#endif
