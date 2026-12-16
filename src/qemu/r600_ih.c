/*
 * KiloScale R600: interrupt handler (IH) ring.
 *
 * 16-byte vectors {src_id, src_data, ring/vm id, reserved} are appended to a
 * ring in GPU address space; WPTR is mirrored to a writeback address and the
 * guest is notified by MSI or INTx.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/pci/msi.h"
#include "hw/pci/pci.h"
#include "r600_priv.h"

#define IH_RB_ENABLE_BIT     (1u << 0)
#define IH_WPTR_WB_ENABLE    (1u << 8)
#define IH_ENABLE_INTR       (1u << 0)

static uint32_t ih_ring_bytes(R600State *s)
{
    return 4u << ((r600_rd(s, R6_IH_RB_CNTL) >> 1) & 0x1f);
}

void r600_ih_init(R600State *s)
{
    qemu_mutex_init(&s->ih_lock);
}

void r600_ih_reset(R600State *s)
{
    qemu_mutex_lock(&s->ih_lock);
    s->ih_rptr = 0;
    s->ih_wptr = 0;
    qemu_mutex_unlock(&s->ih_lock);
}

bool r600_ih_pending(R600State *s)
{
    return (r600_rd(s, R6_IH_CNTL) & IH_ENABLE_INTR) &&
           (r600_rd(s, R6_IH_RB_CNTL) & IH_RB_ENABLE_BIT) &&
           s->ih_rptr != s->ih_wptr;
}

/* Called from any thread (display timers, CP/DMA thread). */
bool r600_ih_push(R600State *s, uint32_t src_id, uint32_t src_data,
                  uint32_t ring_id)
{
    r600_prof_irq++;
    uint32_t cntl = r600_rd(s, R6_IH_RB_CNTL);
    uint32_t size, mask, vec[4];
    uint64_t base;
    bool ok;

    s->st_ih_try[src_id & 0xff]++;
    if (!(cntl & IH_RB_ENABLE_BIT)) {
        s->st_ih_drop++;
        return false;
    }

    qemu_mutex_lock(&s->ih_lock);
    size = ih_ring_bytes(s);
    mask = size - 1;
    base = (uint64_t)r600_rd(s, R6_IH_RB_BASE) << 8;

    vec[0] = cpu_to_le32(src_id & 0xff);
    vec[1] = cpu_to_le32(src_data & 0xfffffff);
    vec[2] = cpu_to_le32(ring_id);
    vec[3] = 0;
    ok = r600_gpu_write(s, base + (s->ih_wptr & mask), vec, 16);
    if (ok) {
        s->ih_wptr = (s->ih_wptr + 16) & mask;
        if (cntl & IH_WPTR_WB_ENABLE) {
            uint64_t wb = ((uint64_t)(r600_rd(s, R6_IH_RB_WPTR_ADDR_HI) & 0xff) << 32) |
                          (r600_rd(s, R6_IH_RB_WPTR_ADDR_LO) & ~3u);

            r600_gpu_write32(s, wb, s->ih_wptr);
        }
        r600_wr(s, R6_IH_RB_WPTR, s->ih_wptr);
    }
    qemu_mutex_unlock(&s->ih_lock);

    R600_DPRINTF(s, R600_DBG_IRQ, "IH push src=%u data=%u wptr=0x%x rptr=0x%x\n",
                 src_id, src_data, s->ih_wptr, s->ih_rptr);
    if (ok) {
        r600_raise_irq(s);
    }
    return ok;
}

uint32_t r600_ih_reg_read(R600State *s, uint32_t off)
{
    switch (off) {
    case R6_IH_RB_WPTR:
        return s->ih_wptr;
    case R6_IH_RB_RPTR:
        return s->ih_rptr;
    default:
        return r600_rd(s, off);
    }
}

void r600_ih_reg_write(R600State *s, uint32_t off, uint32_t val)
{
    switch (off) {
    case R6_IH_RB_CNTL:
        if (val & R6_IH_WPTR_OVERFLOW_CLEAR) {
            val &= ~R6_IH_WPTR_OVERFLOW_CLEAR;
            r600_wr(s, R6_IH_RB_WPTR, s->ih_wptr);
        }
        r600_wr(s, off, val);
        break;
    case R6_IH_RB_RPTR:
        s->ih_rptr = val & (ih_ring_bytes(s) - 1) & ~3u;
        s->st_rptr_wr++;
        r600_wr(s, off, s->ih_rptr);
        r600_update_irq(s);
        break;
    case R6_IH_RB_WPTR:
        /* the driver clears WPTR when (re)initialising the ring */
        s->ih_wptr = val & (ih_ring_bytes(s) - 1) & ~3u;
        r600_wr(s, off, s->ih_wptr);
        r600_update_irq(s);
        break;
    default:
        r600_wr(s, off, val);
        if (off == R6_IH_CNTL) {
            r600_update_irq(s);
        }
        break;
    }
}
