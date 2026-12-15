#!/usr/bin/env python3
"""Guestless 3D end-to-end test for the r600 device (qtest).

Programs the GPU through MMIO exactly like xf86-video-ati's EXA path (r6xx_accel.c /
r600_exa.c): CB/SQ/SPI/PA state with type-0 register writes, SET_ALU_CONST (PS constants),
vertex/texture resources, DRAW_INDEX_AUTO(RECTLIST), SURFACE_SYNC, EVENT_WRITE_EOP fence.
Shaders are the real xf86 EXA solid/copy shaders (tests/isa/xf86_shaders.inc, R600 encoding).
Results are read back through BAR0 and compared pixel by pixel (linear + 2D-tiled CB, copy).

usage: qtest_3d.py [qemu-binary]      (exit 0 on success; test names printed PASS/FAIL)
SPDX-License-Identifier: GPL-2.0-or-later
"""
import os, re, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qtestlib
from qtestlib import *

if len(sys.argv) > 1:
    qtestlib.QEMU = sys.argv[1]

HERE = os.path.dirname(os.path.abspath(__file__))
INC = open(os.path.join(HERE, "../isa/xf86_shaders.inc")).read()
def shader(name):
    m = re.search(r"%s\[\] = \{(.*?)\};" % name, INC, re.S)
    return [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", m.group(1))]

fails = []
def check(name, cond, extra=""):
    print(("PASS " if cond else "FAIL ") + name + (" " + extra if extra and not cond else ""))
    if not cond: fails.append(name)

# ---- register offsets (R6xx, as in xf86-video-ati r600_reg_auto_r6xx.h) ----
CB_COLOR0_BASE, CB_COLOR0_SIZE, CB_COLOR0_VIEW, CB_COLOR0_INFO = 0x28040, 0x28060, 0x28080, 0x280a0
CB_COLOR0_TILE, CB_COLOR0_FRAG, CB_COLOR0_MASK = 0x280c0, 0x280e0, 0x28100
CB_TARGET_MASK, CB_SHADER_MASK, CB_COLOR_CONTROL, CB_BLEND_CONTROL = 0x28238, 0x2823c, 0x28808, 0x28804
PA_SC_SCREEN_SCISSOR_TL, PA_SC_WINDOW_OFFSET, PA_SC_WINDOW_SCISSOR_TL = 0x28030, 0x28200, 0x28204
PA_SC_CLIPRECT_RULE, PA_SC_GENERIC_SCISSOR_TL, PA_SC_VPORT_SCISSOR_0_TL = 0x2820c, 0x28240, 0x28250
PA_CL_VPORT_ZMIN_0 = 0x282d0
PA_CL_CLIP_CNTL, PA_SU_SC_MODE_CNTL, PA_CL_VTE_CNTL, PA_CL_VS_OUT_CNTL = 0x28810, 0x28814, 0x28818, 0x2881c
SQ_PGM_START_PS, SQ_PGM_RESOURCES_PS, SQ_PGM_EXPORTS_PS, SQ_PGM_START_VS, SQ_PGM_RESOURCES_VS = 0x28840, 0x28850, 0x28854, 0x28858, 0x28868
SQ_PGM_CF_OFFSET_PS, SQ_PGM_CF_OFFSET_VS = 0x288cc, 0x288d0
SPI_VS_OUT_CONFIG, SPI_PS_IN_CONTROL_0 = 0x286c4, 0x286cc
DB_DEPTH_CONTROL, DB_SHADER_CONTROL = 0x28800, 0x2880c
VGT_PRIMITIVE_TYPE = 0x8958
SQ_ALU_CONSTANT_PS = 0x30000
SQ_TEX_RESOURCE0, SQ_RES_STRIDE = 0x38000, 0x1c
SQ_VTX_RESOURCE_VS = 0x38000 + 160 * 0x1c
SQ_TEX_SAMPLER0 = 0x3c000
PA_CL_GB_VERT_CLIP_ADJ = 0x28234
VGT_MAX_VTX_INDX, PA_SC_AA_MASK = 0x28400, 0x28c1c   # filled below via name check
DI_PT_RECTLIST, DI_SRC_SEL_AUTO_INDEX = 0x11, 2

W = H = 64
VRAM_MB = 64
RING, RING_BYTES = 0x300000, 0x10000
RT, RT2, TEX = 0x100000, 0x120000, 0x140000
VS_ADDR, PS_ADDR, VS2_ADDR, PS2_ADDR = 0x200000, 0x200400, 0x200800, 0x200c00
VB, FENCE = 0x210000, 0x310000

# ---- 2D-tiled address (port of src/vk/r600_tiling.c, colour, 32bpp, 4 pipes/4 banks/256B) ----
def bit(v, n): return (v >> n) & 1
def pixel_in_micro_32(x, y):
    return bit(x,0) | bit(x,1) << 1 | bit(y,0) << 2 | bit(x,2) << 3 | bit(y,1) << 4 | bit(y,2) << 5
def log2(v): return v.bit_length() - 1
def tiled_off_2d(x, y, pitch_px, bpp=4, np_=2, nb=4, gs=256):
    """Port of offset_in_slice() (2D_TILED_THIN1, slice 0) in src/vk/r600_tiling.c:
    macro tile = 8*nb wide x 8*np tall; pipe = (ty ^ tx) & (np-1); bank = (tx ^ (ty / np)) & (nb-1)."""
    tile_bytes = 64 * bpp
    mt_pitch, mt_height = 8 * nb, 8 * np_
    mt_bytes = tile_bytes * (mt_pitch // 8) * (mt_height // 8) // (np_ * nb)
    per_row = pitch_px // mt_pitch
    mt_off = ((y // mt_height) * per_row + x // mt_pitch) * mt_bytes
    total = mt_off + pixel_in_micro_32(x, y) * bpp
    tx, ty = x // 8, y // 8
    pipe = ((ty ^ tx) & (np_ - 1)) if np_ > 1 else 0
    bank = ((tx ^ (ty // np_)) & (nb - 1)) if nb > 1 else 0
    pib, npb = log2(gs), log2(np_)
    pi_off = total & ((1 << pib) - 1)
    rest = total >> pib
    return pi_off | pipe << pib | rest << (pib + npb + log2(nb)) | bank << (pib + npb)

q = Qlib = None
def main():
    global q
    q = Q(vram_mb=VRAM_MB, opts=",fence_wb=on")
    try:
        run_tests()
    finally:
        q.close()
        log = open(q.dir + "/qemu.log").read()
        if log.strip():
            print("--- qemu log ---"); print(log[-2500:])

wptr = 0
ring = []
SETS = ((0x8000, 0xac00, 0x68), (0x28000, 0x29000, 0x69), (0x30000, 0x32000, 0x6a),
        (0x38000, 0x3c000, 0x6d), (0x3c000, 0x3cff0, 0x6e), (0x3cff0, 0x3e200, 0x6f))
def reg(r, *vals):   # xf86 PACK0/E32 -> SET_*_REG packets (type-0 cannot reach >0x1fffc)
    for lo, hi, op in SETS:
        if lo <= r < hi:
            ring.extend([pkt3(op, len(vals) + 1), (r - lo) >> 2] + list(vals))
            return
    ring.extend([pkt0(r, len(vals))] + list(vals))
def p3(op, *payload):
    ring.append(pkt3(op, len(payload))); ring.extend(payload)

def submit():
    global wptr, ring
    data = dw(*ring)
    q.write(BAR0 + RING + wptr * 4, data)
    wptr += len(ring)
    ring = []
    q.wreg(0xc114, wptr)

def fence(val):
    # SURFACE_SYNC (CB action) then EVENT_WRITE_EOP: data_sel=1 (32-bit), int_sel=0
    p3(0x43, (1 << 25) | (1 << 6), 0xffffffff, 0, 10)
    p3(0x47, 0x14 | (5 << 8), FENCE, 0 | (1 << 29), val, 0)
    submit()
    ok = wait_for(lambda: q.read(BAR0 + FENCE, 4) == dw(val))
    return ok

def default_state():
    reg(CB_SHADER_MASK, 0xf)
    reg(PA_CL_VTE_CNTL, 0x100)                 # VTX_XY_FMT: no viewport transform, no w divide
    reg(PA_CL_CLIP_CNTL, 1 << 16)              # CLIP_DISABLE
    reg(PA_SU_SC_MODE_CNTL, 4)                 # FACE
    reg(PA_CL_VS_OUT_CNTL, 0)
    reg(PA_SC_WINDOW_OFFSET, 0)
    reg(PA_SC_CLIPRECT_RULE, 0xffff)
    for i in range(16):
        reg(PA_SC_VPORT_SCISSOR_0_TL + 8 * i, 0, (8192 << 16) | 8192)
    reg(DB_DEPTH_CONTROL, 0)
    reg(DB_SHADER_CONTROL, (1 << 8) | (1 << 9))
    reg(0x28d0c, (1 << 6) | (1 << 8) if False else 0)  # DB_RENDER_CONTROL left default
    reg(CB_BLEND_CONTROL, 0)

def scissors(w, h):
    reg(PA_SC_GENERIC_SCISSOR_TL, (1 << 31), (h << 16) | w)
    reg(PA_SC_SCREEN_SCISSOR_TL, 0, (h << 16) | w)
    reg(PA_SC_WINDOW_SCISSOR_TL, (1 << 31), (h << 16) | w)

def vs_setup(addr, ngprs):
    p3(0x43, (1 << 27), 0xffffffff, 0, 10)     # SH_ACTION_ENA flush shader cache
    reg(SQ_PGM_START_VS, addr >> 8)
    reg(SQ_PGM_RESOURCES_VS, ngprs)
    reg(SQ_PGM_CF_OFFSET_VS, 0)
def ps_setup(addr, ngprs):
    p3(0x43, (1 << 27), 0xffffffff, 0, 10)
    reg(SQ_PGM_START_PS, addr >> 8)
    reg(SQ_PGM_RESOURCES_PS, ngprs | (1 << 28))   # UNCACHED_FIRST_INST
    reg(SQ_PGM_EXPORTS_PS, 2)
    reg(SQ_PGM_CF_OFFSET_PS, 0)

def render_target(base, array_mode, w, h):
    pitch = w // 8 - 1
    slice_ = (w * ((h + 7) & ~7)) // 64 - 1
    info = (0 << 0) | (0x1a << 2) | (array_mode << 8) | (0 << 12) | (1 << 16) | (0 << 18) | (1 << 20) | (1 << 27)
    reg(CB_COLOR0_BASE, base >> 8)
    reg(CB_COLOR0_TILE, base >> 8)
    reg(CB_COLOR0_FRAG, base >> 8)
    reg(CB_COLOR0_SIZE, (pitch << 0) | (slice_ << 10))
    reg(CB_COLOR0_VIEW, 0)
    reg(CB_COLOR0_MASK, 0)
    reg(CB_COLOR0_INFO, info)
    reg(CB_TARGET_MASK, 0xf)
    reg(CB_COLOR_CONTROL, 0xcc << 16)          # ROP3 = copy

def vtx_resource(addr, nbytes, stride):
    reg(SQ_VTX_RESOURCE_VS, addr, nbytes - 1, (stride << 8) | 0, 1 << 24 if False else 0, 0, 0, 3 << 30)

def draw_rect(nverts):
    reg(VGT_PRIMITIVE_TYPE, DI_PT_RECTLIST)
    p3(0x2a, 0)                                # INDEX_TYPE 16-bit
    p3(0x2f, 1)                                # NUM_INSTANCES
    p3(0x2d, nverts, DI_SRC_SEL_AUTO_INDEX)    # DRAW_INDEX_AUTO

def clear_vram(off, nbytes, val=0):
    q.write(BAR0 + off, struct.pack("<I", val) * (nbytes // 4))

def upload(off, words): q.write(BAR0 + off, dw(*words))

def read_pixel(base, x, y, tiled):
    o = tiled_off_2d(x, y, W) if tiled else (y * W + x) * 4
    return struct.unpack("<I", q.read(BAR0 + base + o, 4))[0]

def cp_bringup(shaders=True):
    """PCI BARs, ring buffer and (optionally) the xf86 shaders.  Resets the ring write pointer."""
    global wptr, ring
    wptr = 0; ring = []
    q.cfg_w(0x10, BAR0); q.cfg_w(0x18, BAR2); q.cfg_w(4, 0x7)
    q.wreg(0xc104, 13)                         # RB_BUFSZ: 8<<13 = 64 KiB
    q.wreg(0xc100, RING >> 8); q.wreg(0xc108, 0); q.wreg(0xc114, 0)
    q.wreg(0x86d8, 0xff)
    if shaders:
        upload(VS_ADDR, shader("xf_solid_vs_r6")); upload(PS_ADDR, shader("xf_solid_ps_r6"))
        upload(VS2_ADDR, shader("xf_copy_vs_r6")); upload(PS2_ADDR, shader("xf_copy_ps_r6"))

def solid_fill(base, fence_val, rect=(8, 8, 40, 40), color=(0.2, 0.4, 0.6, 1.0)):
    x1, y1, x2, y2 = rect
    q.write(BAR0 + VB, struct.pack("<6f", x1, y1, x1, y2, x2, y2))
    default_state(); scissors(W, H)
    vs_setup(VS_ADDR, 2); ps_setup(PS_ADDR, 1)
    render_target(base, 0, W, H)
    reg(SPI_VS_OUT_CONFIG, 0); reg(SPI_PS_IN_CONTROL_0, 0, 0, 0)
    reg(SQ_ALU_CONSTANT_PS, *[f32(c) for c in color])
    vtx_resource(VB, 24, 8)
    draw_rect(3)
    return fence(fence_val)

def run_tests():
    cp_bringup(False)
    # GB_TILING_CONFIG (real RV630: 2 pipes, 4 banks, 256B, row 1, bank swaps) is the device reset default
    check("GB_TILING_CONFIG default", q.rreg(0x98f0) == 0x4902, hex(q.rreg(0x98f0)))
    cp_bringup()

    for name, tiled in (("linear", False), ("2D-tiled", True)):
        base = RT2 if tiled else RT
        clear_vram(base, W * H * 4, 0)
        # vertices: (x1,y1) (x1,y2) (x2,y2)
        x1, y1, x2, y2 = 8, 8, 40, 40
        q.write(BAR0 + VB, struct.pack("<6f", x1, y1, x1, y2, x2, y2))
        default_state()
        scissors(W, H)
        vs_setup(VS_ADDR, 2); ps_setup(PS_ADDR, 1)
        render_target(base, 4 if tiled else 0, W, H)
        reg(SPI_VS_OUT_CONFIG, 0)
        reg(SPI_PS_IN_CONTROL_0, 0, 0, 0)
        reg(SQ_ALU_CONSTANT_PS, f32(0.2), f32(0.4), f32(0.6), f32(1.0))   # SET_ALU_CONST: PS const 0
        vtx_resource(VB, 24, 8)
        draw_rect(3)
        check("solid fill (%s): fence" % name, fence(0x1000 + tiled))
        if os.environ.get("DUMP"):
            nz = sum(1 for yy in range(H) for xx in range(W) if read_pixel(base, xx, yy, tiled))
            print("solid %s: %d non-zero pixels, sample %s" % (name, nz, [hex(read_pixel(base, xx, 20, tiled)) for xx in (4, 12, 20, 30, 38)]))
        inside = read_pixel(base, 20, 20, tiled)
        outside = read_pixel(base, 2, 2, tiled)
        outside2 = read_pixel(base, 50, 50, tiled)
        check("solid fill (%s): inside = 0xff336699" % name, inside == 0xff336699, hex(inside))
        check("solid fill (%s): outside untouched" % name, outside == 0 and outside2 == 0, "%x %x" % (outside, outside2))
        edge_in = read_pixel(base, 39, 39, tiled)
        check("solid fill (%s): last pixel (39,39) filled" % name, edge_in == 0xff336699, hex(edge_in))
        edge_out = read_pixel(base, 40, 40, tiled)
        check("solid fill (%s): (40,40) not filled" % name, edge_out == 0, hex(edge_out))

    # ---- textured copy: 32x32 gradient texture -> dst rect (16,16)+(32x32) ----
    TW = TH = 32
    tex = [0xff000000 | (x * 8) << 16 | (y * 8) << 8 | ((x + y) & 0xff) for y in range(TH) for x in range(TW)]
    upload(TEX, tex)
    clear_vram(RT, W * H * 4, 0)
    sx, sy, dx, dy, w, h = 0, 0, 16, 16, TW, TH
    verts = [dx, dy, sx, sy,  dx, dy + h, sx, sy + h,  dx + w, dy + h, sx + w, sy + h]
    q.write(BAR0 + VB, struct.pack("<12f", *verts))
    default_state(); scissors(W, H)
    vs_setup(VS2_ADDR, 2); ps_setup(PS2_ADDR, 1)
    # texture resource 0 (PS): xf86 r600_set_tex_resource for 8_8_8_8
    pitch = (TW + 7) >> 3
    w0 = (1 << 3) | ((pitch - 1) << 8) | ((TW - 1) << 19)          # tile_mode=1 (linear aligned), dim 1D? -> dim 1 = 2D
    w0 |= 1 << 0                                                    # DIM = 1 (2D)
    w1 = (0x1a << 26) | (TH - 1)
    w4 = (2 << 16) | (1 << 19) | (0 << 22) | (3 << 25) | (1 << 14)  # dst_sel X=Z(2) Y=Y(1) Z=X(0) W=W(3), request_size=1
    w6 = 2 << 30
    reg(SQ_TEX_RESOURCE0, w0, w1, TEX >> 8, 0, w4, 0, w6)
    # sampler 0: clamp last texel, point filter, mc_coord_truncate
    s0 = (2 << 0) | (2 << 3) | (0 << 6)
    s2 = 1 << 12
    reg(SQ_TEX_SAMPLER0, s0, 0, s2)
    render_target(RT, 0, W, H)
    reg(SPI_VS_OUT_CONFIG, 0)                  # vs_export_count = 1-1 = 0
    reg(SPI_PS_IN_CONTROL_0, 1, 0, 0)          # num_interp = 1
    vtx_resource(VB, 48, 16)
    draw_rect(3)
    check("copy: fence", fence(0x2000))
    exp = lambda x, y: tex[y * TW + x]
    got = [read_pixel(RT, 16 + x, 16 + y, False) for (x, y) in ((0, 0), (5, 7), (31, 31), (16, 3))]
    want = [exp(0, 0), exp(5, 7), exp(31, 31), exp(16, 3)]
    check("copy: texels copied", got == want, "%s vs %s" % ([hex(v) for v in got], [hex(v) for v in want]))
    if os.environ.get("DUMP"):
        for yy in range(0, 64, 2):
            print("".join("#" if read_pixel(RT, xx, yy, False) else "." for xx in range(0, 64)))
    check("copy: outside untouched", read_pixel(RT, 4, 4, False) == 0 and read_pixel(RT, 50, 50, False) == 0)

    # ---- DC LUT write port auto-increments the index (Mac gamma code polls it) ----
    q.wreg(0x6488, 5); q.wreg(0x6494, 0x11111111); q.wreg(0x6494, 0x22222222)
    check("LUT: index auto-increments on 30_COLOR writes", q.rreg(0x6488) == 7, hex(q.rreg(0x6488)))
    q.wreg(0x6c88, 0xff); q.wreg(0x6c94, 1)
    check("LUT: D2 index wraps at 0x100", q.rreg(0x6c88) == 0, hex(q.rreg(0x6c88)))
    q.wreg(0x6488, 6)
    check("LUT: entries are stored (read port)", q.rreg(0x6494) == 0x22222222)

    # ---- CP state shadow: SET_* writes are mirrored into the context image, LOAD_* restores ----
    IMG = 0x340000
    clear_vram(IMG, 0x2000, 0)
    p3(0x28, 0x800000ff, 0x800000ff)                         # CONTEXT_CONTROL: load + shadow on
    p3(0x61, IMG, 0, 0x10, 4)                                # LOAD_CONTEXT_REG: image base, off 0x10, 4 dw
    reg(0x28040, 0x11111111, 0x22222222, 0x33333333, 0x44444444)
    check("shadow: fence", fence(0x3100))
    img = q.read(BAR0 + IMG + 0x40, 16)
    check("shadow: SET_CONTEXT_REG mirrored into the image", img == dw(0x11111111, 0x22222222, 0x33333333, 0x44444444), img.hex())
    p3(0x28, 0x800000ff, 0x80000000)                          # shadow off: another context runs
    reg(0x28040, 0, 0, 0, 0)
    p3(0x61, IMG, 0, 0x10, 4)                                # LOAD restores the saved values
    check("shadow: fence 2", fence(0x3101))
    got = [q.rreg(0x28040 + 4 * i) for i in range(4)]
    check("shadow: LOAD_CONTEXT_REG restores the registers", got == [0x11111111, 0x22222222, 0x33333333, 0x44444444], str([hex(v) for v in got]))

    # ---- CP_DMA register-space forms (Apple fills with ONE_REG_WRITE scratch + CP_DMA SAS|SAIC) ----
    FILL = 0x360000
    clear_vram(FILL, 0x2000, 0x0)
    p3(0x57, 0x851c >> 2, 0xdeadbeef)                              # ONE_REG_WRITE SCRATCH_REG7
    p3(0x41, 0x851c, 0, FILL, 0, 0x103 | (1 << 26) | (1 << 28))      # SAS|SAIC fill, size not a dword multiple
    check("CP_DMA fill: fence", fence(0x3200))
    got = q.read(BAR0 + FILL, 0x108)
    exp = struct.pack("<I", 0xdeadbeef) * 0x40 + struct.pack("<I", 0xdeadbeef)[:3] + b"\x00" * 5
    check("CP_DMA fill (SAS|SAIC): replicated, tail bytes exact, rest untouched", got == exp, got[:16].hex() + " ... " + got[0x100:0x108].hex())
    q.write(BAR0 + FILL + 0x400, struct.pack("<I", 0x12345678))
    p3(0x41, FILL + 0x400, 0, 0x8510, 0, 4 | (1 << 27) | (1 << 29))   # memory -> register (DAS|DAIC)
    check("CP_DMA mem->reg: fence", fence(0x3201))
    check("CP_DMA mem->reg: register written", q.rreg(0x8510) == 0x12345678, hex(q.rreg(0x8510)))

    # ---- HDP surface aperture: CPU sees a tiled scanout surface linearly through BAR0 ----
    S0, SW, SH = 0x180000, 64, 64                 # VRAM offset / size of the HDP surface
    DST = 0x1c0000
    q.wreg(0x6104, 0x00400002)                    # D1GRPH_CONTROL: 32bpp, 2D tiled thin1
    q.wreg(0x6110, S0)                            # D1GRPH_PRIMARY_SURFACE_ADDRESS
    q.wreg(0x6120, SW)                            # D1GRPH_PITCH (pixels)
    q.wreg(0x6134, SW); q.wreg(0x6138, SH)        # X/Y_END
    q.wreg(0x6584, (SW << 16) | SH)               # viewport size
    q.wreg(0x6100, 1)                             # GRPH_ENABLE
    q.wreg(0x6080, 1)                             # CRTC_CONTROL enable
    nbytes = SW * SH * 4
    lo, hi = S0 >> 8, (S0 + nbytes - 1) >> 8
    q.wreg(0x2c14, lo); q.wreg(0x2c18, hi); q.wreg(0x2c1c, lo); q.wreg(0x2c20, 0x108); q.wreg(0x2c24, (SW // 8 - 1) | ((SW * SH // 64 - 1) << 10))
    pat = lambda x, y: 0xaa000000 | (y << 8) | x
    lin = b"".join(struct.pack("<I", pat(x, y)) for y in range(SH) for x in range(SW))
    q.write(BAR0 + S0, lin)
    check("HDP: CPU reads back its linear writes", q.read(BAR0 + S0, nbytes) == lin)
    # a CP_DMA copy (no shadow involved) shows the real VRAM layout: must be 2D-tiled
    clear_vram(DST, nbytes, 0)
    p3(0x41, S0 & 0xffffffff, 0, DST & 0xffffffff, 0, nbytes)
    check("HDP: CP_DMA fence", fence(0x3000))
    raw = q.read(BAR0 + DST, nbytes)
    bad = 0
    for y in range(0, SH, 3):
        for x in range(0, SW, 5):
            o = tiled_off_2d(x, y, SW)
            if struct.unpack_from("<I", raw, o)[0] != pat(x, y):
                bad += 1
    check("HDP: CPU linear writes are tiled in VRAM", bad == 0, "%d bad pixels" % bad)
    # GPU draws into the tiled surface; the CPU's linear view must show the result and
    # keep the pixels the CPU wrote before
    q.write(BAR0 + VB, struct.pack("<6f", 8, 8, 8, 40, 40, 40))
    default_state(); scissors(SW, SH)
    vs_setup(VS_ADDR, 2); ps_setup(PS_ADDR, 1)
    render_target(S0, 4, SW, SH)
    reg(SPI_VS_OUT_CONFIG, 0); reg(SPI_PS_IN_CONTROL_0, 0, 0, 0)
    reg(SQ_ALU_CONSTANT_PS, f32(0.2), f32(0.4), f32(0.6), f32(1.0))
    vtx_resource(VB, 24, 8)
    draw_rect(3)
    check("HDP: draw fence", fence(0x3001))
    got = struct.unpack("<I", q.read(BAR0 + S0 + (20 * SW + 20) * 4, 4))[0]
    check("HDP: GPU result visible linearly (inside rect)", got == 0xff336699, hex(got))
    got = struct.unpack("<I", q.read(BAR0 + S0 + (50 * SW + 3) * 4, 4))[0]
    check("HDP: CPU pixels preserved outside the draw", got == pat(3, 50), hex(got))
    # CPU modifies one pixel after the GPU wrote: must not lose either
    q.write(BAR0 + S0 + (20 * SW + 21) * 4, struct.pack("<I", 0x12345678))
    clear_vram(DST, nbytes, 0)
    p3(0x41, S0 & 0xffffffff, 0, DST & 0xffffffff, 0, nbytes)
    check("HDP: second CP_DMA fence", fence(0x3002))
    raw = q.read(BAR0 + DST, nbytes)
    a = struct.unpack_from("<I", raw, tiled_off_2d(21, 20, SW))[0]
    b = struct.unpack_from("<I", raw, tiled_off_2d(20, 20, SW))[0]
    check("HDP: later CPU write reaches VRAM, GPU pixel kept", a == 0x12345678 and b == 0xff336699, "%x %x" % (a, b))

if __name__ == "__main__":
    main()
    print("RESULT:", "FAIL %d: %s" % (len(fails), ", ".join(fails)) if fails else "ALL PASS")
    sys.exit(1 if fails else 0)
