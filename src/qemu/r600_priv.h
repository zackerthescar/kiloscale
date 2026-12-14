/*
 * KiloScale R600-family GPU: device-internal declarations.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef R600_PRIV_H
#define R600_PRIV_H

#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/queue.h"
#include "qemu/units.h"
#include "qom/object.h"
#include "hw/pci/pci_device.h"
#include "hw/i2c/bitbang_i2c.h"
#include "hw/display/i2c-ddc.h"
#include "ui/console.h"
#include "system/memory.h"
#include "ui/surface.h"

#include "r600d.h"
#include "r600_common.h"
#include "r600vk.h"

#define TYPE_R600 "r600"
OBJECT_DECLARE_SIMPLE_TYPE(R600State, R600)

/* Register file: BAR2 only exposes 64 KiB, MM_INDEX reaches the rest. */
#define R600_REG_SPACE   0x40000
#define R600_REG_DW      (R600_REG_SPACE / 4)
#define R600_MMIO_SIZE   0x10000

#define R600_NUM_CRTC    2
#define R600_NUM_DDC     4

/* Debug trace categories (device property "debug"). */
#define R600_DBG_REG     0x01
#define R600_DBG_CP      0x02
#define R600_DBG_IRQ     0x04
#define R600_DBG_DISPLAY 0x08
#define R600_DBG_MC      0x10
#define R600_DBG_DMA     0x20
#define R600_DBG_RV      0x40
#define R600_DBG_STAT    0x80
#define R600_DBG_UVD     0x100

#define R600_DPRINTF(s, cat, fmt, ...) \
    do { \
        if ((s)->debug & (cat)) { \
            qemu_log("r600 %" PRId64 ": " fmt, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) % 100000, ## __VA_ARGS__); \
        } \
    } while (0)

/* IH source ids (r600_irq_process) */
#define R600_IH_SRC_D1_VBLANK_VLINE  1
#define R600_IH_SRC_D2_VBLANK_VLINE  5
#define R600_IH_SRC_D1_PFLIP         9
#define R600_IH_SRC_D2_PFLIP         11
#define R600_IH_SRC_HPD              19
#define R600_IH_SRC_CP_RB            176
#define R600_IH_SRC_CP_EOP           181
#define R600_IH_SRC_DMA_TRAP         224
#define R600_IH_SRC_GUI_IDLE         233

typedef struct R600Crtc {
    R600State *s;
    int idx;
    QemuConsole *con;
    QEMUTimer vblank_timer;
    bool timer_running;
    int64_t vblank_epoch_ns;      /* time of last start of frame */
    int64_t frame_ns;

    /* scanout state last pushed to the console */
    bool active;
    uint32_t width, height, stride, format;
    uint64_t fb_offset;
    uint32_t array_mode;
    uint64_t last_draws;
    DisplaySurface *surface;
    bool tiled_surface;
    int64_t last_update_ms;       /* previous gfx_update (REALTIME) */
    struct DispWorker *dw;        /* tiled/converted scanout renderer thread */
    uint8_t *detile_buf;

    /* hardware cursor */
    uint32_t cur_crc;
    bool cur_defined;
    bool cur_visible;
    int cur_x, cur_y;
    uint8_t cur_cache[64 * 64 * 4];
} R600Crtc;

/* HDP surface aperture (linear CPU view of a tiled scanout surface), see r600_hdp.c */
#define R600_HDP_MAX 4
typedef struct R600HdpSurface {
    bool active;
    bool gpu_dirty;             /* renderer wrote the surface since the last untile */
    uint64_t lo;                /* BAR0 offset of the window */
    uint64_t vram_off, vram_len;
    r600vk_surface sf;
    uint32_t stride, rows;      /* linear shadow geometry */
    MemoryRegion mr;
    uint8_t *shadow, *ref;
} R600HdpSurface;

#define R600_TRAPS 16
typedef struct R600Trap {
    struct R600State *s;
    MemoryRegion mr;
    uint64_t start, len;        /* VRAM byte range while active */
    bool active;
} R600Trap;

/* One command ring executed by the GPU thread */
typedef struct R600Draw R600Draw;

struct R600State {
    PCIDevice parent_obj;

    MemoryRegion bar0;          /* container: vram + HDP shadow overlays */
    MemoryRegion vram;
    MemoryRegion mmio;
    MemoryRegion io;
    uint8_t *vram_ptr;
    R600HdpSurface hdp[R600_HDP_MAX];
    QemuMutex hdp_lock;
    bool hdp_active;
    /* lazy RT write-back (fence_wb=off), r600_trap.c */
    QemuMutex trap_lock;
    QemuCond trap_cond;
    unsigned long *trap_pend, *trap_installed;   /* page bitmaps: GPU data newer than VRAM / MMIO trap installed */
    QEMUBH *trap_bh;
    uint64_t trap_req_gen, trap_done_gen;
    R600Trap trap[R600_TRAPS];
    uint32_t st_trap_hits, st_trap_installs, st_trap_fallbacks;
    struct R600Uvd *uvd;        /* UVD HLE worker (created on the first ring kick) */
    uint32_t st_predexec[256], st_pred_draws, st_predicate_set;
    uint32_t st_ih_try[256], st_ih_drop, st_irq_bh, st_eop_irq_ops, st_rptr_wr;   /* debug=0x80 statistics */
    uint32_t hdp_cpu_mask;      /* HDP windows programmed over MMIO (the CP programs transient ones too) */
    bool shut_down;             /* threads and renderer already torn down (QEMU exiting) */
    VMChangeStateEntry *vmsh;
    bool cp_shadow_on, cp_load_on;     /* CONTEXT_CONTROL state */
    uint32_t cp_shadow_valid;          /* blocks with a known context-image address */
    uint64_t cp_shadow_base[8];
    bool cp_pred_skip;          /* SET_PREDICATION says: skip draws */
    bool occlusion_valid;       /* renderer provides sample counts */
    uint64_t pstat[11];         /* SAMPLE_PIPELINESTAT counters */
    uint64_t so_generated, so_written;
    uint32_t lut[2][256];       /* AVIVO DC_LUT_30_COLOR entries per CRTC */
    uint64_t vram_size;

    /* properties */
    uint32_t vram_mb;
    uint32_t debug;
    char *trace_file;       /* full register access trace */
    FILE *trace_fp;
    QemuMutex trace_lock;
    uint64_t trace_seq;
    bool trace_rep_valid, trace_rep_write;
    uint32_t trace_rep_off, trace_rep_val, trace_rep_count;
    uint32_t ddc_mask;      /* which GPIO DDC blocks have the monitor */
    uint32_t hpd_mask;      /* which HPD pins sense a monitor */
    uint32_t heads;
    uint32_t chip_family;   /* r600_chip */
    uint32_t chip_rev_reg;  /* value of reg 0x5564 (rev in [31:28]) */
    bool bar64;             /* 64-bit BAR0/BAR2 (default: 32-bit, Mac needs <4G) */
    bool fence_wb;          /* fences also write back VRAM render targets (CPU-coherent) */
    bool accel;             /* run draws through the Vulkan renderer */
    bool dce3;              /* DCE3 display (RV620+); RV610/RV630 are DCE2 */
    I2CDDCState ddc;
    I2CBus *i2c_bus;
    bitbang_i2c_interface bb[R600_NUM_DDC];

    /* register file */
    uint32_t regs[R600_REG_DW];
    uint32_t mm_index;
    uint32_t pcie_port_index;
    uint32_t pcie_port[256];
    uint32_t rom_index;
    uint8_t *rom_data;
    uint32_t rom_size;
    uint8_t hwi2c_fifo[512];
    int hwi2c_wmax;
    uint32_t hwi2c_idx;
    bool hwi2c_rw;
    uint32_t rcu_index;
    uint32_t rcu_data[256];
    uint32_t smc_index;
    uint32_t uvd_ctx_index;
    uint32_t uvd_ctx[256];
    uint32_t pif_index;
    uint32_t pif[256];
    uint32_t mc_ind_index;
    uint32_t mc_ind[256];
    uint32_t ucode_addr[4];
    uint8_t unk_logged[R600_REG_DW / 8];

    /* GPU thread (CP + DMA) */
    QemuThread gpu_thread;
    QemuMutex gpu_lock;
    QemuCond gpu_cond;
    bool gpu_thread_running;
    bool gpu_stop;
    bool kick_cp;
    bool kick_dma;
    bool cp_idle;
    bool gpu_busy;           /* the GPU thread is executing a ring */
    QemuCond gpu_idle_cond;
    bool dma_idle;
    bool cp_reset;
    uint32_t cp_rptr;        /* dwords */
    uint32_t dma_rptr;       /* bytes */
    uint32_t cp_gen_ctr;     /* bumped on CP reset / RPTR load */
    uint32_t cp_set_index_type;
    uint32_t cp_num_instances;
    uint64_t cp_index_base;
    uint32_t cp_predicate;
    uint64_t draws;
    uint64_t draws_synced;
    uint64_t draws_rejected;
    uint64_t flush_serial;   /* bumped when renderer output reached VRAM */

    /* async fences */
    QemuThread fence_thread;
    QemuMutex fence_lock;
    QemuCond fence_cond, fence_drained;
    QSIMPLEQ_HEAD(, R600FenceOp) fence_q;
    bool fence_stop, fence_thread_running;
    uint64_t draws_submitted;
    uint64_t last_point;

    /* Vulkan renderer (src/vk); all r600vk_* calls are serialised by rv_lock */
    r600vk *rv;
    bool rv_failed;
    QemuMutex rv_lock;
    r600_draw *draw_snap;

    /* VRAM CPU-write tracking, fanned out from the KVM dirty bitmap */
    QemuMutex dirty_lock;
    unsigned long *dirty_rv;      /* pages the renderer must re-read */
    unsigned long *dirty_disp;    /* pages the display must re-scan */
    int64_t dirty_last_ns;

    /* interrupts */
    QemuMutex ih_lock;
    QEMUBH *irq_bh;
    bool irq_level;
    uint32_t ih_rptr;
    uint32_t ih_wptr;

    /* display */
    R600Crtc crtc[R600_NUM_CRTC];
    uint32_t vblank_status[R600_NUM_CRTC];
    uint32_t vline_status[R600_NUM_CRTC];
    uint32_t grph_int_status[R600_NUM_CRTC];
    uint32_t hpd_int_status;     /* bit per pin */
};

/* r600.c */
uint32_t r600_reg_read(R600State *s, uint32_t off);
void r600_reg_write(R600State *s, uint32_t off, uint32_t val);
void r600_reg_write_cp(R600State *s, uint32_t off, uint32_t val);
void r600_update_irq(R600State *s);
void r600_set_cp_thread(void);
void r600_raise_irq(R600State *s);

/* r600_mc.c */
void r600_watch_cpu_page(uint64_t page_off, const char *who);
int r600_stat_buckets(char *buf, size_t n);
void r600_watch_cpu_flush(const char *who);
void r600_watch_vram_written(uint64_t off, uint64_t len);
extern __thread uint32_t r600_cur_op;   /* PM4 opcode / 0x1000|DMA cmd being executed (debug) */
bool r600_mc_xlate(R600State *s, uint64_t gpu_addr, uint64_t *addr,
                   bool *is_vram);
bool r600_gpu_read(R600State *s, uint64_t gpu_addr, void *buf, size_t len);
bool r600_gpu_write(R600State *s, uint64_t gpu_addr, const void *buf,
                    size_t len);
bool r600_gpu_read32(R600State *s, uint64_t gpu_addr, uint32_t *val);
bool r600_gpu_write32(R600State *s, uint64_t gpu_addr, uint32_t val);
bool r600_gpu_write64(R600State *s, uint64_t gpu_addr, uint64_t val);
bool r600_gpu_copy(R600State *s, uint64_t dst, uint64_t src, size_t len);
bool r600_vram_range(R600State *s, uint64_t gpu_addr, uint64_t *off);
uint64_t r600_fb_start(R600State *s);

/* r600_ih.c */
void r600_ih_init(R600State *s);
void r600_ih_reset(R600State *s);
bool r600_ih_push(R600State *s, uint32_t src_id, uint32_t src_data,
                  uint32_t ring_id);
void r600_ih_reg_write(R600State *s, uint32_t off, uint32_t val);
uint32_t r600_ih_reg_read(R600State *s, uint32_t off);
bool r600_ih_pending(R600State *s);

/* r600_display.c */
void r600_display_init(R600State *s, Error **errp);
void r600_display_exit(R600State *s);
void r600_display_reset(R600State *s);
void r600_display_post_load(R600State *s);
bool r600_display_reg_read(R600State *s, uint32_t off, uint32_t *val);
bool r600_display_reg_write(R600State *s, uint32_t off, uint32_t val);
void r600_ddc_update(R600State *s, int block);

/* r600_cp.c */
void r600_gpu_quiesce(R600State *s, bool abort);
void r600_rv_reset(R600State *s);
void r600_cp_init(R600State *s);
void r600_cp_exit(R600State *s);
void r600_cp_reset(R600State *s);
void r600_cp_kick(R600State *s);
void r600_dma_kick(R600State *s);
void r600_cp_reg_write(R600State *s, uint32_t off, uint32_t val);
uint32_t r600_cp_reg_read(R600State *s, uint32_t off);

/* r600_mc.c: dirty tracking */
void r600_vram_dirty_collect(R600State *s, bool force);
bool r600_vram_test_clear(R600State *s, unsigned long *bm, uint64_t off,
                          uint64_t len);
void r600_tiling_config(R600State *s, r600vk_config *cfg);

/* r600_hdp.c */
void r600_hdp_update(R600State *s);
void r600_hdp_reset(R600State *s);
bool r600_hdp_sync_to_vram(R600State *s);
void r600_hdp_sync_from_vram(R600State *s);
void r600_hdp_debug_dump(R600State *s);
void r600_hdp_note_draw(R600State *s, uint64_t cb_vram_off);
void r600_hdp_vram_written(R600State *s, uint64_t vram_off, uint64_t len);
/* r600_display.c: the tiled surface scanned out by CRTC c, if any */
bool r600_scanout_tiled_surface(R600State *s, int c, r600vk_surface *sf, uint64_t *base_off);

/* r600_fence.c: asynchronous fence side effects */
enum { R600_FENCE_MEM = 1, R600_FENCE_TIMESTAMP, R600_FENCE_REG };

typedef struct R600FenceOp {
    QSIMPLEQ_ENTRY(R600FenceOp) next;
    uint64_t point;
    uint32_t kind;
    uint64_t addr;
    uint64_t value;
    uint32_t nbytes;
    uint32_t reg;
    bool irq;               /* raise the CP EOP interrupt afterwards */
} R600FenceOp;

void r600_fence_init(R600State *s);

extern uint32_t r600_stat_rd[4096], r600_stat_wr[4096];

/* r600_trap.c */
void r600_trap_init(R600State *s);
void r600_trap_exit(R600State *s);
void r600_trap_reset(R600State *s);
void r600_vram_pending(R600State *s, uint64_t off, uint64_t len, bool pending);
void r600_trap_barrier(R600State *s);

/* r600_uvd.c */
typedef struct R600Uvd R600Uvd;
bool r600_uvd_reg_read(R600State *s, uint32_t off, uint32_t *val);
bool r600_uvd_reg_write(R600State *s, uint32_t off, uint32_t val);
void r600_uvd_exit(R600State *s);
void r600_uvd_drop_sessions(R600State *s);
void r600_uvd_post_load(R600State *s);
void r600_fence_exit(R600State *s);
void r600_fence_post(R600State *s, const R600FenceOp *op);
void r600_fence_drain(R600State *s);

/* r600_draw.c: 3D state capture and renderer hook */
r600vk *r600_rv_get(R600State *s);
void r600_draw_init(R600State *s);
void r600_draw_exit(R600State *s);
void r600_draw_submit(R600State *s, uint32_t opcode, const uint32_t *pkt,
                      uint32_t ndw);
void r600_draw_flush(R600State *s);
void r600_draw_flush_fence(R600State *s);
void r600_draw_flush_full(R600State *s);

static inline uint32_t r600_rd(R600State *s, uint32_t off)
{
    return qatomic_read(&s->regs[off >> 2]);
}

static inline void r600_wr(R600State *s, uint32_t off, uint32_t val)
{
    qatomic_set(&s->regs[off >> 2], val);
}

#endif
