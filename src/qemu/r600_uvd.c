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

#define UVD_IH_SRC 124
#define UVD_RING_MAX (1u << 20)

typedef enum { UVD_OP_FENCE, UVD_OP_TRAP, UVD_OP_DECODE } UvdOpKind;

typedef struct UvdOp {
    UvdOpKind kind;
    uint64_t addr;
    uint32_t value;
    uint32_t *msg;          /* decode: message snapshot (2 KiB) */
    uint8_t *bs;            /* decode: bitstream snapshot */
    uint32_t bs_size;
    uint64_t target[3];     /* dpb, dt, feedback */
} UvdOp;

typedef struct UvdSession {
    uint32_t handle;
    uint32_t codec;
    uint32_t width, height;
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
    if (type == 1 && u->have_buf[3] && u->bitstream) {
        uint32_t bsd = msg[10] ? MIN(msg[10], 4u << 20) : (256u << 10);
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
        qemu_log("r600: UVD msg type=%u handle=0x%x stream=%u dw[5..12]=%08x %08x %08x %08x %08x %08x %08x %08x"
                 " dw[28]=%u buffers dpb=%d dt=%d fb=%d bs=0x%" PRIx64 "\n",
                 type, handle, msg[4], msg[5], msg[6], msg[7], msg[8], msg[9], msg[10], msg[11], msg[12],
                 msg[28], u->have_buf[1], u->have_buf[2], u->have_buf[3], u->bitstream);
    }
    uvd_dump(s, u, msg, MIN(msg[0] / 4 ? msg[0] / 4 : 512, 512));
    switch (type) {
    case 0:                                   /* create */
        for (int i = 0; i < 16; i++) {
            if (!u->sess[i].handle) {
                u->sess[i] = (UvdSession){ handle, msg[4], msg[7], msg[8] };
                break;
            }
        }
        break;
    case 2:                                   /* destroy */
        for (int i = 0; i < 16; i++) {
            if (u->sess[i].handle == handle) {
                memset(&u->sess[i], 0, sizeof(u->sess[i]));
            }
        }
        break;
    case 1:                                   /* decode: HLE decode comes with the video renderer (M3/M4) */
        u->decodes++;
        {
            UvdOp op = { .kind = UVD_OP_DECODE };

            op.msg = g_memdup2(msg, sizeof(msg));
            op.target[0] = u->buf[1];
            op.target[1] = u->buf[2];
            op.target[2] = u->buf[3];
            uvd_post(s, u, &op);
        }
        break;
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
static void uvd_exec_op(R600State *s, UvdOp *op)
{
    switch (op->kind) {
    case UVD_OP_FENCE:
        r600_gpu_write32(s, op->addr, op->value);
        break;
    case UVD_OP_TRAP:
        r600_ih_push(s, UVD_IH_SRC, 0, 0);
        break;
    case UVD_OP_DECODE:
        /* M3/M4: r600vk_video_decode_h264(); until then the picture is left untouched */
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
        return true;
    default:
        *val = r600_rd(s, off);
        return true;
    }
}

bool r600_uvd_reg_write(R600State *s, uint32_t off, uint32_t val)
{
    if (!uvd_reg_range(off)) {
        return false;
    }
    r600_wr(s, off, val);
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

void r600_uvd_exit(R600State *s)
{
    R600Uvd *u = s->uvd;

    if (!u) {
        return;
    }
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
