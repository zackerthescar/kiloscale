/*
 * KiloScale R600: display controller (DCE3 on RV630).
 *
 * D1/D2 CRTC + GRPH surface registers drive QemuConsole scanout straight from
 * VRAM, with a software hardware-cursor, vblank timers + IH interrupts, GPIO
 * bit-banged DDC (EDID via QEMU's i2c-ddc) and HPD sense.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/pci/pci.h"
#include "hw/i2c/i2c.h"
#include "pixman.h"
#include "hw/pci/msi.h"
#include "r600_priv.h"

#define D2_OFFSET             0x800

/* offsets within a CRTC block (relative to 0x6000 / 0x6800) */
#define CRTC_H_TOTAL          0x000
#define CRTC_V_TOTAL          0x020
#define CRTC_V_BLANK_START_END 0x024
#define CRTC_CONTROL          0x080
#define CRTC_BLANK_CONTROL    0x084
#define CRTC_STATUS           0x09c
#define CRTC_STATUS_POSITION  0x0a0
#define CRTC_FRAME_COUNT      0x0a4
#define CRTC_STATUS_HV_COUNT  0x0a8
#define CRTC_UPDATE_LOCK      0x0e8
#define GRPH_ENABLE           0x100
#define GRPH_CONTROL          0x104
#define GRPH_PRIMARY_ADDR     0x110
#define GRPH_SECONDARY_ADDR   0x118
#define GRPH_PITCH            0x120
#define GRPH_SURF_OFFSET_X    0x124
#define GRPH_SURF_OFFSET_Y    0x128
#define GRPH_X_START          0x12c
#define GRPH_Y_START          0x130
#define GRPH_X_END            0x134
#define GRPH_Y_END            0x138
#define GRPH_UPDATE           0x144
#define GRPH_INT_STATUS       0x158
#define GRPH_INT_CONTROL      0x15c
#define CUR_CONTROL           0x400
#define CUR_SURFACE_ADDR      0x408
#define CUR_SIZE              0x410
#define CUR_POSITION          0x414
#define CUR_HOT_SPOT          0x418
#define MODE_VBLANK_STATUS    0x534
#define MODE_VLINE_STATUS     0x53c
#define MODE_VIEWPORT_START   0x580
#define MODE_VIEWPORT_SIZE    0x584

#define GRPH_UPDATE_LOCK      (1u << 16)
#define GRPH_UPDATE_PENDING   (1u << 2)

#define DISP_FRAME_NS         (NANOSECONDS_PER_SECOND / 60)

static int crtc_of(uint32_t off, uint32_t *rel)
{
    if (off >= 0x6000 && off < 0x6800) {
        *rel = off - 0x6000;
        return 0;
    }
    if (off >= 0x6800 && off < 0x7000) {
        *rel = off - 0x6800;
        return 1;
    }
    return -1;
}

static uint32_t crtc_reg(R600State *s, int c, uint32_t rel)
{
    return r600_rd(s, 0x6000 + c * D2_OFFSET + rel);
}

/* ---- timing helpers ------------------------------------------------------ */

static bool crtc_enabled(R600State *s, int c)
{
    return crtc_reg(s, c, CRTC_CONTROL) & 1;
}

static void crtc_dims(R600State *s, int c, uint32_t *w, uint32_t *h)
{
    uint32_t vp = crtc_reg(s, c, MODE_VIEWPORT_SIZE);
    uint32_t gw = crtc_reg(s, c, GRPH_X_END) - crtc_reg(s, c, GRPH_X_START);
    uint32_t gh = crtc_reg(s, c, GRPH_Y_END) - crtc_reg(s, c, GRPH_Y_START);

    *w = (vp >> 16) & 0x3fff;
    *h = vp & 0x3fff;
    if (!*w || !*h || *w > gw || *h > gh) {
        *w = gw;
        *h = gh;
    }
}

static void crtc_position(R600State *s, int c, bool *vblank, uint32_t *hpos,
                          uint32_t *vpos)
{
    R600Crtc *cr = &s->crtc[c];
    uint32_t vtotal = (crtc_reg(s, c, CRTC_V_TOTAL) & 0x1fff) + 1;
    uint32_t htotal = (crtc_reg(s, c, CRTC_H_TOTAL) & 0x1fff) + 1;
    uint32_t w, h;
    int64_t phase;

    crtc_dims(s, c, &w, &h);
    if (vtotal < h + 1) {
        vtotal = h + 20;
    }
    if (htotal < w + 1) {
        htotal = w + 160;
    }
    phase = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - cr->vblank_epoch_ns) %
            cr->frame_ns;
    if (phase < 0) {
        phase += cr->frame_ns;
    }
    *vpos = (uint64_t)phase * vtotal / cr->frame_ns;
    *hpos = ((uint64_t)phase * vtotal * htotal / cr->frame_ns) % htotal;
    *vblank = *vpos >= h;
}

/* ---- interrupts ------------------------------------------------------------- */

#define INT_MASK_REG          0x6540

static void vblank_fire(void *opaque)
{
    R600Crtc *cr = opaque;
    R600State *s = cr->s;
    int c = cr->idx;
    uint32_t mask = r600_rd(s, INT_MASK_REG);
    bool was_sent = s->vblank_status[c] & 2;   /* IH vector already queued */

    cr->vblank_epoch_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_mod(&cr->vblank_timer, cr->vblank_epoch_ns + cr->frame_ns);
    if (c == 0) {
        r600_hashwatch_tick(s);
    }
    if ((s->debug & R600_DBG_STAT) && c == 0 && (crtc_reg(s, 0, CRTC_FRAME_COUNT) % 120) == 0) {
        char buf[600], bk[1100];
        int n = 0;

        static bool first_stat = true;
        char pe[300];
        int pn = 0;

        {
            static uint32_t prev_rd[4096], prev_wr[4096];
            char rb[400];
            int rn = 0;

            rb[0] = 0;
            for (int i = 0; i < 4096; i++) {
                uint32_t dr = r600_stat_rd[i] - prev_rd[i], dw = r600_stat_wr[i] - prev_wr[i];

                if ((dr > 2000 || dw > 2000) && rn < (int)sizeof(rb) - 40) {
                    rn += snprintf(rb + rn, sizeof(rb) - rn, " 0x%x:r%u/w%u", i * 4, dr, dw);
                }
                prev_rd[i] = r600_stat_rd[i];
                prev_wr[i] = r600_stat_wr[i];
            }
            if (rn) {
                qemu_log("r600 STAT hot regs per 2s:%s\n", rb);
            }
        }
        pe[0] = 0;
        for (int i = 0; i < 256; i++) {
            if (s->st_predexec[i]) {
                pn += snprintf(pe + pn, sizeof(pe) - pn, " m%02x=%u", i, s->st_predexec[i]);
            }
        }
        bk[0] = 0;
        r600_stat_buckets(bk, sizeof(bk));
        if (first_stat) {
            first_stat = false;         /* the initial all-dirty sweep is not guest activity */
            r600_stat_buckets(NULL, 0);
        }

        for (int i = 0; i < 256; i++) {
            if (s->st_ih_try[i]) {
                n += snprintf(buf + n, sizeof(buf) - n, " src%d=%u", i, s->st_ih_try[i]);
            }
        }
        qemu_log("r600 STAT: draws=%" PRIu64 " ih_try:%s drop=%u irq_bh=%u eop_irq_ops=%u rptr_wr=%u "
                 "CP_INT_CNTL=0x%x CP_INT_STATUS=0x%x IH_CNTL=0x%x IH_RB_CNTL=0x%x wptr=0x%x rptr=0x%x msi=%d HDP_NS=%x,%x,%x HDPw0=%x,%x,%x,%x,%x w1=%x,%x,%x,%x,%x D1GRPH ctl=%x addr=%x pitch=%x act=%d PRED_EXEC masks:%s pred_draws=%u set_pred=%u cpu_dirty_pages/MiB:%s\n",
                 s->draws, buf, s->st_ih_drop, s->st_irq_bh, s->st_eop_irq_ops, s->st_rptr_wr,
                 r600_rd(s, R6_CP_INT_CNTL), r600_rd(s, R6_CP_INT_STATUS), r600_rd(s, R6_IH_CNTL),
                 r600_rd(s, R6_IH_RB_CNTL), s->ih_wptr, s->ih_rptr, msi_enabled(PCI_DEVICE(s)),
                 r600_rd(s, 0x2c04), r600_rd(s, 0x2c08), r600_rd(s, 0x2c0c),
                 r600_rd(s, 0x2c14), r600_rd(s, 0x2c18), r600_rd(s, 0x2c1c), r600_rd(s, 0x2c20), r600_rd(s, 0x2c24),
                 r600_rd(s, 0x2c2c), r600_rd(s, 0x2c30), r600_rd(s, 0x2c34), r600_rd(s, 0x2c38), r600_rd(s, 0x2c3c),
                 r600_rd(s, 0x6104), r600_rd(s, 0x6110), r600_rd(s, 0x6120), s->hdp_active, pe, s->st_pred_draws, s->st_predicate_set, bk);
    }
    r600_wr(s, 0x6000 + c * D2_OFFSET + CRTC_FRAME_COUNT,
            crtc_reg(s, c, CRTC_FRAME_COUNT) + 1);

    s->vblank_status[c] |= 1;
    R600_DPRINTF(s, R600_DBG_IRQ, "vblank crtc%d mask=0x%x pending=%d\n", c, mask, was_sent);
    if (r600_ih_pending(s)) {
        r600_raise_irq(s);      /* re-poke a guest that has not drained the IH */
    }
    if (!was_sent && (mask & (c ? (1u << 8) : (1u << 0)))) {
        s->vblank_status[c] |= 2;
        r600_ih_push(s, c ? R600_IH_SRC_D2_VBLANK_VLINE :
                           R600_IH_SRC_D1_VBLANK_VLINE, 0, 0);
    }
}

static void crtc_timer_update(R600State *s, int c)
{
    R600Crtc *cr = &s->crtc[c];
    bool want = crtc_enabled(s, c);

    if (want && !cr->timer_running) {
        cr->vblank_epoch_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        cr->frame_ns = DISP_FRAME_NS;
        timer_mod(&cr->vblank_timer, cr->vblank_epoch_ns + cr->frame_ns);
        cr->timer_running = true;
    } else if (!want && cr->timer_running) {
        timer_del(&cr->vblank_timer);
        cr->timer_running = false;
    }
}

static uint32_t disp_interrupt_status(R600State *s, int which)
{
    uint32_t v = 0;

    switch (which) {
    case 0:
        if (s->vline_status[0] & 1) {
            v |= R6_LB_D1_VLINE_INTERRUPT;
        }
        if (s->vline_status[1] & 1) {
            v |= R6_LB_D2_VLINE_INTERRUPT;
        }
        if (s->vblank_status[0] & 1) {
            v |= R6_LB_D1_VBLANK_INTERRUPT;
        }
        if (s->vblank_status[1] & 1) {
            v |= R6_LB_D2_VBLANK_INTERRUPT;
        }
        if (s->hpd_int_status & 1) {
            v |= R6_DC_HPD1_INTERRUPT;
        }
        if (s->hpd_int_status & 2) {
            v |= R6_DC_HPD2_INTERRUPT;
        }
        break;
    case 1:
        if (s->hpd_int_status & 4) {
            v |= R6_DC_HPD3_INTERRUPT;
        }
        if (s->hpd_int_status & 8) {
            v |= R6_DC_HPD4_INTERRUPT;
        }
        break;
    default:
        if (s->hpd_int_status & 0x10) {
            v |= R6_DC_HPD5_INTERRUPT;
        }
        if (s->hpd_int_status & 0x20) {
            v |= R6_DC_HPD6_INTERRUPT;
        }
        break;
    }
    return v;
}

/* ---- HPD ------------------------------------------------------------------------ */

/* INT_STATUS register of each HPD pin; INT_CONTROL follows at +4 (DCE3) */
static const uint32_t hpd_status_dce3[6] = { 0x7d00, 0x7d0c, 0x7d18, 0x7d24, 0x7dc0, 0x7df4 };
static const uint32_t hpd_status_dce2[3] = { 0x7d04, 0x7d14, 0x7d28 };

static int hpd_pin_status(R600State *s, uint32_t off)
{
    if (s->dce3) {
        for (int i = 0; i < 6; i++) {
            if (off == hpd_status_dce3[i]) {
                return i;
            }
        }
    } else {
        for (int i = 0; i < 3; i++) {
            if (off == hpd_status_dce2[i]) {
                return i;
            }
        }
    }
    return -1;
}

/* INT_CONTROL register (the interrupt ack lives here) */
static int hpd_pin_intctl(R600State *s, uint32_t off)
{
    if (s->dce3) {
        for (int i = 0; i < 6; i++) {
            if (off == hpd_status_dce3[i] + 4) {
                return i;
            }
        }
    } else {
        for (int i = 0; i < 3; i++) {
            if (off == hpd_status_dce2[i] + 4) {
                return i;
            }
        }
    }
    return -1;
}

/* ---- DDC (bit-banged GPIO) --------------------------------------------------- */

static const uint32_t ddc_base[R600_NUM_DDC] = { 0x7e40, 0x7e50, 0x7e60, 0x7e00 };
#define DDC_CLK_BIT       0
#define DDC_DATA_BIT      8

/* which DDC line owns this register, and which of MASK/A/EN/Y (0..3) */
static int ddc_line_of(uint32_t off, int *which)
{
    for (int b = 0; b < R600_NUM_DDC; b++) {
        if (off >= ddc_base[b] && off < ddc_base[b] + 0x10) {
            *which = (off - ddc_base[b]) >> 2;
            return b;
        }
    }
    return -1;
}

void r600_ddc_update(R600State *s, int b)
{
    uint32_t base = ddc_base[b];
    uint32_t en = r600_rd(s, base + 8);
    uint32_t y = r600_rd(s, base + 0xc);
    bool scl = !(en & (1u << DDC_CLK_BIT));
    bool sda = !(en & (1u << DDC_DATA_BIT));

    if (s->ddc_mask & (1u << b)) {
        bitbang_i2c_set(&s->bb[b], BITBANG_I2C_SCL, scl);
        sda = bitbang_i2c_set(&s->bb[b], BITBANG_I2C_SDA, sda);
    }
    y &= ~((1u << DDC_CLK_BIT) | (1u << DDC_DATA_BIT));
    y |= (scl ? 1u << DDC_CLK_BIT : 0) | (sda ? 1u << DDC_DATA_BIT : 0);
    r600_wr(s, base + 0xc, y);
}


/* ---- hardware I2C engine (DCE2 style, as driven by the Mac ATI kexts) --------------------- */

#define HWI2C_CTRL      0x7d30
#define HWI2C_ARB       0x7d34
#define HWI2C_INTCTL    0x7d38
#define HWI2C_STATUS    0x7d3c
#define HWI2C_TX0       0x7d64
#define HWI2C_TX1       0x7d68
#define HWI2C_DATA      0x7d74

#define HWI2C_ST_DONE   (1u << 2)
#define HWI2C_ST_NACK   (1u << 1)

static void hwi2c_run(R600State *s)
{
    uint32_t line = (r600_rd(s, HWI2C_CTRL) >> 8) & 7;
    uint32_t tx[2] = { r600_rd(s, HWI2C_TX0), r600_rd(s, HWI2C_TX1) };
    uint8_t *f = s->hwi2c_fifo;
    uint32_t pos = 0, rx_at;
    bool ok = line < R600_NUM_DDC && (s->ddc_mask & (1u << line));
    uint32_t status;
    int setup = 0;

    /* setup bytes present in the FIFO = highest written index + 1 */
    setup = s->hwi2c_wmax + 1;
    rx_at = setup;
    R600_DPRINTF(s, R600_DBG_REG, "hwi2c go line=%u tx0=0x%x tx1=0x%x setup=%d\n",
                 line, tx[0], tx[1], setup);
    for (int t = 0; t < 2 && ok; t++) {
        uint32_t count = (tx[t] >> 16) & 0xff;
        bool rd = tx[t] & 1;

        if (!count) {
            continue;
        }
        if (pos >= (uint32_t)setup) {
            break;
        }
        if (!rd) {
            uint8_t addr = f[pos++];

            if (i2c_start_send(s->i2c_bus, addr >> 1)) {
                ok = false;
                break;
            }
            /* count = data bytes following the address byte */
            for (uint32_t i = 0; i < count && pos < (uint32_t)setup; i++) {
                i2c_send(s->i2c_bus, f[pos++]);
            }
            if (t == 1 || !((tx[1] >> 16) & 0xff)) {
                i2c_end_transfer(s->i2c_bus);
            }
        } else {
            uint8_t addr = f[pos++];
            uint32_t n = count;

            if (i2c_start_recv(s->i2c_bus, addr >> 1)) {
                ok = false;
                break;
            }
            for (uint32_t i = 0; i < n && rx_at < sizeof(s->hwi2c_fifo); i++) {
                f[rx_at++] = i2c_recv(s->i2c_bus);
            }
            i2c_end_transfer(s->i2c_bus);
            s->hwi2c_wmax = rx_at - 1;
        }
    }
    status = ok ? HWI2C_ST_DONE : HWI2C_ST_NACK;
    r600_wr(s, HWI2C_STATUS, status);
    r600_wr(s, HWI2C_CTRL, r600_rd(s, HWI2C_CTRL) & ~1u);   /* GO self-clears */
}

static bool hwi2c_reg_read(R600State *s, uint32_t off, uint32_t *val)
{
    switch (off) {
    case HWI2C_ARB:
        *val = r600_rd(s, off) | ((r600_rd(s, off) & 1) ? 2 : 0);
        return true;
    case HWI2C_DATA:
        *val = (uint32_t)s->hwi2c_fifo[s->hwi2c_idx & 0xff] << 8;
        if (s->hwi2c_rw) {
            s->hwi2c_idx++;
        }
        return true;
    default:
        return false;
    }
}

static bool hwi2c_reg_write(R600State *s, uint32_t off, uint32_t val)
{
    switch (off) {
    case HWI2C_CTRL:
        if (val & 2) {                        /* soft reset */
            memset(s->hwi2c_fifo, 0, sizeof(s->hwi2c_fifo));
            s->hwi2c_wmax = -1;
            s->hwi2c_idx = 0;
            r600_wr(s, HWI2C_STATUS, 0);
        }
        r600_wr(s, off, val);
        if (val & 1) {
            hwi2c_run(s);
        }
        return true;
    case HWI2C_INTCTL:
        if (val & 2) {
            r600_wr(s, HWI2C_STATUS, 0);
        }
        r600_wr(s, off, val);
        return true;
    case HWI2C_STATUS:
        return true;
    case HWI2C_DATA:
        if (val & 0x80000000u) {             /* INDEX_WRITE */
            s->hwi2c_idx = (val >> 16) & 0xff;
            s->hwi2c_rw = val & 1;
        }
        if (!s->hwi2c_rw || !(val & 0x80000000u)) {
            s->hwi2c_fifo[s->hwi2c_idx & 0xff] = (val >> 8) & 0xff;
            if ((int)s->hwi2c_idx > s->hwi2c_wmax) {
                s->hwi2c_wmax = s->hwi2c_idx;
            }
            s->hwi2c_idx++;
        }
        return true;
    default:
        return false;
    }
}

/* ---- register hooks ------------------------------------------------------------------ */

bool r600_display_reg_read(R600State *s, uint32_t off, uint32_t *val)
{
    uint32_t rel;
    int c;

    if (hwi2c_reg_read(s, off, val)) {
        return true;
    }

    {
        int w, line = ddc_line_of(off, &w);

        if (line >= 0) {
            *val = r600_rd(s, off);
            return true;
        }
    }
    {
        int pin = hpd_pin_status(s, off);

        if (pin >= 0) {
            *val = ((s->hpd_mask >> pin) & 1 ? 2 : 0) |
                   ((s->hpd_int_status >> pin) & 1);
            return true;
        }
    }
    if (off == (s->dce3 ? R6_DCE3_DISP_INTERRUPT_STATUS : R6_DISP_INTERRUPT_STATUS)) {
        *val = disp_interrupt_status(s, 0);
        return true;
    }
    if (off == (s->dce3 ? R6_DCE3_DISP_INTERRUPT_STATUS_CONTINUE :
                          R6_DISP_INTERRUPT_STATUS_CONTINUE)) {
        *val = disp_interrupt_status(s, 1);
        return true;
    }
    if (s->dce3 && off == R6_DCE3_DISP_INTERRUPT_STATUS_CONTINUE2) {
        *val = disp_interrupt_status(s, 2);
        return true;
    }

    c = crtc_of(off, &rel);
    if (c < 0) {
        return false;
    }
    switch (rel) {
    case CRTC_STATUS: {
        bool vb;
        uint32_t hp, vp;

        crtc_position(s, c, &vb, &hp, &vp);
        *val = crtc_enabled(s, c) ? (vb ? 1 : 0) : 0;
        return true;
    }
    case CRTC_STATUS_POSITION: {
        bool vb;
        uint32_t hp, vp;

        crtc_position(s, c, &vb, &hp, &vp);
        *val = crtc_enabled(s, c) ? (hp << 16) | vp : 0;
        return true;
    }
    case CRTC_STATUS_HV_COUNT: {
        bool vb;
        uint32_t hp, vp;

        crtc_position(s, c, &vb, &hp, &vp);
        *val = (hp << 16) | vp;
        return true;
    }
    case MODE_VBLANK_STATUS:
        *val = s->vblank_status[c] & 1;
        return true;
    case MODE_VLINE_STATUS:
        *val = s->vline_status[c] & 1;
        return true;
    case GRPH_INT_STATUS:
        *val = s->grph_int_status[c] & 1;
        return true;
    case GRPH_UPDATE:
        *val = r600_rd(s, off) & ~GRPH_UPDATE_PENDING;
        if (s->crtc[c].cur_crc & 0x80000000u) {
            /* surface update pending (double buffering) */
            *val |= GRPH_UPDATE_PENDING;
        }
        return true;
    default:
        *val = r600_rd(s, off);
        return true;
    }
}

bool r600_display_reg_write(R600State *s, uint32_t off, uint32_t val)
{
    uint32_t rel;
    int c;

    if (hwi2c_reg_write(s, off, val)) {
        return true;
    }

    {
        int w, line = ddc_line_of(off, &w);

        if (line >= 0) {
            if (w == 3) {
                return true;    /* Y is read-only */
            }
            r600_wr(s, off, val);
            r600_ddc_update(s, line);
            return true;
        }
    }
    {
        int pin = hpd_pin_intctl(s, off);

        if (pin >= 0) {
            if (val & R6_DC_HPDx_INT_ACK) {
                s->hpd_int_status &= ~(1u << pin);
            }
            r600_wr(s, off, val & ~R6_DC_HPDx_INT_ACK);
            return true;
        }
    }

    c = crtc_of(off, &rel);
    if (c < 0) {
        if (off == INT_MASK_REG) {
            r600_wr(s, off, val);
            return true;
        }
        return false;
    }
    switch (rel) {
    case CRTC_CONTROL:
        r600_wr(s, off, val);
        crtc_timer_update(s, c);
        return true;
    case MODE_VBLANK_STATUS:
        if (val & (1u << 4)) {
            s->vblank_status[c] &= ~3u;
        }
        r600_wr(s, off, val & ~(1u << 4));
        return true;
    case MODE_VLINE_STATUS:
        if (val & (1u << 4)) {
            s->vline_status[c] &= ~1u;
        }
        r600_wr(s, off, val & ~(1u << 4));
        return true;
    case GRPH_INT_STATUS:
        return true;
    case GRPH_INT_CONTROL:
        if (val & (1u << 8)) {
            s->grph_int_status[c] &= ~1u;
        }
        r600_wr(s, off, val & ~(1u << 8));
        return true;
    case GRPH_PRIMARY_ADDR:
    case GRPH_SECONDARY_ADDR:
        r600_wr(s, off, val);
        if (crtc_reg(s, c, GRPH_UPDATE) & GRPH_UPDATE_LOCK) {
            s->crtc[c].cur_crc |= 0x80000000u;      /* pending flag */
        }
        return true;
    case GRPH_UPDATE:
        r600_wr(s, off, val);
        if (!(val & GRPH_UPDATE_LOCK)) {
            s->crtc[c].cur_crc &= ~0x80000000u;
        }
        return true;
    default:
        r600_wr(s, off, val);
        return true;
    }
}

/* ---- scanout --------------------------------------------------------------------------- */

typedef struct Scanout {
    bool active;
    uint32_t w, h, bpp, stride, format;   /* format: control reg [10:8]|depth */
    pixman_format_code_t pf;
    bool direct;
    uint64_t off;
    uint32_t array_mode;      /* R600_ARRAY_* */
    uint32_t pitch_px;
    uint64_t base_off;        /* VRAM offset of the surface origin */
    uint64_t gpu_addr;
} Scanout;

static void scanout_get(R600State *s, int c, Scanout *so)
{
    uint32_t ctl = crtc_reg(s, c, GRPH_CONTROL);
    uint32_t depth = ctl & 7, fmt = (ctl >> 8) & 7;
    uint32_t pitch = crtc_reg(s, c, GRPH_PITCH) & 0x3fff;
    uint32_t vps = crtc_reg(s, c, MODE_VIEWPORT_START);
    uint64_t base;

    memset(so, 0, sizeof(*so));
    if (!crtc_enabled(s, c) || !(crtc_reg(s, c, GRPH_ENABLE) & 1)) {
        return;
    }
    crtc_dims(s, c, &so->w, &so->h);
    if (!so->w || !so->h || so->w > 8192 || so->h > 8192) {
        return;
    }
    switch (depth) {
    case 1:
        so->bpp = 2;
        so->pf = fmt == 1 ? PIXMAN_r5g6b5 : fmt == 2 ? PIXMAN_a4r4g4b4 :
                                                       PIXMAN_x1r5g5b5;
        so->direct = fmt == 1;
        break;
    case 2:
        so->bpp = 4;
        so->pf = fmt == 1 ? PIXMAN_a2r10g10b10 : PIXMAN_x8r8g8b8;
        so->direct = fmt != 1;
        break;
    default:
        return;     /* 8bpp palettised / 64bpp: not scanned out */
    }
    if (!pitch) {
        pitch = so->w;
    }
    so->stride = pitch * so->bpp;
    so->format = ctl;
    so->pitch_px = pitch;
    so->array_mode = (ctl >> 20) & 7;
    base = crtc_reg(s, c, GRPH_PRIMARY_ADDR) & ~0xffu;
    so->gpu_addr = base;
    if (!r600_vram_range(s, base, &so->off)) {
        return;
    }
    so->base_off = so->off;
    if (so->array_mode == R600_ARRAY_1D_TILED_THIN1 ||
        so->array_mode == R600_ARRAY_2D_TILED_THIN1) {
        /* tiled: no panning, whole surface is untiled by the CPU */
        so->direct = false;
        if (so->base_off + (uint64_t)so->stride * ((so->h + 63) & ~63u) > s->vram_size) {
            return;
        }
        so->active = true;
        return;
    }
    /* VIEWPORT_START = (x << 16) | y */
    so->off += ((uint64_t)(vps >> 16 & 0x3fff) +
                (uint64_t)(vps & 0x3fff) * pitch) * so->bpp;
    if (so->off + (uint64_t)so->stride * so->h > s->vram_size) {
        return;
    }
    so->active = true;
}

bool r600_scanout_tiled_surface(R600State *s, int c, r600vk_surface *sf, uint64_t *base_off)
{
    Scanout so;

    scanout_get(s, c, &so);
    if (!so.active || so.array_mode < R600_ARRAY_1D_TILED_THIN1) {
        return false;
    }
    memset(sf, 0, sizeof(*sf));
    sf->gpu_addr = so.gpu_addr;
    sf->width = so.w;
    sf->height = so.h;
    sf->pitch_px = so.pitch_px;
    sf->bpp = so.bpp;
    sf->array_mode = so.array_mode;
    *base_off = so.base_off;
    return true;
}

static void convert_to_x8r8g8b8(const Scanout *so, const uint8_t *src,
                                uint8_t *dst, uint32_t dst_stride)
{
    for (uint32_t y = 0; y < so->h; y++) {
        const uint8_t *sp = src + (size_t)y * so->stride;
        uint32_t *dp = (uint32_t *)(dst + (size_t)y * dst_stride);

        for (uint32_t x = 0; x < so->w; x++) {
            uint32_t r, g, b;

            if (so->bpp == 2) {
                uint16_t p = lduw_le_p(sp + 2 * x);

                if (so->pf == PIXMAN_a4r4g4b4) {
                    r = ((p >> 8) & 0xf) * 17;
                    g = ((p >> 4) & 0xf) * 17;
                    b = (p & 0xf) * 17;
                } else {
                    r = ((p >> 10) & 0x1f) * 255 / 31;
                    g = ((p >> 5) & 0x1f) * 255 / 31;
                    b = (p & 0x1f) * 255 / 31;
                }
            } else {
                uint32_t p = ldl_le_p(sp + 4 * x);

                r = (p >> 22) & 0xff;
                g = (p >> 12) & 0xff;
                b = (p >> 2) & 0xff;
            }
            dp[x] = (r << 16) | (g << 8) | b;
        }
    }
}

static void cursor_update(R600State *s, R600Crtc *cr)
{
    int c = cr->idx;
    uint32_t ctl = crtc_reg(s, c, CUR_CONTROL);
    uint32_t size = crtc_reg(s, c, CUR_SIZE);
    uint32_t pos = crtc_reg(s, c, CUR_POSITION);
    uint32_t hot = crtc_reg(s, c, CUR_HOT_SPOT);
    uint32_t w = ((size >> 16) & 0x7f) + 1, h = (size & 0x7f) + 1;
    uint64_t off;
    bool en = (ctl & 1) && cr->active;

    if (!en || w > 64 || h > 64 ||
        !r600_vram_range(s, crtc_reg(s, c, CUR_SURFACE_ADDR) & ~0xffu, &off) ||
        off + 64 * 64 * 4 > s->vram_size) {
        if (cr->cur_visible) {
            qemu_console_set_mouse(cr->con, 0, 0, false);
            cr->cur_visible = false;
        }
        return;
    }
    if (memcmp(cr->cur_cache, s->vram_ptr + off, sizeof(cr->cur_cache)) ||
        !cr->cur_defined || cr->cur_x != (int)w || cr->cur_y != (int)h) {
        QEMUCursor *qc = cursor_alloc(w, h);
        const uint8_t *src = s->vram_ptr + off;

        memcpy(cr->cur_cache, src, sizeof(cr->cur_cache));
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                uint32_t p = ldl_le_p(src + (y * 64 + x) * 4);
                uint32_t a = p >> 24, r = (p >> 16) & 0xff;
                uint32_t g = (p >> 8) & 0xff, b = p & 0xff;

                /* hardware cursor is premultiplied alpha */
                if (a && a != 255) {
                    r = MIN(255, r * 255 / a);
                    g = MIN(255, g * 255 / a);
                    b = MIN(255, b * 255 / a);
                }
                qc->data[y * w + x] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
        qemu_console_set_cursor(cr->con, qc);
        cursor_unref(qc);
        cr->cur_defined = true;
        cr->cur_x = w;
        cr->cur_y = h;
    }
    {
        int x = (int16_t)(pos >> 16) - (int)(hot >> 16);
        int y = (int16_t)(pos & 0xffff) - (int)(hot & 0xffff);

        qemu_console_set_mouse(cr->con, x, y, true);
        cr->cur_visible = true;
    }
}

/*
 * Tiled / converted scanouts are rendered by a per-CRTC worker thread so the BQL (main loop,
 * vcpu MMIO) never waits for the renderer write-back, the untiling or the pixel conversion:
 * gfx_update only collects dirty pages, hands the worker a request and copies the previous
 * result (already linear XRGB8888) into the console surface.
 */
typedef struct DispWorker {
    R600State *s;
    R600Crtc *cr;
    QemuThread thread;
    QemuMutex lock;
    QemuCond cond, done;
    bool stop, has_req, busy, force, ready;
    Scanout req;
    uint8_t *out;
    size_t cap;
    uint32_t out_w, out_h;
    uint64_t last_draws;
} DispWorker;

/* worker: produce one frame; returns true when `out` holds a new image */
static bool disp_render(DispWorker *dw, const Scanout *so, bool force)
{
    R600State *s = dw->s;
    uint64_t len = (uint64_t)so->stride * so->h;
    bool rendered = false;
    const uint8_t *src = s->vram_ptr + so->off;
    uint8_t *tmp = NULL;
    Scanout lin = *so;
    size_t need = (size_t)so->w * so->h * 4;

    if (so->array_mode >= R600_ARRAY_1D_TILED_THIN1) {
        len = (uint64_t)so->stride * ((so->h + 63) & ~63u);
    }
    r600_hdp_debug_dump(s);
    if (r600_hdp_sync_to_vram(s)) {
        rendered = true;            /* CPU-written (HDP) rows were tiled into VRAM */
    }
    if (s->rv && qatomic_read(&s->flush_serial) != dw->last_draws) {
        bool got;

        if (getenv("R600_DUMP_PPM")) {
            qemu_mutex_lock(&s->rv_lock);       /* debug: deterministic dump */
            got = true;
        } else {
            got = qemu_mutex_trylock(&s->rv_lock) == 0;
        }
        if (got) {
            r600_rv_sync(s, so->gpu_addr, len);
            if (getenv("R600_DUMP_PPM")) {
                r600vk_surface sf = {
                    .gpu_addr = so->gpu_addr, .width = so->w, .height = so->h,
                    .pitch_px = so->pitch_px, .bpp = so->bpp,
                    .array_mode = so->array_mode,
                };

                r600vk_dump_ppm(s->rv, getenv("R600_DUMP_PPM"), &sf, 32);
            }
            qemu_mutex_unlock(&s->rv_lock);
            dw->last_draws = qatomic_read(&s->flush_serial);
            rendered = true;
        }
    }
    if (!(r600_vram_test_clear(s, s->dirty_disp, so->base_off, len) || force || rendered)) {
        return false;
    }
    if (so->array_mode >= R600_ARRAY_1D_TILED_THIN1) {
        r600vk_config tc;
        r600vk_surface sf = {
            .gpu_addr = so->gpu_addr, .width = so->w, .height = so->h,
            .pitch_px = so->pitch_px, .bpp = so->bpp,
            .array_mode = so->array_mode,
        };

        r600_tiling_config(s, &tc);
        tmp = g_malloc((size_t)so->w * so->bpp * so->h);
        r600_surface_untile(&tc, &sf, s->vram_ptr + so->base_off, tmp, so->w * so->bpp);
        src = tmp;
        lin.stride = so->w * so->bpp;
    }
    if (dw->cap < need) {
        g_free(dw->out);
        dw->out = g_malloc(need);
        dw->cap = need;
    }
    if (so->bpp == 4 && so->pf == PIXMAN_x8r8g8b8) {
        for (uint32_t y = 0; y < so->h; y++) {
            memcpy(dw->out + (size_t)y * so->w * 4, src + (size_t)y * lin.stride, so->w * 4);
        }
    } else {
        convert_to_x8r8g8b8(&lin, src, dw->out, so->w * 4);
    }
    g_free(tmp);
    R600_DPRINTF(s, R600_DBG_DISPLAY, "disp frame %ux%u mode %u force=%d rendered=%d\n", so->w, so->h, so->array_mode, force, rendered);
    return true;
}

static void *disp_worker(void *arg)
{
    DispWorker *dw = arg;

    rcu_register_thread();
    qemu_mutex_lock(&dw->lock);
    while (!dw->stop) {
        Scanout so;
        bool force;
        bool got;

        if (!dw->has_req) {
            qemu_cond_wait(&dw->cond, &dw->lock);
            continue;
        }
        so = dw->req;
        force = dw->force;
        dw->has_req = false;
        dw->force = false;
        dw->busy = true;
        qemu_mutex_unlock(&dw->lock);
        got = disp_render(dw, &so, force);
        qemu_mutex_lock(&dw->lock);
        dw->busy = false;
        if (got) {
            dw->out_w = so.w;
            dw->out_h = so.h;
            dw->ready = true;
        }
        qemu_cond_broadcast(&dw->done);
    }
    qemu_mutex_unlock(&dw->lock);
    rcu_unregister_thread();
    return NULL;
}

static DispWorker *disp_worker_get(R600Crtc *cr)
{
    DispWorker *dw = cr->dw;

    if (!dw) {
        dw = g_new0(DispWorker, 1);
        dw->s = cr->s;
        dw->cr = cr;
        qemu_mutex_init(&dw->lock);
        qemu_cond_init(&dw->cond);
        qemu_cond_init(&dw->done);
        qemu_thread_create(&dw->thread, "r600-disp", disp_worker, dw, QEMU_THREAD_JOINABLE);
        cr->dw = dw;
    }
    return dw;
}

static void disp_worker_stop(R600Crtc *cr)
{
    DispWorker *dw = cr->dw;

    if (!dw) {
        return;
    }
    qemu_mutex_lock(&dw->lock);
    dw->stop = true;
    qemu_cond_signal(&dw->cond);
    qemu_mutex_unlock(&dw->lock);
    qemu_thread_join(&dw->thread);
    g_free(dw->out);
    qemu_mutex_destroy(&dw->lock);
    qemu_cond_destroy(&dw->cond);
    qemu_cond_destroy(&dw->done);
    g_free(dw);
    cr->dw = NULL;
}

/* main thread: take the finished frame, queue the next request */
static void disp_frame(R600State *s, R600Crtc *cr, const Scanout *so, bool changed)
{
    DispWorker *dw = disp_worker_get(cr);
    bool update = false;

    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    /* a rare caller (QMP screendump, VNC poll after idle) wants the current picture: wait for it */
    bool sync = now - cr->last_update_ms > 150;

    cr->last_update_ms = now;
    r600_vram_dirty_collect(s, false);      /* needs the BQL (KVM dirty log) */
    qemu_mutex_lock(&dw->lock);
    if (sync) {
        /* let a frame already in flight finish, then render one from the current state */
        while (dw->busy || dw->has_req) {
            qemu_cond_wait(&dw->done, &dw->lock);
        }
        dw->req = *so;
        dw->has_req = true;
        dw->force = true;
        qemu_cond_signal(&dw->cond);
        while (dw->has_req || dw->busy) {
            qemu_cond_wait(&dw->done, &dw->lock);
        }
    }
    if (dw->ready) {
        if (dw->out_w == so->w && dw->out_h == so->h) {
            for (uint32_t y = 0; y < so->h; y++) {
                memcpy(surface_data(cr->surface) + (size_t)y * surface_stride(cr->surface),
                       dw->out + (size_t)y * so->w * 4, so->w * 4);
            }
            update = true;
        }
        dw->ready = false;
    }
    if (!dw->busy && !dw->has_req) {
        dw->req = *so;
        dw->has_req = true;
        dw->force = dw->force || changed;
        qemu_cond_signal(&dw->cond);
    } else if (changed) {
        dw->force = true;           /* picked up by the next request */
    }
    qemu_mutex_unlock(&dw->lock);
    if (update) {
        qemu_console_update(cr->con, 0, 0, so->w, so->h);
    }
}

static bool r600_gfx_update(void *opaque)
{
    R600Crtc *cr = opaque;
    R600State *s = cr->s;
    Scanout so;
    bool changed;
    bool dirty;

    scanout_get(s, cr->idx, &so);
    if (!so.active) {
        if (cr->active) {
            qemu_console_resize(cr->con, 640, 480);
            cr->active = false;
            cr->surface = NULL;
        }
        cursor_update(s, cr);
        return true;
    }

    changed = !cr->active || cr->width != so.w || cr->height != so.h ||
              cr->stride != so.stride || cr->format != so.format ||
              cr->fb_offset != so.off || !cr->surface ||
              cr->array_mode != so.array_mode;
    if (changed) {
        DisplaySurface *ds;

        if (so.direct) {
            ds = qemu_create_displaysurface_from(so.w, so.h, so.pf, so.stride,
                                                 s->vram_ptr + so.off);
        } else {
            ds = qemu_create_displaysurface(so.w, so.h);
        }
        qemu_console_set_surface(cr->con, ds);
        cr->surface = ds;
        cr->width = so.w;
        cr->height = so.h;
        cr->stride = so.stride;
        cr->format = so.format;
        cr->fb_offset = so.off;
        cr->array_mode = so.array_mode;
        cr->active = true;
        R600_DPRINTF(s, R600_DBG_DISPLAY, "crtc%d scanout %ux%u stride %u off 0x%"
                     PRIx64 " fmt 0x%x\n", cr->idx, so.w, so.h, so.stride,
                     so.off, so.format);
    }

    if (!so.direct) {
        disp_frame(s, cr, &so, changed);
        cursor_update(s, cr);
        return true;
    }

    {
        uint64_t len = (uint64_t)so.stride * so.h;
        bool rendered = false;

        r600_hdp_debug_dump(s);
        if (r600_hdp_sync_to_vram(s)) {
            rendered = true;        /* CPU-written (HDP) rows were tiled into VRAM */
        }
        /* write rendering back to VRAM; never block the BQL on the renderer */
        if (s->rv && qatomic_read(&s->flush_serial) != cr->last_draws) {
            if (qemu_mutex_trylock(&s->rv_lock) == 0) {
                r600_rv_sync(s, so.gpu_addr, len);
                qemu_mutex_unlock(&s->rv_lock);
                cr->last_draws = qatomic_read(&s->flush_serial);
                rendered = true;
            }
        }
        r600_vram_dirty_collect(s, false);
        dirty = r600_vram_test_clear(s, s->dirty_disp, so.base_off, len) ||
                changed || rendered;
    }
    if (dirty) {
        qemu_console_update(cr->con, 0, 0, so.w, so.h);
    }
    cursor_update(s, cr);
    return true;
}

static void r600_gfx_invalidate(void *opaque)
{
    R600Crtc *cr = opaque;

    cr->active = false;
    cr->surface = NULL;
    cr->cur_defined = false;
}

static const GraphicHwOps r600_gfx_ops = {
    .invalidate = r600_gfx_invalidate,
    .gfx_update = r600_gfx_update,
};

/* ---- setup / teardown ------------------------------------------------------------------ */

void r600_display_init(R600State *s, Error **errp)
{
    for (int c = 0; c < R600_NUM_CRTC; c++) {
        R600Crtc *cr = &s->crtc[c];

        cr->s = s;
        cr->idx = c;
        cr->frame_ns = DISP_FRAME_NS;
        timer_init_ns(&cr->vblank_timer, QEMU_CLOCK_VIRTUAL, vblank_fire, cr);
        if (c < s->heads) {
            cr->con = qemu_graphic_console_create(DEVICE(s), c, &r600_gfx_ops,
                                                  cr);
        }
    }
    s->i2c_bus = i2c_init_bus(DEVICE(s), "r600.ddc");
    for (int b = 0; b < R600_NUM_DDC; b++) {
        bitbang_i2c_init(&s->bb[b], s->i2c_bus);
    }
    i2c_slave_set_address(I2C_SLAVE(&s->ddc), 0x50);
    qdev_realize(DEVICE(&s->ddc), BUS(s->i2c_bus), errp);
}

void r600_display_exit(R600State *s)
{
    for (int c = 0; c < R600_NUM_CRTC; c++) {
        timer_del(&s->crtc[c].vblank_timer);
        disp_worker_stop(&s->crtc[c]);
        if (s->crtc[c].con) {
            qemu_graphic_console_close(s->crtc[c].con);
            s->crtc[c].con = NULL;
        }
    }
}

void r600_display_post_load(R600State *s)
{
    for (int c = 0; c < R600_NUM_CRTC; c++) {
        timer_del(&s->crtc[c].vblank_timer);
        s->crtc[c].timer_running = false;
        s->crtc[c].active = false;         /* console surface is rebuilt by the next refresh */
        s->crtc[c].surface = NULL;
        s->crtc[c].cur_crc = 0;
        s->crtc[c].cur_defined = false;
        crtc_timer_update(s, c);
    }
}

void r600_display_reset(R600State *s)
{
    for (int c = 0; c < R600_NUM_CRTC; c++) {
        timer_del(&s->crtc[c].vblank_timer);
        s->crtc[c].timer_running = false;
        s->crtc[c].active = false;
        s->crtc[c].surface = NULL;
        s->crtc[c].cur_visible = false;
        s->crtc[c].cur_defined = false;
        s->crtc[c].cur_crc = 0;
        s->vblank_status[c] = 0;
        s->vline_status[c] = 0;
        s->grph_int_status[c] = 0;
    }
    s->hpd_int_status = 0;
    for (int b = 0; b < R600_NUM_DDC; b++) {
        r600_wr(s, ddc_base[b] + 0xc, 0x101);
    }
}
