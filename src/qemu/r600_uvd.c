/*
 * KiloScale R600: UVD 1.0 (RV6xx video decoder) high-level emulation.
 *
 * The VCPU firmware is not emulated.  The guest driver (radeon, Apple's ATIRadeonX2000) boots the
 * VCPU (we answer UVD_STATUS bit 1 once UVD_VCPU_CNTL.run is set and the VCPU is out of reset),
 * programs the UVD ring and submits commands as type-0 packets writing the GPCOM mailbox
 * registers.  A worker thread consumes the ring (and IBs started through UVD_RBC_IB_BASE/SIZE):
 *   DATA0/DATA1 = buffer address, CMD = (type << 1): 0 message, 1 DPB, 2 decode target,
 *                 3 feedback, 0x100 bitstream  (inside an IB)
 *   ring level  : CMD 0 = fence write (DATA0 = address, DATA1 = value), CMD 2 = trap (IH 124)
 *   UVD_ENGINE_CNTL = 1 starts the work described by the collected buffers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/thread.h"
#include "r600_priv.h"
#include "r600_uvd.h"

#define UVD_IH_SRC 124
#define UVD_RING_MAX (1u << 20)

typedef enum { UVD_OP_FENCE, UVD_OP_TRAP, UVD_OP_DECODE, UVD_OP_CREATE, UVD_OP_DESTROY } UvdOpKind;

typedef struct UvdOp {
    UvdOpKind kind;
    uint64_t addr;
    uint32_t value;
    uint32_t *msg;          /* decode: message snapshot (2 KiB) */
    uint8_t *bs;            /* decode: bitstream snapshot */
    uint32_t bs_size;
    uint64_t target[3];     /* dpb, dt, feedback */
    uint32_t handle, codec, width, height;   /* create / destroy */
} UvdOp;

#define UVD_SLOTS 17

typedef struct UvdSlot {
    bool used;
    uint32_t frame_num;
    int32_t poc[2];
    uint64_t seq;           /* decode counter when written (LRU for non-reference leftovers) */
} UvdSlot;

typedef struct UvdSession {
    uint32_t handle;
    uint32_t codec;
    uint32_t width, height;
    r600vk_video *video;    /* created at the first decode (renderer needed) */
    bool video_failed;
    UvdSlot slot[UVD_SLOTS];
    uint64_t decode_no;
} UvdSession;

struct R600Uvd {
    QemuThread thread;
    QemuMutex lock;
    QemuCond cond;
    GQueue fifo;
    bool started, stop, busy;
    /* mailbox / buffers collected for the next ENGINE_CNTL */
    uint32_t data0, data1;
    uint64_t buf[4];        /* message, dpb, target, feedback */
    uint64_t bitstream;
    bool have_buf[4];
    UvdSession sess[16];
    unsigned dumpn;
    uint64_t cmds, decodes;
};

#define REGI(r) (r)

static bool uvd_reg_range(uint32_t off)
{
    return off >= 0xef00 && off <= 0xf6f4;
}

static void uvd_post(R600State *s, R600Uvd *u, UvdOp *op);

static uint64_t uvd_ring_base(R600State *s)
{
    return r600_rd(s, R6_UVD_RBC_RB_BASE) |
           ((uint64_t)(r600_rd(s, R6_UVD_LMI_EXT40_ADDR) & 0xff) << 32);
}

static uint32_t uvd_ring_dwords(R600State *s)
{
    uint32_t lg = r600_rd(s, R6_UVD_RBC_RB_CNTL) & 0x1f;

    if (lg < 4 || lg > 20) {
        return 0;
    }
    return (1u << lg) / 4;
}

static void uvd_dump(R600State *s, R600Uvd *u, const uint32_t *msg, uint32_t msg_dw)
{
    const char *dir = getenv("R600_UVD_DUMP");
    char path[512];
    FILE *f;
    uint32_t type = msg[1];

    if (!dir) {
        return;
    }
    snprintf(path, sizeof(path), "%s/uvd-%04u-msg-type%u.bin", dir, u->dumpn, type);
    f = fopen(path, "wb");
    if (f) {
        fwrite(msg, 4, msg_dw, f);
        fclose(f);
    }
    if (type == 1 && u->bitstream) {
        uint32_t bsd = msg[22] ? MIN(msg[22], 4u << 20) : (256u << 10);
        uint8_t *bs = g_malloc(bsd);

        if (r600_gpu_read(s, u->bitstream, bs, bsd)) {
            snprintf(path, sizeof(path), "%s/uvd-%04u-bitstream.bin", dir, u->dumpn);
            f = fopen(path, "wb");
            if (f) {
                fwrite(bs, 1, bsd, f);
                fclose(f);
            }
        }
        g_free(bs);
    }
    u->dumpn++;
}

/* ENGINE_CNTL = 1: process the collected message */
static void uvd_engine_start(R600State *s, R600Uvd *u)
{
    uint32_t msg[512];
    uint32_t type, handle;

    if (!u->have_buf[0]) {
        return;
    }
    memset(msg, 0, sizeof(msg));
    if (!r600_gpu_read(s, u->buf[0], msg, sizeof(msg))) {
        qemu_log_mask(LOG_GUEST_ERROR, "r600: UVD message at 0x%" PRIx64 " unreadable\n", u->buf[0]);
        return;
    }
    for (int i = 0; i < 512; i++) {
        msg[i] = le32_to_cpu(msg[i]);
    }
    type = msg[1];
    handle = msg[2];
    if (s->debug & R600_DBG_UVD) {
        qemu_log("r600: [%" PRId64 "] UVD msg type=%u handle=0x%x stream=%u dw[5..12]=%08x %08x %08x %08x %08x %08x %08x %08x"
                 " dw[28]=%u buffers dpb=%d dt=%d fb=%d bs=0x%" PRIx64 "\n",
                 qemu_clock_get_ms(QEMU_CLOCK_REALTIME) % 1000000, type, handle, msg[4], msg[5], msg[6], msg[7], msg[8], msg[9], msg[10], msg[11], msg[12],
                 msg[28], u->have_buf[1], u->have_buf[2], u->have_buf[3], u->bitstream);
    }
    uvd_dump(s, u, msg, MIN(msg[0] / 4 ? msg[0] / 4 : 512, 512));
    switch (type) {
    case 0: {                                 /* create */
        UvdOp op = { .kind = UVD_OP_CREATE, .handle = handle, .codec = msg[4], .width = msg[7], .height = msg[8] };

        uvd_post(s, u, &op);
        break;
    }
    case 2: {                                 /* destroy */
        UvdOp op = { .kind = UVD_OP_DESTROY, .handle = handle };

        uvd_post(s, u, &op);
        break;
    }
    case 1: {                                 /* decode */
        UvdOp op = { .kind = UVD_OP_DECODE };
        uint32_t bsd = msg[22];

        u->decodes++;
        op.msg = g_memdup2(msg, sizeof(msg));
        op.target[0] = u->buf[1];
        op.target[1] = u->buf[2];
        op.target[2] = u->buf[3];
        if (u->bitstream && bsd && bsd <= (16u << 20)) {
            op.bs = g_malloc(bsd);
            if (r600_gpu_read(s, u->bitstream, op.bs, bsd)) {
                op.bs_size = bsd;
            } else {
                g_free(op.bs);
                op.bs = NULL;
            }
        }
        uvd_post(s, u, &op);
        break;
    }
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "r600: UVD message type %u\n", type);
        break;
    }
    memset(u->have_buf, 0, sizeof(u->have_buf));
    u->bitstream = 0;
}

static void uvd_cmd(R600State *s, R600Uvd *u, uint32_t cmd, bool in_ib)
{
    uint64_t addr = u->data0 | ((uint64_t)u->data1 << 32);
    uint32_t type = cmd >> 1;

    u->cmds++;
    if (!in_ib) {
        UvdOp op = { 0 };

        if (cmd == 0) {                       /* fence: *DATA0 = DATA1 */
            op.kind = UVD_OP_FENCE;
            op.addr = u->data0;
            op.value = u->data1;
            uvd_post(s, u, &op);
        } else if (cmd == 2) {                /* trap */
            op.kind = UVD_OP_TRAP;
            uvd_post(s, u, &op);
        }
        return;
    }
    if (type < 4) {
        u->buf[type] = addr;
        u->have_buf[type] = true;
    } else if (type == 0x100) {
        u->bitstream = addr;                  /* only the first bitstream chunk is recorded */
    }
}

static void uvd_reg_exec(R600State *s, R600Uvd *u, uint32_t reg, uint32_t val, bool in_ib)
{
    switch (reg) {
    case R6_UVD_GPCOM_VCPU_DATA0:
        u->data0 = val;
        break;
    case R6_UVD_GPCOM_VCPU_DATA1:
        u->data1 = val;
        break;
    case R6_UVD_GPCOM_VCPU_CMD:
        uvd_cmd(s, u, val, in_ib);
        break;
    case R6_UVD_ENGINE_CNTL:
        if (val & 1) {
            uvd_engine_start(s, u);
        }
        break;
    default:
        r600_wr(s, reg, val);                 /* UVD_CONTEXT_ID, SEMA/timeout regs ...: storage */
        break;
    }
}

static void uvd_run_buffer(R600State *s, R600Uvd *u, const uint32_t *d, uint32_t n, bool in_ib)
{
    uint32_t i = 0;

    while (i < n) {
        uint32_t h = d[i];

        switch (h >> 30) {
        case 0: {
            uint32_t base = (h & 0x7fff) << 2, cnt = ((h >> 16) & 0x3fff) + 1;
            bool one = h & (1u << 15);

            for (uint32_t k = 0; k < cnt && i + 1 + k < n; k++) {
                uvd_reg_exec(s, u, one ? base : base + 4 * k, d[i + 1 + k], in_ib);
            }
            i += cnt + 1;
            break;
        }
        case 2:
            i++;
            break;
        default:
            qemu_log_mask(LOG_GUEST_ERROR, "r600: UVD bad packet 0x%08x\n", h);
            i++;
            break;
        }
    }
}

static void uvd_run_ib(R600State *s, R600Uvd *u)
{
    uint64_t addr = r600_rd(s, R6_UVD_RBC_IB_BASE) | ((uint64_t)(r600_rd(s, R6_UVD_LMI_EXT40_ADDR) & 0xff) << 32);
    uint32_t n = r600_rd(s, R6_UVD_RBC_IB_SIZE);
    uint32_t *buf;

    if (!n || n > (1u << 16)) {
        return;
    }
    buf = g_malloc(n * 4);
    if (r600_gpu_read(s, addr, buf, n * 4)) {
        for (uint32_t i = 0; i < n; i++) {
            buf[i] = le32_to_cpu(buf[i]);
        }
        uvd_run_buffer(s, u, buf, n, true);
        uvd_engine_start(s, u);         /* IB end: process what it carried (the kernel never writes ENGINE_CNTL) */
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "r600: UVD IB 0x%" PRIx64 " unreadable\n", addr);
    }
    g_free(buf);
}

static void uvd_process_ring(R600State *s, R600Uvd *u)
{
    uint32_t size = uvd_ring_dwords(s);
    uint64_t base = uvd_ring_base(s);

    if (!size || !(r600_rd(s, R6_UVD_VCPU_CNTL) & (1u << 9))) {
        return;
    }
    for (;;) {
        uint32_t rptr = r600_rd(s, R6_UVD_RBC_RB_RPTR) & (size - 1);
        uint32_t wptr = r600_rd(s, R6_UVD_RBC_RB_WPTR) & (size - 1);
        uint32_t h, cnt, avail;

        if (rptr == wptr) {
            return;
        }
        avail = (wptr - rptr) & (size - 1);
        if (!r600_gpu_read(s, base + rptr * 4, &h, 4)) {
            return;
        }
        h = le32_to_cpu(h);
        switch (h >> 30) {
        case 0:
            cnt = ((h >> 16) & 0x3fff) + 2;
            break;
        default:
            cnt = 1;
            break;
        }
        if (cnt > avail) {
            return;                           /* incomplete packet (wptr moves in whole packets) */
        }
        {
            uint32_t pk[0x4002], first = MIN(cnt, size - rptr);

            if (cnt > ARRAY_SIZE(pk)) {
                cnt = ARRAY_SIZE(pk);
            }
            if (!r600_gpu_read(s, base + rptr * 4, pk, first * 4) ||
                (first < cnt && !r600_gpu_read(s, base, pk + first, (cnt - first) * 4))) {
                return;
            }
            for (uint32_t k = 0; k < cnt; k++) {
                pk[k] = le32_to_cpu(pk[k]);
            }
            /* IB_SIZE write starts the IB (BASE was written before in the same ring) */
            if ((pk[0] >> 30) == 0) {
                uint32_t reg0 = (pk[0] & 0x7fff) << 2;

                if (reg0 == R6_UVD_RBC_IB_SIZE) {
                    r600_wr(s, R6_UVD_RBC_IB_SIZE, pk[1]);
                    uvd_run_ib(s, u);
                    goto next;
                }
            }
            uvd_run_buffer(s, u, pk, cnt, false);
        }
next:
        r600_wr(s, R6_UVD_RBC_RB_RPTR, (rptr + cnt) & (size - 1));
    }
}

/*
 * Ring commands are consumed synchronously on the WPTR write (BQL held): the kernel reuses its
 * message page right after submitting (create then destroy), and the real VCPU reads the message
 * within microseconds, so we snapshot everything at submission time.  Only work that must wait
 * for the host decoder (and the fence/trap writes ordered behind it) goes through a FIFO that
 * the worker thread drains.
 */
static UvdSession *uvd_find(R600Uvd *u, uint32_t handle)
{
    for (int i = 0; i < 16; i++) {
        if (u->sess[i].handle == handle) {
            return &u->sess[i];
        }
    }
    return NULL;
}

static void uvd_sess_free(R600State *s, UvdSession *se)
{
    if (se->video) {
        r600vk_video_destroy(se->video);
    }
    memset(se, 0, sizeof(*se));
}

/* DPB bookkeeping: UVD keys pictures by frame_num; map that to the host pool slots */
static int uvd_map_slots(UvdSession *se, r600_uvd_h264_pic *pic)
{
    bool keep[UVD_SLOTS] = { false };
    int cur = -1;

    if (pic->idr) {
        memset(se->slot, 0, sizeof(se->slot));
    }
    {
        uint32_t used = 0, matched = 0, n = pic->num_refs;

        for (int k = 0; k < UVD_SLOTS; k++) {
            used += se->slot[k].used;
        }
        pic->num_refs = 0;
        for (uint32_t i = 0; i < n && matched < used; i++) {
            const r600_uvd_h264_ref *r = &pic->refs[i];
            int found = -1;

            for (int k = 0; k < UVD_SLOTS && found < 0; k++) {
                if (se->slot[k].used && !keep[k] && se->slot[k].frame_num == r->frame_num &&
                    (se->slot[k].poc[0] == r->poc[0] || se->slot[k].poc[1] == r->poc[1] ||
                     r->poc[0] == 0x7fffffff || r->poc[1] == 0x7fffffff)) {
                    found = k;
                }
            }
            if (found < 0) {
                if (i > 0 && r->frame_num == 0 && r->poc[0] == 0 && r->poc[1] == 0) {
                    break;                          /* terminator: the rest is stale */
                }
                continue;                           /* not in our DPB (lost/non-existing) */
            }
            pic->refs[pic->num_refs] = *r;
            pic->refs[pic->num_refs].dpb_idx = found;
            pic->refs[pic->num_refs].valid = true;
            pic->num_refs++;
            keep[found] = true;
            matched++;
        }
    }
    /* second field of a frame already in the DPB goes into the same slot */
    if (pic->field_pic) {
        for (int k = 0; k < UVD_SLOTS; k++) {
            if (se->slot[k].used && se->slot[k].frame_num == pic->frame_num && keep[k]) {
                cur = k;
                break;
            }
        }
    }
    /* everything that is not referenced any more is free */
    for (int k = 0; k < UVD_SLOTS; k++) {
        if (!keep[k]) {
            se->slot[k].used = false;
        }
    }
    if (cur < 0) {
        for (int k = 0; k < UVD_SLOTS; k++) {
            if (!se->slot[k].used) {
                cur = k;
                break;
            }
        }
    }
    return cur;
}

static void uvd_do_decode(R600State *s, UvdOp *op)
{
    R600Uvd *u = s->uvd;
    r600_uvd_h264_pic *pic = g_new0(r600_uvd_h264_pic, 1);
    r600_uvd_feedback fb = { 0 };
    UvdSession *se = uvd_find(u, op->msg[2]);
    int r, cur;

    r = r600_uvd_parse_decode_msg(op->msg, 512, pic);
    if (r < 0 || !se) {
        qemu_log_mask(LOG_UNIMP, "r600: UVD decode not handled (parse %d, session %s)\n", r, se ? "ok" : "missing");
        goto out;
    }
    if (r600_uvd_find_slices(op->bs, op->bs_size, pic) < 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "r600: UVD decode: no slices in %u bytes\n", op->bs_size);
        goto out;
    }
    if (!se->video && !se->video_failed) {
        r600vk *rv;

        qemu_mutex_lock(&s->rv_lock);
        rv = r600_rv_get(s);
        if (rv) {
            se->video = r600vk_video_create(rv, R600_UVD_CODEC_H264, pic->seq.width, pic->seq.height, 16);
        }
        qemu_mutex_unlock(&s->rv_lock);
        se->video_failed = !se->video;
        if (se->video_failed) {
            qemu_log("r600: UVD: Vulkan Video H.264 unavailable, decode skipped\n");
        }
    }
    if (!se->video) {
        goto out;
    }
    cur = uvd_map_slots(se, pic);
    if (cur < 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "r600: UVD: no free DPB slot\n");
        goto out;
    }
    pic->curr_dpb_idx = cur;
    pic->target.gpu_addr_luma += op->target[1];
    pic->target.gpu_addr_chroma += op->target[1];
    int64_t t0 = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

    r = r600vk_video_decode_h264(se->video, pic, &fb);
    int64_t t_dec = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - t0;
    se->slot[cur] = (UvdSlot){ .used = pic->is_reference, .frame_num = pic->frame_num,
                               .poc = { pic->curr_poc[0], pic->curr_poc[1] }, .seq = ++se->decode_no };
    if (s->debug & R600_DBG_UVD) {
        qemu_log("r600: UVD decode h264 %ux%u frame_num=%u idr=%d ref=%d slices=%u refs=%u slot=%d -> %d (status %d) "
                 "dt=0x%" PRIx64 " pitch=%u arr=%u took %" PRId64 " ms\n", pic->seq.width, pic->seq.height, pic->frame_num, pic->idr,
                 pic->is_reference, pic->num_slices, pic->num_refs, cur, r, fb.status, pic->target.gpu_addr_luma,
                 pic->target.pitch_luma, pic->target.array_mode, t_dec);
    }
out:
    g_free(pic);
}

static void uvd_exec_op(R600State *s, UvdOp *op)
{
    R600Uvd *u = s->uvd;
    UvdSession *se;

    switch (op->kind) {
    case UVD_OP_FENCE:
        if (s->debug & R600_DBG_UVD) {
            qemu_log("r600: [%" PRId64 "] UVD fence 0x%" PRIx64 " = %u\n", qemu_clock_get_ms(QEMU_CLOCK_REALTIME) % 1000000, op->addr, op->value);
        }
        r600_gpu_write32(s, op->addr, op->value);
        break;
    case UVD_OP_TRAP:
        r600_ih_push(s, UVD_IH_SRC, 0, 0);
        break;
    case UVD_OP_CREATE:
        if (!uvd_find(u, op->handle)) {
            for (int i = 0; i < 16; i++) {
                if (!u->sess[i].handle) {
                    u->sess[i] = (UvdSession){ .handle = op->handle, .codec = op->codec,
                                               .width = op->width, .height = op->height };
                    break;
                }
            }
        }
        break;
    case UVD_OP_DESTROY:
        se = uvd_find(u, op->handle);
        if (se) {
            uvd_sess_free(s, se);
        }
        break;
    case UVD_OP_DECODE:
        uvd_do_decode(s, op);
        break;
    }
    g_free(op->msg);
    g_free(op->bs);
}

static void *uvd_thread(void *arg)
{
    R600State *s = arg;
    R600Uvd *u = s->uvd;

    rcu_register_thread();
    qemu_mutex_lock(&u->lock);
    while (!u->stop) {
        UvdOp *op = g_queue_pop_head(&u->fifo);

        if (!op) {
            qemu_cond_wait(&u->cond, &u->lock);
            continue;
        }
        u->busy = true;
        qemu_mutex_unlock(&u->lock);
        uvd_exec_op(s, op);
        g_free(op);
        qemu_mutex_lock(&u->lock);
        u->busy = false;
    }
    qemu_mutex_unlock(&u->lock);
    rcu_unregister_thread();
    return NULL;
}

static R600Uvd *uvd_get(R600State *s)
{
    if (!s->uvd) {
        s->uvd = g_new0(R600Uvd, 1);
        qemu_mutex_init(&s->uvd->lock);
        qemu_cond_init(&s->uvd->cond);
        g_queue_init(&s->uvd->fifo);
    }
    return s->uvd;
}

/* Post an op: immediate when nothing is pending, else queued behind the decodes */
static void uvd_post(R600State *s, R600Uvd *u, UvdOp *op)
{
    bool direct;

    qemu_mutex_lock(&u->lock);
    direct = op->kind != UVD_OP_DECODE && g_queue_is_empty(&u->fifo) && !u->busy;
    if (!direct) {
        if (!u->started) {
            u->started = true;
            qemu_thread_create(&u->thread, "r600-uvd", uvd_thread, s, QEMU_THREAD_JOINABLE);
        }
        g_queue_push_tail(&u->fifo, g_memdup2(op, sizeof(*op)));
        qemu_cond_signal(&u->cond);
    }
    qemu_mutex_unlock(&u->lock);
    if (direct) {
        uvd_exec_op(s, op);
    }
}

static void uvd_kick(R600State *s)
{
    R600Uvd *u = uvd_get(s);

    uvd_process_ring(s, u);
}

/* ---- register interface ------------------------------------------------------------------------ */

static void uvd_reg_log(R600State *s, bool wr, uint32_t off, uint32_t val)
{
    static unsigned n;

    if ((s->debug & R600_DBG_UVD) && n++ < 400) {
        qemu_log("r600: UVD reg %s 0x%04x = 0x%08x\n", wr ? "W" : "R", off, val);
    }
}

bool r600_uvd_reg_read(R600State *s, uint32_t off, uint32_t *val)
{
    if (off == 0x7e0) {                       /* CG_UPLL_FUNC_CNTL: control request acknowledged */
        *val = r600_rd(s, off) | 0xc0000000u;
        return true;
    }
    if (!uvd_reg_range(off)) {
        return false;
    }
    switch (off) {
    case R6_UVD_STATUS:
        /* bit 1: VCPU booted (run set, not held in reset) */
        *val = ((r600_rd(s, R6_UVD_VCPU_CNTL) & (1u << 9)) &&
                !(r600_rd(s, R6_UVD_SOFT_RESET) & R6_VCPU_SOFT_RESET)) ? 0x2 : 0;
        break;
    default:
        *val = r600_rd(s, off);
        break;
    }
    uvd_reg_log(s, false, off, *val);
    return true;
}

bool r600_uvd_reg_write(R600State *s, uint32_t off, uint32_t val)
{
    if (!uvd_reg_range(off)) {
        return false;
    }
    r600_wr(s, off, val);
    uvd_reg_log(s, true, off, val);
    switch (off) {
    case R6_UVD_RBC_RB_WPTR:
        uvd_kick(s);
        break;
    case R6_UVD_SOFT_RESET:
    case R6_UVD_VCPU_CNTL:
        if (!(r600_rd(s, R6_UVD_VCPU_CNTL) & (1u << 9))) {
            r600_wr(s, R6_UVD_RBC_RB_RPTR, 0);
        }
        break;
    default:
        break;
    }
    return true;
}

/* wait until the worker has finished everything queued */
static void uvd_drain(R600Uvd *u)
{
    qemu_mutex_lock(&u->lock);
    while (!g_queue_is_empty(&u->fifo) || u->busy) {
        qemu_mutex_unlock(&u->lock);
        g_usleep(1000);
        qemu_mutex_lock(&u->lock);
    }
    qemu_mutex_unlock(&u->lock);
}

/* renderer going away (reset / exit): decode sessions hold its device */
void r600_uvd_drop_sessions(R600State *s)
{
    R600Uvd *u = s->uvd;

    if (!u) {
        return;
    }
    uvd_drain(u);
    for (int i = 0; i < 16; i++) {
        if (u->sess[i].video) {
            r600vk_video_destroy(u->sess[i].video);
            u->sess[i].video = NULL;
            u->sess[i].video_failed = false;
            memset(u->sess[i].slot, 0, sizeof(u->sess[i].slot));
        }
    }
}

void r600_uvd_exit(R600State *s)
{
    R600Uvd *u = s->uvd;

    if (!u) {
        return;
    }
    r600_uvd_drop_sessions(s);
    qemu_mutex_lock(&u->lock);
    u->stop = true;
    qemu_cond_signal(&u->cond);
    qemu_mutex_unlock(&u->lock);
    if (u->started) {
        qemu_thread_join(&u->thread);
    }
    qemu_mutex_destroy(&u->lock);
    qemu_cond_destroy(&u->cond);
    g_free(u);
    s->uvd = NULL;
}

void r600_uvd_post_load(R600State *s)
{
    if (r600_rd(s, R6_UVD_RBC_RB_RPTR) != r600_rd(s, R6_UVD_RBC_RB_WPTR)) {
        uvd_kick(s);
    }
}
