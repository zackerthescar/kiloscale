/*
 * KiloScale R600: UVD message / bitstream parsers (no QEMU dependencies, unit-testable).
 *
 * Wire format = Mesa's struct ruvd_msg (src/gallium/drivers/r600/radeon_uvd.h, also what Apple's
 * ATIRadeonX2000VADriver::SetDecodeMessageFields builds).  Dword indices below are into the
 * little-endian message buffer.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <stddef.h>
#include <string.h>

#include "r600_uvd.h"

/* common header */
#define M_SIZE          0
#define M_TYPE          1
#define M_HANDLE        2
#define M_FEEDBACK_NO   3
#define M_STREAM_TYPE   4
/* create body */
#define C_WIDTH         7
#define C_HEIGHT        8
/* decode body */
#define D_FLAGS         5
#define D_WIDTH         6
#define D_HEIGHT        7
#define D_DPB_SIZE      9
#define D_BSD_SIZE      22
#define D_DT_PITCH      28
#define D_DT_TILING     29
#define D_DT_ARRAY      30
#define D_DT_FIELD      31
#define D_DT_LUMA_TOP   32
#define D_DT_LUMA_BOT   33
#define D_DT_CHROMA_TOP 34
#define D_DT_CHROMA_BOT 35
#define D_DT_SURF_TILE  36
#define D_CODEC         56

/* struct ruvd_h264 (radeon_uvd.h) */
typedef struct {
    uint32_t profile;
    uint32_t level;
    uint32_t sps_info_flags;
    uint32_t pps_info_flags;
    uint8_t  chroma_format;
    uint8_t  bit_depth_luma_minus8;
    uint8_t  bit_depth_chroma_minus8;
    uint8_t  log2_max_frame_num_minus4;
    uint8_t  pic_order_cnt_type;
    uint8_t  log2_max_pic_order_cnt_lsb_minus4;
    uint8_t  num_ref_frames;
    uint8_t  reserved_8bit;
    int8_t   pic_init_qp_minus26;
    int8_t   pic_init_qs_minus26;
    int8_t   chroma_qp_index_offset;
    int8_t   second_chroma_qp_index_offset;
    uint8_t  num_slice_groups_minus1;
    uint8_t  slice_group_map_type;
    uint8_t  num_ref_idx_l0_active_minus1;
    uint8_t  num_ref_idx_l1_active_minus1;
    uint16_t slice_group_change_rate_minus1;
    uint16_t reserved_16bit_1;
    uint8_t  scaling_list_4x4[6][16];
    uint8_t  scaling_list_8x8[2][64];
    uint32_t frame_num;
    uint32_t frame_num_list[16];
    int32_t  curr_field_order_cnt_list[2];
    int32_t  field_order_cnt_list[16][2];
    uint32_t decoded_pic_idx;
    uint32_t curr_pic_ref_frame_num;
    uint8_t  ref_frame_list[16];
} uvd_h264_msg;

_Static_assert(offsetof(uvd_h264_msg, scaling_list_4x4) == 36, "ruvd_h264 layout");
_Static_assert(offsetof(uvd_h264_msg, frame_num) == 260, "ruvd_h264 layout");
_Static_assert(offsetof(uvd_h264_msg, field_order_cnt_list) == 336, "ruvd_h264 layout");

static const uint8_t zz4[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
static const uint8_t zz8[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

int r600_uvd_parse_create_msg(const uint32_t *msg, size_t len_dw, uint32_t *handle,
                              r600_uvd_codec *codec, uint32_t *width, uint32_t *height)
{
    if (len_dw < 12 || msg[M_TYPE] != 0 || !msg[M_HANDLE]) {
        return -EINVAL;
    }
    *handle = msg[M_HANDLE];
    *codec = (r600_uvd_codec)msg[M_STREAM_TYPE];
    *width = msg[C_WIDTH];
    *height = msg[C_HEIGHT];
    return 0;
}

int r600_uvd_parse_decode_msg(const uint32_t *msg, size_t len_dw, r600_uvd_h264_pic *pic)
{
    uvd_h264_msg h;
    size_t need = D_CODEC + sizeof(h) / 4;

    if (len_dw < need || msg[M_TYPE] != 1 || !msg[M_HANDLE]) {
        return -EINVAL;
    }
    if (msg[M_STREAM_TYPE] != R600_UVD_CODEC_H264) {
        return -ENOTSUP;
    }
    memcpy(&h, msg + D_CODEC, sizeof(h));
    memset(pic, 0, sizeof(*pic));

    pic->stream_handle = msg[M_HANDLE];
    pic->feedback_id = msg[M_FEEDBACK_NO];

    /* sequence */
    pic->seq.profile_idc = h.profile == 0 ? 66 : h.profile == 1 ? 77 : 100;
    pic->seq.level_idc = (uint8_t)h.level;
    pic->seq.chroma_format_idc = h.chroma_format;
    pic->seq.bit_depth_luma_minus8 = h.bit_depth_luma_minus8;
    pic->seq.bit_depth_chroma_minus8 = h.bit_depth_chroma_minus8;
    pic->seq.log2_max_frame_num_minus4 = h.log2_max_frame_num_minus4;
    pic->seq.pic_order_cnt_type = h.pic_order_cnt_type;
    pic->seq.log2_max_pic_order_cnt_lsb_minus4 = h.log2_max_pic_order_cnt_lsb_minus4;
    pic->seq.num_ref_frames = h.num_ref_frames;
    pic->seq.direct_8x8_inference_flag = h.sps_info_flags & 1;
    pic->seq.mb_adaptive_frame_field_flag = (h.sps_info_flags >> 1) & 1;
    pic->seq.frame_mbs_only_flag = (h.sps_info_flags >> 2) & 1;
    pic->seq.delta_pic_order_always_zero_flag = (h.sps_info_flags >> 3) & 1;
    pic->seq.width = (uint16_t)msg[D_WIDTH];
    pic->seq.height = (uint16_t)msg[D_HEIGHT];

    /* picture parameters */
    pic->pps.pic_init_qp_minus26 = h.pic_init_qp_minus26;
    pic->pps.pic_init_qs_minus26 = h.pic_init_qs_minus26;
    pic->pps.chroma_qp_index_offset = h.chroma_qp_index_offset;
    pic->pps.second_chroma_qp_index_offset = h.second_chroma_qp_index_offset;
    pic->pps.num_ref_idx_l0_default_active_minus1 = h.num_ref_idx_l0_active_minus1;
    pic->pps.num_ref_idx_l1_default_active_minus1 = h.num_ref_idx_l1_active_minus1;
    pic->pps.num_slice_groups_minus1 = h.num_slice_groups_minus1;
    pic->pps.transform_8x8_mode_flag = h.pps_info_flags & 1;
    pic->pps.redundant_pic_cnt_present_flag = (h.pps_info_flags >> 1) & 1;
    pic->pps.constrained_intra_pred_flag = (h.pps_info_flags >> 2) & 1;
    pic->pps.deblocking_filter_control_present_flag = (h.pps_info_flags >> 3) & 1;
    pic->pps.weighted_bipred_idc = (h.pps_info_flags >> 4) & 3;
    pic->pps.weighted_pred_flag = (h.pps_info_flags >> 6) & 1;
    pic->pps.bottom_field_pic_order_in_frame_present_flag = (h.pps_info_flags >> 7) & 1;
    pic->pps.entropy_coding_mode_flag = (h.pps_info_flags >> 8) & 1;

    /* scaling lists: the message carries them in raster order (VAIQMatrixBufferH264), Vulkan wants
     * the bitstream (zigzag) order.  All-16 = flat = no scaling matrix. */
    {
        bool flat = true;

        for (int l = 0; l < 6; l++) {
            for (int i = 0; i < 16; i++) {
                flat &= h.scaling_list_4x4[l][i] == 16;
            }
        }
        for (int l = 0; l < 2; l++) {
            for (int i = 0; i < 64; i++) {
                flat &= h.scaling_list_8x8[l][i] == 16;
            }
        }
        pic->pps.scaling_matrix_present = !flat;
        if (!flat) {
            for (int l = 0; l < 6; l++) {
                for (int i = 0; i < 16; i++) {
                    pic->pps.scaling_list_4x4[l][i] = h.scaling_list_4x4[l][zz4[i]];
                }
            }
            for (int l = 0; l < 2; l++) {
                for (int i = 0; i < 64; i++) {
                    pic->pps.scaling_list_8x8[l][i] = h.scaling_list_8x8[l][zz8[i]];
                }
            }
        }
    }

    /* current picture */
    pic->frame_num = h.frame_num;
    pic->curr_poc[0] = h.curr_field_order_cnt_list[0];
    pic->curr_poc[1] = h.curr_field_order_cnt_list[1];
    pic->mbaff = pic->seq.mb_adaptive_frame_field_flag;     /* refined by find_slices (field_pic) */

    /* raw reference list: validity is decided in find_slices() (needs the IDR flag) */
    pic->num_refs = 16;
    for (int i = 0; i < 16; i++) {
        pic->refs[i].valid = true;
        pic->refs[i].dpb_idx = 0xff;            /* the device maps frame_num/poc -> DPB slot */
        pic->refs[i].frame_num = h.frame_num_list[i];
        pic->refs[i].poc[0] = h.field_order_cnt_list[i][0];
        pic->refs[i].poc[1] = h.field_order_cnt_list[i][1];
        pic->refs[i].top_field_ref = pic->refs[i].poc[0] != 0x7fffffff;
        pic->refs[i].bottom_field_ref = pic->refs[i].poc[1] != 0x7fffffff;
    }

    /* decoding target: addresses are RELATIVE to the DT buffer; the device adds the base */
    pic->target.gpu_addr_luma = msg[D_DT_LUMA_TOP];
    pic->target.gpu_addr_chroma = msg[D_DT_CHROMA_TOP];
    pic->target.pitch_luma = msg[D_DT_PITCH];
    pic->target.pitch_chroma = msg[D_DT_PITCH] / 2;
    pic->target.width = msg[D_WIDTH];
    pic->target.height = msg[D_HEIGHT];
    switch (msg[D_DT_ARRAY]) {
    case 2:  pic->target.array_mode = R600_ARRAY_1D_TILED_THIN1; break;
    case 4:  pic->target.array_mode = R600_ARRAY_2D_TILED_THIN1; break;
    default: pic->target.array_mode = R600_ARRAY_LINEAR_ALIGNED; break;
    }
    pic->target.field = 0;
    return msg[D_DT_FIELD] ? -ENOTSUP : 0;      /* interlaced (two-layer) targets: not implemented yet */
}

/* ---- slice scanning ---------------------------------------------------------------------- */

typedef struct { const uint8_t *p; size_t n, pos; uint32_t acc; int bits; } br;

static int br_u1(br *b)
{
    if (b->pos >= b->n * 8) {
        return 0;
    }
    int v = (b->p[b->pos >> 3] >> (7 - (b->pos & 7))) & 1;

    b->pos++;
    return v;
}

static uint32_t br_u(br *b, int n)
{
    uint32_t v = 0;

    while (n--) {
        v = (v << 1) | br_u1(b);
    }
    return v;
}

static uint32_t br_ue(br *b)
{
    int zeros = 0;

    while (!br_u1(b) && zeros < 32 && b->pos < b->n * 8) {
        zeros++;
    }
    return ((1u << zeros) - 1) + br_u(b, zeros);
}

/* Parse the first slice header fields we need (after emulation-prevention removal) */
static void parse_slice_header(const uint8_t *nal, uint32_t size, r600_uvd_h264_pic *pic)
{
    uint8_t rbsp[48];
    size_t n = 0;
    br b = { rbsp, 0, 0, 0, 0 };
    uint32_t i, first_mb, slice_type;

    for (i = 1; i < size && n < sizeof(rbsp); i++) {            /* skip the NAL header byte */
        if (i >= 3 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0) {
            continue;
        }
        rbsp[n++] = nal[i];
    }
    b.n = n;
    first_mb = br_ue(&b);
    slice_type = br_ue(&b);
    (void)first_mb;
    (void)slice_type;
    br_ue(&b);                                                   /* pic_parameter_set_id */
    br_u(&b, pic->seq.log2_max_frame_num_minus4 + 4);            /* frame_num */
    pic->field_pic = false;
    pic->bottom_field = false;
    if (!pic->seq.frame_mbs_only_flag) {
        pic->field_pic = br_u1(&b);
        if (pic->field_pic) {
            pic->bottom_field = br_u1(&b);
        }
    }
    pic->mbaff = pic->seq.mb_adaptive_frame_field_flag && !pic->field_pic;
}

int r600_uvd_find_slices(const uint8_t *data, uint32_t size, r600_uvd_h264_pic *pic)
{
    uint32_t i = 0, last_start = 0, ns = 0;
    bool have_last = false, first = true;

    /* the VA frontend zero-pads the buffer to 128 bytes: drop the padding */
    while (size && data[size - 1] == 0) {
        size--;
    }
    pic->bitstream = data;
    pic->bitstream_size = size;
    pic->num_slices = 0;

    for (i = 0; i + 3 < size + 0u; ) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            if (have_last && ns > 0) {
                pic->slices[ns - 1].size = i - last_start;
            }
            if (i + 3 >= size) {
                break;
            }
            uint8_t hdr = data[i + 3];
            unsigned type = hdr & 0x1f;

            if (type == 1 || type == 5) {
                if (ns >= R600_UVD_MAX_SLICES) {
                    return -E2BIG;
                }
                if (first) {
                    pic->idr = type == 5;
                    pic->is_reference = (hdr >> 5) != 0;
                    parse_slice_header(data + i + 3, size - (i + 3), pic);
                    first = false;
                }
                pic->slices[ns].offset = i;
                pic->slices[ns].size = size - i;
                ns++;
                last_start = i;
                have_last = true;
            } else {
                have_last = false;
            }
            i += 3;
        } else {
            i++;
        }
    }
    if (have_last && ns > 0) {
        pic->slices[ns - 1].size = size - last_start;
    }
    pic->num_slices = ns;

    /* reference list: entries up to the first "zero" entry after index 0 (the VA frontend resets the
     * first invalid entry to 0/0/0 and stops; later entries are stale); an IDR has no references */
    if (pic->idr) {
        pic->num_refs = 0;
    } else {
        uint32_t n = 0;

        for (n = 0; n < pic->num_refs && n < pic->seq.num_ref_frames; n++) {
            const r600_uvd_h264_ref *r = &pic->refs[n];

            if (n > 0 && r->frame_num == 0 && r->poc[0] == 0 && r->poc[1] == 0) {
                break;
            }
        }
        pic->num_refs = n;
    }
    return ns ? 0 : -ENOENT;
}
