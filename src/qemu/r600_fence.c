/*
 * KiloScale R600: asynchronous fences.
 *
 * Fence side effects (EVENT_WRITE_EOP data/interrupt, MEM_WRITE, SCRATCH
 * register fences) must become visible only after the GPU work recorded
 * before them has finished. When the renderer still has work outstanding the
 * CP thread tags the side effect with a submission point and queues it; a
 * completion thread waits for the point (r600vk_wait_point, no locks held),
 * writes back GART render targets, then performs the side effect in FIFO
 * order. While the queue is non-empty every later fence-type effect queues
 * behind it, so ordering between fences is preserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "r600_priv.h"

static void fence_exec(R600State *s, R600FenceOp *op)
{
    r600_prof_fence++;
    switch (op->kind) {
    case R600_FENCE_MEM:
        if (op->nbytes == 8) {
            r600_gpu_write64(s, op->addr, op->value);
        } else if (op->nbytes == 4) {
            r600_gpu_write32(s, op->addr, op->value);
        }
        break;
    case R600_FENCE_TIMESTAMP:
        r600_gpu_write64(s, op->addr, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 10);
        break;
    case R600_FENCE_REG:
        r600_reg_write(s, op->reg, op->value);
        break;
    default:
        break;
    }
    if (op->irq) {
        s->st_eop_irq_ops++;
        r600_wr(s, R6_CP_INT_STATUS, r600_rd(s, R6_CP_INT_STATUS) |
                R6_TIME_STAMP_INT_STAT);
        if (r600_rd(s, R6_CP_INT_CNTL) &
            (R6_TIME_STAMP_INT_ENABLE | R6_RB_INT_ENABLE)) {
            r600_ih_push(s, R600_IH_SRC_CP_EOP, 0, 0);
        }
    }
}

void r600_fence_post(R600State *s, const R600FenceOp *op_in)
{
    R600FenceOp *op;
    bool busy, qempty;

    if (getenv("R600_FENCELOG")) {
        qemu_log("r600: FENCELOG post kind=%d addr=0x%" PRIx64 " val=0x%" PRIx64 " irq=%d draws=%" PRIu64 " submitted=%" PRIu64 " synced=%" PRIu64 "\n", op_in->kind, op_in->addr, op_in->value, op_in->irq,
                 s->draws, s->draws_submitted, s->draws_synced);
    }

    qemu_mutex_lock(&s->fence_lock);
    qempty = QSIMPLEQ_EMPTY(&s->fence_q);
    qemu_mutex_unlock(&s->fence_lock);
    busy = s->rv && s->draws != s->draws_submitted;

    if (!busy && qempty) {
        R600FenceOp tmp = *op_in;

        /*
         * Not busy: the draws were already waited for (EVENT_WRITE CACHE_FLUSH -> r600_draw_flush ->
         * wait_idle marks draws_submitted) so no fence-thread sweep will follow.  The CPU-coherent
         * write-back of VRAM render targets must still happen before the fence becomes visible, else a
         * guest that polls this fence and then reads the framebuffer (glReadPixels after glClear) sees
         * the previous frame's bytes.
         */
        if (s->rv && !s->fence_wb && s->draws != qatomic_read(&s->draws_wb)) {
            qemu_mutex_lock(&s->rv_lock);
            r600vk_sync_gart(s->rv);
            qemu_mutex_unlock(&s->rv_lock);
            qatomic_set(&s->draws_wb, s->draws);
        }
        if (s->rv && s->fence_wb && !getenv("R600_NO_IMM_SWEEP") && s->draws != qatomic_read(&s->draws_wb)) {
            uint64_t d = s->draws;

            qemu_mutex_lock(&s->rv_lock);
            r600_rv_sync(s, r600_fb_start(s), s->vram_size);
            r600vk_sync_gart(s->rv);
            qemu_mutex_unlock(&s->rv_lock);
            r600_hdp_sync_from_vram(s);
            qatomic_set(&s->draws_wb, d);
        }
        fence_exec(s, &tmp);
        qatomic_inc(&s->flush_serial);
        return;
    }
    if (busy) {
        qemu_mutex_lock(&s->rv_lock);
        s->last_point = r600vk_submit_point(s->rv);
        qemu_mutex_unlock(&s->rv_lock);
        s->draws_submitted = s->draws;
    }
    op = g_new(R600FenceOp, 1);
    *op = *op_in;
    op->point = s->last_point;
    op->draws = s->draws;
    qemu_mutex_lock(&s->fence_lock);
    QSIMPLEQ_INSERT_TAIL(&s->fence_q, op, next);
    qemu_cond_signal(&s->fence_cond);
    qemu_mutex_unlock(&s->fence_lock);
}

/* wait until every queued fence effect has been performed */
void r600_fence_drain(R600State *s)
{
    qemu_mutex_lock(&s->fence_lock);
    while (!QSIMPLEQ_EMPTY(&s->fence_q) && !s->fence_stop) {
        qemu_cond_wait(&s->fence_drained, &s->fence_lock);
    }
    qemu_mutex_unlock(&s->fence_lock);
}

static void *fence_thread_fn(void *arg)
{
    R600State *s = arg;

    rcu_register_thread();
    qemu_mutex_lock(&s->fence_lock);
    for (;;) {
        R600FenceOp *op;

        while (QSIMPLEQ_EMPTY(&s->fence_q) && !s->fence_stop) {
            qemu_cond_wait(&s->fence_cond, &s->fence_lock);
        }
        if (QSIMPLEQ_EMPTY(&s->fence_q)) {
            break;      /* stop requested and nothing left */
        }
        op = QSIMPLEQ_FIRST(&s->fence_q);
        qemu_mutex_unlock(&s->fence_lock);

        if (s->rv) {
            int64_t ft0 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME), ft1;

            while (r600vk_wait_point(s->rv, op->point, 100 * 1000 * 1000) != 0 &&
                   !s->fence_stop) {
                /* keep waiting */
            }
            ft1 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            r600_prof_fwait_ns += ft1 - ft0;
            qemu_mutex_lock(&s->rv_lock);
            if (s->fence_wb) {
                /* CPU-coherent fences: also write back VRAM render targets */
                r600_rv_sync(s, r600_fb_start(s), s->vram_size);
            } else {
                r600vk_sync_gart_upto(s->rv, op->point);
            }
            qemu_mutex_unlock(&s->rv_lock);
            r600_prof_fsweep_ns += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - ft1;
            r600_hdp_sync_from_vram(s);     /* refresh CPU linear views of covered surfaces */
            if (s->fence_wb) {
                qatomic_set(&s->draws_wb, op->draws);
            }
        }
        if (getenv("R600_FENCELOG")) {
            qemu_log("r600: FENCELOG exec kind=%d addr=0x%" PRIx64 " val=0x%" PRIx64 " point=%" PRIu64 " draws=%" PRIu64 "\n", op->kind, op->addr, op->value, op->point, s->draws);
        }
        fence_exec(s, op);
        qatomic_inc(&s->flush_serial);

        qemu_mutex_lock(&s->fence_lock);
        QSIMPLEQ_REMOVE_HEAD(&s->fence_q, next);
        g_free(op);
        if (QSIMPLEQ_EMPTY(&s->fence_q)) {
            qemu_cond_broadcast(&s->fence_drained);
        }
    }
    qemu_cond_broadcast(&s->fence_drained);
    qemu_mutex_unlock(&s->fence_lock);
    rcu_unregister_thread();
    return NULL;
}

void r600_fence_init(R600State *s)
{
    qemu_mutex_init(&s->fence_lock);
    qemu_cond_init(&s->fence_cond);
    qemu_cond_init(&s->fence_drained);
    QSIMPLEQ_INIT(&s->fence_q);
    s->fence_stop = false;
    qemu_thread_create(&s->fence_thread, "r600-fence", fence_thread_fn, s,
                       QEMU_THREAD_JOINABLE);
    s->fence_thread_running = true;
}

void r600_fence_exit(R600State *s)
{
    if (!s->fence_thread_running) {
        return;
    }
    qemu_mutex_lock(&s->fence_lock);
    s->fence_stop = true;
    qemu_cond_broadcast(&s->fence_cond);
    qemu_mutex_unlock(&s->fence_lock);
    qemu_thread_join(&s->fence_thread);
    s->fence_thread_running = false;
}
