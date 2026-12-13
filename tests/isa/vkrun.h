/* Minimal Vulkan 1.3 harness: draws one full-screen triangle with translated R600 shaders and reads back. */
#ifndef VKRUN_H
#define VKRUN_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "r600isa.h"
#include "r600_drawinfo.h"

typedef struct vkrun vkrun;

typedef enum { VKT_2D, VKT_3D, VKT_CUBE, VKT_2D_ARRAY, VKT_1D, VKT_1D_ARRAY } vkrun_tex_kind;

typedef struct vkrun_tex {
    unsigned w, h;
    unsigned kind;          /* vkrun_tex_kind */
    unsigned depth;         /* 3D depth or number of layers (cube = 6 implied) */
    unsigned levels;        /* mip levels (0 = 1) */
    const float *rgba;      /* RGBA32F texels: for each level, for each slice/layer, h rows of w texels */
    bool is_depth;          /* D32_SFLOAT depth texture: data is w*h floats (single channel) */
} vkrun_tex;

typedef struct vkrun_draw {
    const uint32_t *vs, *ps, *gs;     /* gs optional */
    size_t nvs, nps, ngs;
    const r600isa_binding *binds;     /* PS binding table */
    unsigned nbinds;
    const vkrun_tex *tex;             /* indexed by PS hw_slot (texture resource id) */
    unsigned ntex;
    unsigned width, height, nrt;      /* render target size, number of RGBA32F attachments (1..4) */
    r600_drawinfo *di;                /* will be copied into a device buffer */
    unsigned nvertices;
    bool compare_sampler;             /* samplers get compareEnable (LESS_OR_EQUAL) */
    float *out;                       /* nrt * width*height*4 floats */
} vkrun_job;

vkrun *vkrun_create(void);
void vkrun_destroy(vkrun *v);
/* Allocates host-visible memory with a device address; *ptr mapped. Returns 0 on failure. */
uint64_t vkrun_alloc(vkrun *v, size_t size, void **ptr);
int vkrun_draw(vkrun *v, vkrun_job *d);
const char *vkrun_device_name(vkrun *v);
#endif
