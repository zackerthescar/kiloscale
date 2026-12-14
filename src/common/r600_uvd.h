/*
 * KiloScale R600: UVD H.264 decoder contract (QEMU-independent).
 *
 * The device (src/qemu/r600_uvd.c) HLEs the UVD firmware: it parses the guest's UVD message
 * buffer (create / decode / destroy) and the bitstream buffer, fills the plain structs below
 * and calls the renderer-side video API (implemented by src/vk/r600vk_video.c on top of
 * Vulkan Video).  This header is the ONLY interface between the two sides; it must stay free
 * of QEMU types.  Everything is already host-endian and range checked by the device.
 *
 * Layout facts (from Linux radeon_uvd.c + Mesa struct ruvd_msg) are marked [verify] where the
 * wire format has not been confirmed against a capture; those only affect the device-side
 * parser, never this contract.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef R600_UVD_H
#define R600_UVD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "r600vk.h"     /* r600vk handle, r600vk_surface (tiling description), r600vk_config */

#ifdef __cplusplus
extern "C" {
#endif

#define R600_UVD_MAX_REFS        16     /* H.264 DPB entries in the message */
#define R600_UVD_MAX_SLICES      256    /* per picture; more slices are an error */
#define R600_UVD_MAX_HANDLES     32

/* ---- codec / stream ------------------------------------------------------------------ */

typedef enum {
    R600_UVD_CODEC_H264  = 0,           /* msg[4] stream type */
    R600_UVD_CODEC_VC1   = 1,           /* unsupported by the host decoder */
    R600_UVD_CODEC_MPEG2 = 3,           /* UVD3+ only; unsupported */
    R600_UVD_CODEC_MPEG4 = 4,           /* UVD3+ only; unsupported */
} r600_uvd_codec;

/* ---- SPS / PPS equivalent: everything the UVD message carries about the sequence ------------ */

typedef struct r600_uvd_h264_seq {
    uint8_t  profile_idc;               /* 66 baseline, 77 main, 100 high ... (msg profile) */
    uint8_t  level_idc;                 /* e.g. 41 = 4.1 */
    uint8_t  chroma_format_idc;         /* only 1 (4:2:0) is supported by UVD1 */
    uint8_t  bit_depth_luma_minus8;     /* 0 only on UVD1 */
    uint8_t  bit_depth_chroma_minus8;
    uint8_t  log2_max_frame_num_minus4;
    uint8_t  pic_order_cnt_type;        /* 0, 1, 2 */
    uint8_t  log2_max_pic_order_cnt_lsb_minus4;
    uint8_t  num_ref_frames;            /* max_num_ref_frames */
    bool     direct_8x8_inference_flag;
    bool     mb_adaptive_frame_field_flag;
    bool     frame_mbs_only_flag;
    bool     delta_pic_order_always_zero_flag;
    uint16_t width;                     /* luma samples, multiple of 16 (stream/create size) */
    uint16_t height;                    /* luma samples (frame height, multiple of 16/32) */
    /* not present in the UVD message (left 0 by the device): VUI, cropping, poc type-1 offsets */
} r600_uvd_h264_seq;

typedef struct r600_uvd_h264_pps {
    int8_t   pic_init_qp_minus26;
    int8_t   pic_init_qs_minus26;
    int8_t   chroma_qp_index_offset;
    int8_t   second_chroma_qp_index_offset;
    uint8_t  num_ref_idx_l0_default_active_minus1;
    uint8_t  num_ref_idx_l1_default_active_minus1;
    uint8_t  num_slice_groups_minus1;   /* FMO: must be 0 (unsupported otherwise) */
    uint8_t  weighted_bipred_idc;
    bool     transform_8x8_mode_flag;
    bool     redundant_pic_cnt_present_flag;
    bool     constrained_intra_pred_flag;
    bool     deblocking_filter_control_present_flag;
    bool     weighted_pred_flag;
    bool     entropy_coding_mode_flag;  /* 1 = CABAC, 0 = CAVLC */
    bool     bottom_field_pic_order_in_frame_present_flag;
    /* scaling lists in ZIGZAG scan order, as in the bitstream (Vulkan StdVideo wants this too) */
    bool     scaling_matrix_present;    /* false: flat 16 lists */
    uint8_t  scaling_list_4x4[6][16];
    uint8_t  scaling_list_8x8[2][64];   /* [0] = Intra Y, [1] = Inter Y (4:2:0 only needs two) */
} r600_uvd_h264_pps;

/* ---- one reference / DPB entry ---------------------------------------------------------- */

typedef struct r600_uvd_h264_ref {
    uint8_t  dpb_idx;                   /* index into the host DPB pool == UVD "picture index" */
    bool     valid;                     /* slot holds a decodable picture */
    bool     long_term;
    bool     top_field_ref;             /* field pictures: which fields of the frame are refs */
    bool     bottom_field_ref;
    uint32_t frame_num;                 /* FrameNum (or LongTermFrameIdx when long_term) */
    int32_t  poc[2];                    /* [0] top / [1] bottom field order count */
} r600_uvd_h264_ref;

/* ---- one slice inside the bitstream buffer ------------------------------------------------- */

typedef struct r600_uvd_slice {
    uint32_t offset;                    /* byte offset of the slice NAL (start code) in the bitstream */
    uint32_t size;                      /* bytes up to the next slice / end of data */
} r600_uvd_slice;

/* ---- decode target (NV12) in guest memory ---------------------------------------------------- */

/*
 * The decoded picture must end up in guest memory exactly as UVD would write it, so a guest
 * renderer/scanout (or the CPU through HDP) can read it back.  Luma and chroma are two surfaces:
 *   luma   : width x height,       bpp 1 (R8)   at gpu_addr_luma
 *   chroma : width/2 x height/2,   bpp 2 (RG8)  at gpu_addr_chroma (interleaved CbCr)
 * Both use the same array mode.  Field pictures write every second line (see `field`).
 */
typedef struct r600_uvd_target {
    uint64_t gpu_addr_luma;             /* GPU virtual address (r600 MC address space) */
    uint64_t gpu_addr_chroma;
    uint32_t pitch_luma;                /* PIXELS (bytes: bpp 1) */
    uint32_t pitch_chroma;              /* texels of RG8 (bytes: 2x) */
    uint32_t width, height;             /* luma size actually decoded (coded size, not cropped) */
    uint32_t array_mode;                /* R600_ARRAY_LINEAR_GENERAL/_ALIGNED/1D_TILED_THIN1/2D_TILED_THIN1 */
    uint32_t bank_w, bank_h, mtilea;    /* 2D tiling parameters from the message (0 = from config) */
    uint32_t tile_split;                /* [verify] */
    uint8_t  field;                     /* 0 frame, 1 top field only, 2 bottom field only */
} r600_uvd_target;

/* ---- one decoded picture request ------------------------------------------------------------- */

typedef struct r600_uvd_h264_pic {
    uint32_t stream_handle;             /* msg[2]: session */
    uint32_t feedback_id;               /* msg[3] status feedback number (echoed by the device) */

    r600_uvd_h264_seq seq;
    r600_uvd_h264_pps pps;

    /* current picture */
    bool     idr;                       /* [verify: derived from nal_unit_type 5 in the first slice] */
    bool     is_reference;              /* nal_ref_idc != 0 */
    bool     field_pic;                 /* field_pic_flag */
    bool     bottom_field;              /* bottom_field_flag (valid when field_pic) */
    bool     mbaff;                     /* mb_adaptive_frame_field && !field_pic */
    uint32_t frame_num;
    int32_t  curr_poc[2];               /* CurrFieldOrderCnt top/bottom */
    uint8_t  curr_dpb_idx;              /* DPB pool slot the decoded picture goes into ("decoded_pic_idx") */

    /* reference pictures known to the stream (the whole DPB state sent by the driver) */
    uint8_t  num_refs;                  /* entries used in refs[] */
    r600_uvd_h264_ref refs[R600_UVD_MAX_REFS];

    /* bitstream: raw slice NALs (Annex-B start codes included) copied from the guest */
    const uint8_t *bitstream;           /* valid only during the call */
    uint32_t bitstream_size;
    uint32_t num_slices;
    r600_uvd_slice slices[R600_UVD_MAX_SLICES];

    r600_uvd_target target;
} r600_uvd_h264_pic;

/* ---- feedback ------------------------------------------------------------------------------ */

typedef enum {
    R600_UVD_OK            = 0,
    R600_UVD_ERR_UNSUPPORTED = 1,       /* codec/profile/feature not decodable on the host */
    R600_UVD_ERR_BITSTREAM = 2,         /* corrupt / truncated data */
    R600_UVD_ERR_RESOURCE  = 3,         /* out of host memory / device lost */
} r600_uvd_status;

typedef struct r600_uvd_feedback {
    r600_uvd_status status;
    uint32_t decoded_mbs;               /* macroblocks decoded (optional, 0 if unknown) */
    uint32_t bytes_consumed;            /* bitstream bytes used */
} r600_uvd_feedback;

/* ---- renderer-side API (implemented in src/vk/r600vk_video.c) --------------------------------- */

typedef struct r600vk_video r600vk_video;

typedef struct r600vk_video_caps {
    bool     h264_decode;               /* Vulkan Video H.264 decode usable on this host */
    uint32_t max_width, max_height;
    uint32_t max_dpb_slots;
    uint32_t max_active_refs;
} r600vk_video_caps;

/* Query without creating a session (lets the device fail `create` cleanly). */
bool r600vk_video_get_caps(r600vk *rv, r600vk_video_caps *caps);

/*
 * Create a decode session for one UVD stream handle.  `width`/`height` come from the create
 * message (coded frame size), `max_refs` from the decode message's num_ref_frames (the DPB
 * pool is sized max_refs + 1 and recreated by the callee when a later picture needs more).
 * Returns NULL if unsupported.
 */
r600vk_video *r600vk_video_create(r600vk *rv, r600_uvd_codec codec,
                                  uint32_t width, uint32_t height, uint32_t max_refs);

/*
 * Decode one picture and write the NV12 result into guest memory (target.*) in the target's
 * tiling through the renderer's host interface (write_gpu_mem / vram_written), so it is visible
 * to the GPU and CPU exactly like UVD output.  Blocking (the device calls it from its UVD worker
 * thread, not under the BQL).  On return the picture is also stored in the session DPB slot
 * pic->curr_dpb_idx for use as a reference by later pictures.  Fills *fb.
 * Returns 0 on success, negative errno-style value on failure (fb->status says why).
 */
int r600vk_video_decode_h264(r600vk_video *v, const r600_uvd_h264_pic *pic,
                             r600_uvd_feedback *fb);

/* Drop references / flush (IDR, session reset by the guest, device reset). */
void r600vk_video_reset(r600vk_video *v);

void r600vk_video_destroy(r600vk_video *v);

/* ---- device-side parser (src/qemu/r600_uvd_msg.c, QEMU-free, unit-testable) --------------------- */

/*
 * Parse a UVD *decode* message (little-endian dword buffer of `len_dw` dwords) into `pic`
 * (everything except bitstream/slices which come from the bitstream buffer: the device
 * scans it with r600_uvd_find_slices()).  Returns 0 or a negative errno.
 */
int r600_uvd_parse_decode_msg(const uint32_t *msg, size_t len_dw, r600_uvd_h264_pic *pic);

/* Create message: stream type, size.  Returns 0 or negative errno. */
int r600_uvd_parse_create_msg(const uint32_t *msg, size_t len_dw, uint32_t *handle,
                              r600_uvd_codec *codec, uint32_t *width, uint32_t *height);

/* Scan Annex-B data for slice NALs (nal_unit_type 1/5); fills pic->slices/num_slices. */
int r600_uvd_find_slices(const uint8_t *data, uint32_t size, r600_uvd_h264_pic *pic);

#ifdef __cplusplus
}
#endif
#endif /* R600_UVD_H */
