/*
 * DrawInfo: the per-draw block shared between translated shaders (src/isa) and the Vulkan
 * renderer (src/vk). Shaders get its device address as the only push constant:
 *     layout(push_constant) uniform PC { uint64_t draw_info; };
 * and read it through a PhysicalStorageBuffer64 pointer, std430/scalar layout.
 *
 * Owner: vulkan agent. Shader agent may request changes (mail the lead + vulkan agent).
 * Bump R600_DRAWINFO_VERSION on any layout change.
 */
#ifndef R600_DRAWINFO_H
#define R600_DRAWINFO_H
#include <stdint.h>

#define R600_DRAWINFO_VERSION 7

#define R600_NUM_KCACHE_BUFS   16   /* SQ_ALU_CONST_BUFFER 0..15 per stage */
#define R600_NUM_CFILE_CONSTS 256   /* SQ_ALU_CONSTANT*_ registers per stage (vec4) */
#define R600_NUM_VTX_RES       32   /* buffer resources: 0..15 vertex buffers (fetch shader), 16..31 texture buffers */
#define R600_NUM_STAGES         3   /* 0 = PS, 1 = VS (incl. fetch shader), 2 = GS */

enum { R600_STAGE_PS = 0, R600_STAGE_VS = 1, R600_STAGE_GS = 2 };

typedef struct r600_drawinfo_buffer {
    uint64_t addr;       /* Vulkan buffer device address of byte 0 of the resource (0 = unbound) */
    uint32_t size;       /* bytes accessible from addr; reads beyond return 0 */
    uint32_t stride;     /* vertex stride in bytes (vertex resources), else 0 */
} r600_drawinfo_buffer;   /* 16 bytes */

typedef struct r600_drawinfo_stage {
    float cfile[R600_NUM_CFILE_CONSTS][4];        /* constant file (SQ_ALU_CONSTANT) */
    r600_drawinfo_buffer kcache[R600_NUM_KCACHE_BUFS];
    /* Buffer-type fetch resources (vertex buffers / buffer textures), indexed by
     * resource id relative to the stage's first fetch resource (VS: 160+, see r600d.h). */
    r600_drawinfo_buffer vtx[R600_NUM_VTX_RES];
    /* Per-vtx-resource format (SQ_VTX_CONSTANT_WORD2 fields): [5:0] data_format, [7:6] num_format,
     * [8] format_comp signed, [9] srf_mode, [11:10] endian swap. */
    uint32_t vtx_fmt[R600_NUM_VTX_RES];
    int32_t loop_const[32][4];                    /* SQ_LOOP_CONST: count, init, inc */
    uint32_t bool_const;                          /* SQ_BOOL_CONST */
    uint32_t pad[3];
} r600_drawinfo_stage;

typedef struct r600_drawinfo {
    uint32_t version;          /* R600_DRAWINFO_VERSION */
    uint32_t base_vertex;      /* VGT_INDX_OFFSET */
    uint32_t start_instance;   /* VGT start instance (SQ_VTX_START_INST_LOC) */
    uint32_t pad0;
    float    viewport_xform[6];  /* PA_CL_VPORT_* (debug / non-native paths) */
    float    alpha_ref;          /* SX_ALPHA_REF */
    uint32_t pad1;
    r600_drawinfo_stage stage[R600_NUM_STAGES];
    /* v3: transform feedback. addr = buffer base, size = bytes available, stride = bytes per vertex */
    r600_drawinfo_buffer so_buf[4];
    /* v5: guard-band compensation: the translator multiplies the final clip-space x,y by clip_inv (1/K, K>=1)
     * when key.guard_band is set; the renderer scales the Vulkan viewport by K so window coords are unchanged. */
    float clip_inv[2];
    uint32_t pad2[2];
    /* v6: stream-out fill (vertices already stored) per buffer; the GS atomically increments it per emitted
     * vertex.  Initialised by the renderer before the draw, read back after it. */
    uint32_t so_count[4];
    /* v7: per stage/texture (factor - 1) applied to the t coordinate of NORMALIZED 2D samples: declared height / height of the
     * image the renderer actually created (gigantic linear 'data' textures are bounded to the rows the draw uses). */
    float tex_vscale_m1[R600_NUM_STAGES][16];   /* (factor - 1): zero-initialised DrawInfos mean 'no scaling' */
} r600_drawinfo;

#endif
