/* Replay a draw captured with R600VK_CAPTURE_DIR (see r600vk_draw.c) against the Vulkan renderer.
 *   r600vk-replay cap000.r6cap [out.ppm]
 * Identity GPU-address -> VRAM mapping below VRAM_SIZE; everything else is served from the capture.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include "r600vk.h"

#define VRAM_SIZE (512ull << 20)
#define GART_BASE 0x10000000ull   /* addresses above are 'system memory' (not VRAM) like the device's GART window */

static uint8_t *vram;
struct blob { uint64_t addr, len; uint8_t *data; } blobs[4096];
static int nblobs;

static bool g2v(void *o, uint64_t a, uint64_t *off, uint64_t *contig)
{
    (void)o;
    if (a >= GART_BASE || a >= VRAM_SIZE) {
        return false;
    }
    *off = a;
    if (contig) {
        *contig = VRAM_SIZE - a;
    }
    return true;
}

static bool rd(void *o, uint64_t a, void *dst, uint64_t len)
{
    (void)o;
    for (int i = nblobs - 1; i >= 0; i--) {
        if (a >= blobs[i].addr && a + len <= blobs[i].addr + blobs[i].len) {
            memcpy(dst, blobs[i].data + (a - blobs[i].addr), len);
            return true;
        }
    }
    return false;
}

static bool wr(void *o, uint64_t a, const void *src, uint64_t len)
{
    (void)o;
    for (int i = nblobs - 1; i >= 0; i--) {
        if (a >= blobs[i].addr && a + len <= blobs[i].addr + blobs[i].len) {
            memcpy(blobs[i].data + (a - blobs[i].addr), src, len);
            return true;
        }
    }
    printf("replay: write to unmapped %#llx+%llu\n", (unsigned long long)a, (unsigned long long)len);
    return true;
}

int main(int argc, char **argv)
{
    FILE *f;
    uint32_t hdr[4];
    r600_draw *d;
    r600vk_host_iface h = { 0 };
    r600vk_config cfg = { .device_index = -1, .tiling_npipes = 2, .tiling_nbanks = 4, .tiling_group_size = 256 };
    r600vk *rv;
    int rc, loops = 1, dosync = 0, fillrt = 0;
    uint8_t *before = NULL;

    if (argc < 2 || !(f = fopen(argv[1], "rb"))) {
        fprintf(stderr, "usage: %s cap.r6cap [out.ppm]\n", argv[0]);
        return 2;
    }
    vram = mmap(NULL, VRAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (fread(hdr, sizeof(hdr), 1, f) != 1 || hdr[0] != 0x50414352u || hdr[2] != sizeof(*d)) {
        fprintf(stderr, "bad capture (struct size %u vs %zu)\n", hdr[2], sizeof(*d));
        return 2;
    }
    d = malloc(sizeof(*d));
    if (fread(d, sizeof(*d), 1, f) != 1) {
        return 2;
    }
    for (;;) {
        uint64_t bh[2];

        if (fread(bh, sizeof(bh), 1, f) != 1) {
            break;
        }
        blobs[nblobs].addr = bh[0];
        blobs[nblobs].len = bh[1];
        blobs[nblobs].data = malloc(bh[1]);
        if (fread(blobs[nblobs].data, 1, bh[1], f) != bh[1]) {
            break;
        }
        if (bh[0] < VRAM_SIZE && bh[0] + bh[1] <= VRAM_SIZE) {
            memcpy(vram + bh[0], blobs[nblobs].data, bh[1]);
        }
        nblobs++;
    }
    for (int i = 0; i < nblobs; i++) {
        if (blobs[i].addr == 0xF000000000000000ull) {
            d->imm_indices = (const uint32_t *)blobs[i].data;
        }
    }
    printf("replay: %d blobs, prim %u n %u\n", nblobs, d->prim_type, d->num_indices);
    h.vram = vram;
    h.vram_size = VRAM_SIZE;
    h.gpu_to_vram = g2v;
    h.read_gpu_mem = rd;
    h.write_gpu_mem = wr;
    if (hdr[3]) {
        cfg.tiling_npipes = hdr[3] & 0xff;
        cfg.tiling_nbanks = (hdr[3] >> 8) & 0xff;
        cfg.tiling_group_size = ((hdr[3] >> 16) & 0xff) * 256;
    }
    for (int i = 2; i < argc; i++) {
        if (!strncmp(argv[i], "-pipes=", 7)) {
            cfg.tiling_npipes = atoi(argv[i] + 7);
        } else if (!strncmp(argv[i], "-banks=", 7)) {
            cfg.tiling_nbanks = atoi(argv[i] + 7);
        }
    }
    rv = r600vk_create(&h, &cfg);
    if (!rv) {
        return 1;
    }
    {
        uint64_t cb = (uint64_t)d->context[(0x28040 - R600_CONTEXT_REG_BASE) / 4] << 8;

        for (int i = 0; i < nblobs; i++) {
            if (blobs[i].addr == cb) {
                uint64_t nz = 0;

                for (uint64_t k = 0; k < blobs[i].len; k++) {
                    nz += blobs[i].data[k] != 0;
                }
                printf("RT blob %#llx BEFORE: %llu nonzero bytes\n", (unsigned long long)cb, (unsigned long long)nz);
                before = malloc(blobs[i].len);
                memcpy(before, blobs[i].data, blobs[i].len);
            }
        }
    }
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "-fillrt")) {
            fillrt = 1;
        } else if (!strcmp(argv[i], "-nocull")) {
            d->context[(0x28814 - R600_CONTEXT_REG_BASE) / 4] &= ~3u;
        } else if (!strcmp(argv[i], "-nodepth")) {
            d->context[(0x28800 - R600_CONTEXT_REG_BASE) / 4] = 0;
        } else if (!strcmp(argv[i], "-flipface")) {
            d->context[(0x28814 - R600_CONTEXT_REG_BASE) / 4] ^= 4u;
        } else if (!strcmp(argv[i], "-noscissor")) {
            d->context[(0x28204 - R600_CONTEXT_REG_BASE) / 4] = 0;
            d->context[(0x28208 - R600_CONTEXT_REG_BASE) / 4] = 0;
            d->context[(0x28240 - R600_CONTEXT_REG_BASE) / 4] = 0;
            d->context[(0x28244 - R600_CONTEXT_REG_BASE) / 4] = 0;
        } else if (!strcmp(argv[i], "-sync")) {
            dosync = 1;
        } else if (!strncmp(argv[i], "-tex=", 5)) {
            /* handled after the draw (see below) */
        } else if (!strncmp(argv[i], "-n", 2)) {
            loops = atoi(argv[i] + 2);
        } else if (!strcmp(argv[i], "-trilist")) {
            d->prim_type = R600_PT_TRILIST;
        }
    }
    if (fillrt) {
        uint64_t cb = (uint64_t)d->context[(0x28040 - R600_CONTEXT_REG_BASE) / 4] << 8;

        uint64_t fl = 256 * 256 * 4, bl = 0;

        for (int i = 0; i < nblobs; i++) {
            if (blobs[i].addr == cb) {
                bl = blobs[i].len;
            }
        }
        if (bl && bl < fl) {
            fl = bl;
        }
        memset(vram + cb, 0xaa, fl);
        r600vk_dirty(rv, cb, fl);
        if (before) {
            memset(before, 0xaa, bl < fl ? bl : fl);
        }
    }
    {
        struct timespec t0, t1;

        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int k = 0; k < loops; k++) {
            rc = r600vk_draw(rv, d);
            if (dosync) {
                r600vk_sync(rv, 0, 1ull << 30);
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (loops > 1) {
            printf("%d draws: %.3f ms/draw\n", loops, ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / loops);
        }
    }
    printf("draw rc=%d\n", rc);
    r600vk_wait_idle(rv);
    r600vk_sync(rv, 0, 1ull << 30);
    for (int i = 3; i < argc; i++) {
        unsigned long long a;
        unsigned w, h, p, m, bp;
        char out[256];

        if (!strncmp(argv[i], "-texb=", 6) && sscanf(argv[i] + 6, "%llx:%u:%u:%u:%u:%u:%255s", &a, &w, &h, &p, &m, &bp, out) == 7) {
            /* raw texel dump (any bytes per pixel) as PGM of the first byte, through the renderer's tiler */
            r600vk_surface su = { .gpu_addr = a, .width = p, .height = h, .pitch_px = p, .bpp = bp, .array_mode = m };
            FILE *fo = fopen(out, "wb");

            if (fo) {
                fprintf(fo, "P5\n%u %u\n255\n", w, h);
                for (unsigned y = 0; y < h; y++) {
                    for (unsigned x = 0; x < w; x++) {
                        fputc(vram[a + r600_surface_offset(&cfg, &su, x, y) + (getenv("REPLAY_TEXB_BYTE") ? atoi(getenv("REPLAY_TEXB_BYTE")) : 0)], fo);
                    }
                }
                fclose(fo);
            }
        }

        if (!strncmp(argv[i], "-tex=", 5) && sscanf(argv[i] + 5, "%llx:%u:%u:%u:%u:%255s", &a, &w, &h, &p, &m, out) == 6) {
            r600vk_surface su = { .gpu_addr = a, .width = w, .height = h, .pitch_px = p, .bpp = 4, .array_mode = m };

            r600vk_dump_ppm(rv, out, &su, 32);
        }
    }
    if (getenv("REPLAY_RTDUMP")) {
        FILE *fo = fopen(getenv("REPLAY_RTDUMP"), "wb");
        uint64_t cb = (uint64_t)d->context[(0x28040 - R600_CONTEXT_REG_BASE) / 4] << 8;

        if (fo) {
            fwrite(vram + cb, 1, getenv("REPLAY_RTLEN") ? strtoull(getenv("REPLAY_RTLEN"), NULL, 0) : (1 << 20), fo);
            fclose(fo);
        }
    }
    {
        uint64_t cb = (uint64_t)d->context[(0x28040 - R600_CONTEXT_REG_BASE) / 4] << 8;
        for (int i = 0; i < nblobs; i++) {
            if (blobs[i].addr == cb) {
                uint64_t nz = 0;

                for (uint64_t k = 0; k < blobs[i].len; k++) {
                    nz += (cb < VRAM_SIZE ? vram[cb + k] : blobs[i].data[k]) != 0;
                }
                if (before) {
                    uint64_t diff = 0;

                    const uint8_t *after = cb < VRAM_SIZE ? vram + cb : blobs[i].data;

                    for (uint64_t k = 0; k < blobs[i].len; k++) {
                        diff += before[k] != after[k];
                    }
                    printf("RT blob bytes changed by the draw: %llu\n", (unsigned long long)diff);
                }
                printf("RT blob %#llx: %llu nonzero bytes after wait_idle (first dword %08x)\n", (unsigned long long)cb,
                       (unsigned long long)nz, *(uint32_t *)blobs[i].data);
            }
        }
    }
    {
        uint32_t size = d->context[(0x28060 - R600_CONTEXT_REG_BASE) / 4], info = d->context[(0x280a0 - R600_CONTEXT_REG_BASE) / 4];
        uint32_t pitch = ((size & 0x3ff) + 1) * 8, hh = (((size >> 10) & 0xfffff) + 1) * 64 / pitch;
        r600vk_surface s = { .gpu_addr = (uint64_t)d->context[(0x28040 - R600_CONTEXT_REG_BASE) / 4] << 8, .width = pitch,
                             .height = hh, .pitch_px = pitch, .bpp = 4, .array_mode = (info >> 8) & 15 };
        uint64_t nz = 0;
        uint8_t *px = malloc((uint64_t)pitch * hh * 4);

        r600vk_sync(rv, s.gpu_addr, 1ull << 30);
        r600vk_scanout(rv, &s, 32, px, pitch * 4);
        for (uint64_t i = 0; i < (uint64_t)pitch * hh; i++) {
            nz += px[i * 4] || px[i * 4 + 1] || px[i * 4 + 2];
        }
        printf("RT0 %ux%u: %llu non-black pixels\n", pitch, hh, (unsigned long long)nz);
        if (argc > 2) {
            r600vk_dump_ppm(rv, argv[2], &s, 32);
        }
    }
    r600vk_destroy(rv);
    return rc != 0;
}
