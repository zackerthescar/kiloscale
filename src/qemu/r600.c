/*
 * KiloScale R600-family GPU (QEMU PCI device) -- PCI core, register file.
 *
 * First target: RV630 (Radeon HD 2600 XT, 1002:9588). See
 * docs/ARCHITECTURE.md for the component split.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/edid.h"
#include "hw/pci/msi.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pci.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "r600_priv.h"
#include "r600_regnames.h"

static void r600_vm_state_change(void *opaque, bool running, RunState state);

/* ---- register classification ---------------------------------------------- */

static const struct { uint32_t start, end; } r600_known_ranges[] = {
    { 0x0000, 0x0100 },     /* index/data, PCIe port, RCU */
    { 0x0400, 0x0500 },     /* AVIVO PLLs */
    { 0x0600, 0x0800 },     /* clocks, power management, thermal */
    { 0x0e50, 0x0e70 },     /* SRBM */
    { 0x1400, 0x1800 },     /* VM, ROM, BIOS scratch */
    { 0x2000, 0x3000 },     /* MC, HDP */
    { 0x3000, 0x4000 },     /* IH, DMA config, RLC, CC */
    { 0x5400, 0x5500 },     /* BIF/config */
    { 0x6000, 0x8000 },     /* display, DAC, TMDS, HDMI, GPIO, I2C */
    { 0x8000, 0xd100 },     /* GRBM, CP, SQ, PA, SX, config regs, DMA */
    { 0x28000, 0x40000 },   /* context, resources, samplers, constants */
};

static bool r600_reg_known(uint32_t off)
{
    for (int i = 0; i < ARRAY_SIZE(r600_known_ranges); i++) {
        if (off >= r600_known_ranges[i].start && off < r600_known_ranges[i].end) {
            return true;
        }
    }
    return false;
}

static void r600_log_unknown(R600State *s, uint32_t off, bool write,
                             uint32_t val)
{
    uint32_t idx = off >> 2;

    if (s->unk_logged[idx >> 3] & (1u << (idx & 7))) {
        return;
    }
    s->unk_logged[idx >> 3] |= 1u << (idx & 7);
    qemu_log_mask(LOG_UNIMP, "r600: unknown register %s 0x%05x%s0x%08x\n",
                  write ? "write" : "read", off, write ? " <- " : " = ", val);
}

/* ---- register access trace (debug=1 and/or trace_file=) -------------------- */

static __thread bool r600_in_cp;      /* set by the GPU thread */

void r600_set_cp_thread(void)
{
    r600_in_cp = true;
}

static const char *r600_regname(uint32_t off)
{
    int lo = 0, hi = ARRAY_SIZE(r600_regnames) - 1;

    while (lo <= hi) {
        int mid = (lo + hi) / 2;

        if (r600_regnames[mid].off == off) {
            return r600_regnames[mid].name;
        }
        if (r600_regnames[mid].off < off) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return "";
}

static void r600_trace_reg(R600State *s, bool write, uint32_t off, uint32_t val)
{
    if (s->trace_fp) {
        qemu_mutex_lock(&s->trace_lock);
        if (s->trace_rep_valid && s->trace_rep_off == off &&
            s->trace_rep_val == val && s->trace_rep_write == write) {
            s->trace_rep_count++;           /* poll loops: collapse repeats */
            qemu_mutex_unlock(&s->trace_lock);
            return;
        }
        if (s->trace_rep_count) {
            fprintf(s->trace_fp, "   (previous access repeated %u more times)\n",
                    s->trace_rep_count);
            s->trace_rep_count = 0;
        }
        s->trace_rep_valid = true;
        s->trace_rep_off = off;
        s->trace_rep_val = val;
        s->trace_rep_write = write;
        fprintf(s->trace_fp, "%" PRIu64 " %c 0x%05x %s 0x%08x %s\n",
                qatomic_fetch_inc(&s->trace_seq), write ? 'W' : 'R', off,
                r600_regname(off), val, r600_in_cp ? "cp" : "cpu");
        qemu_mutex_unlock(&s->trace_lock);
    } else if (s->debug & R600_DBG_REG) {
        R600_DPRINTF(s, R600_DBG_REG, "%s 0x%05x %s = 0x%08x\n",
                     write ? "wr" : "rd", off, r600_regname(off), val);
    }
}

/* ---- register read/write ----------------------------------------------------- */

static uint32_t r600_gpu_clock(void)
{
    return (uint32_t)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 10);
}

uint32_t r600_stat_rd[4096], r600_stat_wr[4096];   /* debug=0x80: per-register access counts (reg>>2 & 0xfff... hashed) */

uint32_t r600_reg_read(R600State *s, uint32_t off)
{
    uint32_t val;

    off &= ~3u;
    r600_stat_rd[(off >> 2) & 4095]++;
    if (off >= R600_REG_SPACE) {
        qemu_log_mask(LOG_GUEST_ERROR, "r600: read beyond register space 0x%x\n",
                      off);
        return 0;
    }

    if (r600_display_reg_read(s, off, &val)) {
        goto out;
    }
    if (r600_uvd_reg_read(s, off, &val)) {
        goto out;
    }
    switch (off) {
    case 0x6494:
    case 0x6c94: {              /* DC_LUT_30_COLOR read port auto-increments too */
        uint32_t idxreg = off - 0x0c, idx = r600_rd(s, idxreg) & 0xff;

        val = s->lut[off == 0x6c94][idx];
        r600_wr(s, idxreg, (idx + 1) & 0xff);
        break;
    }
    case R6_CONFIG_MEMSIZE:
    case R6_CONFIG_APER_SIZE:
        val = s->vram_size;
        break;
    case R6_CONFIG_F0_BASE:
        val = pci_get_bar_addr(PCI_DEVICE(s), 0);
        break;
    case 0x5564:    /* chip revision in bits 31:28 (read by the Mac kexts) */
        val = s->chip_rev_reg;
        break;
    case 0x38:      /* PCIE_PORT_INDEX */
        val = s->pcie_port_index;
        break;
    case 0x3c:      /* PCIE_PORT_DATA */
        val = s->pcie_port[s->pcie_port_index & 0xff];
        break;
    case 0xa8:      /* ROM_INDEX (byte offset) */
        val = s->rom_index;
        break;
    case 0xac:      /* ROM_DATA: dword at ROM_INDEX, auto-increment */
        val = 0;
        if (s->rom_data && s->rom_index + 4 <= s->rom_size) {
            val = ldl_le_p(s->rom_data + s->rom_index);
        } else if (s->rom_data && s->rom_index < s->rom_size) {
            for (uint32_t i = 0; s->rom_index + i < s->rom_size; i++) {
                val |= (uint32_t)s->rom_data[s->rom_index + i] << (8 * i);
            }
        }
        s->rom_index += 4;
        break;
    case 0x100:     /* RCU_INDEX */
        val = s->rcu_index;
        break;
    case 0x104:     /* RCU_DATA */
        val = s->rcu_data[s->rcu_index & 0xff];
        break;
    case R6_GRBM_STATUS:
        val = 0x1f;     /* idle; CMDFIFO_AVAIL = 31 */
        break;
    case R6_GRBM_STATUS2:
    case 0xe50:         /* SRBM_STATUS: all idle */
    case R6_CP_STAT:
        val = 0;
        break;
    case R6_RLC_GPU_CLOCK_COUNT_LSB:
        val = r600_gpu_clock();
        break;
    case R6_RLC_GPU_CLOCK_COUNT_MSB:
        val = 0;
        break;
    case R6_IH_RB_RPTR:
    case R6_IH_RB_WPTR:
        val = r600_ih_reg_read(s, off);
        break;
    case R6_CP_RB_RPTR:
    case R6_DMA_RB_RPTR:
    case R6_DMA_STATUS_REG:
        val = r600_cp_reg_read(s, off);
        break;
    case 0x7af8:    /* LVTMA_PWRSEQ_STATE: sequencer done (bit 4) once powered; no timeout in the kext */
        val = r600_rd(s, off) | 0x10;
        break;
    case 0x1470:    /* VM_CONTEXT0_REQUEST_RESPONSE: invalidation requests complete at once (RESPONSE_TYPE = 1),
                     * the guest polls this register up to usec_timeout (100k) times after every TLB flush */
        val = getenv("R600_VMRESP_OLD") ? r600_rd(s, off) : (r600_rd(s, off) & ~0xf0u) | 0x10;     /* env: A/B measurement only */
        break;
    case 0x450:     /* P1PLL_CNTL / P2PLL_CNTL: PLLs always report lock (bits 21:20) */
    case 0x454:
        val = r600_rd(s, off) | 0x00300000;
        break;
    default:
        val = r600_rd(s, off);
        if (!r600_reg_known(off)) {
            r600_log_unknown(s, off, false, val);
        }
        break;
    }
out:
    r600_trace_reg(s, false, off, val);
    return val;
}

static void r600_scratch_wb(R600State *s, uint32_t idx, uint32_t val)
{
    if (r600_rd(s, R6_SCRATCH_UMSK) & (1u << idx)) {
        uint64_t addr = ((uint64_t)r600_rd(s, R6_SCRATCH_ADDR) << 8) + idx * 4;

        r600_gpu_write32(s, addr, val);
    }
}

void r600_reg_write(R600State *s, uint32_t off, uint32_t val)
{
    off &= ~3u;
    r600_stat_wr[(off >> 2) & 4095]++;
    if (off >= R600_REG_SPACE) {
        qemu_log_mask(LOG_GUEST_ERROR, "r600: write beyond register space "
                      "0x%x\n", off);
        return;
    }
    r600_trace_reg(s, true, off, val);

    if (off == 0x6494 || off == 0x6c94) {
        /* AVIVO_DC_LUT_30_COLOR: the write port auto-increments DC_LUT_RW_INDEX */
        uint32_t idxreg = off - 0x0c, idx = r600_rd(s, idxreg) & 0xff;

        s->lut[off == 0x6c94][idx] = val;
        r600_wr(s, off, val);
        r600_wr(s, idxreg, (idx + 1) & 0xff);
        return;
    }
    if (r600_display_reg_write(s, off, val)) {
        return;
    }
    if (r600_uvd_reg_write(s, off, val)) {
        return;
    }
    switch (off) {
    case 0x38:
        s->pcie_port_index = val;
        break;
    case 0x3c:
        s->pcie_port[s->pcie_port_index & 0xff] = val;
        break;
    case 0xa8:
        s->rom_index = val;
        break;
    case 0xac:
        break;      /* ROM_DATA is read-only */
    case 0x100:
        s->rcu_index = val;
        break;
    case 0x104:
        s->rcu_data[s->rcu_index & 0xff] = val;
        break;
    case R6_CONFIG_MEMSIZE:
    case R6_CONFIG_APER_SIZE:
    case R6_CONFIG_F0_BASE:
    case R6_GRBM_STATUS:
    case R6_GRBM_STATUS2:
    case 0xe50:
        break;      /* read-only */
    case R6_GRBM_SOFT_RESET:
        r600_wr(s, off, val);
        if (val & 1) {          /* SOFT_RESET_CP: abandon the ring, back to ring start */
            if (!r600_in_cp) {
                r600_gpu_quiesce(s, true);
            }
            r600_cp_reset(s);
            r600_wr(s, R6_CP_RB_RPTR, 0);
            r600_wr(s, R6_CP_ME_CNTL, r600_rd(s, R6_CP_ME_CNTL) | (1u << 28));
        }
        break;
    case R6_SRBM_SOFT_RESET:
        r600_wr(s, off, val);
        if (val & (1u << 10)) { /* IH */
            r600_ih_reset(s);
        }
        if ((val & (1u << 12)) && !r600_in_cp) {   /* DMA */
            r600_gpu_quiesce(s, true);
            r600_cp_reset(s);
        }
        break;
    case R6_SCRATCH_REG0 ... R6_SCRATCH_REG7:
        r600_wr(s, off, val);
        r600_scratch_wb(s, (off - R6_SCRATCH_REG0) >> 2, val);
        break;
    case R6_IH_RB_CNTL ... R6_IH_CNTL:
        r600_ih_reg_write(s, off, val);
        break;
    case R6_CP_RB_WPTR:
    case R6_CP_RB_RPTR_WR:
    case R6_CP_RB_CNTL:
    case R6_CP_ME_CNTL:
    case R6_CP_INT_STATUS:
    case R6_DMA_RB_WPTR:
    case R6_DMA_RB_RPTR:
    case R6_DMA_RB_CNTL:
        r600_cp_reg_write(s, off, val);
        break;
    case R6_HDP_REG_COHERENCY_FLUSH_CNTL:
        break;
    default:
        r600_wr(s, off, val);
        if (!r600_reg_known(off)) {
            r600_log_unknown(s, off, true, val);
        }
        break;
    }
}

/* Writes issued by the CP (PM4) go through the same path. */
void r600_reg_write_cp(R600State *s, uint32_t off, uint32_t val)
{
    if ((off == 0x28818 || (off >= 0x2843c && off <= 0x28450)) && getenv("R600_REGWATCH")) {
        qemu_log("r600: REGWATCH mmio/type0 reg 0x%05x = 0x%08x draw#%" PRIu64 "\n", off, val, s->draws);
    }
    r600_reg_write(s, off, val);
}

/* ---- interrupts ------------------------------------------------------------------ */

void r600_update_irq(R600State *s)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    bool level = r600_ih_pending(s);

    if (!msi_enabled(pdev)) {
        pci_set_irq(pdev, level);
    }
    s->irq_level = level;
}

static void r600_irq_bh(void *opaque)
{
    R600State *s = opaque;
    PCIDevice *pdev = PCI_DEVICE(s);

    R600_DPRINTF(s, R600_DBG_IRQ, "irq bh: ih_cntl=0x%x rb_cntl=0x%x w=0x%x r=0x%x msi=%d\n",
                 r600_rd(s, R6_IH_CNTL), r600_rd(s, R6_IH_RB_CNTL), s->ih_wptr, s->ih_rptr, msi_enabled(pdev));
    if (!(r600_rd(s, R6_IH_CNTL) & R6_ENABLE_INTR) || !r600_ih_pending(s)) {
        r600_update_irq(s);
        return;
    }
    s->st_irq_bh++;
    if (msi_enabled(pdev)) {
        R600_DPRINTF(s, R600_DBG_IRQ, "msi_notify addr=0x%x%08x data=0x%x\n",
                     pci_get_long(pdev->config + 0xa8), pci_get_long(pdev->config + 0xa4),
                     pci_get_word(pdev->config + 0xac));
        msi_notify(pdev, 0);
    } else {
        r600_update_irq(s);
    }
}

void r600_raise_irq(R600State *s)
{
    qemu_bh_schedule(s->irq_bh);
}

/* ---- MMIO / IO BAR --------------------------------------------------------------------- */

static uint64_t r600_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    R600State *s = opaque;
    uint32_t val;

    if (addr == 0) {
        val = s->mm_index;
    } else if (addr == 4) {
        val = r600_reg_read(s, s->mm_index);
    } else {
        val = r600_reg_read(s, addr);
    }
    if (size < 4) {
        val = (val >> ((addr & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
    }
    return val;
}

static void r600_mmio_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    R600State *s = opaque;
    uint32_t v = val;

    if (size < 4) {
        uint32_t old, shift = (addr & 3) * 8;
        uint32_t mask = MAKE_64BIT_MASK(0, size * 8) << shift;

        old = addr == 0 ? s->mm_index :
              addr == 4 ? r600_reg_read(s, s->mm_index) :
                          r600_reg_read(s, addr);
        v = (old & ~mask) | ((v << shift) & mask);
    }
    if (addr == 0) {
        s->mm_index = v;
    } else {
        uint32_t reg = addr == 4 ? s->mm_index : addr;

        r600_reg_write(s, reg, v);
        if (reg >= 0x2c14 && reg < 0x2cd8) {
            s->hdp_cpu_mask |= 1u << ((reg - 0x2c14) / 0x18);  /* CPU-programmed window */
        }
        /* HDP surface windows follow the HDP regs and the scanout setup */
        if ((reg >= 0x2c14 && reg < 0x2cd8) || (reg >= 0x6080 && reg < 0x6200) ||
            (reg >= 0x6880 && reg < 0x6a00)) {
            r600_hdp_update(s);
        }
    }
}

static const MemoryRegionOps r600_mmio_ops = {
    .read = r600_mmio_read,
    .write = r600_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- device lifecycle -------------------------------------------------------------------- */

static void r600_reset_regs(R600State *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->unk_logged, 0, sizeof(s->unk_logged));
    s->mm_index = 0;
    s->rom_index = 0;
    s->hwi2c_wmax = -1;
    s->pcie_port_index = 0;
    s->rcu_index = 0;
    memset(s->pcie_port, 0, sizeof(s->pcie_port));
    memset(s->rcu_data, 0, sizeof(s->rcu_data));

    r600_wr(s, R6_MC_VM_FB_LOCATION,
            (uint32_t)(((s->vram_size - 1) >> 24) << 16));
    /* GRBM/CP: halted until the driver loads microcode and starts the ME */
    r600_wr(s, R6_CP_ME_CNTL, 0x30000000);
    r600_wr(s, R6_CP_RB_CNTL, 0);
    r600_wr(s, R6_DMA_STATUS_REG, R6_DMA_IDLE);
    /* display PLLs as left by a POSTed VBIOS (27 MHz ref, VCO 1080 MHz): the Mac
     * display controller divides by these in getVClk() */
    r600_wr(s, 0x404, 0x00000001); r600_wr(s, 0x430, 0x00280000);
    r600_wr(s, 0x43c, 0x00000008); r600_wr(s, 0x450, 0x00000000);
    r600_wr(s, 0x468, 0x00000008);
    r600_wr(s, 0x414, 0x00000001); r600_wr(s, 0x434, 0x00280000);
    r600_wr(s, 0x444, 0x00000008); r600_wr(s, 0x454, 0x00000000);
    r600_wr(s, 0x46c, 0x00000008);
    r600_wr(s, 0x538, 0x00000000);
    r600_wr(s, 0x04dc, 0x0000001b);   /* time base: low 6 bits are a divisor in the Mac LVTMA code */
    /*
     * Real RV630 (HD 2600) topology, as Linux radeon r600_gpu_init derives it for CHIP_RV630:
     * max_pipes 2, max_tile_pipes 2, max_simds 3, max_backends 1, 128-bit GDDR3/4 (4 x 32-bit channels),
     * 4 banks, burst length 0 (256 B group), NOOFROWS 1 (row tiling / sample split 1 = 2 KB row), bank swaps 1.
     * Fused-off units are reported as inactive/disabled bit masks, as on the real chip.
     */
    r600_wr(s, R6_RAMCFG, 0x00000004);                    /* NOOFBANK 0 (4 banks), NOOFROWS 1, BURSTLENGTH 0, 32-bit chan */
    r600_wr(s, 0x2004, 0x00002000);                       /* CHMAP: NOOFCHAN 2 -> 4 channels */
    r600_wr(s, R6_GB_TILING_CONFIG, 0x00004902);          /* 2 pipes, 4 banks, 256 B, row 1, bank swaps 1, sample split 1 */
    r600_wr(s, R6_CC_GC_SHADER_PIPE_CONFIG, 0x00f8fc00);  /* inactive QD pipes 2-7, SIMDs 3-7 */
    r600_wr(s, 0x8954, 0x00f8fc00);                      /* GC_USER_SHADER_PIPE_CONFIG */
    r600_wr(s, R6_CC_RB_BACKEND_DISABLE, 0x00fe0000);     /* backend 0 only (1 RB) */
}

static void r600_reset(DeviceState *dev)
{
    R600State *s = R600(dev);

    /* stop everything that can still touch guest/VRAM memory, then drop renderer state */
    r600_gpu_quiesce(s, true);
    r600_rv_reset(s);
    r600_hdp_reset(s);
    s->hdp_cpu_mask = 0;
    r600_reset_regs(s);
    r600_cp_reset(s);
    r600_ih_reset(s);
    r600_display_reset(s);
    s->cp_set_index_type = 0;
    s->cp_num_instances = 1;
    s->cp_pred_skip = false;
    memset(s->pstat, 0, sizeof(s->pstat));
    s->so_generated = s->so_written = 0;
    memset(s->lut, 0, sizeof(s->lut));
    if (s->dirty_disp) {
        bitmap_fill(s->dirty_disp, s->vram_size >> 12);
        bitmap_fill(s->dirty_rv, s->vram_size >> 12);
    }
    s->irq_level = false;
    pci_set_irq(PCI_DEVICE(s), 0);
}

/* ---- migration ---------------------------------------------------------------------- */

static int r600_pre_save(void *opaque)
{
    R600State *s = opaque;

    /* the VM is stopped: let queued work finish, then make VRAM canonical */
    r600_gpu_quiesce(s, false);
    if (s->rv) {
        qemu_mutex_lock(&s->rv_lock);
        r600vk_wait_idle(s->rv);
        r600_rv_sync(s, r600_fb_start(s), s->vram_size);
        qemu_mutex_unlock(&s->rv_lock);
    }
    r600_hdp_sync_to_vram(s);
    return 0;
}

static int r600_post_load(void *opaque, int version_id)
{
    R600State *s = opaque;

    r600_gpu_quiesce(s, true);
    r600_rv_reset(s);                   /* renderer caches are rebuilt lazily */
    r600_hdp_reset(s);
    r600_hdp_update(s);                 /* shadows are rebuilt from the loaded VRAM */
    r600_display_post_load(s);
    bitmap_fill(s->dirty_disp, s->vram_size >> 12);
    bitmap_fill(s->dirty_rv, s->vram_size >> 12);
    qatomic_inc(&s->flush_serial);
    r600_update_irq(s);
    /* resume ring processing where the saved state left off */
    r600_cp_kick(s);
    return 0;
}

static const VMStateDescription vmstate_r600 = {
    .name = "r600",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = r600_pre_save,
    .post_load = r600_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, R600State),
        VMSTATE_UINT32_ARRAY(regs, R600State, R600_REG_DW),
        VMSTATE_UINT32(mm_index, R600State),
        VMSTATE_UINT32(pcie_port_index, R600State),
        VMSTATE_UINT32_ARRAY(pcie_port, R600State, 256),
        VMSTATE_UINT32(rom_index, R600State),
        VMSTATE_UINT8_ARRAY(hwi2c_fifo, R600State, 512),
        VMSTATE_INT32(hwi2c_wmax, R600State),
        VMSTATE_UINT32(hwi2c_idx, R600State),
        VMSTATE_BOOL(hwi2c_rw, R600State),
        VMSTATE_UINT32(rcu_index, R600State),
        VMSTATE_UINT32_ARRAY(rcu_data, R600State, 256),
        VMSTATE_UINT32(smc_index, R600State),
        VMSTATE_UINT32(uvd_ctx_index, R600State),
        VMSTATE_UINT32_ARRAY(uvd_ctx, R600State, 256),
        VMSTATE_UINT32(pif_index, R600State),
        VMSTATE_UINT32_ARRAY(pif, R600State, 256),
        VMSTATE_UINT32(mc_ind_index, R600State),
        VMSTATE_UINT32_ARRAY(mc_ind, R600State, 256),
        VMSTATE_UINT32_ARRAY(ucode_addr, R600State, 4),
        VMSTATE_UINT32(cp_rptr, R600State),
        VMSTATE_UINT32(dma_rptr, R600State),
        VMSTATE_UINT32(cp_set_index_type, R600State),
        VMSTATE_UINT32(cp_num_instances, R600State),
        VMSTATE_UINT64(cp_index_base, R600State),
        VMSTATE_UINT32(cp_predicate, R600State),
        VMSTATE_BOOL(cp_pred_skip, R600State),
        VMSTATE_BOOL(cp_shadow_on, R600State),
        VMSTATE_BOOL(cp_load_on, R600State),
        VMSTATE_UINT32(cp_shadow_valid, R600State),
        VMSTATE_UINT64_ARRAY(cp_shadow_base, R600State, 8),
        VMSTATE_UINT32(hdp_cpu_mask, R600State),
        VMSTATE_UINT64_ARRAY(pstat, R600State, 11),
        VMSTATE_UINT64(so_generated, R600State),
        VMSTATE_UINT64(so_written, R600State),
        VMSTATE_UINT32_2DARRAY(lut, R600State, 2, 256),
        VMSTATE_UINT32(ih_rptr, R600State),
        VMSTATE_UINT32(ih_wptr, R600State),
        VMSTATE_BOOL(irq_level, R600State),
        VMSTATE_UINT32_ARRAY(vblank_status, R600State, R600_NUM_CRTC),
        VMSTATE_UINT32_ARRAY(vline_status, R600State, R600_NUM_CRTC),
        VMSTATE_UINT32_ARRAY(grph_int_status, R600State, R600_NUM_CRTC),
        VMSTATE_UINT32(hpd_int_status, R600State),
        VMSTATE_END_OF_LIST()
    },
};

static uint32_t r600_config_read(PCIDevice *pdev, uint32_t addr, int len)
{
    R600State *s = R600(pdev);
    uint32_t v = pci_default_read_config(pdev, addr, len);

    if (s->trace_fp) {
        qemu_mutex_lock(&s->trace_lock);
        s->trace_rep_valid = false;
        fprintf(s->trace_fp, "%" PRIu64 " CR 0x%03x len%d 0x%08x\n",
                qatomic_fetch_inc(&s->trace_seq), addr, len, v);
        qemu_mutex_unlock(&s->trace_lock);
    }
    return v;
}

static void r600_config_write(PCIDevice *pdev, uint32_t addr, uint32_t val,
                              int len)
{
    R600State *s = R600(pdev);

    if (s->trace_fp) {
        qemu_mutex_lock(&s->trace_lock);
        s->trace_rep_valid = false;
        fprintf(s->trace_fp, "%" PRIu64 " CW 0x%03x len%d 0x%08x\n",
                qatomic_fetch_inc(&s->trace_seq), addr, len, val);
        qemu_mutex_unlock(&s->trace_lock);
    }
    pci_default_write_config(pdev, addr, val, len);
    msi_write_config(pdev, addr, val, len);
}

static void r600_realize(PCIDevice *pdev, Error **errp)
{
    R600State *s = R600(pdev);
    uint8_t *conf = pdev->config;

    /* i2c-ddc builds its EDID at instance_init, before our xres/yres/... properties are set: rebuild it now */
    qemu_edid_generate(s->ddc.edid_blob, sizeof(s->ddc.edid_blob), &s->ddc.edid_info);

    if (s->vram_mb < 16 || s->vram_mb > 2048 || !is_power_of_2(s->vram_mb)) {
        error_setg(errp, "r600: vram_mb must be a power of two in 16..2048");
        return;
    }
    if (s->heads < 1 || s->heads > R600_NUM_CRTC) {
        error_setg(errp, "r600: heads must be 1 or 2");
        return;
    }
    s->vram_size = (uint64_t)s->vram_mb << 20;
    s->chip_family = R600_CHIP_RV630;

    memory_region_init_ram(&s->vram, OBJECT(s), "r600.vram", s->vram_size,
                           errp);
    if (*errp) {
        return;
    }
    s->vram_ptr = memory_region_get_ram_ptr(&s->vram);
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    memory_region_init(&s->bar0, OBJECT(s), "r600.bar0", s->vram_size);
    memory_region_add_subregion(&s->bar0, 0, &s->vram);
    qemu_mutex_init(&s->hdp_lock);
    s->vmsh = qemu_add_vm_change_state_handler(r600_vm_state_change, s);

    memory_region_init_io(&s->mmio, OBJECT(s), &r600_mmio_ops, s, "r600.mmio",
                          R600_MMIO_SIZE);
    memory_region_init_alias(&s->io, OBJECT(s), "r600.io", &s->mmio, 0, 0x100);

    {
        /* Mac OS X 10.6 cannot map BARs above 4 GiB: default to 32-bit BARs */
        uint8_t t = s->bar64 ? PCI_BASE_ADDRESS_MEM_TYPE_64 :
                               PCI_BASE_ADDRESS_MEM_TYPE_32;

        pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY |
                         PCI_BASE_ADDRESS_MEM_PREFETCH | t, &s->bar0);
        pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY | t, &s->mmio);
    }
    pci_register_bar(pdev, 4, PCI_BASE_ADDRESS_SPACE_IO, &s->io);

    conf[PCI_INTERRUPT_PIN] = 1;
    pci_set_byte(conf + PCI_REVISION_ID, 0x00);

    if (pci_pm_init(pdev, 0x50, errp) < 0) {
        return;
    }
    if (pci_is_express(pdev)) {
        if (pcie_endpoint_cap_init(pdev, 0x58) < 0) {
            error_setg(errp, "r600: cannot add PCIe capability");
            return;
        }
    }
    if (msi_init(pdev, 0xa0, 1, true, false, errp) < 0) {
        return;
    }

    if (pdev->romfile) {
        gsize len = 0;

        if (g_file_get_contents(pdev->romfile, (gchar **)&s->rom_data, &len,
                                NULL)) {
            s->rom_size = len;
        }
    }
    if (s->trace_file) {
        s->trace_fp = fopen(s->trace_file, "w");
        if (!s->trace_fp) {
            error_setg_errno(errp, errno, "r600: cannot open trace_file '%s'",
                             s->trace_file);
            return;
        }
        setvbuf(s->trace_fp, NULL, _IOFBF, 1 << 16);
        qemu_mutex_init(&s->trace_lock);
    }
    s->irq_bh = qemu_bh_new(r600_irq_bh, s);
    r600_ih_init(s);
    r600_draw_init(s);
    r600_display_init(s, errp);
    if (*errp) {
        return;
    }
    r600_reset_regs(s);
    r600_cp_init(s);
}

/*
 * QEMU is going down (SIGTERM, quit): stop every thread that talks to the Vulkan driver and
 * destroy the renderer *before* exit() runs the driver's atexit handlers / static
 * destructors underneath them (that raced into a SIGSEGV with live GPU/fence/display threads).
 */
static void r600_vm_state_change(void *opaque, bool running, RunState state)
{
    R600State *s = opaque;

    if (running || state != RUN_STATE_SHUTDOWN || s->shut_down) {
        return;
    }
    s->shut_down = true;
    r600_uvd_exit(s);
    r600_cp_exit(s);
    r600_display_exit(s);
    r600_draw_exit(s);
}

static void r600_exit(PCIDevice *pdev)
{
    R600State *s = R600(pdev);

    qemu_del_vm_change_state_handler(s->vmsh);
    if (!s->shut_down) {
        r600_uvd_exit(s);
        r600_cp_exit(s);
        r600_display_exit(s);
        r600_draw_exit(s);
    }
    msi_uninit(pdev);
    qemu_bh_delete(s->irq_bh);
    g_free(s->rom_data);
    if (s->trace_fp) {
        fclose(s->trace_fp);
        s->trace_fp = NULL;
    }
}

static const Property r600_props[] = {
    DEFINE_PROP_UINT32("vram_mb", R600State, vram_mb, 256),
    DEFINE_PROP_UINT32("debug", R600State, debug, 0),
    DEFINE_PROP_STRING("trace_file", R600State, trace_file),
    DEFINE_PROP_UINT32("ddc_mask", R600State, ddc_mask, 0xf),
    DEFINE_PROP_UINT32("hpd_mask", R600State, hpd_mask, 0x3f),
    DEFINE_PROP_UINT32("heads", R600State, heads, 1),
    DEFINE_PROP_BOOL("dce3", R600State, dce3, false),
    DEFINE_PROP_BOOL("accel", R600State, accel, true),
    DEFINE_PROP_BOOL("bar64", R600State, bar64, false),
    DEFINE_PROP_BOOL("fence_wb", R600State, fence_wb, true),
    DEFINE_PROP_UINT32("chip_rev_reg", R600State, chip_rev_reg, 0),
    DEFINE_EDID_PROPERTIES(R600State, ddc.edid_info),
};

static void r600_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = r600_realize;
    k->config_read = r600_config_read;
    k->config_write = r600_config_write;
    k->exit = r600_exit;
    k->vendor_id = 0x1002;
    k->device_id = 0x9588; /* RV630 Radeon HD 2600 XT */
    k->revision = 0x00;
    k->class_id = PCI_CLASS_DISPLAY_VGA;
    k->subsystem_vendor_id = 0x1002;
    k->subsystem_id = 0x9588;
    dc->desc = "ATI Radeon HD 2600 (R600 family, KiloScale)";
    dc->hotpluggable = false;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    device_class_set_props(dc, r600_props);
    device_class_set_legacy_reset(dc, r600_reset);
    dc->vmsd = &vmstate_r600;
}

static void r600_instance_init(Object *o)
{
    R600State *s = R600(o);

    object_initialize_child(o, "edid", &s->ddc, TYPE_I2CDDC);
}

static const TypeInfo r600_info = {
    .name = TYPE_R600,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(R600State),
    .instance_init = r600_instance_init,
    .class_init = r600_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { },
    },
};

static void r600_register_types(void)
{
    type_register_static(&r600_info);
}
type_init(r600_register_types)
