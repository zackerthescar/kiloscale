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
        uint64_t start = (uint64_t)r600_rd(s, R6_VM_CONTEXT0_PAGE_TABLE_START_ADDR) << 12;
        uint64_t end = ((uint64_t)r600_rd(s, R6_VM_CONTEXT0_PAGE_TABLE_END_ADDR) << 12) | 0xfff;

        if (gpu_addr >= start && gpu_addr <= end) {
            uint64_t table_gpu = (uint64_t)r600_rd(s, R6_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR) << 12;
            uint64_t pte_off, pte;

            if (!r600_vram_range(s, table_gpu + ((gpu_addr - start) >> 12) * 8,
                                 &pte_off) || pte_off + 8 > s->vram_size) {
                return false;
            }
            pte = ldq_le_p(s->vram_ptr + pte_off);
            if (!(pte & R600_PTE_VALID)) {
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

static bool r600_gpu_rw(R600State *s, uint64_t gpu_addr, void *buf, size_t len,
                        bool is_write)
{
    uint8_t *p = buf;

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
