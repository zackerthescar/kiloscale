/*
 * KiloScale R600: memory controller / GART address translation.
 *
 * GPU virtual addresses are resolved to either VRAM offsets or guest
 * physical addresses:
 *   - MC_VM_FB_LOCATION window            -> VRAM
 *   - VM_CONTEXT0 (PCIE GART) range       -> page table walk
 *     (PTE: bit0 valid, bit1 system, bits 12.. address)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "system/dma.h"
#include "hw/pci/pci.h"
#include "qemu/bitops.h"
#include "r600_priv.h"

#define R600_PTE_VALID    (1u << 0)
#define R600_PTE_SYSTEM   (1u << 1)
#define R600_PTE_ADDR_MASK 0x000000fffffff000ULL

uint64_t r600_fb_start(R600State *s)
{
    uint32_t fb = r600_rd(s, R6_MC_VM_FB_LOCATION);

    return (uint64_t)(fb & 0xffff) << 24;
}

/* GPU address in the FB window -> VRAM offset */
bool r600_vram_range(R600State *s, uint64_t gpu_addr, uint64_t *off)
{
    uint32_t fb = r600_rd(s, R6_MC_VM_FB_LOCATION);
    uint64_t start = (uint64_t)(fb & 0xffff) << 24;
    uint64_t end = ((uint64_t)(fb >> 16) << 24) | 0xffffff;

    if (gpu_addr >= start && gpu_addr <= end &&
        gpu_addr - start < s->vram_size) {
        *off = gpu_addr - start;
        return true;
    }
    return false;
}

/*
 * Translate one address. *addr receives a VRAM offset (is_vram) or a guest
 * physical address. The returned range is valid for the rest of the page
 * (GART) or window; callers split transfers at 4 KiB boundaries.
 */
bool r600_mc_xlate(R600State *s, uint64_t gpu_addr, uint64_t *addr,
                   bool *is_vram)
{
    uint64_t off;

    if (r600_vram_range(s, gpu_addr, &off)) {
        *addr = off;
        *is_vram = true;
        return true;
    }

    if (r600_rd(s, R6_VM_CONTEXT0_CNTL) & R6_ENABLE_CONTEXT) {
        /* RV6xx register numbering (Linux r600d.h); the Mac kext programs the
         * RV770-style block (0x153c/0x155c/0x157c) - honour whichever is set */
        uint32_t base_reg = R6_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR;
        uint32_t start_reg = R6_VM_CONTEXT0_PAGE_TABLE_START_ADDR;
        uint32_t end_reg = R6_VM_CONTEXT0_PAGE_TABLE_END_ADDR;
        uint64_t start, end;

        if (r600_rd(s, 0x157c) || r600_rd(s, 0x155c)) {
            base_reg = 0x153c;
            start_reg = 0x155c;
            end_reg = 0x157c;
        }
        start = (uint64_t)r600_rd(s, start_reg) << 12;
        end = ((uint64_t)r600_rd(s, end_reg) << 12) | 0xfff;

        if (gpu_addr >= start && gpu_addr <= end) {
            uint64_t table_gpu = (uint64_t)r600_rd(s, base_reg) << 12;
            uint64_t pte_off, pte;

            if (!r600_vram_range(s, table_gpu + ((gpu_addr - start) >> 12) * 8,
                                 &pte_off) || pte_off + 8 > s->vram_size) {
                return false;
            }
            pte = ldq_le_p(s->vram_ptr + pte_off);
            if (!(pte & R600_PTE_VALID)) {
                static unsigned misses;

                if (misses == 3 || misses == 600) {
                    /* debug: how populated is the table? (valid entries per 512-entry group) */
                    uint64_t groups[512] = { 0 }, total = 0, flagsum[16] = { 0 };
                    uint64_t nent = (end - start + 1) >> 12, tvram;

                    if (r600_vram_range(s, table_gpu, &tvram) && tvram + nent * 8 <= s->vram_size) {
                        char line[1500];
                        int w = 0;

                        for (uint64_t k = 0; k < nent; k++) {
                            uint64_t e = ldq_le_p(s->vram_ptr + tvram + k * 8);

                            if (e & R600_PTE_VALID) {
                                groups[k >> 9]++;
                                total++;
                            }
                            flagsum[(e >> 0) & 15]++;
                        }
                        for (uint64_t g = 0; g < (nent >> 9) && w < 1300; g++) {
                            if (groups[g]) {
                                w += snprintf(line + w, sizeof(line) - w, " %" PRIx64 ":%" PRIu64, g << 9, groups[g]);
                            }
                        }
                        qemu_log("r600: GART table dump: %" PRIu64 " entries, %" PRIu64 " valid; valid per 512-group:%s; low-nibble histogram:"
                                 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " (0,1,2,3)\n", nent, total, line,
                                 flagsum[0], flagsum[1], flagsum[2], flagsum[3]);
                    }
                }
                if (misses++ < 64) {
                    qemu_log("r600: GART miss va=0x%" PRIx64 " page %" PRIu64 " pte@vram 0x%" PRIx64
                             " = 0x%016" PRIx64 " (table base 0x%" PRIx64 ")\n", gpu_addr,
                             (gpu_addr - start) >> 12, pte_off, pte, table_gpu);
                }
                return false;
            }
            *addr = (pte & R600_PTE_ADDR_MASK) | (gpu_addr & 0xfff);
            if (pte & R600_PTE_SYSTEM) {
                *is_vram = false;
            } else {
                /* PTE points into the FB window */
                *is_vram = true;
                if (!r600_vram_range(s, *addr, &off)) {
                    return false;
                }
                *addr = off;
            }
            return true;
        }
    }
    return false;
}

/* Debug: R600_WATCH=<vram offset>,<len> logs GPU-side accesses (CP/DMA packets) to that VRAM range */
__thread uint32_t r600_cur_op;
static bool watch_init, watch_on;
static uint64_t watch_off, watch_len;

static void watch_parse(void)
{
    if (!watch_init) {
        const char *w = getenv("R600_WATCH");

        watch_init = true;
        if (w && sscanf(w, "%" SCNx64 ",%" SCNx64, &watch_off, &watch_len) == 2) {
            watch_on = true;
        }
    }
}

/* debug=0x80: CPU-dirtied VRAM pages per 1 MiB bucket (all consumers of the KVM dirty log) */
static uint32_t cpu_bucket[2048];

static void stat_cpu_page(uint64_t page_off)
{
    cpu_bucket[(page_off >> 20) & 2047]++;
}

int r600_stat_buckets(char *buf, size_t n)
{
    int w = 0, shown = 0;

    if (!buf) {
        memset(cpu_bucket, 0, sizeof(cpu_bucket));
        return 0;
    }
    for (int i = 0; i < 2048 && shown < 48; i++) {
        if (cpu_bucket[i]) {
            w += snprintf(buf + w, n - w, " %dM:%u", i, cpu_bucket[i]);
            shown++;
        }
    }
    return w;
}

/* Debug: R600_HASHWATCH=<vram offset>,<len>: hash the range every vblank and log changes with the
 * counts of CPU-dirty / renderer-writeback / GPU-side-write events that touched it since the last change. */
static uint64_t hw_off, hw_len, hw_last_hash;
static bool hw_init, hw_on, hw_have;
static unsigned hw_cpu, hw_rv, hw_gpu;

static void hw_parse(void)
{
    if (!hw_init) {
        const char *w = getenv("R600_HASHWATCH");

        hw_init = true;
        if (w && sscanf(w, "%" SCNx64 ",%" SCNx64, &hw_off, &hw_len) == 2 && hw_len) {
            hw_on = true;
        }
    }
}

void r600_hashwatch_tick(R600State *s)
{
    uint64_t h = 1469598103934665603ull;

    hw_parse();
    if (!hw_on || hw_off + hw_len > s->vram_size) {
        return;
    }
    for (uint64_t i = 0; i < hw_len; i++) {
        h = (h ^ s->vram_ptr[hw_off + i]) * 1099511628211ull;
    }
    if (!hw_have || h != hw_last_hash) {
        qemu_log("r600: HASHWATCH [0x%" PRIx64 "+0x%" PRIx64 "] hash %016" PRIx64 " (was %016" PRIx64 ") since last: cpu_dirty=%u renderer_wb=%u gpu_write=%u"
                 " first16=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x draws=%" PRIu64 "\n", hw_off, hw_len, h, hw_last_hash, hw_cpu, hw_rv, hw_gpu,
                 s->vram_ptr[hw_off], s->vram_ptr[hw_off + 1], s->vram_ptr[hw_off + 2], s->vram_ptr[hw_off + 3], s->vram_ptr[hw_off + 4], s->vram_ptr[hw_off + 5],
                 s->vram_ptr[hw_off + 6], s->vram_ptr[hw_off + 7], s->vram_ptr[hw_off + 8], s->vram_ptr[hw_off + 9], s->vram_ptr[hw_off + 10], s->vram_ptr[hw_off + 11],
                 s->vram_ptr[hw_off + 12], s->vram_ptr[hw_off + 13], s->vram_ptr[hw_off + 14], s->vram_ptr[hw_off + 15], s->draws);
        hw_last_hash = h;
        hw_have = true;
        hw_cpu = hw_rv = hw_gpu = 0;
    }
}

/* debug: aggregate page-granular CPU writes into the watched range; flushed per fan-out */
static unsigned watch_pages;
static uint64_t watch_first, watch_last;

void r600_watch_cpu_page(uint64_t page_off, const char *who)
{
    stat_cpu_page(page_off);
    hw_parse();
    if (hw_on && page_off < hw_off + hw_len && page_off + 4096 > hw_off) {
        hw_cpu++;
    }
    watch_parse();
    if (watch_on && page_off < watch_off + watch_len && page_off + 4096 > watch_off) {
        if (!watch_pages++) {
            watch_first = page_off;
        }
        watch_last = page_off;
    }
}

uint64_t r600_dbg_draws;

void r600_watch_cpu_flush(const char *who)
{
    static unsigned n, seen;

    if (watch_pages && n++ < 500) {
        qemu_log("r600: WATCH CPU/BAR0 wrote %u pages [0x%" PRIx64 "..0x%" PRIx64 "] seen by %s (flush #%u) draw#%" PRIu64 "\n",
                 watch_pages, watch_first, watch_last, who, seen, r600_dbg_draws);
    }
    seen += watch_pages != 0;
    watch_pages = 0;
}

void r600_watch_vram_written(uint64_t off, uint64_t len)
{
    static unsigned n;

    hw_parse();
    if (hw_on && off < hw_off + hw_len && off + len > hw_off) {
        hw_rv++;
    }

    watch_parse();
    if (watch_on && off < watch_off + watch_len && off + len > watch_off && n++ < 400) {
        qemu_log("r600: WATCH renderer wrote vram 0x%" PRIx64 "+0x%" PRIx64 "\n", off, len);
    }
}

static void watch_log(uint64_t gpu_addr, uint64_t addr, size_t chunk, bool is_write)
{
    static unsigned n;

    hw_parse();
    if (hw_on && is_write && addr < hw_off + hw_len && addr + chunk > hw_off) {
        hw_gpu++;
    }
    watch_parse();
    if (watch_on && is_write && addr < watch_off + watch_len && addr + chunk > watch_off && n++ < 400) {
        qemu_log("r600: WATCH %s va=0x%" PRIx64 " vram=0x%" PRIx64 " len=%zu op=0x%x\n",
                 is_write ? "write" : "read", gpu_addr, addr, chunk, r600_cur_op);
    }
}

static bool r600_gpu_rw(R600State *s, uint64_t gpu_addr, void *buf, size_t len,
                        bool is_write)
{
    uint8_t *p = buf;
    static uint64_t gw_lo, gw_len;
    static bool gw_init;

    if (!gw_init) {
        const char *w = getenv("R600_GARTWATCH");

        gw_init = true;
        if (w && sscanf(w, "%" SCNx64 ",%" SCNx64, &gw_lo, &gw_len) != 2) {
            gw_len = 0;
        }
    }
    if (gw_len && gpu_addr < gw_lo + gw_len && gpu_addr + len > gw_lo) {
        qemu_log("r600: GARTWATCH %s gpu 0x%" PRIx64 "+0x%zx draw#%" PRIu64 " ctx=%s first=%08x\n", is_write ? "WRITE" : "read", gpu_addr, len, s->draws,
                 is_write ? "write" : "read", len >= 4 ? ldl_le_p(buf) : 0);
    }
    while (len) {
        uint64_t addr;
        bool is_vram;
        size_t chunk = 0x1000 - (gpu_addr & 0xfff);

        if (chunk > len) {
            chunk = len;
        }
        if (!r600_mc_xlate(s, gpu_addr, &addr, &is_vram)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "r600: GPU %s of unmapped address 0x%" PRIx64 "\n",
                          is_write ? "write" : "read", gpu_addr);
            return false;
        }
        if (is_vram) {
            if (addr + chunk > s->vram_size) {
                return false;
            }
            watch_log(gpu_addr, addr, chunk, is_write);
            if (is_write) {
                memcpy(s->vram_ptr + addr, p, chunk);
                memory_region_set_dirty(&s->vram, addr, chunk);
            } else {
                memcpy(p, s->vram_ptr + addr, chunk);
            }
        } else {
            MemTxResult r;

            if (is_write) {
                r = pci_dma_write(PCI_DEVICE(s), addr, p, chunk);
            } else {
                r = pci_dma_read(PCI_DEVICE(s), addr, p, chunk);
            }
            if (r != MEMTX_OK) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "r600: DMA %s failed at guest 0x%" PRIx64 "\n",
                              is_write ? "write" : "read", addr);
                return false;
            }
        }
        p += chunk;
        gpu_addr += chunk;
        len -= chunk;
    }
    return true;
}

bool r600_gpu_read(R600State *s, uint64_t gpu_addr, void *buf, size_t len)
{
    return r600_gpu_rw(s, gpu_addr, buf, len, false);
}

bool r600_gpu_write(R600State *s, uint64_t gpu_addr, const void *buf,
                    size_t len)
{
    return r600_gpu_rw(s, gpu_addr, (void *)buf, len, true);
}

bool r600_gpu_read32(R600State *s, uint64_t gpu_addr, uint32_t *val)
{
    uint32_t v;

    if (!r600_gpu_read(s, gpu_addr, &v, 4)) {
        return false;
    }
    *val = le32_to_cpu(v);
    return true;
}

bool r600_gpu_write32(R600State *s, uint64_t gpu_addr, uint32_t val)
{
    uint32_t v = cpu_to_le32(val);

    return r600_gpu_write(s, gpu_addr, &v, 4);
}

bool r600_gpu_write64(R600State *s, uint64_t gpu_addr, uint64_t val)
{
    uint64_t v = cpu_to_le64(val);

    return r600_gpu_write(s, gpu_addr, &v, 8);
}

bool r600_gpu_copy(R600State *s, uint64_t dst, uint64_t src, size_t len)
{
    uint8_t *tmp = g_malloc(MIN(len, 64 * KiB));
    bool ok = true;

    while (len && ok) {
        size_t n = MIN(len, 64 * KiB);

        ok = r600_gpu_read(s, src, tmp, n) && r600_gpu_write(s, dst, tmp, n);
        src += n;
        dst += n;
        len -= n;
    }
    g_free(tmp);
    return ok;
}

/* ---- VRAM dirty fan-out ------------------------------------------------------ */

#define PAGE_SHIFT_R6 12

void r600_vram_dirty_collect(R600State *s, bool force)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    DirtyBitmapSnapshot *snap;
    uint64_t pages = s->vram_size >> PAGE_SHIFT_R6;

    qemu_mutex_lock(&s->dirty_lock);
    if (!force && now - s->dirty_last_ns < 2 * SCALE_MS) {
        qemu_mutex_unlock(&s->dirty_lock);
        return;
    }
    s->dirty_last_ns = now;
    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0, s->vram_size,
                                                  DIRTY_MEMORY_VGA);
    for (uint64_t p = 0; p < pages; p++) {
        if (memory_region_snapshot_get_dirty(&s->vram, snap,
                                             p << PAGE_SHIFT_R6, 4096)) {
            r600_watch_cpu_page(p << PAGE_SHIFT_R6, "dirty fan-out");
            set_bit(p, s->dirty_rv);
            set_bit(p, s->dirty_disp);
        }
    }
    g_free(snap);
    r600_watch_cpu_flush("fan-out");
    qemu_mutex_unlock(&s->dirty_lock);
}

/* returns true if any page in [off, off+len) was dirty, and clears them */
bool r600_vram_test_clear(R600State *s, unsigned long *bm, uint64_t off,
                          uint64_t len)
{
    uint64_t first = off >> PAGE_SHIFT_R6;
    uint64_t last = (off + len - 1) >> PAGE_SHIFT_R6;
    bool dirty = false;

    qemu_mutex_lock(&s->dirty_lock);
    for (uint64_t p = first; p <= last && p < (s->vram_size >> PAGE_SHIFT_R6); p++) {
        if (test_and_clear_bit(p, bm)) {
            dirty = true;
        }
    }
    qemu_mutex_unlock(&s->dirty_lock);
    return dirty;
}

/* decode GB_TILING_CONFIG (written by the driver in r600_gpu_init) */
void r600_tiling_config(R600State *s, r600vk_config *cfg)
{
    uint32_t t = r600_rd(s, R6_GB_TILING_CONFIG);

    memset(cfg, 0, sizeof(*cfg));
    cfg->device_index = -1;
    cfg->tiling_npipes = 1u << ((t >> 1) & 7);
    cfg->tiling_nbanks = 4u << ((t >> 4) & 3);
    cfg->tiling_group_size = 256u << ((t >> 6) & 3);
    cfg->tiling_row_size = 1024u << ((t >> 8) & 7);
}
