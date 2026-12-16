/*
 * r600vk internals.  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef R600VK_INTERNAL_H
#define R600VK_INTERNAL_H

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>
#include "r600vk.h"
#include "r600isa.h"
#include "r600_drawinfo.h"

#define RV_SURF_UNBOUNDED (1u << 8)     /* surface key flag: extent guessed from scissor/viewport (guest declared 'unbounded') */
#define RV_MAX_SURFS      1024
#define RV_MAX_SURF_BYTES (192ull << 20)    /* one surface, as laid out in guest memory */
#define RV_MAX_IMG_BYTES  (2048ull << 20)   /* all cached images together */
#define RV_MAX_STAGING    (640ull << 20)
#define RV_MAX_PIPES      256
#define RV_MAX_SHADERS    256
#define RV_MAX_SAMPLERS   128
#define RV_UPLOAD_SIZE    (128u << 20)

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
    RV_PACK_Z24S8_TEX,      /* colour texture view of a Z24S8 depth surface: converted to R32G32_SFLOAT (z, s/255) */
    RV_PACK_D24S8,          /* hw 8_24 (S in top byte) <-> VK_FORMAT_D24_UNORM_S8_UINT, 2 planes */
} rv_pack;

enum { RV_PERM_NONE = 0, RV_PERM_ABGR, RV_PERM_ARGB };   /* 8888 memory byte order variants (CB comp swap) */

typedef struct rv_surf_key {
    uint64_t off;           /* byte offset in VRAM */
    uint32_t w, h, pitch_px, bpp, array_mode, flags;
    uint32_t vkfmt, pack;
    uint32_t slice;         /* render targets: array slice / 3D depth slice selected by CB_COLOR_VIEW */
    uint32_t levels;        /* mip levels (0/1 = base only) */
    uint32_t mip_delta;     /* byte offset of level 1 relative to the base (SQ_TEX_RESOURCE MIP_ADDRESS - BASE_ADDRESS) */
    uint32_t perm;          /* RV_PERM_*: byte permutation between memory and the canonical Vulkan layout */
    uint32_t layers;        /* 0/1 = single; arrays, cube (6) and 3D (depth) */
    uint32_t vtype;         /* 0 = 2D, else hardware SQ_TEX_DIM + 1 (1D=1, 3D=3, cube=4, 1D_ARRAY=5, 2D_ARRAY=6) */
    uint32_t swz[4];        /* VkComponentSwizzle for the image view */
    uint64_t tag;           /* identity of decoded (CPU-converted) sources: content fingerprint */
    uint64_t src_bytes;     /* decoded sources: bytes the source occupies in VRAM (dirty-range tracking) */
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
    uint64_t src_hash;      /* hash of the VRAM bytes at upload time */
    bool hashed;
    uint32_t dy0, dy1;      /* pixel rows [dy0,dy1) the GPU drew into since the last writeback (0,0 = unknown/all) */
    uint64_t wstamp;        /* sequence number of the last GPU write (alias ordering) */
    VkBuffer snap_buf;      /* GPU-side baseline (device-local) used by the compute tile-merge writeback */
    VkDeviceMemory snap_mem;
    VkDeviceAddress snap_addr;
    uint8_t *snap;          /* VRAM bytes when the image was last in sync (render targets): writeback merge baseline */
} rv_surf;

typedef struct rv_shader {
    bool used;
    uint64_t id;
    int stage;
    uint64_t keyhash, dump_hash;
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
    uint32_t prov_last;             /* PA_SU_SC_MODE_CNTL.PROVOKING_VTX_LAST */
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
    uint64_t st_size, st_off;        /* upload staging: bump allocator, reset when the batch is submitted */
    bool st_coherent;
    bool has_provoking;
    bool nocache, nohash, alias_reload;
    uint64_t stale_hits, wseq;
    bool stats, nomerge, nobatch, no_cliprect, clip_winoff, cap_clip, cap_fail;
    const char *dump_present;       /* R600VK_DUMP_PRESENT=dir: dump the target of every cliprected full-screen draw */
    uint32_t n_present_dumps, dump_present_max;
    uint64_t prof_ns[12], prof_t, cur_vmin;
    float cur_tex_vscale;
    uint64_t cur_vs_hash, cur_ps_hash;   /* .r6sd dump hashes of the shaders of the draw being set up (debug) */
    uint32_t cur_fbh;               /* framebuffer height of the draw being set up */
    uint64_t cur_vbound;            /* vertex-id bound (+1) of the draw being set up, 0 = unknown */
    /* GPU tiling (compute): see r600vk_surf.c */
    int tile_state;                  /* 0 = untried, 1 = ready, -1 = unavailable */
    VkPipeline tile_pipe;
    VkPipelineLayout tile_layout;
    VkShaderModule tile_mod;
    VkBuffer gscr_buf;
    VkDeviceMemory gscr_mem;
    VkDeviceAddress gscr_addr;
    uint64_t gscr_size;
    VkBuffer gtile_buf;                 /* device-local copy of a surface's VRAM span: the tile shader's scattered stores go here, then one linear copy to host memory */
    VkDeviceMemory gtile_mem;
    VkDeviceAddress gtile_addr;
    uint64_t gtile_size;
    bool gread_pending;              /* the open batch reads VRAM at execution time (GPU uploads) */
    uint32_t gwb_n;                  /* GPU writebacks recorded but not yet executed: [off,len] pairs */
    uint64_t gwb[32][2];
    uint64_t sync_seq;
    uint32_t nsynced;
    uint64_t synced[16][2];
    uint64_t st_sub_n, st_sub_ns, st_wait_ns, st_sub_draws, st_pipe_n, st_pipe_ns, st_xl_n, st_xl_ns, st_sm_ns;
    uint64_t st_draws, st_draw_ns, st_sync_ns, st_sync_n, st_wb_n, st_wb_ns, st_up_n, st_up_ns;
    uint64_t img_bytes;
    bool occlusion_on;
    uint64_t samples_passed;
    VkQueryPool occ_pool;
    VkBuffer rb_buf;                 /* read-back (GPU -> CPU) staging, cached memory */
    VkDeviceMemory rb_mem;
    uint8_t *rb_ptr;
    uint64_t rb_size;
    bool rb_coherent;
    bool in_draw;                    /* inside draw_impl: the upload arena must not be recycled */
    uint32_t batch_draws;            /* draws recorded in the open command buffer */
    /* descriptors */
    VkDescriptorPool dpool;
    /* caches */
    rv_surf surfs[RV_MAX_SURFS];
    int16_t surf_hash[4096];            /* key hash -> surfs[] index hint (validated with key_equal; -1/stale = scan) */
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
    uint32_t cap_sc_w, cap_sc_h;     /* R600VK_CAPTURE_SC=WxH: capture draws whose final scissor is this size */
    uint32_t cap_cb_w, cap_cb_h, cap_skip, cap_match;   /* R600VK_CAPTURE_CB=WxH[,skip]: draws into a colour target of that size */
    uint32_t cap_tex_w, cap_tex_h;   /* R600VK_CAPTURE_TEX=WxH: draws whose texture 0 has this size */
    uint64_t cap_ps;                 /* R600VK_CAPTURE_PS=<hex addr of the pixel shader> */
    uint32_t last_so_count[4];
    uint32_t dump_max, dump_count;
    /* stats */
    uint64_t n_draws, n_uploads, n_writebacks, n_pipes, n_shaders, n_writebacks_gpu;
    uint64_t st_wbg_n, st_wbg_ns, st_wbc_n, st_wbc_ns, st_wbgart_n;
};

void rv_log(r600vk *rv, int level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int rv_find_memtype(r600vk *rv, uint32_t bits, VkMemoryPropertyFlags want);
int rv_make_host_buffer(r600vk *rv, uint64_t size, VkBufferUsageFlags usage, VkBuffer *b,
                        VkDeviceMemory *m, void **ptr, bool cached, bool *coherent);
void rv_staging_flush(r600vk *rv);       /* make CPU writes to staging visible to the GPU (non-coherent types) */
int rv_cmd_begin(r600vk *rv);
int rv_cmd_submit(r600vk *rv);
bool rv_vram_off(r600vk *rv, uint64_t gpu_addr, uint64_t *off, uint64_t *contig);
void rv_barrier_all(r600vk *rv);

/* mip chain layout (libdrm radeon_surface.c r6_surface_init_*) */
#define RV_MAX_LEVELS 15
typedef struct rv_level {
    uint32_t w, h, d;           /* real dimensions of the level (image) */
    uint32_t pitch_px, nblk_y;  /* allocated (aligned) pitch/height */
    uint32_t mode;              /* array mode of this level */
    uint64_t off, slice_size, size;
} rv_level;
int rv_mip_layout(const r600vk *rv, const rv_surf_key *k, rv_level *lv);

/* surfaces (r600vk_surf.c) */
typedef struct rv_surf_req {
    rv_surf_key key;
    bool for_write;
    bool no_upload;         /* contents will be fully overwritten */
    const uint8_t *src_override;  /* explicit backing bytes (tests), else NULL */
    uint64_t gart_addr;     /* surface lives in GART/system memory at this GPU VA (key.off = vram_size + addr) */
} rv_surf_req;
void rv_surf_set_dirty(r600vk *rv, rv_surf *s, bool dirty);
rv_surf *rv_surf_acquire(r600vk *rv, const rv_surf_req *req);
bool rv_surf_cached_valid(r600vk *rv, const rv_surf_key *k);
#define RV_SURF_BCNATIVE (1u << 20)   /* key.flags: S3TC/RGTC texture uploaded as native BCn blocks (hw format in flags[15:10]) */
#define RV_SURF_BCDEC (1u << 9)      /* key.flags: S3TC/RGTC texture decoded to RGBA8 on the CPU; hw format in flags[15:10] */
int rv_surf_writeback(r600vk *rv, rv_surf *s);
void rv_cpu_sync(r600vk *rv, uint64_t off, uint64_t len);
void rv_flush_range(r600vk *rv, uint64_t off, uint64_t len);
void rv_invalidate_range(r600vk *rv, uint64_t off, uint64_t len);
void rv_surf_free(r600vk *rv, rv_surf *s);
void rv_surfs_destroy(r600vk *rv);
uint64_t rv_surf_bytes(const r600vk *rv, const rv_surf_key *k);
uint64_t rv_staging_alloc(r600vk *rv, uint64_t size);   /* offset into st_ptr, UINT64_MAX on failure */
void rv_trim_buffers(r600vk *rv);
int rv_rb_reserve(r600vk *rv, uint64_t size);
void rv_rb_invalidate(r600vk *rv);
void rv_gwb_done(r600vk *rv);       /* a submit completed: report pending GPU writeback ranges */
int rv_cmd_submit_keep(r600vk *rv);       /* submit + wait without recycling the per-draw arena */

/* formats (r600vk_fmt.c) */
typedef struct rv_fmt { VkFormat vk; uint32_t bpp; uint32_t pack; uint32_t perm; } rv_fmt;
bool rv_color_format(uint32_t hw_fmt, uint32_t number_type, uint32_t comp_swap, rv_fmt *out);
bool rv_tex_format(uint32_t hw_fmt, uint32_t num_format, uint32_t comp_signed, bool srgb, rv_fmt *out);
bool rv_depth_format(r600vk *rv, uint32_t hw_fmt, rv_fmt *out);

/* upload ring */
bool rv_read_gpu(r600vk *rv, uint64_t gpu_addr, void *dst, uint64_t len);
bool rv_read_gpu_partial(r600vk *rv, uint64_t gpu_addr, void *dst, uint64_t len);
uint64_t rv_up_alloc(r600vk *rv, uint64_t size, uint64_t align, void **ptr);

/* draw (r600vk_draw.c) */
void rv_draw_destroy(r600vk *rv);

static inline uint64_t rv_now_ns(void)
{
    struct timespec t_;

    clock_gettime(CLOCK_MONOTONIC, &t_);
    return (uint64_t)t_.tv_sec * 1000000000ull + (uint64_t)t_.tv_nsec;
}

#endif
