/* Unit test for the UVD message/bitstream parsers using messages captured from Mesa r600 VA-API
 * (ffmpeg -hwaccel vaapi, 640x360 Main profile).  Build: see tests/device/run_all.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "r600_uvd.h"

static uint8_t *slurp(const char *dir, const char *name, size_t *n)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(*n + 4);
    if (fread(b, 1, *n, f) != *n) exit(2);
    fclose(f);
    return b;
}

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } else printf("PASS %s\n", #c); } while (0)

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "tests/device/data";
    size_t n;
    uint32_t handle, w, h;
    r600_uvd_codec codec;
    uint8_t *m = slurp(dir, "uvd-0002-msg-type0.bin", &n);

    CHECK(r600_uvd_parse_create_msg((uint32_t *)m, n / 4, &handle, &codec, &w, &h) == 0);
    CHECK(codec == R600_UVD_CODEC_H264 && w == 640 && h == 368 && handle != 0);
    free(m);

    for (int k = 3; k <= 4; k++) {
        char nm[64];
        size_t nb;
        r600_uvd_h264_pic *pic = calloc(1, sizeof(*pic));

        snprintf(nm, sizeof(nm), "uvd-%04d-msg-type1.bin", k);
        m = slurp(dir, nm, &n);
        snprintf(nm, sizeof(nm), "uvd-%04d-bitstream.bin", k);
        uint8_t *bs = slurp(dir, nm, &nb);

        CHECK(r600_uvd_parse_decode_msg((uint32_t *)m, n / 4, pic) == 0);
        CHECK(pic->seq.width == 640 && pic->seq.height == 368);
        CHECK(pic->seq.profile_idc == 77 && pic->seq.chroma_format_idc == 1);
        CHECK(pic->seq.frame_mbs_only_flag && pic->pps.entropy_coding_mode_flag);
        CHECK(pic->target.pitch_luma == 768 && pic->target.array_mode == R600_ARRAY_LINEAR_ALIGNED);
        CHECK(r600_uvd_find_slices(bs, nb, pic) == 0);
        CHECK(pic->num_slices == 1 && pic->slices[0].offset == 0 && pic->slices[0].size == pic->bitstream_size);
        CHECK(!pic->field_pic && pic->frame_num == (uint32_t)(k - 3));
        CHECK(k == 3 ? (pic->idr && pic->num_refs == 0) : (!pic->idr && pic->num_refs >= 1));
        free(pic); free(m); free(bs);
    }
    printf(fails ? "RESULT: FAIL %d\n" : "RESULT: ALL PASS\n", fails);
    return fails != 0;
}
