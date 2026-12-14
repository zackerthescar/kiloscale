/*
 * KiloScale R600: lazy render-target write-back ("fence_wb=off").
 *
 * With fence_wb=on every fence writes all GPU-dirty VRAM render targets back into guest VRAM so a CPU
 * access always sees GPU results.  That costs a full read-back of every RT/depth buffer per frame even
 * though the CPU almost never looks at them.  Here the renderer reports the VRAM ranges that hold
 * GPU data newer than VRAM (r600vk_host_iface.vram_pending); we make the *first guest CPU access*
 * (read or write) to those pages fault into QEMU by overlaying page-granular MMIO "trap" regions on BAR0.
 * The handler writes the range back (r600vk_sync), removes the trap and completes the access.
 *
 *  - Traps are created/removed on the main thread (memory topology needs the BQL) from a BH; the fence
 *    thread calls r600_trap_barrier() before it makes a fence visible: it waits (bounded) for the BH to
 *    cover every pending page and falls back to writing back whatever is still uncovered.
 *  - HDP windows keep their own shadow: pending pages inside a window are written back + untiled at the
 *    fence exactly as with fence_wb=on (r600_hdp marks them).
 *  - GART render targets are written back at fences as before (no trapping of system RAM).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/bitmap.h"
#include "system/memory.h"
#include "r600_priv.h"

#define TRAP_GAP_PAGES  16      /* merge pending runs separated by fewer clean pages */

static unsigned trap_slot_count(void)
{
    return R600_TRAPS;
}

static void trap_hit(R600State *s, R600Trap *t)
{
    uint64_t first = t->start >> 12, last = (t->start + t->len - 1) >> 12;

    if (!qatomic_xchg(&t->active, false)) {
        return;                         /* racing second access: already handled */
    }
    qemu_mutex_lock(&s->rv_lock);
    if (s->rv) {
        r600vk_sync(s->rv, r600_fb_start(s) + t->start, t->len);
    }
    qemu_mutex_unlock(&s->rv_lock);
    qemu_mutex_lock(&s->trap_lock);
    bitmap_clear(s->trap_pend, first, last - first + 1);
    bitmap_clear(s->trap_installed, first, last - first + 1);
    qemu_mutex_unlock(&s->trap_lock);
    memory_region_set_enabled(&t->mr, false);
    s->st_trap_hits++;
    if (s->debug & R600_DBG_STAT) {
        qemu_log("r600: TRAP hit [0x%" PRIx64 "+0x%" PRIx64 "] hits=%u installs=%u fallbacks=%u\n", t->start, t->len,
                 s->st_trap_hits, s->st_trap_installs, s->st_trap_fallbacks);
    }
}

static uint64_t trap_read(void *opaque, hwaddr off, unsigned size)
{
    R600Trap *t = opaque;
    R600State *s = t->s;

    trap_hit(s, t);
    return ldn_le_p(s->vram_ptr + t->start + off, size);
}

static void trap_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    R600Trap *t = opaque;
    R600State *s = t->s;

    trap_hit(s, t);
    stn_le_p(s->vram_ptr + t->start + off, size, val);
    memory_region_set_dirty(&s->vram, t->start + off, size);    /* host-pointer write bypasses the dirty log */
}

static const MemoryRegionOps trap_ops = {
    .read = trap_read,
    .write = trap_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/* pages that the HDP shadow machinery owns (they are written back + untiled at the fence) */
static bool page_in_hdp(R600State *s, uint64_t page)
{
    uint64_t a = page << 12;

    for (int i = 0; i < R600_HDP_MAX; i++) {
        const R600HdpSurface *h = &s->hdp[i];

        if (h->active && a < h->vram_off + h->vram_len && a + 4096 > h->vram_off) {
            return true;
        }
    }
    return false;
}

/* main thread: make the installed traps match the pending page set */
static void trap_update_bh(void *opaque)
{
    R600State *s = opaque;
    uint64_t pages = s->vram_size >> 12, p = 0;
    struct { uint64_t a, b; } want[R600_TRAPS * 4];
    unsigned nwant = 0;

    qemu_mutex_lock(&s->trap_lock);
    while (p < pages) {
        uint64_t a, b, gap;

        p = find_next_bit(s->trap_pend, pages, p);
        if (p >= pages) {
            break;
        }
        a = p;
        b = p;
        for (gap = 0; b + 1 + gap < pages && gap <= TRAP_GAP_PAGES;) {
            if (test_bit(b + 1 + gap, s->trap_pend)) {
                b += 1 + gap;
                gap = 0;
            } else {
                gap++;
            }
        }
        p = b + 1;
        if (nwant < ARRAY_SIZE(want)) {
            want[nwant].a = a;
            want[nwant].b = b;
            nwant++;
        }
    }
    qemu_mutex_unlock(&s->trap_lock);

    /* drop traps whose range is no longer wanted, keep those that still match */
    for (unsigned i = 0; i < trap_slot_count(); i++) {
        R600Trap *t = &s->trap[i];
        bool keep = false;

        if (!qatomic_read(&t->active)) {
            continue;
        }
        for (unsigned k = 0; k < nwant; k++) {
            if ((t->start >> 12) >= want[k].a && ((t->start + t->len - 1) >> 12) <= want[k].b) {
                keep = true;
                want[k].a = ~0ull;          /* covered (remaining uncovered parts get their own region) */
                break;
            }
        }
        if (!keep && qatomic_xchg(&t->active, false)) {
            uint64_t f = t->start >> 12, l = (t->start + t->len - 1) >> 12;

            memory_region_set_enabled(&t->mr, false);
            qemu_mutex_lock(&s->trap_lock);
            bitmap_clear(s->trap_installed, f, l - f + 1);
            qemu_mutex_unlock(&s->trap_lock);
        }
    }
    /* install the new ranges (skipping HDP-owned pages) */
    for (unsigned k = 0; k < nwant; k++) {
        uint64_t a = want[k].a, b = want[k].b;

        if (a == ~0ull) {
            continue;
        }
        while (a <= b && page_in_hdp(s, a)) {
            a++;
        }
        while (b >= a && page_in_hdp(s, b)) {
            b--;
        }
        if (a > b) {
            continue;
        }
        for (unsigned i = 0; i < trap_slot_count(); i++) {
            R600Trap *t = &s->trap[i];

            if (qatomic_read(&t->active)) {
                continue;
            }
            t->start = a << 12;
            t->len = (b - a + 1) << 12;
            memory_region_transaction_begin();
            memory_region_set_size(&t->mr, t->len);
            memory_region_set_address(&t->mr, t->start);
            memory_region_set_enabled(&t->mr, true);
            memory_region_transaction_commit();
            qatomic_set(&t->active, true);
            qemu_mutex_lock(&s->trap_lock);
            bitmap_set(s->trap_installed, a, b - a + 1);
            qemu_mutex_unlock(&s->trap_lock);
            s->st_trap_installs++;
            break;
        }
    }
    qemu_mutex_lock(&s->trap_lock);
    s->trap_done_gen = s->trap_req_gen;
    qemu_cond_broadcast(&s->trap_cond);
    qemu_mutex_unlock(&s->trap_lock);
}

/* renderer callback (any thread): the VRAM range holds GPU data newer than VRAM (or no longer does) */
void r600_vram_pending(R600State *s, uint64_t off, uint64_t len, bool pending)
{
    uint64_t first, last;

    if (!len || off >= s->vram_size || !s->trap_pend) {
        return;
    }
    len = MIN(len, s->vram_size - off);
    first = off >> 12;
    last = (off + len - 1) >> 12;
    qemu_mutex_lock(&s->trap_lock);
    if (pending) {
        bitmap_set(s->trap_pend, first, last - first + 1);
        s->trap_req_gen++;
    } else {
        bitmap_clear(s->trap_pend, first, last - first + 1);
    }
    qemu_mutex_unlock(&s->trap_lock);
    if (pending) {
        qemu_bh_schedule(s->trap_bh);
    }
}

/*
 * Fence thread, before a fence becomes visible: every pending VRAM page must either be trapped or
 * written back.  HDP windows with pending data are flagged so the fence's HDP refresh writes them back.
 */
void r600_trap_barrier(R600State *s)
{
    uint64_t pages = s->vram_size >> 12, p;
    int64_t deadline = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 3;
    bool uncovered;

    if (!s->trap_pend) {
        return;
    }
    /* HDP windows: pending data inside => refresh at this fence */
    qemu_mutex_lock(&s->trap_lock);
    for (int i = 0; i < R600_HDP_MAX; i++) {
        R600HdpSurface *h = &s->hdp[i];

        if (h->active) {
            uint64_t f = h->vram_off >> 12, l = (h->vram_off + h->vram_len - 1) >> 12;

            if (find_next_bit(s->trap_pend, l + 1, f) <= l) {
                qatomic_set(&h->gpu_dirty, true);
            }
        }
    }
    qemu_mutex_unlock(&s->trap_lock);

    for (;;) {
        uncovered = false;
        qemu_mutex_lock(&s->trap_lock);
        for (p = find_next_bit(s->trap_pend, pages, 0); p < pages;
             p = find_next_bit(s->trap_pend, pages, p + 1)) {
            if (!test_bit(p, s->trap_installed) && !page_in_hdp(s, p)) {
                uncovered = true;
                break;
            }
        }
        if (!uncovered) {
            qemu_mutex_unlock(&s->trap_lock);
            return;
        }
        if (qemu_clock_get_ms(QEMU_CLOCK_REALTIME) >= deadline || s->shut_down) {
            qemu_mutex_unlock(&s->trap_lock);
            break;
        }
        qemu_bh_schedule(s->trap_bh);
        qemu_cond_timedwait(&s->trap_cond, &s->trap_lock, 1);
        qemu_mutex_unlock(&s->trap_lock);
    }
    /* the main thread did not get to it in time: write the uncovered pages back now (correctness first) */
    qemu_mutex_lock(&s->trap_lock);
    p = 0;
    while ((p = find_next_bit(s->trap_pend, pages, p)) < pages) {
        uint64_t q = p;

        if (test_bit(p, s->trap_installed) || page_in_hdp(s, p)) {
            p++;
            continue;
        }
        while (q + 1 < pages && test_bit(q + 1, s->trap_pend) && !test_bit(q + 1, s->trap_installed)) {
            q++;
        }
        qemu_mutex_unlock(&s->trap_lock);
        qemu_mutex_lock(&s->rv_lock);
        if (s->rv) {
            r600vk_sync(s->rv, r600_fb_start(s) + (p << 12), (q - p + 1) << 12);
        }
        qemu_mutex_unlock(&s->rv_lock);
        qemu_mutex_lock(&s->trap_lock);
        s->st_trap_fallbacks++;
        p = q + 1;
    }
    qemu_mutex_unlock(&s->trap_lock);
}

void r600_trap_init(R600State *s)
{
    uint64_t pages = s->vram_size >> 12;

    qemu_mutex_init(&s->trap_lock);
    qemu_cond_init(&s->trap_cond);
    s->trap_pend = bitmap_new(pages);
    s->trap_installed = bitmap_new(pages);
    s->trap_bh = qemu_bh_new(trap_update_bh, s);
    for (unsigned i = 0; i < R600_TRAPS; i++) {
        R600Trap *t = &s->trap[i];

        t->s = s;
        memory_region_init_io(&t->mr, OBJECT(s), &trap_ops, t, "r600.trap", 4096);
        memory_region_add_subregion_overlap(&s->bar0, 0, &t->mr, 10);
        memory_region_set_enabled(&t->mr, false);
    }
}

void r600_trap_exit(R600State *s)
{
    if (!s->trap_pend) {
        return;
    }
    qemu_bh_delete(s->trap_bh);
    for (unsigned i = 0; i < R600_TRAPS; i++) {
        memory_region_del_subregion(&s->bar0, &s->trap[i].mr);
        object_unparent(OBJECT(&s->trap[i].mr));
    }
    g_free(s->trap_pend);
    g_free(s->trap_installed);
    s->trap_pend = NULL;
}

/* device reset / state load: the renderer is rebuilt, nothing is pending any more */
void r600_trap_reset(R600State *s)
{
    if (!s->trap_pend) {
        return;
    }
    qemu_mutex_lock(&s->trap_lock);
    bitmap_zero(s->trap_pend, s->vram_size >> 12);
    qemu_mutex_unlock(&s->trap_lock);
    qemu_bh_schedule(s->trap_bh);
}
