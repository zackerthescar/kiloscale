/*
 * R600 surface tiling (CPU reference implementation).
 *
 * Derived from the address computation of AMD's addrlib (MIT), as shipped in Mesa
 * (src/amd/addrlib, ComputeSurfaceAddrFromCoord{Micro,Macro}Tiled).  The R6xx pipe selection for
 * 4/8 pipes follows the Evergreen-style XOR pattern and is unverified; 1/2-pipe is exact.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <string.h>
#include "r600vk.h"

#define BIT(v, n) (((v) >> (n)) & 1u)

static uint32_t log2u(uint32_t v)
{
    uint32_t r = 0;

    while (v > 1) {
        v >>= 1;
        r++;
    }
    return r;
}

static uint32_t pixel_in_micro(uint32_t x, uint32_t y, uint32_t bpp_bits, bool depth)
{
    uint32_t x0 = BIT(x, 0), x1 = BIT(x, 1), x2 = BIT(x, 2);
    uint32_t y0 = BIT(y, 0), y1 = BIT(y, 1), y2 = BIT(y, 2);

    if (depth) {
        return x0 | y0 << 1 | x1 << 2 | y1 << 3 | x2 << 4 | y2 << 5;
    }
    switch (bpp_bits) {
    case 8:
        return x0 | x1 << 1 | x2 << 2 | y1 << 3 | y0 << 4 | y2 << 5;
    case 16:
        return x0 | x1 << 1 | x2 << 2 | y0 << 3 | y1 << 4 | y2 << 5;
    case 32:
        return x0 | x1 << 1 | y0 << 2 | x2 << 3 | y1 << 4 | y2 << 5;
    case 64:
        return x0 | y0 << 1 | x1 << 2 | x2 << 3 | y1 << 4 | y2 << 5;
    default: /* 128 */
        return y0 | x0 << 1 | x1 << 2 | x2 << 3 | y1 << 4 | y2 << 5;
    }
}

/*
 * R6xx macro-tile geometry follows the kernel's CS checker (r600_cs.c r600_get_array_mode_alignment):
 * pitch is aligned to 8 * nbanks (x selects the bank), height to 8 * npipes (y selects the pipe).
 * The exact XOR swizzle is unverified (see docs/vk-notes.md): pipe = ty ^ tx (low bits), bank = tx ^ (ty >> npb).
 */
static uint32_t pipe_from_coord(uint32_t x, uint32_t y, uint32_t npipes)
{
    uint32_t tx = x / 8, ty = y / 8, m = npipes - 1;

    return npipes > 1 ? ((ty ^ tx) & m) : 0;
}

static uint32_t bank_from_coord(uint32_t x, uint32_t y, uint32_t npipes, uint32_t nbanks)
{
    uint32_t tx = x / 8, ty = y / 8;

    return nbanks > 1 ? ((tx ^ (ty / npipes)) & (nbanks - 1)) : 0;
}

static void cfg_defaults(const r600vk_config *c, uint32_t *np, uint32_t *nb, uint32_t *gs)
{
    *np = c && c->tiling_npipes ? c->tiling_npipes : 2;     /* RV630 */
    *nb = c && c->tiling_nbanks ? c->tiling_nbanks : 4;
    *gs = c && c->tiling_group_size ? c->tiling_group_size : 256;
}

static uint64_t offset_in_slice(const r600vk_config *cfg, const r600vk_surface *s, uint32_t x, uint32_t y,
                                uint32_t slice)
{
    uint32_t bpp_bits = s->bpp * 8;
    bool depth = s->flags & R600VK_SURF_DEPTH;
    uint32_t np, nb, gs;

    cfg_defaults(cfg, &np, &nb, &gs);
    switch (s->array_mode) {
    case R600_ARRAY_1D_TILED_THIN1: {
        uint64_t tile_bytes = 64 * s->bpp;
        uint64_t tile = (uint64_t)(y / 8) * (s->pitch_px / 8) + x / 8;

        return tile * tile_bytes + (uint64_t)pixel_in_micro(x, y, bpp_bits, depth) * s->bpp;
    }
    case R600_ARRAY_2D_TILED_THIN1: {
        uint32_t tile_bytes = 64 * s->bpp;
        uint32_t mt_pitch = 8 * nb;
        uint32_t mt_height = 8 * np;
        uint64_t mt_bytes = (uint64_t)tile_bytes * (mt_pitch / 8) * (mt_height / 8) / (np * nb);
        uint32_t per_row = s->pitch_px / mt_pitch;
        uint64_t mt_off = ((uint64_t)(y / mt_height) * per_row + x / mt_pitch) * mt_bytes;
        uint64_t total = mt_off + (uint64_t)pixel_in_micro(x, y, bpp_bits, depth) * s->bpp;
        uint32_t pipe = pipe_from_coord(x, y, np);
        uint32_t bank = (bank_from_coord(x, y, np, nb) ^ ((nb / 2 - 1) * slice)) & (nb - 1);
        uint32_t pib = log2u(gs), npb = log2u(np);
        uint64_t pi_mask = (1u << pib) - 1;
        uint64_t pi_off = total & pi_mask;
        uint64_t rest = total >> pib;     /* bank interleave = 1 -> no bits */

        return pi_off | (uint64_t)pipe << pib | rest << (pib + npb + log2u(nb)) |
               (uint64_t)bank << (pib + npb);
    }
    default: {
        uint64_t pitch = s->pitch_px ? s->pitch_px : s->width;

        return (y * pitch + x) * s->bpp;
    }
    }
}

uint64_t r600_surface_offset_slice(const r600vk_config *cfg, const r600vk_surface *s, uint32_t x, uint32_t y,
                                   uint32_t slice)
{
    return slice * r600_surface_size(cfg, s) + offset_in_slice(cfg, s, x, y, slice);
}

uint64_t r600_surface_offset(const r600vk_config *cfg, const r600vk_surface *s, uint32_t x, uint32_t y)
{
    return offset_in_slice(cfg, s, x, y, 0);
}

uint64_t r600_surface_size(const r600vk_config *cfg, const r600vk_surface *s)
{
    uint32_t np, nb, gs;
    uint64_t h = s->height;

    cfg_defaults(cfg, &np, &nb, &gs);
    if (s->array_mode == R600_ARRAY_2D_TILED_THIN1) {
        h = (h + 8 * np - 1) / (8 * np) * (8 * np);
    } else if (s->array_mode == R600_ARRAY_1D_TILED_THIN1) {
        h = (h + 7) & ~7ull;
    }
    return h * s->pitch_px * s->bpp;
}

/* Micro-tile pixel offset tables (index = (y&7)*8 + (x&7)) in bytes. */
static void micro_table(uint32_t bpp, bool depth, uint32_t tab[64])
{
    for (uint32_t y = 0; y < 8; y++) {
        for (uint32_t x = 0; x < 8; x++) {
            tab[y * 8 + x] = pixel_in_micro(x, y, bpp * 8, depth) * bpp;
        }
    }
}

static inline void px_copy(uint8_t *dst, const uint8_t *src, uint32_t bpp)
{
    switch (bpp) {
    case 1: *dst = *src; break;
    case 2: memcpy(dst, src, 2); break;
    case 4: memcpy(dst, src, 4); break;
    case 8: memcpy(dst, src, 8); break;
    default: memcpy(dst, src, bpp); break;
    }
}

static void copy_pixels(const r600vk_config *cfg, const r600vk_surface *s, uint8_t *surf,
                        uint8_t *lin, uint32_t lpitch, bool to_surf, uint32_t slice, uint32_t row0, uint32_t row1)
{
    uint32_t np, nb, gs, bpp = s->bpp, tab[64];
    bool depth = s->flags & R600VK_SURF_DEPTH;

    cfg_defaults(cfg, &np, &nb, &gs);
    surf += slice * r600_surface_size(cfg, s);
    if (s->array_mode != R600_ARRAY_1D_TILED_THIN1 && s->array_mode != R600_ARRAY_2D_TILED_THIN1) {
        uint64_t pitch = s->pitch_px ? s->pitch_px : s->width;

        for (uint32_t y = row0; y < s->height && y < row1; y++) {
            uint8_t *a = surf + y * pitch * bpp, *b = lin + (uint64_t)y * lpitch;

            if (to_surf) {
                memcpy(a, b, (uint64_t)s->width * bpp);
            } else {
                memcpy(b, a, (uint64_t)s->width * bpp);
            }
        }
        return;
    }
    micro_table(bpp, depth, tab);
    {
        uint32_t tile_bytes = 64 * bpp;
        uint32_t pib = log2u(gs), npb = log2u(np), nbb = log2u(nb);
        uint32_t mt_pitch = 8 * nb, mt_height = 8 * np;
        uint32_t per_row = s->pitch_px / mt_pitch;
        bool two_d = s->array_mode == R600_ARRAY_2D_TILED_THIN1;

        for (uint32_t ty = row0 / 8; ty * 8 < s->height && ty * 8 < row1; ty++) {
            for (uint32_t tx = 0; tx * 8 < s->width; tx++) {
                uint32_t x0 = tx * 8, y0 = ty * 8;
                uint64_t total0, pi_mask = ((uint64_t)1 << pib) - 1;
                uint32_t pipe = 0, bank = 0;

                if (two_d) {
                    total0 = ((uint64_t)(y0 / mt_height) * per_row + x0 / mt_pitch) * tile_bytes;
                    pipe = pipe_from_coord(x0, y0, np);
                    bank = (bank_from_coord(x0, y0, np, nb) ^ ((nb / 2 - 1) * slice)) & (nb - 1);
                } else {
                    total0 = ((uint64_t)ty * (s->pitch_px / 8) + tx) * tile_bytes;
                }
                if (bpp == 4 && x0 + 8 <= s->width && y0 + 8 <= s->height) {
                    /* full 8x8 micro tile of 32-bit pixels: no per-pixel bounds checks or size switch */
                    uint64_t base = two_d ? 0 : total0;
                    uint8_t *tilep;

                    if (two_d) {
                        uint64_t o0 = (total0 & pi_mask) | (uint64_t)pipe << pib |
                                      (total0 >> pib) << (pib + npb + nbb) | (uint64_t)bank << (pib + npb);

                        tilep = surf + o0;     /* micro tile of 256 bytes never crosses a group boundary */
                    } else {
                        tilep = surf + base;
                    }
                    for (uint32_t py = 0; py < 8; py++) {
                        uint8_t *brow = lin + (uint64_t)(y0 + py) * lpitch + (uint64_t)x0 * 4;

                        for (uint32_t px = 0; px < 8; px++) {
                            uint32_t *a32 = (uint32_t *)(tilep + (tab[py * 8 + px] - tab[0]));
                            uint32_t *b32 = (uint32_t *)(brow + px * 4);

                            if (to_surf) {
                                memcpy(a32, b32, 4);
                            } else {
                                memcpy(b32, a32, 4);
                            }
                        }
                    }
                    continue;
                }
                for (uint32_t py = 0; py < 8 && y0 + py < s->height; py++) {
                    for (uint32_t px = 0; px < 8 && x0 + px < s->width; px++) {
                        uint64_t total = total0 + tab[py * 8 + px], o;
                        uint8_t *a, *b = lin + (uint64_t)(y0 + py) * lpitch + (uint64_t)(x0 + px) * bpp;

                        if (two_d) {
                            o = (total & pi_mask) | (uint64_t)pipe << pib |
                                (total >> pib) << (pib + npb + nbb) | (uint64_t)bank << (pib + npb);
                        } else {
                            o = total;
                        }
                        a = surf + o;
                        if (to_surf) {
                            px_copy(a, b, bpp);
                        } else {
                            px_copy(b, a, bpp);
                        }
                    }
                }
            }
        }
    }
}

void r600_surface_untile(const r600vk_config *cfg, const r600vk_surface *s, const uint8_t *surf,
                         uint8_t *linear, uint32_t linear_pitch_bytes)
{
    copy_pixels(cfg, s, (uint8_t *)surf, linear, linear_pitch_bytes, false, 0, 0, UINT32_MAX);
}

void r600_surface_untile_slice(const r600vk_config *cfg, const r600vk_surface *s, const uint8_t *surf,
                               uint8_t *linear, uint32_t linear_pitch_bytes, uint32_t slice)
{
    copy_pixels(cfg, s, (uint8_t *)surf, linear, linear_pitch_bytes, false, slice, 0, UINT32_MAX);
}

void r600_surface_tile_slice(const r600vk_config *cfg, const r600vk_surface *s, uint8_t *surf,
                             const uint8_t *linear, uint32_t linear_pitch_bytes, uint32_t slice)
{
    copy_pixels(cfg, s, surf, (uint8_t *)linear, linear_pitch_bytes, true, slice, 0, UINT32_MAX);
}

void r600_surface_tile(const r600vk_config *cfg, const r600vk_surface *s, uint8_t *surf,
                       const uint8_t *linear, uint32_t linear_pitch_bytes)
{
    copy_pixels(cfg, s, surf, (uint8_t *)linear, linear_pitch_bytes, true, 0, 0, UINT32_MAX);
}

void r600_cfg_geometry(const r600vk_config *cfg, uint32_t *npipes, uint32_t *nbanks, uint32_t *group_bytes)
{
    cfg_defaults(cfg, npipes, nbanks, group_bytes);
}

void r600_surface_tile_rows(const r600vk_config *cfg, const r600vk_surface *s, uint8_t *surf,
                            const uint8_t *linear, uint32_t linear_pitch_bytes, uint32_t slice, uint32_t row0, uint32_t row1)
{
    copy_pixels(cfg, s, surf, (uint8_t *)linear, linear_pitch_bytes, true, slice, row0, row1);
}
