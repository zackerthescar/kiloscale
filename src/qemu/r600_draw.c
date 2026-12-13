/*
 * KiloScale R600: 3D draw capture. Packets that start a draw snapshot the
 * shadowed register state (s->regs, context/resource/sampler/alu ranges) and
 * hand it to the Vulkan renderer. Until src/vk/r600vk.h is available this is a
 * stub that only counts and optionally logs draws.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "r600_priv.h"

void r600_draw_init(R600State *s)
{
    s->draws = 0;
}

void r600_draw_exit(R600State *s)
{
}

void r600_draw_flush(R600State *s)
{
    /* renderer sync point (EOP / SURFACE_SYNC / readback): nothing queued yet */
}

void r600_draw_submit(R600State *s, uint32_t opcode, const uint32_t *p,
                      uint32_t ndw)
{
    switch (opcode) {
    case R6_PACKET3_INDEX_TYPE:
        if (ndw >= 1) {
            s->cp_set_index_type = p[0];
        }
        break;
    case R6_PACKET3_NUM_INSTANCES:
        if (ndw >= 1) {
            s->cp_num_instances = p[0];
        }
        break;
    case R6_PACKET3_DRAW_INDEX_AUTO:
    case R6_PACKET3_DRAW_INDEX_2:
    case R6_PACKET3_DRAW_INDEX:
    case R6_PACKET3_DRAW_INDEX_IMMD:
    case R6_PACKET3_DRAW_INDEX_IMMD_BE:
        s->draws++;
        R600_DPRINTF(s, R600_DBG_CP, "draw op=0x%x ndw=%u total=%" PRIu64 "\n",
                     opcode, ndw, s->draws);
        break;
    default:
        break;
    }
}
