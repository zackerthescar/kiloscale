/* Tiling bijection + round-trip tests. SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "r600vk.h"

static int check(const r600vk_config *cfg, uint32_t mode, uint32_t bpp, uint32_t w, uint32_t h,
                 uint32_t pitch, uint32_t flags)
{
    r600vk_surface s = { .width = w, .height = h, .pitch_px = pitch, .bpp = bpp,
                         .array_mode = mode, .flags = flags };
    uint64_t size = r600_surface_size(cfg, &s);
    uint8_t *surf = calloc(1, size), *lin = malloc((uint64_t)w * h * bpp), *back = calloc(1, (uint64_t)w * h * bpp);
    uint32_t pw = pitch, ph = size / bpp / pitch;
    uint8_t *seen = calloc(1, size / bpp);
    int bad = 0;

    /* every pixel of the padded surface must map to a distinct slot inside the allocation */
    for (uint32_t y = 0; y < ph; y++) {
        for (uint32_t x = 0; x < pw; x++) {
            uint64_t o = r600_surface_offset(cfg, &s, x, y);
            if (o % bpp || o / bpp >= size / bpp || seen[o / bpp]++) {
                bad++;
            }
        }
    }
    for (uint64_t i = 0; i < (uint64_t)w * h * bpp; i++) {
        lin[i] = rand();
    }
    r600_surface_tile(cfg, &s, surf, lin, w * bpp);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            if (memcmp(surf + r600_surface_offset(cfg, &s, x, y), lin + ((uint64_t)y * w + x) * bpp, bpp)) {
                bad++;
            }
        }
    }
    r600_surface_untile(cfg, &s, surf, back, w * bpp);
    if (memcmp(lin, back, (uint64_t)w * h * bpp)) {
        bad++;
    }
    if (mode != R600_ARRAY_LINEAR_ALIGNED) {
        uint8_t *big = malloc(size * 4), *out = malloc((uint64_t)w * h * bpp);

        for (uint64_t i = 0; i < size * 4; i++) {
            big[i] = rand();
        }
        for (uint32_t sl = 0; sl < 4; sl += 3) {
            r600_surface_untile_slice(cfg, &s, big, out, w * bpp, sl);
            for (uint32_t y = 0; y < h; y++) {
                for (uint32_t x = 0; x < w; x++) {
                    if (memcmp(big + r600_surface_offset_slice(cfg, &s, x, y, sl), out + ((uint64_t)y * w + x) * bpp, bpp)) {
                        bad++;
                    }
                }
            }
        }
        free(big);
        free(out);
    }
    printf("mode=%u bpp=%u %ux%u pitch=%u pipes=%u banks=%u: %s\n", mode, bpp, w, h, pitch,
           cfg->tiling_npipes, cfg->tiling_nbanks, bad ? "FAIL" : "ok");
    free(surf); free(lin); free(back); free(seen);
    return bad != 0;
}

int main(void)
{
    int fail = 0;
    static const uint32_t bpps[] = { 1, 2, 4, 8, 16 };
    static const uint32_t pipes[] = { 1, 2, 4, 8 }, banks[] = { 4, 8 };

    for (int pi = 0; pi < 4; pi++) {
        for (int bi = 0; bi < 2; bi++) {
            r600vk_config cfg = { .tiling_npipes = pipes[pi], .tiling_nbanks = banks[bi],
                                  .tiling_group_size = 256 };
            for (int k = 0; k < 5; k++) {
                uint32_t mtp = 8 * banks[bi] * (256 / (64 * bpps[k]) ? 256 / (64 * bpps[k]) : 1);
                uint32_t pitch = (200 + mtp - 1) / mtp * mtp;
                fail |= check(&cfg, R600_ARRAY_2D_TILED_THIN1, bpps[k], 200, 77, pitch, 0);
                fail |= check(&cfg, R600_ARRAY_2D_TILED_THIN1, bpps[k], 200, 77, pitch, R600VK_SURF_DEPTH);
                if (!pi && !bi) {
                    fail |= check(&cfg, R600_ARRAY_1D_TILED_THIN1, bpps[k], 100, 37, 104, 0);
                    fail |= check(&cfg, R600_ARRAY_LINEAR_ALIGNED, bpps[k], 100, 37, 128, 0);
                }
            }
        }
    }
    printf(fail ? "FAIL\n" : "PASS\n");
    return fail;
}
