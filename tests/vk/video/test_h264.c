/*
 * KiloScale R600: Vulkan Video H.264 decode test.
 *
 * Usage: test_h264 clip.h264 ref.nv12 width height [linear|1d|2d|all]
 *
 * Parses an Annex-B H.264 stream with a minimal host-side parser (SPS/PPS/slice header, POC, DPB
 * with sliding window + MMCO 1-6 for frames), fills r600_uvd_h264_pic exactly like the device's
 * UVD message parser would, decodes every picture through r600vk_video_decode_h264() into a fake
 * "VRAM" (linear, 1D- or 2D-tiled NV12 targets), reads the pictures back through the untiler and
 * compares them with the ffmpeg-decoded reference (display order) -> PSNR / bit-exactness.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "r600vk.h"
#include "r600_uvd.h"

#define FAKE_VRAM (64u << 20)

/* ---- fake host --------------------------------------------------------------------------- */
static uint8_t *g_vram;
static unsigned g_written_calls;

static bool h_read(void *o, uint64_t a, void *d, uint64_t n)
{
    (void)o;
    if (a + n > FAKE_VRAM) return false;
    memcpy(d, g_vram + a, n);
    return true;
}
static bool h_write(void *o, uint64_t a, const void *s, uint64_t n)
{
    (void)o;
    if (a + n > FAKE_VRAM) return false;
    memcpy(g_vram + a, s, n);
    return true;
}
static bool h_g2v(void *o, uint64_t a, uint64_t *off, uint64_t *c)
{
    (void)o;
    if (a >= FAKE_VRAM) return false;
    *off = a;
    if (c) *c = FAKE_VRAM - a;
    return true;
}
static void h_vw(void *o, uint64_t off, uint64_t len) { (void)o; (void)off; (void)len; g_written_calls++; }

/* ---- bit reader on RBSP ---------------------------------------------------------------------- */
typedef struct { uint8_t d[512]; uint32_t n; uint32_t pos; uint32_t rbsp_bits; } br;

static void br_init(br *b, const uint8_t *nal, uint32_t len)
{
    uint32_t z = 0;
    b->n = 0;
    b->pos = 0;
    for (uint32_t i = 0; i < len && b->n < sizeof(b->d); i++) {
        if (z >= 2 && nal[i] == 3) { z = 0; continue; }
        z = nal[i] == 0 ? z + 1 : 0;
        b->d[b->n++] = nal[i];
    }
    /* position of the rbsp stop bit (last 1 bit) */
    b->rbsp_bits = b->n * 8;
    for (int i = (int)b->n - 1; i >= 0; i--) {
        if (b->d[i]) { int t = __builtin_ctz(b->d[i]); b->rbsp_bits = i * 8 + (7 - t); break; }
    }
}
static uint32_t u(br *b, int n)
{
    uint32_t v = 0;
    while (n--) {
        v = (v << 1) | ((b->d[b->pos >> 3] >> (7 - (b->pos & 7))) & 1);
        b->pos++;
    }
    return v;
}
static uint32_t ue(br *b)
{
    int z = 0;
    while (!u(b, 1) && z < 32) z++;
    return z ? (1u << z) - 1 + u(b, z) : 0;
}
static int32_t se(br *b)
{
    uint32_t k = ue(b);
    return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2);
}

/* ---- stream state -------------------------------------------------------------------------- */
typedef struct {
    bool valid;
    uint8_t profile, level, chroma_format, num_ref_frames, poc_type, log2_fn, log2_poc_lsb;
    bool frame_mbs_only, mbaff, direct8x8, delta_poc_zero, scaling;
    uint16_t w, h;
    bool gaps;
} sps_t;
typedef struct {
    bool valid;
    int sps_id;
    r600_uvd_h264_pps pps;
} pps_t;

static sps_t g_sps[32];
static pps_t g_pps[256];

static const uint8_t def4_intra[16] = { 6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42 };
static const uint8_t def4_inter[16] = { 10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34 };
static const uint8_t def8_intra[64] = { 6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23, 23, 23, 23, 23, 23, 25,
    25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31, 31, 33, 33,
    33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42 };
static const uint8_t def8_inter[64] = { 9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21, 21, 21, 21, 21, 21, 22,
    22, 22, 22, 22, 22, 22, 24, 24, 24, 24, 24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27, 27, 28, 28,
    28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35 };

static int parse_scaling_list(br *b, uint8_t *list, int n)
{
    int last = 8, next = 8;
    for (int j = 0; j < n; j++) {
        if (next) {
            next = (last + se(b) + 256) % 256;
            if (j == 0 && next == 0) return 1;      /* use default list */
        }
        list[j] = next ? next : last;
        last = list[j];
    }
    return 0;
}

static int parse_sps(const uint8_t *nal, uint32_t len)
{
    br b;
    br_init(&b, nal + 1, len - 1);
    sps_t s = {0};
    s.profile = u(&b, 8);
    u(&b, 8);
    s.level = u(&b, 8);
    uint32_t id = ue(&b);
    s.chroma_format = 1;
    if (s.profile == 100 || s.profile == 110 || s.profile == 122 || s.profile == 244 || s.profile == 44 ||
        s.profile == 83 || s.profile == 86 || s.profile == 118 || s.profile == 128) {
        s.chroma_format = ue(&b);
        if (s.chroma_format == 3) u(&b, 1);
        ue(&b); ue(&b); u(&b, 1);
        if (u(&b, 1)) {
            s.scaling = true;
            fprintf(stderr, "SPS scaling matrix: not supported by the test parser\n");
            return -1;
        }
    }
    s.log2_fn = ue(&b) + 4;
    s.poc_type = ue(&b);
    if (s.poc_type == 0) {
        s.log2_poc_lsb = ue(&b) + 4;
    } else if (s.poc_type == 1) {
        fprintf(stderr, "poc type 1 unsupported by test parser\n");
        return -1;
    }
    s.num_ref_frames = ue(&b);
    s.gaps = u(&b, 1);
    uint32_t wm = ue(&b) + 1, hm = ue(&b) + 1;
    s.frame_mbs_only = u(&b, 1);
    if (!s.frame_mbs_only) s.mbaff = u(&b, 1);
    s.direct8x8 = u(&b, 1);
    s.w = wm * 16;
    s.h = hm * 16 * (s.frame_mbs_only ? 1 : 2);
    s.valid = true;
    if (id < 32) g_sps[id] = s;
    return 0;
}

static int parse_pps(const uint8_t *nal, uint32_t len)
{
    br b;
    br_init(&b, nal + 1, len - 1);
    pps_t p = {0};
    uint32_t id = ue(&b);
    p.sps_id = ue(&b);
    p.pps.entropy_coding_mode_flag = u(&b, 1);
    p.pps.bottom_field_pic_order_in_frame_present_flag = u(&b, 1);
    p.pps.num_slice_groups_minus1 = ue(&b);
    if (p.pps.num_slice_groups_minus1) return -1;
    p.pps.num_ref_idx_l0_default_active_minus1 = ue(&b);
    p.pps.num_ref_idx_l1_default_active_minus1 = ue(&b);
    p.pps.weighted_pred_flag = u(&b, 1);
    p.pps.weighted_bipred_idc = u(&b, 2);
    p.pps.pic_init_qp_minus26 = se(&b);
    p.pps.pic_init_qs_minus26 = se(&b);
    p.pps.chroma_qp_index_offset = se(&b);
    p.pps.deblocking_filter_control_present_flag = u(&b, 1);
    p.pps.constrained_intra_pred_flag = u(&b, 1);
    p.pps.redundant_pic_cnt_present_flag = u(&b, 1);
    p.pps.second_chroma_qp_index_offset = p.pps.chroma_qp_index_offset;
    if (b.pos < b.rbsp_bits) {
        p.pps.transform_8x8_mode_flag = u(&b, 1);
        if (u(&b, 1)) {
            int n8 = p.pps.transform_8x8_mode_flag ? 2 : 0;
            for (int i = 0; i < 6 + n8; i++) {
                uint8_t *l = i < 6 ? p.pps.scaling_list_4x4[i] : p.pps.scaling_list_8x8[i - 6];
                int sz = i < 6 ? 16 : 64, r = 0;
                const uint8_t *def = i < 6 ? (i < 3 ? def4_intra : def4_inter) : (i == 6 ? def8_intra : def8_inter);
                if (u(&b, 1)) {
                    r = parse_scaling_list(&b, l, sz);
                    if (r) memcpy(l, def, sz);
                } else if (i == 0 || i == 3 || i >= 6) {
                    memcpy(l, def, sz);                 /* fall-back rule A: defaults */
                } else {
                    memcpy(l, p.pps.scaling_list_4x4[i - 1], sz);
                }
            }
            p.pps.scaling_matrix_present = true;
        }
        p.pps.second_chroma_qp_index_offset = se(&b);
    }
    p.valid = true;
    if (id < 256) g_pps[id] = p;
    return 0;
}

/* ---- DPB model --------------------------------------------------------------------------------- */
typedef struct {
    bool used, lt;
    int slot;
    uint32_t frame_num, lt_idx;
    int32_t poc[2];
} dpb_e;

static dpb_e g_dpb[32];
static int g_ndpb;
static int32_t g_prev_poc_msb, g_prev_poc_lsb;
static uint32_t g_prev_fn, g_fn_off;

typedef struct {
    uint8_t *y, *uv;        /* untiled copy of the decoded picture */
    int idr_period;
    int32_t poc;
    int type;
} outpic;

static outpic *g_out;
static size_t g_nout, g_capout;

static int pick_slot(void)
{
    for (int s = 0; s < 17; s++) {
        bool taken = false;
        for (int i = 0; i < g_ndpb; i++) {
            if (g_dpb[i].used && g_dpb[i].slot == s) taken = true;
        }
        if (!taken) return s;
    }
    return -1;
}

static void dpb_remove(int i) { g_dpb[i].used = false; }

typedef struct {
    int type, mmco_n;
    struct { uint32_t op, a, b; } mmco[16];
    bool adaptive, lt_flag, idr;
    uint32_t frame_num, idr_id;
    int32_t poc_lsb, delta_bottom;
    uint32_t sps_id, pps_id;
    bool field, bottom;
    uint32_t first_mb;
} slice_hdr;

static int parse_slice(const uint8_t *nal, uint32_t len, int nal_ref_idc, bool idr, slice_hdr *h)
{
    br b;
    br_init(&b, nal + 1, len - 1);
    memset(h, 0, sizeof(*h));
    h->idr = idr;
    h->first_mb = ue(&b);
    h->type = ue(&b) % 5;
    h->pps_id = ue(&b);
    pps_t *p = &g_pps[h->pps_id];
    sps_t *s = &g_sps[p->sps_id];
    if (!p->valid || !s->valid) return -1;
    h->sps_id = p->sps_id;
    h->frame_num = u(&b, s->log2_fn);
    if (!s->frame_mbs_only) {
        h->field = u(&b, 1);
        if (h->field) h->bottom = u(&b, 1);
    }
    if (idr) h->idr_id = ue(&b);
    if (s->poc_type == 0) {
        h->poc_lsb = u(&b, s->log2_poc_lsb);
        if (p->pps.bottom_field_pic_order_in_frame_present_flag && !h->field) h->delta_bottom = se(&b);
    }
    if (p->pps.redundant_pic_cnt_present_flag) ue(&b);
    int nl0 = p->pps.num_ref_idx_l0_default_active_minus1 + 1, nl1 = p->pps.num_ref_idx_l1_default_active_minus1 + 1;
    if (h->type == 1) u(&b, 1);
    if (h->type == 0 || h->type == 1 || h->type == 3) {
        if (u(&b, 1)) {
            nl0 = ue(&b) + 1;
            if (h->type == 1) nl1 = ue(&b) + 1;
        }
    }
    if (h->type != 2 && h->type != 4) {
        for (int l = 0; l < (h->type == 1 ? 2 : 1); l++) {
            if (u(&b, 1)) {
                uint32_t idc;
                while ((idc = ue(&b)) != 3 && idc < 3) ue(&b);
            }
        }
    }
    if ((p->pps.weighted_pred_flag && (h->type == 0 || h->type == 3)) ||
        (p->pps.weighted_bipred_idc == 1 && h->type == 1)) {
        ue(&b);
        ue(&b);
        for (int l = 0; l < (h->type == 1 ? 2 : 1); l++) {
            for (int i = 0; i < (l ? nl1 : nl0); i++) {
                if (u(&b, 1)) { se(&b); se(&b); }
                if (u(&b, 1)) { for (int k = 0; k < 4; k++) se(&b); }
            }
        }
    }
    if (nal_ref_idc) {
        if (idr) {
            u(&b, 1);
            h->lt_flag = u(&b, 1);
        } else if ((h->adaptive = u(&b, 1))) {
            uint32_t op;
            while ((op = ue(&b)) != 0 && h->mmco_n < 16) {
                h->mmco[h->mmco_n].op = op;
                if (op == 1 || op == 2 || op == 6 || op == 4) h->mmco[h->mmco_n].a = ue(&b);
                if (op == 3) { h->mmco[h->mmco_n].a = ue(&b); h->mmco[h->mmco_n].b = ue(&b); }
                h->mmco_n++;
            }
        }
    }
    return 0;
}

typedef struct {
    int nal_type, ref_idc;
    uint32_t off, len;      /* off = start code position */
    uint32_t hdr;           /* offset of NAL header byte */
} nal_t;

static int find_nals(const uint8_t *d, uint32_t n, nal_t **out)
{
    int cnt = 0, cap = 1024;
    nal_t *a = malloc(cap * sizeof(*a));
    uint32_t i = 0;
    while (i + 3 < n) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            uint32_t hdr = i + 3, sc = (i > 0 && d[i - 1] == 0) ? i - 1 : i;
            if (cnt) a[cnt - 1].len = sc - a[cnt - 1].off;
            if (cnt == cap) { cap *= 2; a = realloc(a, cap * sizeof(*a)); }
            a[cnt++] = (nal_t){ d[hdr] & 31, (d[hdr] >> 5) & 3, sc, 0, hdr };
            i += 3;
        } else {
            i++;
        }
    }
    if (cnt) a[cnt - 1].len = n - a[cnt - 1].off;
    *out = a;
    return cnt;
}

/* ---- decode one access unit ----------------------------------------------------------------- */
static r600vk_config g_cfg = { .device_index = -1, .tiling_npipes = 4, .tiling_nbanks = 4,
                               .tiling_group_size = 256, .tiling_row_size = 4 };
static r600vk_video *g_vid;
static r600vk *g_rv;
static uint32_t g_array_mode;
static int g_idr_period = -1;
static unsigned g_pic_count;

static void surf_desc(const sps_t *s, r600vk_surface *l, r600vk_surface *c)
{
    uint32_t pitch = (s->w + 63) & ~63u;         /* >= 8*nbanks alignment for 2D tiling */
    *l = (r600vk_surface){ .gpu_addr = 0x100000, .width = s->w, .height = s->h, .pitch_px = pitch, .bpp = 1,
                           .array_mode = g_array_mode };
    uint32_t cp = ((s->w / 2) + 63) & ~63u;
    *c = (r600vk_surface){ .gpu_addr = 0x100000 + 0x1000000, .width = s->w / 2, .height = s->h / 2, .pitch_px = cp,
                           .bpp = 2, .array_mode = g_array_mode };
}

static int decode_au(const uint8_t *data, nal_t *nals, int first, int last, const slice_hdr *h0,
                     int ref_idc)
{
    static r600_uvd_h264_pic pic;
    static uint8_t bs[8 << 20];
    const pps_t *p = &g_pps[h0->pps_id];
    const sps_t *s = &g_sps[h0->sps_id];
    uint32_t bsn = 0;

    memset(&pic, 0, sizeof(pic));
    pic.seq = (r600_uvd_h264_seq){
        .profile_idc = s->profile, .level_idc = s->level, .chroma_format_idc = 1,
        .log2_max_frame_num_minus4 = s->log2_fn - 4, .pic_order_cnt_type = s->poc_type,
        .log2_max_pic_order_cnt_lsb_minus4 = s->log2_poc_lsb ? s->log2_poc_lsb - 4 : 0,
        .num_ref_frames = s->num_ref_frames, .direct_8x8_inference_flag = s->direct8x8,
        .mb_adaptive_frame_field_flag = s->mbaff, .frame_mbs_only_flag = s->frame_mbs_only,
        .delta_pic_order_always_zero_flag = s->delta_poc_zero, .width = s->w, .height = s->h };
    pic.pps = p->pps;
    pic.idr = h0->idr;
    pic.is_reference = ref_idc != 0;
    pic.field_pic = h0->field;
    pic.bottom_field = h0->bottom;
    pic.mbaff = s->mbaff && !h0->field;
    pic.frame_num = h0->frame_num;
    pic.stream_handle = 1;

    /* POC (frames only) */
    uint32_t max_fn = 1u << s->log2_fn;
    int32_t poc;
    if (h0->idr) {
        g_prev_poc_msb = g_prev_poc_lsb = 0;
        g_fn_off = 0;
        g_prev_fn = 0;
        for (int i = 0; i < g_ndpb; i++) dpb_remove(i);
        g_idr_period++;
    }
    if (s->poc_type == 0) {
        int32_t max_lsb = 1 << s->log2_poc_lsb, msb;
        if (h0->poc_lsb < g_prev_poc_lsb && g_prev_poc_lsb - h0->poc_lsb >= max_lsb / 2) msb = g_prev_poc_msb + max_lsb;
        else if (h0->poc_lsb > g_prev_poc_lsb && h0->poc_lsb - g_prev_poc_lsb > max_lsb / 2) msb = g_prev_poc_msb - max_lsb;
        else msb = g_prev_poc_msb;
        pic.curr_poc[0] = msb + h0->poc_lsb;
        pic.curr_poc[1] = pic.curr_poc[0] + (h0->field ? 0 : h0->delta_bottom);
        poc = pic.curr_poc[0] < pic.curr_poc[1] ? pic.curr_poc[0] : pic.curr_poc[1];
        if (ref_idc) { g_prev_poc_msb = msb; g_prev_poc_lsb = h0->poc_lsb; }
    } else {
        if (!h0->idr && g_prev_fn > h0->frame_num) g_fn_off += max_fn;
        g_prev_fn = h0->frame_num;
        poc = h0->idr ? 0 : 2 * (g_fn_off + h0->frame_num) - (ref_idc ? 0 : 1);
        pic.curr_poc[0] = pic.curr_poc[1] = poc;
    }

    /* refs: everything marked "used for reference" */
    for (int i = 0; i < g_ndpb; i++) {
        if (!g_dpb[i].used) continue;
        pic.refs[pic.num_refs++] = (r600_uvd_h264_ref){
            .dpb_idx = g_dpb[i].slot, .valid = true, .long_term = g_dpb[i].lt,
            .top_field_ref = true, .bottom_field_ref = true,
            .frame_num = g_dpb[i].lt ? g_dpb[i].lt_idx : g_dpb[i].frame_num,
            .poc = { g_dpb[i].poc[0], g_dpb[i].poc[1] } };
    }
    int slot = pick_slot();
    if (slot < 0) { fprintf(stderr, "no free dpb slot\n"); return -1; }
    pic.curr_dpb_idx = slot;

    for (int i = first; i < last; i++) {
        memcpy(bs + bsn, data + nals[i].off, nals[i].len);
        pic.slices[pic.num_slices++] = (r600_uvd_slice){ bsn, nals[i].len };
        bsn += nals[i].len;
    }
    pic.bitstream = bs;
    pic.bitstream_size = bsn;
    r600vk_surface l, c;
    surf_desc(s, &l, &c);
    pic.target = (r600_uvd_target){ .gpu_addr_luma = l.gpu_addr, .gpu_addr_chroma = c.gpu_addr,
        .pitch_luma = l.pitch_px, .pitch_chroma = c.pitch_px, .width = s->w, .height = s->h,
        .array_mode = g_array_mode };

    if (!g_vid) {
        g_vid = r600vk_video_create(g_rv, R600_UVD_CODEC_H264, s->w, s->h, s->num_ref_frames);
        if (!g_vid) { fprintf(stderr, "r600vk_video_create failed\n"); return -1; }
    }
    if (getenv("VERBOSE")) {
        printf("dec %u: type %d idr %d ref %d fn %u poc %d slot %d nrefs %d:", g_pic_count, h0->type, h0->idr, ref_idc, h0->frame_num, poc, slot, pic.num_refs);
        for (int i = 0; i < pic.num_refs; i++) printf(" [s%d fn%u poc%d%s]", pic.refs[i].dpb_idx, pic.refs[i].frame_num, pic.refs[i].poc[0], pic.refs[i].long_term ? " LT" : "");
        printf(" mmco %d\n", h0->mmco_n);
    }
    r600_uvd_feedback fb;
    int rc = r600vk_video_decode_h264(g_vid, &pic, &fb);
    if (rc < 0) {
        fprintf(stderr, "pic %u (poc %d frame_num %u type %d): decode failed rc=%d status=%d\n", g_pic_count,
                poc, h0->frame_num, h0->type, rc, fb.status);
        return -1;
    }

    /* read back through the untiler */
    if (g_nout == g_capout) {
        g_capout = g_capout ? g_capout * 2 : 256;
        g_out = realloc(g_out, g_capout * sizeof(*g_out));
    }
    outpic *o = &g_out[g_nout++];
    o->y = malloc((size_t)s->w * s->h);
    o->uv = malloc((size_t)s->w * s->h / 2);
    o->idr_period = g_idr_period;
    o->poc = poc;
    o->type = h0->type;
    r600_surface_untile(&g_cfg, &l, g_vram + l.gpu_addr, o->y, s->w);
    r600_surface_untile(&g_cfg, &c, g_vram + c.gpu_addr, o->uv, s->w);
    g_pic_count++;

    /* reference marking */
    if (ref_idc) {
        int curlt = 0;
        dpb_e cur = { .used = true, .slot = slot, .frame_num = h0->frame_num,
                      .poc = { pic.curr_poc[0], pic.curr_poc[1] } };
        if (h0->idr) {
            if (h0->lt_flag) { cur.lt = true; cur.lt_idx = 0; }
        } else if (h0->adaptive) {
            for (int m = 0; m < h0->mmco_n; m++) {
                uint32_t op = h0->mmco[m].op, a = h0->mmco[m].a, bb = h0->mmco[m].b;
                int32_t pn = (int32_t)h0->frame_num - (int32_t)(a + 1);
                for (int i = 0; i < g_ndpb; i++) {
                    dpb_e *d = &g_dpb[i];
                    if (!d->used) continue;
                    int32_t fnw = d->frame_num > h0->frame_num ? (int32_t)d->frame_num - (int32_t)max_fn : (int32_t)d->frame_num;
                    if (op == 1 && !d->lt && fnw == pn) d->used = false;
                    if (op == 2 && d->lt && d->lt_idx == a) d->used = false;
                    if (op == 3 && d->lt && d->lt_idx == bb) d->used = false;
                    if (op == 4 && d->lt && d->lt_idx >= a) d->used = false;
                    if (op == 5) d->used = false;
                }
                if (op == 3) {
                    for (int i = 0; i < g_ndpb; i++) {
                        dpb_e *d = &g_dpb[i];
                        int32_t fnw = d->frame_num > h0->frame_num ? (int32_t)d->frame_num - (int32_t)max_fn : (int32_t)d->frame_num;
                        if (d->used && !d->lt && fnw == pn) { d->lt = true; d->lt_idx = bb; }
                    }
                }
                if (op == 6) { cur.lt = true; cur.lt_idx = a; curlt = 1; }
            }
        } else {
            int n = 0, best = -1;
            int32_t bestw = 0;
            for (int i = 0; i < g_ndpb; i++) {
                if (g_dpb[i].used) n++;
            }
            if (n >= (s->num_ref_frames ? s->num_ref_frames : 1)) {
                for (int i = 0; i < g_ndpb; i++) {
                    dpb_e *d = &g_dpb[i];
                    if (!d->used || d->lt) continue;
                    int32_t fnw = d->frame_num > h0->frame_num ? (int32_t)d->frame_num - (int32_t)max_fn : (int32_t)d->frame_num;
                    if (best < 0 || fnw < bestw) { best = i; bestw = fnw; }
                }
                if (best >= 0) g_dpb[best].used = false;
            }
        }
        (void)curlt;
        int ins = -1;
        for (int i = 0; i < g_ndpb; i++) if (!g_dpb[i].used) { ins = i; break; }
        if (ins < 0) ins = g_ndpb++;
        g_dpb[ins] = cur;
    }
    return 0;
}

static int cmp_out(const void *a, const void *b)
{
    const outpic *x = a, *y = b;
    if (x->idr_period != y->idr_period) return x->idr_period - y->idr_period;
    return x->poc < y->poc ? -1 : x->poc > y->poc;
}

static const char *modes[] = { "linear", "1d", "2d" };

static int run_mode(const uint8_t *data, uint32_t n, const char *refpath, int w, int h, int mode)
{
    const uint32_t am[] = { R600_ARRAY_LINEAR_ALIGNED, R600_ARRAY_1D_TILED_THIN1, R600_ARRAY_2D_TILED_THIN1 };
    nal_t *nals;
    int nn = find_nals(data, n, &nals);

    g_array_mode = am[mode];
    g_nout = 0;
    g_idr_period = -1;
    g_pic_count = 0;
    g_ndpb = 0;
    memset(g_dpb, 0, sizeof(g_dpb));
    memset(g_vram, 0, FAKE_VRAM);
    if (g_vid) { r600vk_video_destroy(g_vid); g_vid = NULL; }

    int au_first = -1;
    slice_hdr cur = {0}, sh;
    int cur_ref = 0, rc = 0;
    for (int i = 0; i <= nn && !rc; i++) {
        int t = i < nn ? nals[i].nal_type : -1;
        bool is_slice = t == 1 || t == 5;
        bool new_au = false;
        if (is_slice) {
            if (parse_slice(data + nals[i].hdr, nals[i].len - (nals[i].hdr - nals[i].off), nals[i].ref_idc, t == 5, &sh)) {
                fprintf(stderr, "slice parse failed\n"); rc = -1; break;
            }
            new_au = au_first >= 0 && sh.first_mb == 0;
        } else if (au_first >= 0) {
            new_au = true;
        }
        if (new_au) {
            rc = decode_au(data, nals, au_first, i, &cur, cur_ref);
            au_first = -1;
        }
        if (is_slice && au_first < 0) { au_first = i; cur = sh; cur_ref = nals[i].ref_idc; }
        else if (t == 7) rc = parse_sps(data + nals[i].hdr, nals[i].len - (nals[i].hdr - nals[i].off));
        else if (t == 8) rc = parse_pps(data + nals[i].hdr, nals[i].len - (nals[i].hdr - nals[i].off));
    }
    free(nals);
    if (rc) return rc;

    qsort(g_out, g_nout, sizeof(*g_out), cmp_out);
    FILE *f = fopen(refpath, "rb");
    if (!f) { perror(refpath); return -1; }
    size_t fs = (size_t)w * h * 3 / 2;
    uint8_t *ref = malloc(fs);
    unsigned exact = 0, total = 0;
    double minpsnr = 1e9;
    while (total < g_nout && fread(ref, 1, fs, f) == fs) {
        outpic *o = &g_out[total];
        double se_y = 0, se_c = 0;
        for (size_t k = 0; k < (size_t)w * h; k++) { int d = o->y[k] - ref[k]; se_y += d * d; }
        for (size_t k = 0; k < (size_t)w * h / 2; k++) { int d = o->uv[k] - ref[(size_t)w * h + k]; se_c += d * d; }
        double mse = (se_y + se_c) / fs;
        double psnr = mse == 0 ? 99.0 : 10 * log10(255.0 * 255.0 / mse);
        if (mse == 0) exact++;
        if (getenv("VERBOSE")) printf("  out %u: period %d poc %d type %d psnr %.2f\n", total, o->idr_period, o->poc, o->type, psnr);
        if (psnr < minpsnr) minpsnr = psnr;
        total++;
    }
    if (getenv("DUMP")) { FILE *d = fopen(getenv("DUMP"), "wb"); for (size_t i = 0; i < g_nout; i++) { fwrite(g_out[i].y, 1, (size_t)w * h, d); fwrite(g_out[i].uv, 1, (size_t)w * h / 2, d); } fclose(d); }
    long extra = 0;
    while (fread(ref, 1, fs, f) == fs) extra++;
    fclose(f);
    free(ref);
    printf("[%s] decoded %zu pictures, compared %u (ref has %ld more): bit-exact %u, min PSNR %.2f dB\n",
           modes[mode], g_nout, total, extra, exact, minpsnr);
    for (size_t i = 0; i < g_nout; i++) { free(g_out[i].y); free(g_out[i].uv); }
    if (total != g_nout || extra || minpsnr < 45.0) {
        fprintf(stderr, "FAIL (%s)\n", modes[mode]);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: %s clip.h264 ref.nv12 w h [linear|1d|2d|all]\n", argv[0]);
        return 77;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 77; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *data = malloc(n);
    if (fread(data, 1, n, f) != (size_t)n) return 1;
    fclose(f);

    g_vram = aligned_alloc(4096, FAKE_VRAM);
    memset(g_vram, 0, FAKE_VRAM);
    r600vk_host_iface host = { .vram = g_vram, .vram_size = FAKE_VRAM, .read_gpu_mem = h_read,
                               .write_gpu_mem = h_write, .gpu_to_vram = h_g2v, .vram_written = h_vw };
    if (getenv("VALIDATE")) g_cfg.flags |= R600VK_CFG_VALIDATION;
    g_rv = r600vk_create(&host, &g_cfg);
    if (!g_rv) { fprintf(stderr, "r600vk_create failed (no Vulkan?)\n"); return 77; }
    r600vk_video_caps caps;
    if (!r600vk_video_get_caps(g_rv, &caps) || !caps.h264_decode) {
        fprintf(stderr, "no Vulkan Video H.264 decode: skipping\n");
        return 77;
    }
    printf("caps: max %ux%u dpb %u refs %u\n", caps.max_width, caps.max_height, caps.max_dpb_slots, caps.max_active_refs);
    int w = atoi(argv[3]), h = atoi(argv[4]);
    const char *which = argc > 5 ? argv[5] : "all";
    int rc = 0;
    for (int m = 0; m < 3; m++) {
        if (strcmp(which, "all") && strcmp(which, modes[m])) continue;
        rc |= run_mode(data, n, argv[2], w, h, m) ? 1 : 0;
    }
    if (g_vid) r600vk_video_destroy(g_vid);
    r600vk_destroy(g_rv);
    return rc;
}
