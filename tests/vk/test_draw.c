/* End-to-end draw tests: xf86-video-ati EXA solid/copy shaders into linear and tiled VRAM surfaces.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "r600vk.h"
#include "xf86_shaders.inc"

#define GPU_BASE 0xF0000000ull
#define VRAM_SIZE (64ull << 20)
#define GART_BASE 0x10000000ull       /* simulated GART window, backed by vram + 32 MiB, invisible to gpu_to_vram */
#define GART_BACK (32ull << 20)
#define GART_SIZE (16ull << 20)

static uint64_t host_off(uint64_t a)
{
    return a >= GART_BASE && a < GART_BASE + GART_SIZE ? GART_BACK + (a - GART_BASE) : a - GPU_BASE;
}

static uint8_t *vram;
static int fails;

static bool g2v(void *o, uint64_t a, uint64_t *off, uint64_t *contig)
{
    (void)o;
    if (a < GPU_BASE || a >= GPU_BASE + VRAM_SIZE) {
        return false;
    }
    *off = a - GPU_BASE;
    if (contig) {
        *contig = VRAM_SIZE - *off;
    }
    return true;
}

static bool rd(void *o, uint64_t a, void *dst, uint64_t len)
{
    uint64_t off;

    (void)o;
    if ((a < GART_BASE || a >= GART_BASE + GART_SIZE) && !g2v(NULL, a, &off, NULL)) {
        return false;
    }
    off = host_off(a);
    memcpy(dst, vram + off, len);
    return true;
}

static bool wr(void *o, uint64_t a, const void *src, uint64_t len)
{
    uint64_t off;

    (void)o;
    if ((a < GART_BASE || a >= GART_BASE + GART_SIZE) && !g2v(NULL, a, &off, NULL)) {
        return false;
    }
    off = host_off(a);
    memcpy(vram + off, src, len);
    return true;
}

#define CTX(d, r) ((d)->context[((r) - R600_CONTEXT_REG_BASE) / 4])

static void rect(uint32_t *tl, uint32_t *br, int w, int h)
{
    *tl = 0;
    *br = w | (uint32_t)h << 16;
}

/* Common state for an EXA 2D draw into surface at gpu `rt`. */
static r600_draw *base_draw(uint64_t rt, int w, int pitch, int h, int mode, int swap)
{
    r600_draw *d = calloc(1, sizeof(*d));

    d->struct_size = sizeof(*d);
    d->chip = R600_CHIP_RV630;
    d->kind = R600_DRAW_AUTO;
    d->prim_type = R600_PT_RECTLIST;
    d->num_indices = 3;
    d->num_instances = 1;
    CTX(d, 0x28040) = rt >> 8;                                     /* CB_COLOR0_BASE */
    CTX(d, 0x28060) = (pitch / 8 - 1) | ((pitch * h / 64 - 1) << 10);           /* CB_COLOR0_SIZE */
    CTX(d, 0x280a0) = 26 << 2 | mode << 8 | 0 << 12 | swap << 16;              /* 8_8_8_8 UNORM */
    CTX(d, 0x28238) = 0xf;                                                       /* CB_TARGET_MASK */
    CTX(d, 0x2823c) = 0xf;                                                       /* CB_SHADER_MASK */
    CTX(d, 0x28808) = 0xcc << 16;                                                /* ROP3 copy */
    CTX(d, 0x28810) = (1u << 19) | (1u << 16);                                   /* DX clip space, clip disable */
    CTX(d, 0x28818) = (1 << 8) | (1 << 9) | (1 << 10);                           /* VTE: window coords, no vport xform */
    rect(&CTX(d, 0x28030), &CTX(d, 0x28034), w, h);
    CTX(d, 0x28204) = 1u << 31; CTX(d, 0x28208) = w | (uint32_t)h << 16;
    CTX(d, 0x28240) = 1u << 31; CTX(d, 0x28244) = w | (uint32_t)h << 16;
    return d;
}

static void put_prog(r600_draw *d, uint64_t gpu, uint32_t reg, const uint32_t *dw, size_t n)
{
    memcpy(vram + (gpu - GPU_BASE), dw, n * 4);
    CTX(d, reg) = gpu >> 8;
    (void)d;
}

static void set_vbo(r600_draw *d, uint64_t gpu, const float *v, size_t nbytes, unsigned stride)
{
    uint32_t *res = r600_res(d, R600_RES_VS_FIRST);

    memcpy(vram + (gpu - GPU_BASE), v, nbytes);
    res[0] = (uint32_t)gpu;
    res[1] = nbytes - 1;
    res[2] = (gpu >> 32) | stride << 8 | 30u << 20;     /* 32_32_FLOAT */
    res[6] = 3u << 30;                                  /* valid buffer */
}

static int check_px(r600vk *rv, const r600vk_surface *s, int x, int y, uint32_t exp, const char *what)
{
    uint32_t v;
    const uint8_t *p = vram + host_off(s->gpu_addr) + r600_surface_offset(NULL, s, x, y);

    (void)rv;
    memcpy(&v, p, 4);
    if (v != exp) {
        printf("  FAIL %s: pixel (%d,%d) = %08x, expected %08x\n", what, x, y, v, exp);
        return 1;
    }
    return 0;
}

static void test_solid(r600vk *rv, int mode, bool gart)
{
    const int W = 64, H = 64;
    int pitch = 64, bad = 0;
    uint64_t rt = gart ? GART_BASE + 0x100000 : GPU_BASE + 0x100000;
    r600vk_surface s = { .gpu_addr = rt, .width = W, .height = H, .pitch_px = pitch, .bpp = 4, .array_mode = mode };
    r600_draw *d;
    /* rect (10,5)-(40,50): v0=(x1,y2) v1=(x2,y2) v2=(x1,y1)? EXA order: (x1,y2),(x2,y2),(x1,y1) */
    float v[6] = { 10, 5, 10, 50, 40, 50 };
    float col[4] = { 1.0f, 128 / 255.0f, 64 / 255.0f, 1.0f };
    int rc;

    printf("solid fill, array_mode %d%s\n", mode, gart ? " (GART-backed RT)" : "");
    memset(vram + host_off(rt), 0x11, W * H * 4);
    r600vk_dirty(rv, rt, W * H * 4);
    d = base_draw(rt, W, pitch, H, mode, 0);
    put_prog(d, GPU_BASE + 0x0000, 0x28858, xf_solid_vs_r6, sizeof(xf_solid_vs_r6) / 4);
    put_prog(d, GPU_BASE + 0x0100, 0x28840, xf_solid_ps_r6, sizeof(xf_solid_ps_r6) / 4);
    set_vbo(d, GPU_BASE + 0x1000, v, sizeof(v), 8);
    memcpy(d->alu_const[0], col, sizeof(col));
    rc = r600vk_draw(rv, d);
    printf("  draw rc=%d\n", rc);
    r600vk_sync(rv, rt, W * H * 4);
    if (!rc) {
        bad += check_px(rv, &s, 20, 20, 0xff4080ffu, "inside");
        bad += check_px(rv, &s, 10, 5, 0xff4080ffu, "top-left corner");
        bad += check_px(rv, &s, 39, 49, 0xff4080ffu, "bottom-right inside");
        bad += check_px(rv, &s, 5, 20, 0x11111111u, "outside left");
        bad += check_px(rv, &s, 20, 55, 0x11111111u, "outside below");
        bad += check_px(rv, &s, 40, 20, 0x11111111u, "outside right edge");
    }
    printf("  %s\n", (rc || bad) ? "FAIL" : "ok");
    fails += rc || bad;
    free(d);
}


static void test_copy(r600vk *rv, int mode, bool normalized, int tpitch)
{
    const int W = 64, H = 64, S = 16;
    uint64_t rt = GPU_BASE + 0x100000, tex = GPU_BASE + 0x20000;
    r600vk_surface s = { .gpu_addr = rt, .width = W, .height = H, .pitch_px = 64, .bpp = 4, .array_mode = mode };
    r600_draw *d;
    uint32_t *tp = (uint32_t *)(vram + 0x20000);
    float fs = normalized ? 1.0f / S : 1.0f;
    float v[12] = { 10, 21, 0, S * fs, 26, 21, S * fs, S * fs, 10, 5, 0, 0 };
    float vb[12];
    int rc, bad = 0;

    (void)normalized;
    /* vertex layout: pos(2) + tex(2) per vertex, stride 16 */
    for (int i = 0; i < 3; i++) {
        vb[i * 4 + 0] = v[i * 4 + 0 - i * 0 + 0 * 0];
    }
    {
        float verts[3][4] = { { 10, 5, 0, 0 }, { 10, 21, 0, S * fs }, { 26, 21, S * fs, S * fs } };

        memcpy(vb, verts, sizeof(verts));
    }
    uint32_t ref[16 * 16];
    for (int y = 0; y < S; y++) {
        for (int x = 0; x < S; x++) {
            tp[y * tpitch + x] = 0xff000000u | (y * 16) << 8 | (x * 16);
            ref[y * S + x] = tp[y * tpitch + x];
        }
    }
    printf("copy blit, array_mode %d, %s coords, texture pitch %d\n", mode, normalized ? "normalized" : "pixel", tpitch);
    memset(vram + 0x100000, 0x11, W * H * 4);
    r600vk_dirty(rv, rt, W * H * 4);
    r600vk_dirty(rv, tex, S * tpitch * 4);
    d = base_draw(rt, W, 64, H, mode, 0);
    put_prog(d, GPU_BASE + 0x0000, 0x28858, xf_copy_vs_r6, sizeof(xf_copy_vs_r6) / 4);
    put_prog(d, GPU_BASE + 0x0100, 0x28840, xf_copy_ps_r6, sizeof(xf_copy_ps_r6) / 4);
    set_vbo(d, GPU_BASE + 0x1000, vb, sizeof(vb), 16);
    CTX(d, 0x286cc) = 1;                        /* SPI_PS_IN_CONTROL_0: NUM_INTERP = 1 */
    CTX(d, 0x28644) = 0;                        /* SPI_PS_INPUT_CNTL_0: semantic 0 */
    CTX(d, 0x28614) = 0;                        /* SPI_VS_OUT_ID_0 */
    {
        uint32_t *res = r600_res(d, R600_RES_PS_FIRST);

        res[0] = 1 | 1 << 3 | (tpitch / 8 - 1) << 8 | (S - 1) << 19;
        res[1] = (S - 1) | 26u << 26;
        res[2] = tex >> 8;
        res[4] = 0 << 16 | 1 << 19 | 2 << 22 | 3 << 25;
        res[6] = 2u << 30;
        d->sampler[0][0][0] = 2 | 2 << 3 | 2 << 6;
    }
    rc = r600vk_draw(rv, d);
    printf("  draw rc=%d\n", rc);
    r600vk_sync(rv, rt, W * H * 4);
    if (!rc) {
        for (int y = 0; y < S; y += 5) {
            for (int x = 0; x < S; x += 5) {
                bad += check_px(rv, &s, 10 + x, 5 + y, ref[y * S + x], "copied texel");
            }
        }
        bad += check_px(rv, &s, 9, 10, 0x11111111u, "outside left");
        bad += check_px(rv, &s, 26, 10, 0x11111111u, "outside right");
    }
    printf("  %s\n", (rc || bad) ? "FAIL" : "ok");
    fails += rc || bad;
    free(d);
}

/* Depth buffer: hardware clear emulation + depth test (LESS), tiled D32F depth. */
static void test_depth(r600vk *rv, int zmode)
{
    const int W = 64, H = 64;
    uint64_t rt = GPU_BASE + 0x100000, zb = GPU_BASE + 0x200000;
    r600vk_surface s = { .gpu_addr = rt, .width = W, .height = H, .pitch_px = 64, .bpp = 4,
                         .array_mode = R600_ARRAY_LINEAR_ALIGNED };
    float va[6] = { 10, 5, 10, 50, 40, 50 };
    float vb[6] = { 20, 20, 20, 60, 60, 60 };
    float colA[4] = { 1, 0, 0, 1 }, colB[4] = { 0, 0, 1, 1 };
    int bad = 0, rc = 0;
    r600_draw *d;

    printf("depth clear + LESS test, depth array_mode %d\n", zmode);
    uint64_t sp0 = r600vk_samples_passed(rv);
    r600vk_set_occlusion(rv, true);
    memset(vram + host_off(rt), 0x11, W * H * 4);
    memset(vram + host_off(zb), 0, W * H * 4);
    r600vk_dirty(rv, rt, W * H * 4);
    r600vk_dirty(rv, zb, W * H * 4);
    for (int step = 0; step < 3 && !rc; step++) {
        d = base_draw(rt, W, 64, H, R600_ARRAY_LINEAR_ALIGNED, 0);
        put_prog(d, GPU_BASE + 0x0000, 0x28858, xf_solid_vs_r6, sizeof(xf_solid_vs_r6) / 4);
        put_prog(d, GPU_BASE + 0x0100, 0x28840, xf_solid_ps_r6, sizeof(xf_solid_ps_r6) / 4);
        CTX(d, 0x2800c) = zb >> 8;
        CTX(d, 0x28000) = (64 / 8 - 1) | ((64 * 64 / 64 - 1) << 10);
        CTX(d, 0x28010) = 6 | zmode << 15;                 /* D32_FLOAT */
        if (step == 0) {
            float cz = 1.0f, col0[4] = { 0, 0, 0, 0 };

            CTX(d, 0x28d0c) = 1;                            /* DB_RENDER_CONTROL: depth clear */
            memcpy(&CTX(d, 0x2802c), &cz, 4);
            set_vbo(d, GPU_BASE + 0x1000, (float[]){ 0, 0, 0, 64, 64, 64 }, 24, 8);
            memcpy(d->alu_const[0], col0, 16);
            CTX(d, 0x28238) = 0;                            /* no colour write */
        } else {
            CTX(d, 0x28800) = 2 | 4 | (1 << 4);             /* Z test+write, LESS */
            set_vbo(d, GPU_BASE + 0x1000, step == 1 ? va : vb, 24, 8);
            memcpy(d->alu_const[0], step == 1 ? colA : colB, 16);
        }
        rc = r600vk_draw(rv, d);
        free(d);
    }
    r600vk_set_occlusion(rv, false);
    {
        uint64_t sp = r600vk_samples_passed(rv) - sp0;

        /* 4096 (depth-clear rect) + A (~675) + B (part outside A) */
        printf("  occlusion samples passed = %llu\n", (unsigned long long)sp);
        if (sp < 4096 + 675 || sp > 8000) {
            printf("  FAIL occlusion count\n");
            bad++;
        }
    }
    r600vk_sync(rv, rt, W * H * 4);
    if (!rc) {
        /* A (red) covers (10..40,5..50) at z=0; B (blue) at z=0 must fail LESS inside A, pass elsewhere */
        bad += check_px(rv, &s, 20, 20, 0xff0000ffu, "A inside (B rejected by depth)");
        bad += check_px(rv, &s, 50, 40, 0xffff0000u, "B only region");
        bad += check_px(rv, &s, 5, 5, 0x11111111u, "untouched");
    }
    printf("  rc=%d %s\n", rc, (rc || bad) ? "FAIL" : "ok");
    fails += rc || bad;
}

int main(void)
{
    r600vk_host_iface h = { 0 };
    r600vk_config cfg = { .device_index = -1, .tiling_npipes = 2, .tiling_nbanks = 4, .tiling_group_size = 256 };
    r600vk *rv;

    vram = mmap(NULL, VRAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    h.vram = vram;
    h.vram_size = VRAM_SIZE;
    h.gpu_to_vram = g2v;
    h.read_gpu_mem = rd;
    h.write_gpu_mem = wr;
    rv = r600vk_create(&h, &cfg);
    if (!rv) {
        printf("FAIL create\n");
        return 1;
    }
    test_solid(rv, R600_ARRAY_LINEAR_ALIGNED, false);
    test_solid(rv, R600_ARRAY_2D_TILED_THIN1, false);
    test_solid(rv, R600_ARRAY_LINEAR_ALIGNED, true);
    test_solid(rv, R600_ARRAY_2D_TILED_THIN1, true);
    test_copy(rv, R600_ARRAY_LINEAR_ALIGNED, false, 16);
    test_copy(rv, R600_ARRAY_2D_TILED_THIN1, false, 16);
    test_copy(rv, R600_ARRAY_LINEAR_ALIGNED, false, 32);
    test_depth(rv, R600_ARRAY_LINEAR_ALIGNED);
    test_depth(rv, R600_ARRAY_2D_TILED_THIN1);
    r600vk_destroy(rv);
    printf(fails ? "FAIL\n" : "PASS\n");
    return fails != 0;
}
