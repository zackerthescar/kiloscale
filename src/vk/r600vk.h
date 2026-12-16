/*
 * r600vk: QEMU-independent Vulkan renderer for the KiloScale R600 emulation.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Owner: vulkan agent.  DRAFT API v1 - the device agent (src/qemu) fills r600_draw from its
 * register shadow, the renderer decodes it.  No QEMU headers, no calls into QEMU other than the
 * callbacks in r600vk_host_iface.  All r600vk_* calls must come from one thread at a time
 * (the CP thread); r600vk_dirty() may be called from any thread.
 */
#ifndef R600VK_H
#define R600VK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "r600_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define R600VK_API_VERSION 1

/* ---- register-space layout of the snapshot (byte offsets / 4 = dword index) ---- */
#define R600_CONFIG_REG_BASE    0x08000u   /* SET_CONFIG_REG   0x8000..0xAFFF */
#define R600_CONFIG_REG_END     0x0B000u
#define R600_CONTEXT_REG_BASE   0x28000u   /* SET_CONTEXT_REG  0x28000..0x2CFFF (0x2FFFF max) */
#define R600_CONTEXT_REG_END    0x30000u
#define R600_ALU_CONST_BASE     0x30000u   /* SET_ALU_CONST: PS 0x30000, VS 0x31000, 256 vec4 each */
#define R600_NUM_ALU_CONST_DW   1024u
#define R600_RESOURCE_BASE      0x38000u   /* SET_RESOURCE: resource n lives at 0x38000 + 28*n (7 dwords: words 0..6;
                                              * NOT 32-byte spaced!) */
#define R600_RESOURCE_STRIDE    0x1cu
#define R600_NUM_RESOURCES      352u       /* PS 0-159, VS 160-319, FS 320-335, GS 336-351 */
#define R600_RES_PS_FIRST       0
#define R600_RES_VS_FIRST       160
#define R600_RES_FS_FIRST       320
#define R600_RES_GS_FIRST       336
#define R600_SAMPLER_BASE       0x3C000u   /* SET_SAMPLER: 3 dwords each, 18 per stage */
#define R600_SAMPLERS_PER_STAGE 18u
#define R600_LOOP_CONST_BASE    0x3E200u   /* SET_LOOP_CONST: 32 per stage (PS, VS, GS) */
#define R600_BOOL_CONST_BASE    0x3E380u   /* SET_BOOL_CONST: 1 dword per stage */

#define R600_CONFIG_DWORDS   ((R600_CONFIG_REG_END - R600_CONFIG_REG_BASE) / 4)
#define R600_CONTEXT_DWORDS  ((R600_CONTEXT_REG_END - R600_CONTEXT_REG_BASE) / 4)

/* Primitive types (VGT_PRIMITIVE_TYPE values, DI_PT_*). */
enum {
    R600_PT_NONE = 0, R600_PT_POINTLIST = 1, R600_PT_LINELIST = 2, R600_PT_LINESTRIP = 3,
    R600_PT_TRILIST = 4, R600_PT_TRIFAN = 5, R600_PT_TRISTRIP = 6,
    R600_PT_LINELIST_ADJ = 10, R600_PT_LINESTRIP_ADJ = 11, R600_PT_TRILIST_ADJ = 12,
    R600_PT_TRISTRIP_ADJ = 13, R600_PT_RECTLIST = 17, R600_PT_LINELOOP = 18,
    R600_PT_QUADLIST = 19, R600_PT_QUADSTRIP = 20, R600_PT_POLYGON = 21,
};

/* How the draw's vertices are produced. */
typedef enum r600_draw_kind {
    R600_DRAW_AUTO = 0,     /* DRAW_INDEX_AUTO: indices 0..count-1 */
    R600_DRAW_INDEXED = 1,  /* DRAW_INDEX / DRAW_INDEX_2: index buffer in GPU memory */
    R600_DRAW_IMMD = 2,     /* DRAW_INDEX_IMMD: indices inline in imm_indices */
} r600_draw_kind;

/*
 * Snapshot of everything a draw depends on.  Plain data (no pointers except imm_indices), so the
 * device can memcpy its shadow into it.  Registers are stored by dword index relative to the
 * block base (e.g. context reg 0x28350 -> context[(0x28350-0x28000)/4]).  Unset registers must be 0
 * unless the device tracks hardware reset defaults.
 */
typedef struct r600_draw {
    uint32_t struct_size;               /* sizeof(r600_draw), for versioning */
    r600_chip chip;
    uint32_t kind;                      /* r600_draw_kind */
    uint32_t prim_type;                 /* R600_PT_* (also in VGT_PRIMITIVE_TYPE) */
    uint32_t num_indices;               /* vertex count / index count */
    uint32_t num_instances;
    uint32_t index_size;                /* 16 or 32 (from VGT_DMA_INDEX_TYPE) */
    uint32_t index_swap;                /* VGT_DMA_SWAP_MODE */
    uint64_t index_gpu_addr;            /* DRAW_INDEX base (GPU VA) */
    uint32_t num_imm_indices;           /* DRAW_INDEX_IMMD */
    const uint32_t *imm_indices;        /* valid only during the call */
    uint32_t config[R600_CONFIG_DWORDS];
    uint32_t context[R600_CONTEXT_DWORDS];
    uint32_t alu_const[2][R600_NUM_ALU_CONST_DW];   /* [0]=PS, [1]=VS */
    /* SQ_TEX_RESOURCE/SQ_VTX_CONSTANT words 0..6 of resource n (word 7 unused); in register space the
     * resources are 0x1c bytes apart (0x38000 + 28*n).  Use r600_res() to access. */
    uint32_t resource[R600_NUM_RESOURCES][8];
    uint32_t sampler[3][R600_SAMPLERS_PER_STAGE][3];/* [PS,VS,GS] */
    uint32_t loop_const[3][32];
    uint32_t bool_const[3];
    /* SET_CTL_CONST: SQ_VTX_BASE_VTX_LOC (0x3cff0) / SQ_VTX_START_INST_LOC (0x3cff4) */
    uint32_t base_vtx_loc;
    uint32_t start_instance;
    uint64_t draw_serial;               /* device draw counter (debug: matches R600_DRAWCSV rows); 0 if unset */
} r600_draw;

static inline uint32_t *r600_res(r600_draw *d, uint32_t id)
{
    return d->resource[id];
}

static inline const uint32_t *r600_res_c(const r600_draw *d, uint32_t id)
{
    return d->resource[id];
}

/* ---- host interface: everything the renderer needs from the emulator ---- */

typedef struct r600vk_host_iface {
    void *opaque;
    /*
     * Guest VRAM.  `vram` must stay mapped and page-aligned for the renderer's lifetime
     * (QEMU RAM block).  vram_size is a multiple of 4096.
     */
    void *vram;
    uint64_t vram_size;
    /*
     * Read/write device-visible (GPU) memory outside VRAM: GART-mapped system memory.  `gpu_addr`
     * is a GPU virtual address as programmed in the registers (the renderer does not know
     * MC_VM_FB_LOCATION); resolution to VRAM offset / guest-physical is the device's job.
     * Return false on failure (unmapped).  VRAM addresses may be passed here too.
     */
    bool (*read_gpu_mem)(void *opaque, uint64_t gpu_addr, void *dst, uint64_t len);
    bool (*write_gpu_mem)(void *opaque, uint64_t gpu_addr, const void *src, uint64_t len);
    /*
     * Optional.  Called (from the renderer's calling thread, inside sync/flush/wait_idle/submit-completion)
     * after the renderer has written render-target/depth results into VRAM: [vram_off, vram_off+len) holds
     * fresh tiled data.  The device uses it to refresh linear CPU shadows (HDP apertures).
     * Guest-memory (GART) surfaces are reported through write_gpu_mem instead.
     */
    void (*vram_written)(void *opaque, uint64_t vram_off, uint64_t len);
    /*
     * Optional.  Called by the renderer right before it reads [vram_off, vram_off+len) of VRAM for a draw
     * (texture upload, vertex/constant buffer, shader code, index buffer).  The device must make any
     * CPU writes to that range visible first: i.e. collect the KVM dirty bits for the range and call
     * r600vk_dirty() for the dirty pages.  Without it the renderer only sees CPU writes that were fanned
     * out earlier (rate-limited), which shows up as stale textures.
     */
    void (*cpu_sync)(void *opaque, uint64_t vram_off, uint64_t len);
    /* Optional.  Quiet probe: is the GPU virtual page containing gpu_addr currently mapped (VRAM or system)?
     * Used for surfaces whose real extent is unknown so unmapped pages are skipped without error logs. */
    bool (*gpu_mapped)(void *opaque, uint64_t gpu_addr);
    /* Optional.  VRAM coherency notification: pending=true when the GPU image of a VRAM-backed surface becomes newer than
     * the VRAM bytes (called once per false->true transition, not per draw; [vram_off, vram_off+len) is the surface's
     * whole byte range, a superset of what a later writeback will touch); pending=false when that surface has been
     * written back (r600vk_sync/flush/scanout/eviction) or dropped because the CPU overwrote it.  Always the WHOLE
     * surface extent, both ways.  Called synchronously on whatever thread is inside the r600vk_* call (draw: CP thread,
     * sync: caller's thread) with the caller's serialisation lock (rv_lock) held, so the callback must not take it.
     * GART-backed surfaces are never reported (their writeback is not lazy). */
    void (*vram_pending)(void *opaque, uint64_t vram_off, uint64_t len, bool pending);
    /*
     * Translate a GPU VA to an offset in `vram` (fast path).  Returns false if the address is not
     * VRAM-backed.  *contig_len = bytes contiguous from there (optional, may be NULL).
     */
    bool (*gpu_to_vram)(void *opaque, uint64_t gpu_addr, uint64_t *vram_off, uint64_t *contig_len);
    /* Optional logging sink; NULL -> stderr. */
    void (*log)(void *opaque, int level, const char *msg);
} r600vk_host_iface;

typedef struct r600vk r600vk;

typedef struct r600vk_config {
    uint32_t flags;
#define R600VK_CFG_VALIDATION   (1u << 0)   /* enable VK_LAYER_KHRONOS_validation if present */
#define R600VK_CFG_NO_HOSTMEM   (1u << 1)   /* force the mirror path (no external_memory_host) */
    int32_t  device_index;                  /* -1 = auto (prefer discrete) */
    /* Chip tiling configuration (GB_TILING_CONFIG decode): */
    uint32_t tiling_npipes, tiling_nbanks, tiling_group_size, tiling_row_size;
} r600vk_config;

typedef struct r600vk_info {
    char device_name[256];
    bool vram_imported;                     /* true: VRAM is zero-copy host-memory import */
    uint64_t vram_device_address;           /* buffer device address of vram byte 0 (if imported) */
    uint32_t api_version;
} r600vk_info;

/* ---- lifecycle ---- */
r600vk *r600vk_create(const r600vk_host_iface *host, const r600vk_config *cfg);   /* NULL on failure */
void r600vk_destroy(r600vk *rv);
void r600vk_get_info(const r600vk *rv, r600vk_info *out);

/* ---- rendering ---- */
/* Stream-out: vertices written to each of the 4 buffers by the most recent r600vk_draw (GS stream-out counts
 * every emitted vertex; VS stream-out counts the drawn vertices). */
/* Occlusion: while enabled every draw is wrapped in an occlusion query and submitted immediately; the
 * counter accumulates samples passing the depth/stencil tests over all draws since the first enable. */
void r600vk_set_occlusion(r600vk *rv, bool enable);
uint64_t r600vk_samples_passed(r600vk *rv);
void r600vk_get_streamout_counts(const r600vk *rv, uint32_t counts[4]);
/* Returns 0 on success; negative: unsupported state (logged), the draw is skipped. */
int r600vk_draw(r600vk *rv, const r600_draw *d);

/*
 * Coherency.  r600vk_dirty(): the CPU/DMA/another agent wrote [gpu_addr, +len) -> cached images
 * overlapping it are invalidated (re-uploaded on next use).  r600vk_sync(): make VRAM bytes in the
 * range reflect all GPU rendering (writeback of cached render targets), blocking.  r600vk_flush():
 * submit pending work (non-blocking); r600vk_wait_idle(): flush + wait.
 */
void r600vk_dirty(r600vk *rv, uint64_t gpu_addr, uint64_t len);
int r600vk_sync(r600vk *rv, uint64_t gpu_addr, uint64_t len);
int r600vk_flush(r600vk *rv);
int r600vk_wait_idle(r600vk *rv);
/* submit + wait for completion WITHOUT writing render targets back to VRAM (guest-visible bytes stay stale until r600vk_sync/wait_idle/a fence):
 * for per-draw CACHE_FLUSH events where nothing reads the result. */
int r600vk_flush_nowb(r600vk *rv);
/*
 * Submission points (timeline).  r600vk_submit_point(): CP thread, submits pending work and returns a
 * monotonic point P that is reached when all work recorded so far has finished.  completed_point() and
 * wait_point() are thread-safe and do not need the caller's lock.  sync_gart_upto(p): after
 * wait_point(p), write back GART-backed surfaces whose last writer <= p.
 * (Current implementation executes each draw synchronously, so every returned point is already
 * complete; the API is stable for the upcoming batched/async path.)
 */
uint64_t r600vk_submit_point(r600vk *rv);
uint64_t r600vk_completed_point(r600vk *rv);
int r600vk_wait_point(r600vk *rv, uint64_t p, uint64_t timeout_ns);
int r600vk_sync_gart_upto(r600vk *rv, uint64_t p);
/* Write back only GART/system-memory backed dirty surfaces (cheap fence path; VRAM surfaces are
 * written back on demand by r600vk_sync/scanout/copy). */
int r600vk_sync_gart(r600vk *rv);

/* ---- DMA / blit helpers (all addresses are GPU VAs; ranges in VRAM or GART) ---- */
int r600vk_copy(r600vk *rv, uint64_t dst, uint64_t src, uint64_t len);
int r600vk_fill(r600vk *rv, uint64_t dst, uint32_t value, uint64_t len);

typedef struct r600vk_surface {
    uint64_t gpu_addr;
    uint32_t width, height, pitch_px;       /* pixels */
    uint32_t bpp;                           /* bytes per pixel (1,2,4,8,16) */
    uint32_t array_mode;                    /* ARRAY_LINEAR_GENERAL=0, LINEAR_ALIGNED=1, 1D_TILED_THIN1=2, 2D_TILED_THIN1=4 */
    uint32_t endian;                        /* ENDIAN_* swap */
    uint32_t flags;
#define R600VK_SURF_DEPTH   (1u << 0)       /* depth/stencil sample order inside micro tiles */
} r600vk_surface;

/* r600vk_surface.array_mode values (ARRAY_* in CB_COLORn_INFO / DB_DEPTH_INFO) */
enum {
    R600_ARRAY_LINEAR_GENERAL = 0, R600_ARRAY_LINEAR_ALIGNED = 1,
    R600_ARRAY_1D_TILED_THIN1 = 2, R600_ARRAY_2D_TILED_THIN1 = 4,
};

/* Surface-to-surface copy (CB/2D engine, R600 blit packets). */
int r600vk_blit(r600vk *rv, const r600vk_surface *dst, int32_t dx, int32_t dy,
                const r600vk_surface *src, int32_t sx, int32_t sy, uint32_t w, uint32_t h);

/*
 * Scanout: produce top-down BGRA8 (little-endian XRGB8888) pixels of a surface, handling
 * tiling, 565/1555/2101010 -> 8888 and flushing cached render targets first.
 * `out` has out_pitch bytes per row.  Returns 0 on success.
 */
int r600vk_scanout(r600vk *rv, const r600vk_surface *s, uint32_t fmt_bpp_bits,
                   uint8_t *out, uint32_t out_pitch);

/* Debug: write a surface as a binary PPM (via the scanout path).  Set R600VK_TRACE=1 in the
 * environment to log every draw (targets, formats, shader addresses, result). */
int r600vk_dump_ppm(r600vk *rv, const char *path, const r600vk_surface *s, uint32_t fmt_bpp_bits);

/* Pure software helpers (also used by tests): address of pixel (x,y) in a tiled/linear surface. */
uint64_t r600_surface_offset(const r600vk_config *cfg, const r600vk_surface *s, uint32_t x, uint32_t y);
uint64_t r600_surface_offset_slice(const r600vk_config *cfg, const r600vk_surface *s, uint32_t x, uint32_t y,
                                   uint32_t slice);
void r600_surface_untile_slice(const r600vk_config *cfg, const r600vk_surface *s, const uint8_t *surf,
                               uint8_t *linear, uint32_t linear_pitch_bytes, uint32_t slice);
/* Like tile_slice but only pixel rows [row0,row1) (multiples of 8; the matching bytes are within the surface). */
void r600_surface_tile_rows(const r600vk_config *cfg, const r600vk_surface *s, uint8_t *surf,
                            const uint8_t *linear, uint32_t linear_pitch_bytes, uint32_t slice, uint32_t row0, uint32_t row1);
void r600_surface_tile_slice(const r600vk_config *cfg, const r600vk_surface *s, uint8_t *surf,
                             const uint8_t *linear, uint32_t linear_pitch_bytes, uint32_t slice);
void r600_cfg_geometry(const r600vk_config *cfg, uint32_t *npipes, uint32_t *nbanks, uint32_t *group_bytes);
/* Smallest allocation covering the surface for this mode (pitch/height already aligned by caller). */
uint64_t r600_surface_size(const r600vk_config *cfg, const r600vk_surface *s);
/* CPU tile/untile between a VRAM-resident surface and a tightly packed linear image. */
void r600_surface_untile(const r600vk_config *cfg, const r600vk_surface *s, const uint8_t *surf,
                         uint8_t *linear, uint32_t linear_pitch_bytes);
void r600_surface_tile(const r600vk_config *cfg, const r600vk_surface *s, uint8_t *surf,
                       const uint8_t *linear, uint32_t linear_pitch_bytes);

#ifdef __cplusplus
}
#endif
#endif
