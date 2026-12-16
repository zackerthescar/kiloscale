/*
 * KiloScale R600: command processor (PM4) and async DMA engine.
 *
 * One host thread ("r600-gpu") executes the GFX ring (type-0/2/3 PM4
 * packets, indirect buffers) and the DMA ring. Guest-visible effects are
 * register writes, memory writes (fences) and IH interrupt vectors.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "hw/pci/pci.h"
#include "r600_priv.h"

#define CP_ME_HALT_BIT      (1u << 28)
#define CP_RB_NO_UPDATE     (1u << 27)
#define CP_RB_RPTR_WR_ENA   (1u << 31)

#define PKT_TYPE(h)   ((h) >> 30)
#define PKT_COUNT(h)  (((h) >> 16) & 0x3fff)
#define PKT3_OP(h)    (((h) >> 8) & 0xff)

#define CP_MAX_IB_DEPTH   4
#define CP_MAX_IB_DWORDS  (4u * 1024 * 1024)

typedef struct CpExec {
    R600State *s;
    uint32_t gen;
    int depth;
    bool abort;
    uint32_t skip;
    bool pred;                  /* current packet has the PREDICATE bit */
    const uint32_t *next;       /* dwords following the current packet */
    uint32_t left;
} CpExec;

static uint32_t cp_gen(R600State *s)
{
    return qatomic_read(&s->cp_gen_ctr);   /* reused as generation counter */
}

static void cp_bump_gen(R600State *s)
{
    qatomic_inc(&s->cp_gen_ctr);
}

static uint32_t cp_ring_dwords(R600State *s)
{
    return (8u << (r600_rd(s, R6_CP_RB_CNTL) & 0x3f)) / 4;
}

static uint64_t cp_wb_rptr_addr(R600State *s)
{
    return ((uint64_t)(r600_rd(s, R6_CP_RB_RPTR_ADDR_HI) & 0xff) << 32) |
           (r600_rd(s, R6_CP_RB_RPTR_ADDR) & ~3u);
}

static void cp_writeback_rptr(R600State *s)
{
    if (!(r600_rd(s, R6_CP_RB_CNTL) & CP_RB_NO_UPDATE) && cp_wb_rptr_addr(s)) {
        r600_gpu_write32(s, cp_wb_rptr_addr(s), qatomic_read(&s->cp_rptr));
    }
}

static void cp_set_rptr(R600State *s, uint32_t gen, uint32_t val)
{
    qemu_mutex_lock(&s->gpu_lock);
    if (cp_gen(s) == gen) {
        qatomic_set(&s->cp_rptr, val);
        r600_wr(s, R6_CP_RB_RPTR, val);
    }
    qemu_mutex_unlock(&s->gpu_lock);
}

static bool cp_cntl_int_enabled(R600State *s, uint32_t mask)
{
    return r600_rd(s, R6_CP_INT_CNTL) & mask;
}

/* ---- register helpers --------------------------------------------------- */

static void shadow_ref_set(int blk, uint64_t imgbase, uint32_t idx, const uint32_t *v, uint32_t n);

static int cp_block_of(uint32_t reg)
{
    static const struct { uint32_t lo, hi; int blk; } t[] = {
        { 0x8000, 0xac00, 0 }, { 0x28000, 0x29000, 1 }, { 0x30000, 0x32000, 2 },
        { 0x3e380, 0x3e400, 3 }, { 0x3e200, 0x3e380, 4 }, { 0x38000, 0x3c000, 5 },
        { 0x3c000, 0x3cff0, 6 }, { 0x3cff0, 0x3e200, 7 },
    };

    for (int i = 0; i < ARRAY_SIZE(t); i++) {
        if (reg >= t[i].lo && reg < t[i].hi) {
            return t[i].blk;
        }
    }
    return -1;
}

static const uint32_t cp_block_base[8] = {
    0x8000, 0x28000, 0x30000, 0x3e380, 0x3e200, 0x38000, 0x3c000, 0x3cff0,
};

static const char *cp_src = "set";      /* debug: which packet kind drives cp_set_regs (R600_REGWATCH) */

static void cp_set_regs(R600State *s, uint32_t base, const uint32_t *v,
                        uint32_t n, bool via_mmio)
{
    uint32_t i;
    static int rw = -1;

    if (rw < 0) {
        rw = getenv("R600_REGWATCH") != NULL;
    }
    if (getenv("R600_PKTLOG")) {
        qemu_log("r600: PKTLOG %s reg 0x%05x n=%u v0=%08x draw#%" PRIu64 "\n", cp_src, base, n, n ? v[0] : 0, s->draws);
    }
    if (rw) {
        for (i = 0; i < n; i++) {
            uint32_t reg = base + 4 * i;

            if (reg == 0x28818 || (reg >= 0x2843c && reg <= 0x28450)) {
                qemu_log("r600: REGWATCH %s reg 0x%05x = 0x%08x (old 0x%08x) shadow_on=%d draw#%" PRIu64 "\n", cp_src, reg, v[i],
                         r600_rd(s, reg), s->cp_shadow_on, s->draws);
            }
        }
    }

    /* CP state shadow: while shadowing is on, register writes are mirrored into the context
     * image that the LOAD_* packets (context switch) restore from */
    if (s->cp_shadow_on) {
        int blk = cp_block_of(base);

        if (blk >= 0 && s->cp_shadow_valid & (1u << blk)) {
            uint64_t a = s->cp_shadow_base[blk] + (uint64_t)(base - cp_block_base[blk]);
            uint32_t tmp[64];

            for (uint32_t k = 0; k < n; k += ARRAY_SIZE(tmp)) {
                uint32_t m = MIN(n - k, ARRAY_SIZE(tmp));

                for (uint32_t j = 0; j < m; j++) {
                    tmp[j] = cpu_to_le32(v[k + j]);
                }
                r600_gpu_write(s, a + 4 * (uint64_t)k, tmp, m * 4);
                shadow_ref_set(blk, s->cp_shadow_base[blk], (uint32_t)((base - cp_block_base[blk]) / 4 + k), v + k, m);
            }
        }
    }

    for (i = 0; i < n; i++) {
        uint32_t reg = base + 4 * i;

        if (reg >= R600_REG_SPACE) {
            break;
        }
        if (via_mmio) {
            r600_reg_write_cp(s, reg, v[i]);
        } else {
            r600_wr(s, reg, v[i]);
        }
    }
}

static inline uint64_t gpu64(uint32_t lo, uint32_t hi);

/*
 * Apple's PM4 state-shadow LOAD_* packets (R6xx CP; layout inferred from the Mac kext
 * emitters, see docs/device-notes.md): payload = {addr_lo, addr_hi, (reg_offset, ndw)*}.
 * ndw dwords are read from the memory image at addr + reg_offset*4 (the image mirrors the
 * register block) and written to block_base + reg_offset*4 like SET_* packets do.
 */
static const uint32_t cp_load_base[8] = {
    R6_PACKET3_SET_CONFIG_REG_OFFSET, R6_PACKET3_SET_CONTEXT_REG_OFFSET,
    R6_PACKET3_SET_ALU_CONST_OFFSET, R6_PACKET3_SET_BOOL_CONST_OFFSET,
    R6_PACKET3_SET_LOOP_CONST_OFFSET, R6_PACKET3_SET_RESOURCE_OFFSET,
    R6_PACKET3_SET_SAMPLER_OFFSET, R6_PACKET3_SET_CTL_CONST_OFFSET,
};
static const char *const cp_load_name[8] = {
    "LOAD_CONFIG_REG", "LOAD_CONTEXT_REG", "LOAD_ALU_CONST", "LOAD_BOOL_CONST",
    "LOAD_LOOP_CONST", "LOAD_RESOURCE", "LOAD_SAMPLER", "LOAD_CTL_CONST",
};

/* debug (R600_SHADOWCHECK): host copy of every dword we mirrored into a context image, to detect images
 * that something else (CPU, renderer write-back, DMA) modified before a LOAD_* restores them */
#define SHADOW_IMGS 4
static uint32_t shadow_ref[8][SHADOW_IMGS][0x4000];
static uint8_t shadow_ref_valid[8][SHADOW_IMGS][0x4000];
static uint64_t shadow_ref_base[8][SHADOW_IMGS];
static bool shadow_check_init, shadow_check_on;

static int shadow_slot(int blk, uint64_t imgbase, bool create)
{
    static unsigned rr;

    for (int i = 0; i < SHADOW_IMGS; i++) {
        if (shadow_ref_base[blk][i] == imgbase) {
            return i;
        }
    }
    if (!create) {
        return -1;
    }
    for (int i = 0; i < SHADOW_IMGS; i++) {
        if (!shadow_ref_base[blk][i]) {
            shadow_ref_base[blk][i] = imgbase;
            return i;
        }
    }
    {
        int i = rr++ % SHADOW_IMGS;

        shadow_ref_base[blk][i] = imgbase;
        memset(shadow_ref_valid[blk][i], 0, sizeof(shadow_ref_valid[blk][i]));
        return i;
    }
}

static void shadow_ref_set(int blk, uint64_t imgbase, uint32_t idx, const uint32_t *v, uint32_t n)
{
    int sl;

    if (!shadow_check_init) {
        shadow_check_init = true;
        shadow_check_on = getenv("R600_SHADOWCHECK");
    }
    if (!shadow_check_on) {
        return;
    }
    sl = shadow_slot(blk, imgbase, true);
    for (uint32_t i = 0; i < n && idx + i < 0x4000; i++) {
        shadow_ref[blk][sl][idx + i] = v[i];
        shadow_ref_valid[blk][sl][idx + i] = 1;
    }
}

static void shadow_ref_check(int blk, uint64_t imgbase, uint32_t idx, const uint32_t *v, uint32_t n)
{
    static unsigned bad, total, calls, noref;
    int sl;

    if (!shadow_check_on) {
        return;
    }
    sl = shadow_slot(blk, imgbase, false);
    if (sl < 0) {
        if (noref++ < 30) {
            qemu_log("r600: SHADOWCHECK block %d LOAD from never-mirrored image 0x%" PRIx64 " (first use of that context image)\n", blk, imgbase);
        }
        return;
    }
    if (calls++ < 10) {
        qemu_log("r600: SHADOWCHECK block %d image 0x%" PRIx64 " idx 0x%x n=%u (%u bad / %u checked so far)\n", blk, imgbase, idx, n, bad, total);
    }
    for (uint32_t i = 0; i < n && idx + i < 0x4000; i++) {
        if (shadow_ref_valid[blk][sl][idx + i]) {
            total++;
            if (shadow_ref[blk][sl][idx + i] != v[i] && bad++ < 200) {
                qemu_log("r600: SHADOWCHECK block %d reg dword 0x%x (image 0x%" PRIx64 "): mirrored 0x%08x but image now holds 0x%08x (%u bad / %u checked)\n",
                         blk, idx + i, imgbase, shadow_ref[blk][sl][idx + i], v[i], bad, total);
            }
        }
    }
}

static void cp_log_pkt(R600State *s, const char *name, uint32_t op,
                       const uint32_t *p, uint32_t cnt, const uint32_t *data)
{
    static int budget = 80;

    if (!(s->debug & R600_DBG_CP) || budget <= 0) {
        return;
    }
    budget--;
    qemu_log("r600: PM4 %s (0x%x) %u dw:", name, op, cnt);
    for (uint32_t i = 0; i < cnt && i < 12; i++) {
        qemu_log(" %08x", p[i]);
    }
    if (data) {
        qemu_log(" | data0 %08x %08x %08x %08x", data[0], data[1], data[2], data[3]);
    }
    qemu_log("\n");
}

static void cp_load_regs(CpExec *x, uint32_t op, const uint32_t *p, uint32_t cnt)
{
    R600State *s = x->s;
    uint32_t blk = op - 0x60, base = cp_load_base[blk];
    uint64_t addr;

    if (cnt < 4) {
        return;
    }
    if (!s->cp_load_on) {
        if (getenv("R600_REGWATCH")) {
            qemu_log("r600: REGWATCH LOADPKT op 0x%x IGNORED (load_on=0) draw#%" PRIu64 "\n", op, s->draws);
        }
        return;
    }
    addr = gpu64(p[0] & ~3u, p[1] & 0xff);
    if (getenv("R600_REGWATCH")) {
        qemu_log("r600: REGWATCH LOADPKT op 0x%x addr 0x%" PRIx64 " load_on=%d shadow_on=%d ranges:", op, addr, s->cp_load_on, s->cp_shadow_on);
        for (uint32_t k = 2; k + 1 < cnt; k += 2) {
            qemu_log(" (0x%x,%u)", p[k], p[k + 1] & 0xfffff);
        }
        qemu_log(" draw#%" PRIu64 "\n", s->draws);
    }
    cp_src = "LOAD";
    s->cp_shadow_base[blk] = addr;
    s->cp_shadow_valid |= 1u << blk;
    for (uint32_t k = 2; k + 1 < cnt; k += 2) {
        uint32_t off = p[k], n = p[k + 1] & 0xfffff;
        uint32_t buf[64];

        if (n > 0x4000) {
            continue;
        }
        for (uint32_t done = 0; done < n;) {
            uint32_t chunk = MIN(n - done, ARRAY_SIZE(buf));

            if (!r600_gpu_read(s, addr + 4 * (uint64_t)(off + done), buf, chunk * 4)) {
                qemu_log_mask(LOG_GUEST_ERROR, "r600: %s: cannot read image at 0x%" PRIx64
                              "\n", cp_load_name[blk], addr + 4 * (uint64_t)(off + done));
                return;
            }
            if (!done) {
                cp_log_pkt(s, cp_load_name[blk], op, p, cnt, buf);
            }
            for (uint32_t i = 0; i < chunk; i++) {
                buf[i] = le32_to_cpu(buf[i]);
            }
            shadow_ref_check(blk, addr, off + done, buf, chunk);
            cp_set_regs(s, base + 4 * (off + done), buf, chunk, blk == 0);
            done += chunk;
        }
    }
    cp_src = "set";
}

static bool cp_poll_cmp(uint32_t func, uint32_t val, uint32_t ref)
{
    switch (func) {
    case 0: return true;
    case 1: return val < ref;
    case 2: return val <= ref;
    case 3: return val == ref;
    case 4: return val != ref;
    case 5: return val >= ref;
    case 6: return val > ref;
    default: return true;
    }
}

static bool cp_should_abort(CpExec *x)
{
    R600State *s = x->s;

    return x->abort || qatomic_read(&s->gpu_stop) || cp_gen(s) != x->gen;
}

static uint64_t gpu64(uint32_t lo, uint32_t hi)
{
    return ((uint64_t)(hi & 0xff) << 32) | lo;
}

/* ---- PM4 ------------------------------------------------------------------ */

/*
 * CP_DMA {src_lo, src_hi[7:0] | CP_SYNC<<31, dst_lo, dst_hi[7:0], command}.
 * command[20:0] = byte count, SAS/DAS (26/27): source/destination address is a REGISTER (byte offset)
 * instead of memory, SAIC/DAIC (28/29): do not increment the source/destination address after each dword.
 * Apple's blitter fills memory with `ONE_REG_WRITE value -> SCRATCH_REG7; CP_DMA(SAS|SAIC) reg -> dst`
 * (R600BltDevice::WriteCpDmaClear), and WriteCpDmaRegs moves data between memory and registers.
 * The transfer is performed synchronously, so CP_SYNC / RAW_WAIT need no extra work.
 */
static void cp_dma(R600State *s, const uint32_t *p)
{
    uint32_t cmd = p[4], size = cmd & 0x1fffff;
    bool sas = cmd & R6_PACKET3_CP_DMA_CMD_SAS, das = cmd & R6_PACKET3_CP_DMA_CMD_DAS;
    bool saic = cmd & R6_PACKET3_CP_DMA_CMD_SAIC, daic = cmd & R6_PACKET3_CP_DMA_CMD_DAIC;
    uint64_t src = sas ? (p[0] & ~3u) : gpu64(p[0], p[1]);
    uint64_t dst = das ? (p[2] & ~3u) : gpu64(p[2], p[3]);

    if (!size) {
        return;
    }
    R600_DPRINTF(s, R600_DBG_DMA, "CP_DMA %s0x%" PRIx64 " -> %s0x%" PRIx64 " %u bytes cmd 0x%08x\n", sas ? "reg " : "", src,
                 das ? "reg " : "", dst, size, cmd);
    r600_draw_flush(s);
    if (!sas && !das && !saic && !daic) {           /* plain memory -> memory copy */
        r600_draw_sync_range(s, src, size);         /* GPU-rendered VRAM must be in memory before we copy it */
        if (!r600_gpu_copy(s, dst, src, size)) {
            qemu_log_mask(LOG_GUEST_ERROR, "r600: CP_DMA copy 0x%" PRIx64 " -> 0x%" PRIx64 " (%u) failed\n",
                          src, dst, size);
        }
        return;
    }
    if (sas && saic && !das) {                      /* fill: replicate one register value */
        uint32_t v = r600_reg_read(s, (uint32_t)src);
        uint32_t chunk[4096];
        uint64_t d = dst;
        uint32_t left = size;

        for (uint32_t i = 0; i < 4096; i++) {
            chunk[i] = cpu_to_le32(v);
        }
        while (left) {
            uint32_t n = MIN(left, sizeof(chunk));

            if (!r600_gpu_write(s, d, chunk, n)) {
                qemu_log_mask(LOG_GUEST_ERROR, "r600: CP_DMA fill 0x%" PRIx64 " (%u) failed\n", d, n);
                return;
            }
            d += n;
            left -= n;
        }
        return;
    }
    /* general case: dword by dword (the tail < 4 bytes only moves its low bytes) */
    if (!sas) {
        r600_draw_sync_range(s, src, saic ? 4 : size);
    }
    for (uint32_t off = 0; off < size; off += 4) {
        uint32_t n = MIN(4u, size - off), v = 0;

        if (sas) {
            v = r600_reg_read(s, (uint32_t)src);
        } else {
            uint32_t m = 0;

            if (!r600_gpu_read(s, src, &m, n)) {
                return;
            }
            v = le32_to_cpu(m);
        }
        if (!saic) {
            src += 4;
        }
        if (das) {
            r600_reg_write_cp(s, (uint32_t)dst, v);
        } else {
            uint32_t m = cpu_to_le32(v);

            if (!r600_gpu_write(s, dst, &m, n)) {
                return;
            }
        }
        if (!daic) {
            dst += 4;
        }
    }
}

static void cp_exec_dwords(CpExec *x, const uint32_t *d, uint32_t n);
static bool return_all_masks;       /* R600_PREDEXEC_ALL: execute every PRED_EXEC block */

static void cp_run_ib(CpExec *x, uint64_t addr, uint32_t ndw)
{
    R600State *s = x->s;
    uint32_t *buf;

    if (x->depth >= CP_MAX_IB_DEPTH || ndw > CP_MAX_IB_DWORDS) {
        qemu_log_mask(LOG_GUEST_ERROR, "r600: bad IB depth=%d size=%u\n",
                      x->depth, ndw);
        return;
    }
    buf = g_try_malloc(ndw * 4 + 4);
    if (!buf) {
        return;
    }
    if (r600_gpu_read(s, addr, buf, ndw * 4)) {
        for (uint32_t i = 0; i < ndw; i++) {
            buf[i] = le32_to_cpu(buf[i]);
        }
        R600_DPRINTF(s, R600_DBG_CP, "IB 0x%" PRIx64 " %u dw\n", addr, ndw);
        x->depth++;
        cp_exec_dwords(x, buf, ndw);
        x->depth--;
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "r600: cannot read IB at 0x%" PRIx64 "\n", addr);
    }
    g_free(buf);
}

static void cp_wait_reg_mem(CpExec *x, const uint32_t *p, uint32_t cnt)
{
    R600State *s = x->s;
    uint32_t func = p[0] & 7;
    bool mem = p[0] & 0x10;
    uint32_t ref = p[3], mask = p[4];
    uint64_t addr = gpu64(p[1] & ~3u, p[2]);

    if (cnt < 6) {
        return;
    }
    for (;;) {
        uint32_t val = 0;

        if (mem) {
            r600_gpu_read32(s, addr, &val);
        } else {
            val = r600_reg_read(s, p[1] & 0x3fffc);
        }
        if (cp_poll_cmp(func, val & mask, ref)) {
            return;
        }
        if (cp_should_abort(x)) {
            return;
        }
        g_usleep(50);
    }
}

/*
 * STRMOUT_BUFFER_UPDATE {control, dst_lo, dst_hi, src_lo/offset, src_hi}: set the buffer's
 * write offset (dwords) from the packet / memory, optionally store the current offset
 * (the "filled size") to memory.
 */
static void cp_strmout_update(R600State *s, const uint32_t *p, uint32_t cnt)
{
    uint32_t ctl, buf, src, offreg;

    if (cnt < 5) {
        return;
    }
    ctl = p[0];
    buf = (ctl >> 8) & 3;
    src = (ctl >> 1) & 3;
    offreg = 0x28ad0 + 16 * buf + 12;       /* VGT_STRMOUT_BUFFER_OFFSET_n */
    r600_draw_flush(s);
    if (ctl & 1) {
        r600_gpu_write32(s, gpu64(p[1], p[2]), r600_rd(s, offreg));
    }
    switch (src) {
    case 0:
        r600_wr(s, offreg, p[3]);
        break;
    case 2: {
        uint32_t v;

        if (r600_gpu_read32(s, gpu64(p[3], p[4]), &v)) {
            r600_wr(s, offreg, v);
        }
        break;
    }
    default:
        break;
    }
    R600_DPRINTF(s, R600_DBG_CP, "STRMOUT_BUFFER_UPDATE buf=%u ctl=0x%x off=%u\n", buf, ctl,
                 r600_rd(s, offreg));
}

/*
 * SET_PREDICATION {addr_lo, addr_hi | flags}: flags: PRED_OP bits 18:16 (0 clear, 1 ZPASS,
 * 2 PRIMCOUNT), DRAW_VISIBLE bit 8, CONTINUE bit 31.  ZPASS reads the per-backend
 * {begin, end} u64 pairs written by ZPASS_DONE.  Without renderer occlusion counts
 * everything stays visible.
 */
static void cp_set_predication(R600State *s, const uint32_t *p, uint32_t cnt)
{
    uint32_t op;
    bool want_visible, visible = true;

    if (cnt < 2) {
        return;
    }
    op = (p[1] >> 16) & 7;
    s->st_predicate_set++;
    want_visible = (p[1] >> 8) & 1;
    if (op == 0) {
        s->cp_pred_skip = false;
        return;
    }
    if (op == 3) {              /* BOOL64: visible if the 64-bit value at addr is non-zero */
        uint64_t v;

        if (r600_gpu_read(s, gpu64(p[0], p[1] & 0xff), &v, 8)) {
            visible = le64_to_cpu(v) != 0;
        }
    }
    if (op == 1 && s->occlusion_valid) {
        uint64_t sum = 0, addr = gpu64(p[0], p[1] & 0xff);
        uint64_t v[8];

        if (r600_gpu_read(s, addr, v, sizeof(v))) {
            for (int i = 0; i < 4; i++) {
                uint64_t b = le64_to_cpu(v[2 * i]), e = le64_to_cpu(v[2 * i + 1]);

                if ((b & e) >> 63) {
                    sum += (e & ~(1ULL << 63)) - (b & ~(1ULL << 63));
                }
            }
            visible = sum != 0;
        }
    }
    s->cp_pred_skip = visible != want_visible;
}

static void cp_event_write(CpExec *x, const uint32_t *p, uint32_t cnt)
{
    R600State *s = x->s;
    uint32_t ev = p[0] & 0x3f;

    if (ev == 0x16 || ev == 0x14) {
        r600_draw_flush_event(s);
    }
    if (cnt >= 3) {
        uint64_t addr = gpu64(p[1] & ~7u, p[2]);

        R600_DPRINTF(s, R600_DBG_CP, "EVENT_WRITE ev=0x%x idx=%u addr=0x%" PRIx64 "\n", ev, (p[0] >> 8) & 0xf, addr);
        switch (ev) {
        case 0x1e: /* SAMPLE_PIPELINESTAT: 11 x u64 */
            for (int i = 0; i < 11; i++) {
                r600_gpu_write64(s, addr + 8 * i, s->pstat[i]);
            }
            break;
        case 0x20: /* SAMPLE_STREAMOUTSTATS: { PrimitiveStorageNeeded, NumPrimitivesWritten } */
            r600_gpu_write64(s, addr, s->so_generated);
            r600_gpu_write64(s, addr + 8, s->so_written);
            break;
        case 0x15: /* ZPASS_DONE: per-backend {begin,end} u64 pairs; bit 63 = valid */
        {
            uint64_t samples = 0;
            r600vk *rv = r600_rv_get(s);

            if (rv) {
                r600_draw_flush(s);
                qemu_mutex_lock(&s->rv_lock);
                if (!s->occlusion_valid) {
                    r600vk_set_occlusion(rv, true);
                    s->occlusion_valid = true;
                }
                samples = r600vk_samples_passed(rv);
                qemu_mutex_unlock(&s->rv_lock);
            }
            for (int i = 0; i < 4; i++) {
                r600_gpu_write64(s, addr + 16 * i, (1ULL << 63) | (i ? 0 : samples));
            }
            break;
        }
        default:
            break;
        }
    }
}

static void cp_event_write_eop(CpExec *x, const uint32_t *p, uint32_t cnt)
{
    R600State *s = x->s;
    R600FenceOp op = { .irq = false };
    uint32_t data_sel, int_sel;

    if (cnt < 5) {
        return;
    }
    op.addr = gpu64(p[1] & ~3u, p[2]);
    data_sel = p[2] >> 29;
    int_sel = (p[2] >> 24) & 3;
    switch (data_sel) {
    case 1:
        op.kind = R600_FENCE_MEM;
        op.nbytes = 4;
        op.value = p[3];
        break;
    case 2:
        op.kind = R600_FENCE_MEM;
        op.nbytes = 8;
        op.value = ((uint64_t)p[4] << 32) | p[3];
        break;
    case 3:
        op.kind = R600_FENCE_TIMESTAMP;
        break;
    default:
        op.kind = 0;
        break;
    }
    op.irq = int_sel != 0;
    R600_DPRINTF(s, R600_DBG_CP, "EOP ev=0x%x addr=0x%" PRIx64 " dsel=%u isel=%u data=0x%x\n",
                 p[0] & 0x3f, op.addr, data_sel, int_sel, p[3]);
    if (op.kind || op.irq) {
        r600_fence_post(s, &op);
    }
}

static void cp_exec_pkt3_inner(CpExec *x, uint32_t op, const uint32_t *p, uint32_t cnt);
uint64_t r600_prof_op_ns[256], r600_prof_op_n[256];

static void cp_exec_pkt3(CpExec *x, uint32_t op, const uint32_t *p, uint32_t cnt)
{
    static int prof = -1;
    int64_t t0;

    if (prof < 0) {
        prof = getenv("R600_PROF") != NULL;
    }
    if (!prof) {
        cp_exec_pkt3_inner(x, op, p, cnt);
        return;
    }
    t0 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    cp_exec_pkt3_inner(x, op, p, cnt);
    r600_prof_op_ns[op & 255] += qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - t0;
    r600_prof_op_n[op & 255]++;
}

static void cp_exec_pkt3_inner(CpExec *x, uint32_t op, const uint32_t *p,
                               uint32_t cnt)
{
    R600State *s = x->s;

    r600_cur_op = op;
    if (getenv("R600_OPLOG")) {
        static uint64_t ocnt[256];

        ocnt[op & 255]++;
        if (op != R6_PACKET3_SET_CONTEXT_REG && op != R6_PACKET3_SET_RESOURCE && (op < 0x60 || op > 0x67) && op != R6_PACKET3_SET_ALU_CONST &&
            op != R6_PACKET3_SET_SAMPLER && op != R6_PACKET3_SET_CONFIG_REG && op != R6_PACKET3_SET_CTL_CONST && op != R6_PACKET3_SET_LOOP_CONST &&
            op != R6_PACKET3_SET_BOOL_CONST && op != R6_PACKET3_CONTEXT_CONTROL && op != R6_PACKET3_NOP && op != R6_PACKET3_PRED_EXEC) {
            qemu_log("r600: OPLOG op 0x%02x cnt %u p0=%08x p1=%08x p2=%08x p3=%08x draw#%" PRIu64 " #%" PRIu64 "\n", op, cnt, cnt > 0 ? p[0] : 0, cnt > 1 ? p[1] : 0,
                     cnt > 2 ? p[2] : 0, cnt > 3 ? p[3] : 0, s->draws, ocnt[op & 255]);
        }
    }
    switch (op) {
    case R6_PACKET3_CONTEXT_CONTROL:
        cp_log_pkt(s, "CONTEXT_CONTROL", op, p, cnt, NULL);
        if (getenv("R600_REGWATCH")) {
            qemu_log("r600: REGWATCH CONTEXT_CONTROL %08x %08x (cnt %u) draw#%" PRIu64 "\n", p[0], cnt > 1 ? p[1] : 0, cnt, s->draws);
        }
        if (cnt >= 2) {
            /* {load control, shadow control}: bit 31 = enable, low bits select blocks */
            s->cp_load_on = (p[0] & 0x80000000u) && (p[0] & 0xff);
            s->cp_shadow_on = (p[1] & 0x80000000u) && (p[1] & 0xff);
        }
        break;
    case 0x60: case 0x61: case 0x62: case 0x63:
    case 0x64: case 0x65: case 0x66: case 0x67:
        cp_load_regs(x, op, p, cnt);
        break;
    case R6_PACKET3_NOP:
    case R6_PACKET3_ME_INITIALIZE:
    case R6_PACKET3_PFP_SYNC_ME:
    case R6_PACKET3_START_3D_CMDBUF:
    case R6_PACKET3_MEM_SEMAPHORE:
    case R6_PACKET3_STRMOUT_BASE_UPDATE:
    case R6_PACKET3_SURFACE_BASE_UPDATE:
    case R6_PACKET3_MPEG_INDEX:
        break;
    case R6_PACKET3_SET_PREDICATION:
        cp_set_predication(s, p, cnt);
        break;
    case R6_PACKET3_PRED_EXEC:
        /* {EXEC_COUNT[13:0] dwords governed, DEVICE_SELECT[31:24] GPU mask}: single GPU = bit 0;
         * a mask without it skips the following EXEC_COUNT dwords (mask 0 = unspecified: run) */
        if (cnt >= 1) {
            uint32_t mask = p[0] >> 24, n = p[0] & 0x3fff;

            s->st_predexec[mask]++;
            {
                static int budget = 80;
                static bool all, all_init;

                if (!all_init) {
                    all_init = true;
                    all = getenv("R600_PREDEXEC_ALL");
                }
                if (all) {
                    return_all_masks = true;
                }
                if (getenv("R600_PREDLOG") && budget > 0 && x->left) {
                    uint32_t k = 0, m = MIN(n, x->left);

                    budget--;
                    qemu_log("r600: PRED_EXEC mask=%02x count=%u:", mask, n);
                    while (k < m && k < 40) {
                        uint32_t hh = x->next[k];

                        if (PKT_TYPE(hh) == 3) {
                            qemu_log(" [op%02x/%u", PKT3_OP(hh), PKT_COUNT(hh) + 1);
                            if (PKT_COUNT(hh) >= 1 && k + 2 < m) {
                                qemu_log(" %x", x->next[k + 1]);
                            }
                            qemu_log("]");
                            k += PKT_COUNT(hh) + 2;
                        } else if (PKT_TYPE(hh) == 0) {
                            qemu_log(" [reg%05x/%u]", (hh & 0x7fff) << 2, PKT_COUNT(hh) + 1);
                            k += PKT_COUNT(hh) + 2;
                        } else {
                            k++;
                        }
                    }
                    qemu_log("\n");
                }
            }
            if (getenv("R600_REGWATCH") && x->left) {
                uint32_t k = 0, m = MIN(n, x->left), ndraw = 0, nvte = 0, nset = 0;

                while (k < m) {
                    uint32_t hh = x->next[k];

                    if (PKT_TYPE(hh) == 3) {
                        uint32_t o = PKT3_OP(hh);

                        if (o == 0x2d || o == 0x2e || o == 0x27 || o == 0x2a || o == 0x2b) {
                            ndraw++;
                        }
                        if (o == R6_PACKET3_SET_CONTEXT_REG && k + 1 < m) {
                            uint32_t r0 = 0x28000 + (x->next[k + 1] << 2), nn = PKT_COUNT(hh);

                            nset++;
                            if (r0 <= 0x28818 && 0x28818 < r0 + 4 * nn) {
                                nvte++;
                            }
                        }
                        k += PKT_COUNT(hh) + 2;
                    } else if (PKT_TYPE(hh) == 0) {
                        k += PKT_COUNT(hh) + 2;
                    } else {
                        k++;
                    }
                }
                qemu_log("r600: REGWATCH PRED_EXEC mask=%02x count=%u %s: draws=%u setctx=%u setVTE=%u draw#%" PRIu64 "\n", mask, n,
                         (mask && !(mask & 1) && !return_all_masks) ? "SKIPPED" : "executed", ndraw, nset, nvte, s->draws);
            }
            if (mask && !(mask & 1) && !return_all_masks) {
                x->skip = n;
            }
        }
        break;
    case R6_PACKET3_STRMOUT_BUFFER_UPDATE:
        cp_strmout_update(s, p, cnt);
        break;
    case R6_PACKET3_INDIRECT_BUFFER:
    case R6_PACKET3_INDIRECT_BUFFER_MP:
    case 0x3f:      /* R7xx-style INDIRECT_BUFFER (Mac Lion): same {addr_lo, addr_hi, size} body */
        if (cnt >= 3) {
            cp_run_ib(x, gpu64(p[0] & ~3u, p[1]), p[2] & 0xfffff);
        }
        break;
    case R6_PACKET3_SET_CONFIG_REG:
        if (cnt >= 2) {
            uint32_t reg = R6_PACKET3_SET_CONFIG_REG_OFFSET + (p[0] << 2);

            if (reg >= R6_PACKET3_SET_CONFIG_REG_OFFSET &&
                reg < R6_PACKET3_SET_CONFIG_REG_END) {
                cp_set_regs(s, reg, p + 1, cnt - 1, true);
            }
        }
        break;
    case R6_PACKET3_SET_CONTEXT_REG:
    case R6_PACKET3_SET_ALU_CONST:
    case R6_PACKET3_SET_BOOL_CONST:
    case R6_PACKET3_SET_LOOP_CONST:
    case R6_PACKET3_SET_RESOURCE:
    case R6_PACKET3_SET_SAMPLER:
    case R6_PACKET3_SET_CTL_CONST:
        if (cnt >= 2) {
            static const struct { uint32_t op, base, end; } t[] = {
                { R6_PACKET3_SET_CONTEXT_REG, R6_PACKET3_SET_CONTEXT_REG_OFFSET, R6_PACKET3_SET_CONTEXT_REG_END },
                { R6_PACKET3_SET_ALU_CONST, R6_PACKET3_SET_ALU_CONST_OFFSET, R6_PACKET3_SET_ALU_CONST_END },
                { R6_PACKET3_SET_BOOL_CONST, R6_PACKET3_SET_BOOL_CONST_OFFSET, R6_PACKET3_SET_BOOL_CONST_END },
                { R6_PACKET3_SET_LOOP_CONST, R6_PACKET3_SET_LOOP_CONST_OFFSET, R6_PACKET3_SET_LOOP_CONST_END },
                { R6_PACKET3_SET_RESOURCE, R6_PACKET3_SET_RESOURCE_OFFSET, R6_PACKET3_SET_RESOURCE_END },
                { R6_PACKET3_SET_SAMPLER, R6_PACKET3_SET_SAMPLER_OFFSET, R6_PACKET3_SET_SAMPLER_END },
                { R6_PACKET3_SET_CTL_CONST, R6_PACKET3_SET_CTL_CONST_OFFSET, R6_PACKET3_SET_CTL_CONST_END },
            };

            for (int i = 0; i < ARRAY_SIZE(t); i++) {
                if (t[i].op == op) {
                    uint32_t reg = t[i].base + (p[0] << 2);

                    if (reg >= t[i].base && reg + 4 * (cnt - 1) <= t[i].end) {
                        cp_set_regs(s, reg, p + 1, cnt - 1, false);
                    } else {
                        qemu_log_mask(LOG_GUEST_ERROR,
                                      "r600: PM4 op 0x%x register 0x%x out of range\n",
                                      op, reg);
                    }
                }
            }
        }
        break;
    case R6_PACKET3_ONE_REG_WRITE:
        if (cnt >= 2) {
            r600_reg_write_cp(s, (p[0] & 0xffff) << 2, p[1]);
        }
        break;
    case R6_PACKET3_REG_RMW:
        if (cnt >= 3) {
            /* dst reg = (dst & p[1]) | p[2] when both are immediates */
            uint32_t reg = (p[0] & 0xffff) << 2;
            uint32_t v = r600_reg_read(s, reg);

            r600_reg_write_cp(s, reg, (v & ~p[1]) | p[2]);
        }
        break;
    case R6_PACKET3_COND_EXEC:
        if (cnt >= 4) {
            uint32_t v = 0;

            r600_gpu_read32(s, gpu64(p[0] & ~3u, p[1]), &v);
            if (v == 0) {
                x->skip = p[2];
            }
        }
        break;
    case R6_PACKET3_WAIT_REG_MEM:
        cp_wait_reg_mem(x, p, cnt);
        break;
    case R6_PACKET3_MEM_WRITE:
        if (cnt >= 4) {
            R600FenceOp op = { .kind = R600_FENCE_MEM };

            op.addr = gpu64(p[0] & ~3u, p[1]);
            if (getenv("R600_REGWATCH")) {
                qemu_log("r600: REGWATCH MEM_WRITE addr 0x%" PRIx64 " sel18=%d data=%08x %08x draw#%" PRIu64 "\n", op.addr, !!(p[1] & (1u << 18)), p[2], p[3], s->draws);
            }
            if (p[1] & (1u << 18)) {
                op.nbytes = 4;
                op.value = p[2];
            } else {
                op.nbytes = 8;
                op.value = ((uint64_t)p[3] << 32) | p[2];
            }
            r600_fence_post(s, &op);
        }
        break;
    case R6_PACKET3_COPY_DW:
        if (cnt >= 5) {
            uint32_t v = 0;

            if (p[0] & 1) {
                r600_gpu_read32(s, gpu64(p[1], p[2]), &v);
            } else {
                v = r600_reg_read(s, p[1] << 2);
            }
            if (p[0] & 2) {
                r600_gpu_write32(s, gpu64(p[3], p[4]), v);
            } else {
                r600_reg_write_cp(s, p[3] << 2, v);
            }
        }
        break;
    case R6_PACKET3_COND_WRITE:
        if (cnt >= 9) {
            /* ordinal2: function[2:0], poll_space[4], write_space[8]; */
            uint32_t v = 0;
            uint32_t func = p[0] & 7;

            if (p[0] & 0x10) {
                r600_gpu_read32(s, gpu64(p[1], p[2]), &v);
            } else {
                v = r600_reg_read(s, p[1]);
            }
            if (cp_poll_cmp(func, v & p[4], p[3])) {
                if (p[0] & 0x100) {
                    r600_gpu_write32(s, gpu64(p[5], p[6]), p[7]);
                } else {
                    r600_reg_write_cp(s, p[5], p[7]);
                }
            }
        }
        break;
    case R6_PACKET3_SURFACE_SYNC:
        r600_draw_flush_fence(s);
        break;
    case R6_PACKET3_CP_DMA:
        if (cnt >= 5) {
            cp_dma(s, p);
        }
        break;
    case R6_PACKET3_EVENT_WRITE:
        cp_event_write(x, p, cnt);
        break;
    case R6_PACKET3_EVENT_WRITE_EOP:
        cp_event_write_eop(x, p, cnt);
        break;
    case R6_PACKET3_INDEX_TYPE:
    case R6_PACKET3_NUM_INSTANCES:
    case R6_PACKET3_DRAW_INDEX:
    case R6_PACKET3_DRAW_INDEX_2:
    case R6_PACKET3_DRAW_INDEX_AUTO:
    case R6_PACKET3_DRAW_INDEX_IMMD:
    case R6_PACKET3_DRAW_INDEX_IMMD_BE:
        if (x->pred) {
            s->st_pred_draws++;
        }
        if (!(x->pred && s->cp_pred_skip)) {
            r600_draw_submit(s, op, p, cnt);
        } else if (getenv("R600_OPLOG")) {
            qemu_log("r600: OPLOG DRAW SKIPPED by SET_PREDICATION op 0x%02x draw#%" PRIu64 "\n", op, s->draws);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "r600: unhandled PM4 opcode 0x%02x (%u dw)\n",
                      op, cnt);
        break;
    }
}

/* Execute a linear buffer of PM4 dwords. */
static void cp_exec_dwords(CpExec *x, const uint32_t *d, uint32_t n)
{
    R600State *s = x->s;
    uint32_t i = 0;

    while (i < n && !cp_should_abort(x)) {
        uint32_t h = d[i];
        uint32_t cnt;

        if (x->skip) {
            x->skip--;
            i++;
            continue;
        }
        switch (PKT_TYPE(h)) {
        case 0:
            cnt = PKT_COUNT(h) + 1;
            if (i + 1 + cnt > n) {
                return;
            }
            {
                uint32_t base = (h & 0x7fff) << 2;
                bool one = h & (1u << 15);

                for (uint32_t k = 0; k < cnt; k++) {
                    uint32_t reg = one ? base : base + 4 * k;

                    if (reg >= R6_SCRATCH_REG0 && reg <= R6_SCRATCH_REG7) {
                        /* register fences (Mac X2000): ordered like EOP fences */
                        R600FenceOp op = { .kind = R600_FENCE_REG, .reg = reg,
                                           .value = d[i + 1 + k] };

                        r600_fence_post(s, &op);
                    } else {
                        r600_reg_write_cp(s, reg, d[i + 1 + k]);
                    }
                }
            }
            i += cnt + 1;
            break;
        case 2:
            i++;
            break;
        case 3:
            cnt = PKT_COUNT(h) + 1;
            if (i + 1 + cnt > n) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "r600: truncated PM4 type-3 packet 0x%08x\n", h);
                return;
            }
            R600_DPRINTF(s, R600_DBG_CP, "PKT3 op=0x%02x cnt=%u\n",
                         PKT3_OP(h), cnt);
            x->pred = h & 1;                /* PREDICATE bit: honour SET_PREDICATION */
            x->next = d + i + 1 + cnt;
            x->left = n - (i + 1 + cnt);
            cp_exec_pkt3(x, PKT3_OP(h), d + i + 1, cnt);
            i += cnt + 1;
            break;
        default:
            qemu_log_mask(LOG_GUEST_ERROR,
                          "r600: invalid PM4 type-1 packet 0x%08x\n", h);
            i++;
            break;
        }
    }
}

/* Process everything between RPTR and WPTR of the GFX ring. */
/* GUI idle interrupts: IH source 233 on context busy / empty transitions (CP_INT_CNTL 19 / 20) */
static void cp_gui_idle_irq(R600State *s, bool busy)
{
    r600_prof_idle_irq++;
    uint32_t en = busy ? R6_CNTX_BUSY_INT_ENABLE : R6_CNTX_EMPTY_INT_ENABLE;

    if (r600_rd(s, R6_CP_INT_CNTL) & en) {
        r600_wr(s, R6_CP_INT_STATUS, r600_rd(s, R6_CP_INT_STATUS) | en);
        r600_ih_push(s, R600_IH_SRC_GUI_IDLE, 0, 0);
    }
}

uint64_t r600_prof_ff[4];
uint64_t r600_prof_flush_n, r600_prof_flush_ns, r600_prof_dirty_ns, r600_prof_draw_ns, r600_prof_draw_n, r600_prof_fsweep_ns, r600_prof_fwait_ns;
uint32_t r600_prof_idle_irq, r600_prof_irq, r600_prof_fence;

static void cp_run_ring(R600State *s)
{
    bool did_work = false;

    r600_hdp_sync_to_vram(s);       /* CPU-written HDP surface rows -> tiled VRAM */
    for (;;) {
        uint32_t gen = cp_gen(s);
        uint32_t size = cp_ring_dwords(s), mask = size - 1;
        uint32_t rptr = qatomic_read(&s->cp_rptr) & mask;
        uint32_t wptr = r600_rd(s, R6_CP_RB_WPTR) & mask;
        uint64_t base = (uint64_t)r600_rd(s, R6_CP_RB_BASE) << 8;
        uint32_t avail = (wptr - rptr) & mask;
        uint32_t *buf;
        CpExec x = { .s = s, .gen = gen };
        uint32_t i = 0;

        if (r600_rd(s, R6_CP_ME_CNTL) & CP_ME_HALT_BIT) {
            return;
        }
        if (!avail) {
            if (did_work) {
                r600_draw_flush(s);         /* the 3D engine is really idle before we say so */
                cp_gui_idle_irq(s, false);
            }
            return;
        }
        if (!did_work) {
            did_work = true;
            cp_gui_idle_irq(s, true);
        }
        buf = g_try_malloc(avail * 4);
        if (!buf) {
            return;
        }
        /* gather (the ring may wrap) */
        {
            uint32_t first = MIN(avail, size - rptr);
            bool ok = r600_gpu_read(s, base + rptr * 4, buf, first * 4);

            if (ok && first < avail) {
                ok = r600_gpu_read(s, base, buf + first, (avail - first) * 4);
            }
            if (!ok) {
                qemu_log_mask(LOG_GUEST_ERROR, "r600: cannot read CP ring at "
                              "0x%" PRIx64 "\n", base);
                g_free(buf);
                return;
            }
        }
        for (uint32_t k = 0; k < avail; k++) {
            buf[k] = le32_to_cpu(buf[k]);
        }

        /* execute packet by packet so RPTR advances */
        while (i < avail && !cp_should_abort(&x)) {
            uint32_t h = buf[i], len;

            switch (PKT_TYPE(h)) {
            case 0:
            case 3:
                len = PKT_COUNT(h) + 2;
                break;
            default:
                len = 1;
                break;
            }
            if (i + len > avail) {
                break;
            }
            cp_exec_dwords(&x, buf + i, len);
            i += len;
            if (x.skip) {
                uint32_t k = MIN(x.skip, avail - i);

                i += k;
                x.skip = 0;
            }
            cp_set_rptr(s, gen, (rptr + i) & mask);
            if ((i & 0xff) == 0) {
                cp_writeback_rptr(s);
            }
        }
        g_free(buf);
        cp_writeback_rptr(s);
        if (cp_should_abort(&x) || i < avail) {
            return;
        }
    }
}

/* ---- DMA engine ----------------------------------------------------------- */

#define DMA_RB_ENABLE_BIT     (1u << 0)
#define DMA_RPTR_WB_ENABLE    (1u << 12)

static uint32_t dma_ring_bytes(R600State *s)
{
    return 4u << ((r600_rd(s, R6_DMA_RB_CNTL) >> 1) & 0x3f);
}

typedef struct DmaExec {
    R600State *s;
    int depth;
} DmaExec;

static void dma_exec(DmaExec *x, const uint32_t *d, uint32_t n);

static void dma_run_ib(DmaExec *x, uint64_t addr, uint32_t ndw)
{
    uint32_t *buf;

    if (x->depth >= 2 || ndw > CP_MAX_IB_DWORDS) {
        return;
    }
    buf = g_try_malloc(ndw * 4 + 4);
    if (!buf) {
        return;
    }
    if (r600_gpu_read(x->s, addr, buf, ndw * 4)) {
        for (uint32_t i = 0; i < ndw; i++) {
            buf[i] = le32_to_cpu(buf[i]);
        }
        x->depth++;
        dma_exec(x, buf, ndw);
        x->depth--;
    }
    g_free(buf);
}

static void dma_exec(DmaExec *x, const uint32_t *d, uint32_t n)
{
    R600State *s = x->s;
    uint32_t i = 0;

    while (i < n) {
        uint32_t h = d[i];
        uint32_t cmd = h >> 28, cnt = h & 0xffff, tiled = (h >> 23) & 1;
        uint32_t len = 1;

        r600_cur_op = 0x1000 | cmd;

        switch (cmd) {
        case R6_DMA_PACKET_WRITE:
            len = 3 + cnt;
            if (i + len > n) {
                return;
            }
            if (!tiled) {
                uint64_t dst = gpu64(d[i + 1] & ~3u, d[i + 2]);

                R600_DPRINTF(s, R600_DBG_DMA, "DMA write 0x%" PRIx64 " %u dw\n",
                             dst, cnt);
                for (uint32_t k = 0; k < cnt; k++) {
                    r600_gpu_write32(s, dst + 4 * k, d[i + 3 + k]);
                }
            } else {
                qemu_log_mask(LOG_UNIMP, "r600: tiled DMA write hdr=0x%08x dst=0x%08x 0x%08x cnt=%u\n", h, d[i + 1], d[i + 2], cnt);
            }
            break;
        case R6_DMA_PACKET_COPY:
            len = 4;
            if (i + len > n) {
                return;
            }
            if (!tiled) {
                uint64_t dst = gpu64(d[i + 1] & ~3u, d[i + 3] >> 16);
                uint64_t src = gpu64(d[i + 2] & ~3u, d[i + 3]);

                R600_DPRINTF(s, R600_DBG_DMA, "DMA copy 0x%" PRIx64 " <- 0x%"
                             PRIx64 " %u dw\n", dst, src, cnt);
                r600_draw_flush(s);
                r600_gpu_copy(s, dst, src, (size_t)cnt * 4);
            } else {
                qemu_log_mask(LOG_UNIMP, "r600: tiled DMA copy hdr=0x%08x %08x %08x %08x\n", h, d[i + 1], d[i + 2], d[i + 3]);
            }
            break;
        case R6_DMA_PACKET_INDIRECT_BUFFER:
            len = 3;
            if (i + len > n) {
                return;
            }
            dma_run_ib(x, gpu64(d[i + 1] & ~0x1fu, d[i + 2]), d[i + 2] >> 16);
            break;
        case R6_DMA_PACKET_SEMAPHORE:
            len = 3;
            break;
        case R6_DMA_PACKET_FENCE:
            len = 4;
            if (i + len > n) {
                return;
            }
            r600_gpu_write32(s, gpu64(d[i + 1] & ~3u, d[i + 2]), d[i + 3]);
            break;
        case R6_DMA_PACKET_TRAP:
            if (r600_rd(s, R6_DMA_CNTL) & R6_TRAP_ENABLE) {
                r600_ih_push(s, R600_IH_SRC_DMA_TRAP, 0, 0);
            }
            break;
        case R6_DMA_PACKET_CONSTANT_FILL:
            len = 4;
            if (i + len > n) {
                return;
            }
            {
                uint64_t dst = gpu64(d[i + 1] & ~3u, d[i + 3] >> 16);
                uint32_t v = d[i + 2];

                for (uint32_t k = 0; k < cnt; k++) {
                    r600_gpu_write32(s, dst + 4 * k, v);
                }
            }
            break;
        case R6_DMA_PACKET_NOP:
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "r600: unhandled DMA packet 0x%08x\n", h);
            break;
        }
        i += len;
    }
}

static void dma_run_ring(R600State *s)
{
    for (;;) {
        uint32_t size = dma_ring_bytes(s), mask = size - 1;
        uint32_t rptr = qatomic_read(&s->dma_rptr) & mask;
        uint32_t wptr = r600_rd(s, R6_DMA_RB_WPTR) & mask;
        uint64_t base = (uint64_t)r600_rd(s, R6_DMA_RB_BASE) << 8;
        uint32_t avail = ((wptr - rptr) & mask) / 4;
        uint32_t *buf;
        DmaExec x = { .s = s };
        uint32_t i = 0;

        if (!(r600_rd(s, R6_DMA_RB_CNTL) & DMA_RB_ENABLE_BIT) || !avail) {
            return;
        }
        buf = g_try_malloc(avail * 4);
        if (!buf) {
            return;
        }
        {
            uint32_t first = MIN(avail * 4, size - rptr);
            bool ok = r600_gpu_read(s, base + rptr, buf, first);

            if (ok && first < avail * 4) {
                ok = r600_gpu_read(s, base, (uint8_t *)buf + first,
                                   avail * 4 - first);
            }
            if (!ok) {
                g_free(buf);
                return;
            }
        }
        for (uint32_t k = 0; k < avail; k++) {
            buf[k] = le32_to_cpu(buf[k]);
        }
        while (i < avail) {
            uint32_t h = buf[i];
            uint32_t cmd = h >> 28, cnt = h & 0xffff, len;

            switch (cmd) {
            case R6_DMA_PACKET_WRITE: len = 3 + cnt; break;
            case R6_DMA_PACKET_COPY: len = 4; break;
            case R6_DMA_PACKET_INDIRECT_BUFFER: len = 3; break;
            case R6_DMA_PACKET_SEMAPHORE: len = 3; break;
            case R6_DMA_PACKET_FENCE: len = 4; break;
            case R6_DMA_PACKET_CONSTANT_FILL: len = 4; break;
            default: len = 1; break;
            }
            if (i + len > avail) {
                break;
            }
            dma_exec(&x, buf + i, len);
            i += len;
        }
        g_free(buf);
        {
            uint32_t newr = (rptr + i * 4) & mask;

            qatomic_set(&s->dma_rptr, newr);
            r600_wr(s, R6_DMA_RB_RPTR, newr);
            if (r600_rd(s, R6_DMA_RB_CNTL) & DMA_RPTR_WB_ENABLE) {
                uint64_t wb = ((uint64_t)(r600_rd(s, R6_DMA_RB_RPTR_ADDR_HI) & 0xff) << 32) |
                              (r600_rd(s, R6_DMA_RB_RPTR_ADDR_LO) & ~3u);

                r600_gpu_write32(s, wb, newr);
            }
        }
        if (i < avail) {
            return;
        }
    }
}

/* ---- thread ----------------------------------------------------------------- */

static void *r600_gpu_thread(void *arg)
{
    R600State *s = arg;

    rcu_register_thread();
    r600_set_cp_thread();
    qemu_mutex_lock(&s->gpu_lock);
    while (!s->gpu_stop) {
        bool cp = s->kick_cp, dma = s->kick_dma;

        if (!cp && !dma) {
            qemu_cond_wait(&s->gpu_cond, &s->gpu_lock);
            continue;
        }
        s->kick_cp = false;
        s->kick_dma = false;
        s->cp_idle = !cp;
        s->gpu_busy = true;
        qemu_mutex_unlock(&s->gpu_lock);
        if (cp) {
            static int prof = -1;
            static int64_t last_print, busy_ns, kicks, draws0;
            int64_t t0;

            if (prof < 0) {
                prof = getenv("R600_PROF") != NULL;
            }
            t0 = prof ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
            cp_run_ring(s);
            if (prof) {
                int64_t t1 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

                busy_ns += t1 - t0;
                kicks++;
                if (!last_print) {
                    last_print = t1;
                    draws0 = s->draws;
                }
                if (t1 - last_print >= 1000000000LL) {
                    qemu_log("r600: PROF 1s: kicks=%" PRId64 " cp_busy=%" PRId64 " ms draws=%" PRId64 " flush_full=%" PRId64 "/%" PRId64 " ms [rv draw %" PRId64 " ms/%" PRId64 " draws, push_dirty %" PRId64 " ms; fence thread: wait %" PRId64 " ms sweep %" PRId64 " ms] gui_idle_irq=%u irq_push=%u fence_ops=%u\n",
                             kicks, busy_ns / 1000000, (int64_t)s->draws - draws0, (int64_t)r600_prof_flush_n, (int64_t)(r600_prof_flush_ns / 1000000), (int64_t)(r600_prof_draw_ns / 1000000), (int64_t)r600_prof_draw_n,
                             (int64_t)(r600_prof_dirty_ns / 1000000), (int64_t)(r600_prof_fwait_ns / 1000000), (int64_t)(r600_prof_fsweep_ns / 1000000),
                             r600_prof_idle_irq, r600_prof_irq, r600_prof_fence);
                    qemu_log("r600: PROF   flush_full: wait_idle %" PRIu64 " ms, sync_gart %" PRIu64 " ms, fence_drain %" PRIu64 " ms, hdp %" PRIu64 " ms\n", r600_prof_ff[0] / 1000000, r600_prof_ff[1] / 1000000, r600_prof_ff[2] / 1000000, r600_prof_ff[3] / 1000000);
                    memset(r600_prof_ff, 0, sizeof(r600_prof_ff));
                    {
                        for (int o = 0; o < 256; o++) {
                            if (r600_prof_op_ns[o] > 20000000ULL) {
                                qemu_log("r600: PROF   op 0x%02x: %" PRIu64 " ms over %" PRIu64 " packets\n", o, r600_prof_op_ns[o] / 1000000, r600_prof_op_n[o]);
                            }
                        }
                        memset(r600_prof_op_ns, 0, sizeof(r600_prof_op_ns));
                        memset(r600_prof_op_n, 0, sizeof(r600_prof_op_n));
                    }
                    last_print = t1; busy_ns = 0; kicks = 0; draws0 = s->draws;
                    r600_prof_dirty_ns = r600_prof_draw_ns = r600_prof_draw_n = r600_prof_fsweep_ns = r600_prof_fwait_ns = 0;
                    r600_prof_flush_n = r600_prof_flush_ns = r600_prof_idle_irq = r600_prof_irq = r600_prof_fence = 0;
                }
            }
        }
        if (dma) {
            dma_run_ring(s);
        }
        qemu_mutex_lock(&s->gpu_lock);
        s->gpu_busy = false;
        qemu_cond_broadcast(&s->gpu_idle_cond);
    }
    qemu_mutex_unlock(&s->gpu_lock);
    rcu_unregister_thread();
    return NULL;
}

void r600_cp_init(R600State *s)
{
    qemu_mutex_init(&s->gpu_lock);
    qemu_cond_init(&s->gpu_cond);
    qemu_cond_init(&s->gpu_idle_cond);
    s->gpu_stop = false;
    qemu_thread_create(&s->gpu_thread, "r600-gpu", r600_gpu_thread, s,
                       QEMU_THREAD_JOINABLE);
    s->gpu_thread_running = true;
    r600_fence_init(s);
}

void r600_cp_exit(R600State *s)
{
    if (!s->gpu_thread_running) {
        return;
    }
    qemu_mutex_lock(&s->gpu_lock);
    s->gpu_stop = true;
    qemu_cond_signal(&s->gpu_cond);
    qemu_mutex_unlock(&s->gpu_lock);
    qemu_thread_join(&s->gpu_thread);
    s->gpu_thread_running = false;
    r600_fence_exit(s);
    qemu_mutex_destroy(&s->gpu_lock);
    qemu_cond_destroy(&s->gpu_cond);
    qemu_cond_destroy(&s->gpu_idle_cond);
}

void r600_cp_reset(R600State *s)
{
    qemu_mutex_lock(&s->gpu_lock);
    cp_bump_gen(s);
    qatomic_set(&s->cp_rptr, 0);
    qatomic_set(&s->dma_rptr, 0);
    s->cp_pred_skip = false;
    s->cp_load_on = true;
    s->cp_shadow_on = false;
    s->cp_shadow_valid = 0;
    qemu_mutex_unlock(&s->gpu_lock);
}

/*
 * Stop the command processors and wait until the GPU thread and the fence queue are idle.
 * With abort the ring being executed is abandoned (soft reset); without it the rings are
 * run to the current WPTR first (used before saving state).  BQL held; the GPU thread never
 * takes it.
 */
void r600_gpu_quiesce(R600State *s, bool abort)
{
    if (!s->gpu_thread_running) {
        return;
    }
    qemu_mutex_lock(&s->gpu_lock);
    if (abort) {
        cp_bump_gen(s);
        s->kick_cp = false;
        s->kick_dma = false;
    }
    {
        int64_t deadline = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 2000;

        while (s->gpu_busy || s->kick_cp || s->kick_dma) {
            qemu_cond_timedwait(&s->gpu_idle_cond, &s->gpu_lock, 100);
            if (!s->gpu_busy && !s->kick_cp && !s->kick_dma) {
                break;
            }
            if (!s->gpu_busy) {
                qemu_cond_signal(&s->gpu_cond);     /* a kick is pending: let it run */
            }
            if (!abort && qemu_clock_get_ms(QEMU_CLOCK_REALTIME) > deadline) {
                /* the ring is stuck (e.g. WAIT_REG_MEM on a stopped CPU): abandon it */
                cp_bump_gen(s);
                abort = true;
            }
        }
    }
    qemu_mutex_unlock(&s->gpu_lock);
    r600_fence_drain(s);
}

void r600_cp_kick(R600State *s)
{
    qemu_mutex_lock(&s->gpu_lock);
    s->kick_cp = true;
    qemu_cond_signal(&s->gpu_cond);
    qemu_mutex_unlock(&s->gpu_lock);
}

void r600_dma_kick(R600State *s)
{
    qemu_mutex_lock(&s->gpu_lock);
    s->kick_dma = true;
    qemu_cond_signal(&s->gpu_cond);
    qemu_mutex_unlock(&s->gpu_lock);
}

/* ---- register hooks (called under BQL from MMIO, or from the GPU thread) ---- */

uint32_t r600_cp_reg_read(R600State *s, uint32_t off)
{
    switch (off) {
    case R6_CP_RB_RPTR:
        return qatomic_read(&s->cp_rptr);
    case R6_DMA_RB_RPTR:
        return qatomic_read(&s->dma_rptr);
    case R6_DMA_STATUS_REG:
        return R6_DMA_IDLE;
    default:
        return r600_rd(s, off);
    }
}

void r600_cp_reg_write(R600State *s, uint32_t off, uint32_t val)
{
    switch (off) {
    case R6_CP_RB_WPTR:
        r600_wr(s, off, val);
        r600_cp_kick(s);
        break;
    case R6_CP_RB_RPTR_WR:
        r600_wr(s, off, val);
        if (r600_rd(s, R6_CP_RB_CNTL) & CP_RB_RPTR_WR_ENA) {
            qemu_mutex_lock(&s->gpu_lock);
            cp_bump_gen(s);
            qatomic_set(&s->cp_rptr, val & (cp_ring_dwords(s) - 1));
            r600_wr(s, R6_CP_RB_RPTR, s->cp_rptr);
            qemu_mutex_unlock(&s->gpu_lock);
        }
        break;
    case R6_CP_RB_CNTL:
        r600_wr(s, off, val);
        break;
    case R6_CP_ME_CNTL:
        r600_wr(s, off, val);
        if (!(val & CP_ME_HALT_BIT)) {
            r600_cp_kick(s);
        }
        break;
    case R6_CP_INT_STATUS:
        /* writing RB_INT_STAT raises the ring interrupt (software fence) */
        if (val & R6_RB_INT_STAT) {
            r600_wr(s, off, r600_rd(s, off) | R6_RB_INT_STAT);
            if (cp_cntl_int_enabled(s, R6_RB_INT_ENABLE)) {
                r600_ih_push(s, R600_IH_SRC_CP_RB, 0, 0);
            }
        }
        if (val & R6_TIME_STAMP_INT_STAT) {
            r600_wr(s, off, r600_rd(s, off) | R6_TIME_STAMP_INT_STAT);
        }
        break;
    case R6_DMA_RB_WPTR:
        r600_wr(s, off, val);
        r600_dma_kick(s);
        break;
    case R6_DMA_RB_RPTR:
        qemu_mutex_lock(&s->gpu_lock);
        qatomic_set(&s->dma_rptr, val & (dma_ring_bytes(s) - 1) & ~3u);
        r600_wr(s, off, s->dma_rptr);
        qemu_mutex_unlock(&s->gpu_lock);
        break;
    case R6_DMA_RB_CNTL:
        r600_wr(s, off, val);
        if (val & DMA_RB_ENABLE_BIT) {
            r600_dma_kick(s);
        }
        break;
    default:
        r600_wr(s, off, val);
        break;
    }
}
