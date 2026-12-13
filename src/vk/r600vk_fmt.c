/*
 * R600 -> Vulkan format tables.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "r600vk_internal.h"

enum { NT_UNORM, NT_SNORM, NT_USCALED, NT_SSCALED, NT_UINT, NT_SINT, NT_SRGB, NT_FLOAT };

/* number type -> index into { UNORM, SNORM, UINT, SINT, SRGB, SFLOAT } style rows */
#define ROW6(u, s, ui, si, srgb, f) { u, s, ui, si, srgb, f }

typedef struct fmt_row { uint8_t hw; uint8_t bpp; VkFormat v[6]; /* unorm snorm uint sint srgb float */ } fmt_row;

static const fmt_row rows[] = {
    { 1,  1,  ROW6(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT, VK_FORMAT_R8_SRGB, 0) },
    { 7,  2,  ROW6(VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8_SRGB, 0) },
    { 26, 4,  ROW6(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_SRGB, 0) },
    { 5,  2,  ROW6(VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT, 0, VK_FORMAT_R16_SFLOAT) },
    { 6,  2,  ROW6(0, 0, 0, 0, 0, VK_FORMAT_R16_SFLOAT) },
    { 15, 4,  ROW6(VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT, 0, VK_FORMAT_R16G16_SFLOAT) },
    { 16, 4,  ROW6(0, 0, 0, 0, 0, VK_FORMAT_R16G16_SFLOAT) },
    { 31, 8,  ROW6(VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT, 0, VK_FORMAT_R16G16B16A16_SFLOAT) },
    { 32, 8,  ROW6(0, 0, 0, 0, 0, VK_FORMAT_R16G16B16A16_SFLOAT) },
    { 13, 4,  ROW6(0, 0, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT, 0, VK_FORMAT_R32_SFLOAT) },
    { 14, 4,  ROW6(0, 0, 0, 0, 0, VK_FORMAT_R32_SFLOAT) },
    { 29, 8,  ROW6(0, 0, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SINT, 0, VK_FORMAT_R32G32_SFLOAT) },
    { 30, 8,  ROW6(0, 0, 0, 0, 0, VK_FORMAT_R32G32_SFLOAT) },
    { 34, 16, ROW6(0, 0, VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT, 0, VK_FORMAT_R32G32B32A32_SFLOAT) },
    { 35, 16, ROW6(0, 0, 0, 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT) },
};

static int row_index(VkFormat v, const fmt_row *r)
{
    (void)v;
    (void)r;
    return 0;
}

bool rv_color_format(uint32_t hw, uint32_t nt, uint32_t swap, rv_fmt *out)
{
    out->pack = RV_PACK_RAW;
    out->perm = 0;
    (void)row_index;
    /* packed formats first */
    switch (hw) {
    case 8:   /* 5_6_5 */
        out->bpp = 2;
        /* gallium names channels LSB-first: Mesa's B5G6R5 (red in the top bits) uses SWAP_STD_REV */
        out->vk = swap == 2 ? VK_FORMAT_R5G6B5_UNORM_PACK16 : VK_FORMAT_B5G6R5_UNORM_PACK16;
        return nt == NT_UNORM;
    case 10:  /* 1_5_5_5 */
        out->bpp = 2;
        out->vk = VK_FORMAT_A1R5G5B5_UNORM_PACK16;
        return nt == NT_UNORM;
    case 12:  /* 5_5_5_1 */
        out->bpp = 2;
        out->vk = VK_FORMAT_R5G5B5A1_UNORM_PACK16;
        return nt == NT_UNORM;
    case 25:  /* 2_10_10_10 */
        out->bpp = 4;
        out->vk = swap == 1 ? VK_FORMAT_A2R10G10B10_UNORM_PACK32 : VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        return nt == NT_UNORM;
    case 21: case 22: case 23: case 24:  /* 10_11_11 / 11_11_10 float */
        out->bpp = 4;
        out->vk = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        return true;
    default:
        break;
    }
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        VkFormat f = 0;

        if (rows[i].hw != hw) {
            continue;
        }
        out->bpp = rows[i].bpp;
        switch (nt) {
        case NT_UNORM: case NT_USCALED: f = rows[i].v[0]; break;
        case NT_SNORM: case NT_SSCALED: f = rows[i].v[1]; break;
        case NT_UINT: f = rows[i].v[2]; break;
        case NT_SINT: f = rows[i].v[3]; break;
        case NT_SRGB: f = rows[i].v[4]; break;
        case NT_FLOAT: f = rows[i].v[5]; break;
        }
        if (!f && nt != NT_FLOAT) {
            f = rows[i].v[5];           /* float-only hw formats ignore the number type */
        }
        if (!f && nt == NT_FLOAT) {
            f = rows[i].v[0];
        }
        if (!f) {
            return false;
        }
        if (hw == 26 && swap == 1) {    /* SWAP_ALT: BGRA byte order */
            switch (f) {
            case VK_FORMAT_R8G8B8A8_UNORM: f = VK_FORMAT_B8G8R8A8_UNORM; break;
            case VK_FORMAT_R8G8B8A8_SNORM: f = VK_FORMAT_B8G8R8A8_SNORM; break;
            case VK_FORMAT_R8G8B8A8_UINT: f = VK_FORMAT_B8G8R8A8_UINT; break;
            case VK_FORMAT_R8G8B8A8_SINT: f = VK_FORMAT_B8G8R8A8_SINT; break;
            case VK_FORMAT_R8G8B8A8_SRGB: f = VK_FORMAT_B8G8R8A8_SRGB; break;
            default: break;
            }
        } else if (hw == 26 && swap == 2) {
            out->perm = RV_PERM_ABGR;   /* memory bytes A,B,G,R */
        } else if (hw == 26 && swap == 3) {
            out->perm = RV_PERM_ARGB;   /* memory bytes A,R,G,B */
        }
        out->vk = f;
        return true;
    }
    return false;
}

bool rv_tex_format(uint32_t hw, uint32_t num_format, uint32_t comp_signed, bool srgb, rv_fmt *out)
{
    uint32_t nt;

    if (hw == 19) {            /* 24_8: depth in the low 24 bits (X), stencil in the top byte (Y) */
        out->vk = VK_FORMAT_R32G32_SFLOAT;
        out->bpp = 4;          /* memory bytes per pixel */
        out->pack = RV_PACK_Z24S8_TEX;
        out->perm = 0;
        return true;
    }

    if (num_format == 1) {
        nt = comp_signed ? NT_SINT : NT_UINT;
    } else if (hw == 6 || hw == 14 || hw == 16 || hw == 30 || hw == 32 || hw == 35) {
        nt = NT_FLOAT;
    } else {
        nt = comp_signed == 1 ? NT_SNORM : NT_UNORM;
    }
    if (srgb && hw == 26) {
        nt = NT_SRGB;
    }
    return rv_color_format(hw, nt, 0, out);
}

bool rv_depth_format(r600vk *rv, uint32_t hw, rv_fmt *out)
{
    switch (hw) {
    case 1:
        out->vk = VK_FORMAT_D16_UNORM; out->bpp = 2; out->pack = RV_PACK_RAW;
        return true;
    case 6:
        out->vk = VK_FORMAT_D32_SFLOAT; out->bpp = 4; out->pack = RV_PACK_RAW;
        return true;
    case 2: case 3:
        if (!rv->has_d24s8) {
            return false;
        }
        out->vk = VK_FORMAT_D24_UNORM_S8_UINT; out->bpp = 4; out->pack = RV_PACK_D24S8;
        return true;
    default:
        return false;
    }
}
