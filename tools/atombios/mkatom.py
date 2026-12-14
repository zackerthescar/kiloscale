#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
mkatom.py - synthetic AtomBIOS PCI option ROM generator for KiloScale (R600 family).

Produces a legacy (0x55AA / PCIR code type 0) PCI option ROM that carries an
AtomBIOS image for an RV630 (Radeon HD 2600 XT, PCI 1002:9588): ATOM_ROM_HEADER,
master command table / master data table, real ATOM bytecode command tables
(written with the small assembler below) and the data tables the Linux radeon
driver and Apple's ATI2600 kexts consume.

Stdlib only.  See docs/atombios-notes.md for the register semantics of every table.
"""
import argparse
import struct
import sys

# --------------------------------------------------------------------------
# ATOM bytecode assembler (encoding verified against drivers/gpu/drm/radeon/atom.c)
# --------------------------------------------------------------------------
A_REG, A_PS, A_WS, A_FB, A_ID, A_IMM, A_PLL, A_MC = range(8)
DW, W0, W8, W16, B0, B8, B16, B24 = range(8)
_WIDTH = {DW: 4, W0: 2, W8: 2, W16: 2, B0: 1, B8: 1, B16: 1, B24: 1}
_DSTFIELD = {DW: 0, W0: 0, W8: 1, W16: 2, B0: 0, B8: 1, B16: 2, B24: 3}

# opcode bases; opcode = base + destination kind (REG,PS,WS,FB,PLL,MC -> 0..5 )
_KIND_IDX = {A_REG: 0, A_PS: 1, A_WS: 2, A_FB: 3, A_PLL: 4, A_MC: 5}
OPB = dict(move=1, and_=7, or_=13, shift_left=19, shift_right=25, mul=31, div=37,
           add=43, sub=49, compare=60, test=74, clear=84, mask=92, xor=103,
           shl=109, shr=115)
OP_SET_ATI_PORT, OP_SET_PCI_PORT, OP_SET_SYSIO_PORT = 55, 56, 57
OP_SET_REG_BLOCK, OP_SET_FB_BASE, OP_SWITCH = 58, 59, 66
OP_JUMP = dict(always=67, eq=68, below=69, above=70, beq=71, aeq=72, ne=73)
OP_DELAY_MS, OP_DELAY_US, OP_CALL_TABLE = 80, 81, 82
OP_NOP, OP_EOT, OP_POSTCARD, OP_SET_DATA_BLOCK = 90, 91, 98, 102

WS_QUOTIENT, WS_REMAINDER, WS_DATAPTR, WS_SHIFT = 0x40, 0x41, 0x42, 0x43


class Opd:
    """An ATOM operand: argument kind, index, and sub-dword alignment."""

    def __init__(self, kind, idx, align=DW):
        self.kind, self.idx, self.align = kind, idx, align

    def at(self, align):
        return Opd(self.kind, self.idx, align)

    def enc(self):
        if self.kind in (A_REG, A_ID):
            return struct.pack('<H', self.idx)
        return struct.pack('<B', self.idx)


def REG(byte_off, align=DW):
    assert byte_off % 4 == 0 and byte_off != 0
    return Opd(A_REG, byte_off >> 2, align)


def PS(i, align=DW):
    return Opd(A_PS, i, align)


def WS(i, align=DW):
    return Opd(A_WS, i, align)


def FB(i, align=DW):
    return Opd(A_FB, i, align)


def PLL(i, align=DW):
    return Opd(A_PLL, i, align)


def MC(i, align=DW):
    return Opd(A_MC, i, align)


class Imm:
    def __init__(self, v):
        self.v = v


class Asm:
    """Assembles one ATOM command table."""

    def __init__(self, name, frev=1, crev=1, ps_bytes=0):
        self.name, self.frev, self.crev, self.ps = name, frev, crev, ps_bytes
        self.code = bytearray()
        self.labels = {}
        self.fix = []
        self.maxws = -1
        self.uid = 0

    # -- helpers
    def pos(self):
        return 6 + len(self.code)

    def lbl(self, name):
        assert name not in self.labels, name
        self.labels[name] = self.pos()

    def new(self, hint='L'):
        self.uid += 1
        return '%s%d' % (hint, self.uid)

    def _ws(self, o):
        if isinstance(o, Opd) and o.kind == A_WS and o.idx < 0x40:
            self.maxws = max(self.maxws, o.idx)

    def _src(self, s, align):
        """encode a source; returns (argkind, bytes)"""
        if isinstance(s, Imm):
            n = _WIDTH[align]
            return A_IMM, (s.v & ((1 << (8 * n)) - 1)).to_bytes(n, 'little')
        self._ws(s)
        return s.kind, s.enc()

    def _binary(self, op, dst, src, mask=None):
        self._ws(dst)
        sa = src.align if isinstance(src, Opd) else dst.align
        assert _WIDTH[sa] == _WIDTH[dst.align], (self.name, op, dst.align, sa)
        if not isinstance(src, Imm):
            assert src.kind != A_ID or True
        kind, sbytes = self._src(src, sa)
        attr = kind | (sa << 3) | (_DSTFIELD[dst.align] << 6)
        opc = OPB[op] + _KIND_IDX[dst.kind]
        out = bytes([opc, attr]) + dst.enc()
        if mask is not None:
            out += (mask & ((1 << (8 * _WIDTH[sa])) - 1)).to_bytes(_WIDTH[sa], 'little')
        out += sbytes
        self.code += out

    # -- data movement / ALU
    def move(self, dst, src): self._binary('move', dst, src)
    def and_(self, dst, src): self._binary('and_', dst, src)
    def or_(self, dst, src): self._binary('or_', dst, src)
    def xor(self, dst, src): self._binary('xor', dst, src)
    def add(self, dst, src): self._binary('add', dst, src)
    def sub(self, dst, src): self._binary('sub', dst, src)
    def mul(self, dst, src): self._binary('mul', dst, src)      # result -> WS[QUOTIENT]
    def div(self, dst, src): self._binary('div', dst, src)      # WS[QUOTIENT], WS[REMAINDER]
    def compare(self, dst, src): self._binary('compare', dst, src)
    def test(self, dst, src): self._binary('test', dst, src)

    def mask(self, dst, mask, src):
        """dst = (dst & mask) | src"""
        self._binary('mask', dst, src, mask=mask)

    def clear(self, dst):
        self._ws(dst)
        attr = (dst.align << 3) | ({0: 0, 1: 0, 2: 1, 3: 2, 4: 0, 5: 1, 6: 2, 7: 3}[dst.align] << 6)
        self.code += bytes([OPB['clear'] + _KIND_IDX[dst.kind], attr]) + dst.enc()

    def shl(self, dst, n):
        """dst <<= n (dword destination only)"""
        assert dst.align == DW
        self._ws(dst)
        self.code += bytes([OPB['shift_left'] + _KIND_IDX[dst.kind], 0]) + dst.enc() + bytes([n])

    def shr(self, dst, n):
        assert dst.align == DW
        self._ws(dst)
        self.code += bytes([OPB['shift_right'] + _KIND_IDX[dst.kind], 0]) + dst.enc() + bytes([n])

    # -- control flow
    def jump(self, cond, label):
        self.code.append(OP_JUMP[cond])
        self.fix.append((len(self.code), label))
        self.code += b'\0\0'

    def switch(self, src, cases):
        """cases: [(value, label)]"""
        self._ws(src)
        attr = src.kind | (src.align << 3)
        self.code += bytes([OP_SWITCH, attr]) + src.enc()
        n = _WIDTH[src.align]
        for v, label in cases:
            self.code.append(0x63)
            self.code += (v & ((1 << (8 * n)) - 1)).to_bytes(n, 'little')
            self.fix.append((len(self.code), label))
            self.code += b'\0\0'
        self.code += struct.pack('<H', 0x5A5A)

    def call(self, table_index): self.code += bytes([OP_CALL_TABLE, table_index])
    def delay_us(self, n): self.code += bytes([OP_DELAY_US, n])
    def delay_ms(self, n): self.code += bytes([OP_DELAY_MS, n])
    def set_reg_block(self, byte_off): self.code += bytes([OP_SET_REG_BLOCK]) + struct.pack('<H', byte_off >> 2)
    def set_data_block(self, idx): self.code += bytes([OP_SET_DATA_BLOCK, idx])
    def postcard(self, v): self.code += bytes([OP_POSTCARD, v])
    def nop(self): self.code.append(OP_NOP)

    def eot(self):
        self.code.append(OP_EOT)

    def build(self):
        for at, label in self.fix:
            struct.pack_into('<H', self.code, at, self.labels[label])
        # Header WS size is in BYTES (Apple's interpreter allocates ws+0x20 bytes and indexes WS[n]
        # at ws_base + 4*n, so a dword count there overflows the kalloc block: heap corruption on
        # SL/Lion).  Linux's atom.c does 4*ws bytes which is merely generous.
        ws = 4 * (self.maxws + 1)
        size = 6 + len(self.code)
        assert ws <= 0xff and self.ps < 0x80
        return struct.pack('<HBBBB', size, self.frev, self.crev, ws, self.ps) + bytes(self.code)


# --------------------------------------------------------------------------
# R6xx register map (byte offsets in the MMIO BAR)
# --------------------------------------------------------------------------
class R:
    BIOS_0_SCRATCH = 0x1724
    BIOS_1_SCRATCH = 0x1728
    BIOS_2_SCRATCH = 0x172c
    BIOS_3_SCRATCH = 0x1730
    BIOS_4_SCRATCH = 0x1734
    BIOS_5_SCRATCH = 0x1738
    BIOS_6_SCRATCH = 0x173c
    BIOS_7_SCRATCH = 0x1740

    # engine / memory PLL (KiloScale model, see docs/atombios-notes.md)
    CG_SPLL_FUNC_CNTL = 0x600
    CG_SPLL_FUNC_CNTL_2 = 0x604
    CG_SPLL_FUNC_CNTL_3 = 0x608
    CG_SPLL_STATUS = 0x60c
    GENERAL_PWRMGT = 0x618
    MPLL_FUNC_CNTL = 0x630
    MPLL_FUNC_CNTL_2 = 0x634
    MPLL_STATUS = 0x638

    # pixel PLLs
    EXT1_PPLL_REF_DIV_SRC = 0x400
    EXT1_PPLL_REF_DIV = 0x404
    EXT1_PPLL_UPDATE_LOCK = 0x408
    EXT1_PPLL_UPDATE_CNTL = 0x40c
    EXT2_PPLL_REF_DIV_SRC = 0x410
    EXT2_PPLL_REF_DIV = 0x414
    EXT2_PPLL_UPDATE_LOCK = 0x418
    EXT2_PPLL_UPDATE_CNTL = 0x41c
    EXT1_PPLL_FB_DIV = 0x430
    EXT2_PPLL_FB_DIV = 0x434
    EXT1_PPLL_POST_DIV_SRC = 0x438
    EXT1_PPLL_POST_DIV = 0x43c
    EXT2_PPLL_POST_DIV_SRC = 0x440
    EXT2_PPLL_POST_DIV = 0x444
    EXT1_PPLL_CNTL = 0x448
    EXT2_PPLL_CNTL = 0x44c
    P1PLL_CNTL = 0x450
    P2PLL_CNTL = 0x454
    P1PLL_INT_SS_CNTL = 0x458
    P2PLL_INT_SS_CNTL = 0x45c
    PCLK_CRTC1_CNTL = 0x480
    PCLK_CRTC2_CNTL = 0x484

    VGA_RENDER_CONTROL = 0x300
    D1VGA_CONTROL = 0x330
    D2VGA_CONTROL = 0x338

    MC_VM_FB_LOCATION = 0x2180
    MC_VM_AGP_TOP = 0x2184
    MC_VM_AGP_BOT = 0x2188
    MC_VM_AGP_BASE = 0x218c

    # display controller, D1 (D2 = +0x800)
    D1CRTC_H_TOTAL = 0x6000
    D1CRTC_H_BLANK_START_END = 0x6004
    D1CRTC_H_SYNC_A = 0x6008
    D1CRTC_H_SYNC_A_CNTL = 0x600c
    D1CRTC_H_SYNC_B = 0x6010
    D1CRTC_H_SYNC_B_CNTL = 0x6014
    D1CRTC_V_TOTAL = 0x6020
    D1CRTC_V_BLANK_START_END = 0x6024
    D1CRTC_V_SYNC_A = 0x6028
    D1CRTC_V_SYNC_A_CNTL = 0x602c
    D1CRTC_V_SYNC_B = 0x6030
    D1CRTC_V_SYNC_B_CNTL = 0x6034
    D1CRTC_CONTROL = 0x6080
    D1CRTC_BLANK_CONTROL = 0x6084
    D1CRTC_INTERLACE_CONTROL = 0x6088
    D1CRTC_BLACK_COLOR = 0x6098
    D1CRTC_MASTER_UPDATE_LOCK = 0x60e0
    D1CRTC_UPDATE_LOCK = 0x60e8
    D1GRPH_ENABLE = 0x6100
    D1GRPH_X_START = 0x612c
    D1GRPH_Y_START = 0x6130
    D1GRPH_X_END = 0x6134
    D1GRPH_Y_END = 0x6138
    D1GRPH_SURFACE_OFFSET_X = 0x6124
    D1GRPH_SURFACE_OFFSET_Y = 0x6128
    D1MODE_EXT_OVERSCAN_LEFT_RIGHT = 0x6588
    D1MODE_EXT_OVERSCAN_TOP_BOTTOM = 0x658c
    D1SCL_SCALER_ENABLE = 0x6590
    D1SCL_SCALER_TAP_CONTROL = 0x6594
    D1SCL_UPDATE = 0x65cc
    DC_LUT_AUTOFILL = 0x64a0

    # DAC A / B (B = A + 0x200)
    DACA_ENABLE = 0x7800
    DACA_SOURCE_SELECT = 0x7804
    DACA_FORCE_OUTPUT_CNTL = 0x783c
    DACA_FORCE_DATA = 0x7840
    DACA_COMPARATOR_ENABLE = 0x784c
    DACA_COMPARATOR_OUTPUT = 0x7854
    DACA_POWERDOWN = 0x7850
    DACB_ENABLE = 0x7a00
    DACB_SOURCE_SELECT = 0x7a04
    DACB_FORCE_OUTPUT_CNTL = 0x7a3c
    DACB_FORCE_DATA = 0x7a40
    DACB_COMPARATOR_ENABLE = 0x7a4c
    DACB_COMPARATOR_OUTPUT = 0x7a54
    DACB_POWERDOWN = 0x7a50

    # TMDSA / LVTMA (LVTMA = TMDSA + 0x200)
    TMDSA_CNTL = 0x7880
    TMDSA_SOURCE_SELECT = 0x7884
    TMDSA_COLOR_FORMAT = 0x7888
    TMDSA_BIT_DEPTH_CONTROL = 0x7894
    TMDSA_DCBALANCER_CONTROL = 0x78d0
    TMDSA_DATA_SYNCHRONIZATION = 0x78d8
    TMDSA_CLOCK_ENABLE = 0x7900
    TMDSA_TRANSMITTER_ENABLE = 0x7904
    TMDSA_TRANSMITTER_CONTROL = 0x7910
    LVTMA_CNTL = 0x7a80
    LVTMA_SOURCE_SELECT = 0x7a84
    LVTMA_COLOR_FORMAT = 0x7a88
    LVTMA_BIT_DEPTH_CONTROL = 0x7a94
    LVTMA_DCBALANCER_CONTROL = 0x7ad0
    LVTMA_DATA_SYNCHRONIZATION = 0x7ad8
    LVTMA_CLOCK_ENABLE = 0x7b00
    LVTMA_TRANSMITTER_ENABLE = 0x7b04
    LVTMA_TRANSMITTER_CONTROL = 0x7b10

    DC_GPIO_DDC1_MASK = 0x7e40   # DDC1..3 = 0x7e40 + 0x10*n, DDC4 = 0x7e00 (Apple ATI2600Controller setupStatus)
    DC_GPIO_HPD_MASK = 0x7e90
    DC_GPIO_HPD_A = 0x7e94
    DC_GPIO_HPD_EN = 0x7e98
    DC_GPIO_HPD_Y = 0x7e9c
    DC_I2C_CONTROL = 0x7d30


CRTC2_OFF = 0x800      # D2 register block = D1 + 0x800
DAC_B_OFF = 0x200
LVTMA_OFF = 0x200

# ATOM constants
ATOM_DISABLE, ATOM_ENABLE = 0, 1
ATOM_DEVICE_CRT1, ATOM_DEVICE_LCD1, ATOM_DEVICE_TV1, ATOM_DEVICE_DFP1 = 0x1, 0x2, 0x4, 0x8
ATOM_DEVICE_CRT2, ATOM_DEVICE_DFP2, ATOM_DEVICE_CV, ATOM_DEVICE_DFP3 = 0x10, 0x80, 0x100, 0x200
DEV_IDX = dict(CRT1=0, LCD1=1, TV1=2, DFP1=3, CRT2=4, LCD2=5, DFP6=6, DFP2=7, CV=8, DFP3=9)
ATOM_S0_CRT1_COLOR, ATOM_S0_CRT2_COLOR = 0x2, 0x200


# --------------------------------------------------------------------------
# Master table slot numbers (ATOM_MASTER_LIST_OF_COMMAND_TABLES order)
# --------------------------------------------------------------------------
CMD_NAMES = """ASIC_Init GetDisplaySurfaceSize ASIC_RegistersInit VRAM_BlockVenderDetection DIGxEncoderControl
MemoryControllerInit EnableCRTCMemReq MemoryParamAdjust DVOEncoderControl GPIOPinControl SetEngineClock
SetMemoryClock SetPixelClock EnableDispPowerGating ResetMemoryDLL ResetMemoryDevice MemoryPLLInit
AdjustDisplayPll AdjustMemoryController EnableASIC_StaticPwrMgt SetUniphyInstance DAC_LoadDetection
LVTMAEncoderControl HW_Misc_Operation DAC1EncoderControl DAC2EncoderControl DVOOutputControl
CV1OutputControl GetConditionalGoldenSetting TVEncoderControl PatchMCSetting MC_SEQ_Control Gfx_Harvesting
EnableScaler BlankCRTC EnableCRTC GetPixelClock EnableVGA_Render GetSCLKOverMCLKRatio SetCRTC_Timing
SetCRTC_OverScan SetCRTC_Replication SelectCRTC_Source EnableGraphSurfaces UpdateCRTC_DoubleBufferRegisters
LUT_AutoFill EnableHW_IconCursor GetMemoryClock GetEngineClock SetCRTC_UsingDTDTiming ExternalEncoderControl
LVTMAOutputControl VRAM_BlockDetectionByStrap MemoryCleanUp ProcessI2cChannelTransaction
WriteOneByteToHWAssistedI2C ReadHWAssistedI2CStatus SpeedFanControl PowerConnectorDetection
MC_Synchronization ComputeMemoryEnginePLL MemoryRefreshConversion VRAM_GetCurrentInfoBlock
DynamicMemorySettings MemoryTraining EnableSpreadSpectrumOnPPLL TMDSAOutputControl SetVoltage
DAC1OutputControl DAC2OutputControl ComputeMemoryClockParam ClockSource MemoryDeviceInit GetDispObjectInfo
DIG1EncoderControl DIG2EncoderControl DIG1TransmitterControl DIG2TransmitterControl
ProcessAuxChannelTransaction DPEncoderService GetVoltageInfo""".split()
CMD = {n: i for i, n in enumerate(CMD_NAMES)}
# aliases from atombios.h (same slot, different driver-side names)
CMD_ALIAS = dict(TMDS1EncoderControl='PatchMCSetting', TMDSAEncoderControl='PatchMCSetting',
                 TMDS2EncoderControl='LVTMAEncoderControl', LVTMATransmitterControl='DIG2TransmitterControl',
                 UNIPHYTransmitterControl='DIG1TransmitterControl', DynamicClockGating='EnableDispPowerGating',
                 ReadEDIDFromHWAssistedI2C='ProcessI2cChannelTransaction', LVDSEncoderControl='MC_SEQ_Control',
                 LCD1OutputControl='HW_Misc_Operation', TV1OutputControl='Gfx_Harvesting',
                 DFP1OutputControl='TMDSAOutputControl', DFP2OutputControl='LVTMAOutputControl',
                 CRT1OutputControl='DAC1OutputControl', CRT2OutputControl='DAC2OutputControl')
for _k, _v in CMD_ALIAS.items():
    CMD[_k] = CMD[_v]

DATA_NAMES = """UtilityPipeLine MultimediaCapabilityInfo MultimediaConfigInfo StandardVESA_Timing FirmwareInfo
PaletteData LCD_Info DIGTransmitterInfo AnalogTV_Info SupportedDevicesInfo GPIO_I2C_Info VRAM_UsageByFirmware
GPIO_Pin_LUT VESA_ToInternalModeLUT ComponentVideoInfo PowerPlayInfo CompassionateData SaveRestoreInfo
PPLL_SS_Info OemInfo XTMDS_Info MclkSS_Info Object_Header IndirectIOAccess MC_InitParameter ASIC_VDDC_Info
ASIC_InternalSS_Info TV_VideoMode VRAM_Info MemoryTrainingInfo IntegratedSystemInfo ASIC_ProfilingInfo
VoltageObjectInfo PowerSourceInfo""".split()
DATA = {n: i for i, n in enumerate(DATA_NAMES)}

REF_CLK_10KHZ = 2700          # 27 MHz crystal
ENGINE_CLK_10KHZ = 80000      # 800 MHz
MEMORY_CLK_10KHZ = 110000     # 1100 MHz (GDDR4 on the XT)


# --------------------------------------------------------------------------
# Command tables
# --------------------------------------------------------------------------
def regblock_by(a, sel, step_bytes):
    """reg_block = sel * step (WS[REGPTR]); sel is a PS operand holding 0/1."""
    a.move(WS(0x48), Imm(0))
    L = a.new()
    a.compare(sel, Imm(0))
    a.jump('eq', L)
    a.move(WS(0x48), Imm(step_bytes >> 2))
    a.lbl(L)


def zext(a, ws, src):
    """WS[ws] = zero-extended PS field."""
    a.move(WS(ws), Imm(0))
    if src.align == DW:
        a.move(WS(ws), src)
    else:
        a.move(WS(ws, B0 if src.align >= B0 else W0), src)


def set_bits(a, reg, bits):
    a.or_(REG(reg), Imm(bits))


def clr_bits(a, reg, bits):
    a.and_(REG(reg), Imm(~bits & 0xFFFFFFFF))


def emit_timing(a, w):
    """Program D1/D2CRTC_{H,V}_* from canonical WS fields (current reg block is CRTC1/2)."""
    t0, t1 = WS(30), WS(31)

    def pack(dst_reg, lo_expr, hi_expr):
        lo_expr(t0)
        hi_expr(t1)
        a.shl(t1, 16)
        a.or_(t0, t1)
        a.move(REG(dst_reg), t0)

    def minus1(reg, v):
        a.move(t0, v)
        a.sub(t0, Imm(1))
        a.move(REG(reg), t0)

    def copy(v):
        return lambda t: a.move(t, v)

    def sumv(x, y):
        def f(t):
            a.move(t, x)
            a.add(t, y)
        return f

    def difv(x, y):
        def f(t):
            a.move(t, x)
            a.sub(t, y)
        return f

    minus1(R.D1CRTC_H_TOTAL, w['htot'])
    pack(R.D1CRTC_H_BLANK_START_END, sumv(w['hdisp'], w['ovR']), difv(w['htot'], w['ovL']))
    pack(R.D1CRTC_H_SYNC_A, copy(w['hss']), sumv(w['hss'], w['hsw']))
    a.move(t0, w['misc'])
    a.and_(t0, Imm(0x2))          # HSyncPolarity (1 = active low)
    a.shl(t0, 15)                 # -> bit 16 of H_SYNC_A_CNTL
    a.move(REG(R.D1CRTC_H_SYNC_A_CNTL), t0)
    a.move(REG(R.D1CRTC_H_SYNC_B), Imm(0))
    a.move(REG(R.D1CRTC_H_SYNC_B_CNTL), Imm(0))
    minus1(R.D1CRTC_V_TOTAL, w['vtot'])
    pack(R.D1CRTC_V_BLANK_START_END, sumv(w['vdisp'], w['ovB']), difv(w['vtot'], w['ovT']))
    pack(R.D1CRTC_V_SYNC_A, copy(w['vss']), sumv(w['vss'], w['vsw']))
    a.move(t0, w['misc'])
    a.and_(t0, Imm(0x4))          # VSyncPolarity
    a.shl(t0, 14)                 # -> bit 16
    a.move(REG(R.D1CRTC_V_SYNC_A_CNTL), t0)
    a.move(REG(R.D1CRTC_V_SYNC_B), Imm(0))
    a.move(REG(R.D1CRTC_V_SYNC_B_CNTL), Imm(0))
    a.move(t0, w['misc'])
    a.and_(t0, Imm(0x80))         # Interlace
    a.shr(t0, 7)
    a.move(REG(R.D1CRTC_INTERLACE_CONTROL), t0)


def canon(a):
    return dict(htot=WS(0), hdisp=WS(1), hss=WS(2), hsw=WS(3), vtot=WS(4), vdisp=WS(5), vss=WS(6), vsw=WS(7),
                misc=WS(8), ovR=WS(9), ovL=WS(10), ovB=WS(11), ovT=WS(12), crtc=WS(13))


def t_set_crtc_timing():
    a = Asm('SetCRTC_Timing', 1, 1, 24)
    w = canon(a)
    zext(a, 0, PS(0, W0)); zext(a, 1, PS(0, W16)); zext(a, 2, PS(1, W0)); zext(a, 3, PS(1, W16))
    zext(a, 4, PS(2, W0)); zext(a, 5, PS(2, W16)); zext(a, 6, PS(3, W0)); zext(a, 7, PS(3, W16))
    zext(a, 8, PS(4, W0)); zext(a, 13, PS(4, B16)); zext(a, 9, PS(4, B24))
    zext(a, 10, PS(5, B0)); zext(a, 11, PS(5, B8)); zext(a, 12, PS(5, B16))
    regblock_by(a, WS(13), CRTC2_OFF)
    emit_timing(a, w)
    a.move(WS(0x48), Imm(0))
    a.eot()
    return a


def t_set_crtc_dtd():
    a = Asm('SetCRTC_UsingDTDTiming', 1, 1, 24)
    w = canon(a)
    zext(a, 1, PS(0, W0))                       # hdisp = H_Size
    zext(a, 0, PS(0, W16)); a.add(WS(0), WS(1))  # htot = H_Size + H_Blanking
    zext(a, 5, PS(1, W0))
    zext(a, 4, PS(1, W16)); a.add(WS(4), WS(5))
    zext(a, 2, PS(2, W0)); a.add(WS(2), WS(1))   # hss = H_Size + SyncOffset
    zext(a, 3, PS(2, W16))
    zext(a, 6, PS(3, W0)); a.add(WS(6), WS(5))
    zext(a, 7, PS(3, W16))
    zext(a, 8, PS(4, W0))
    zext(a, 9, PS(4, B16)); a.move(WS(10), WS(9))   # h border (right = left)
    zext(a, 11, PS(4, B24)); a.move(WS(12), WS(11))
    zext(a, 13, PS(5, B0))
    regblock_by(a, WS(13), CRTC2_OFF)
    emit_timing(a, w)
    a.move(WS(0x48), Imm(0))
    a.eot()
    return a


def t_enable_crtc():
    a = Asm('EnableCRTC', 1, 1, 4)
    zext(a, 0, PS(0, B0))
    regblock_by(a, WS(0), CRTC2_OFF)
    off, end = a.new(), a.new()
    a.compare(PS(0, B8), Imm(0))
    a.jump('eq', off)
    set_bits(a, R.D1CRTC_CONTROL, 1)           # CRTC_MASTER_EN
    a.jump('always', end)
    a.lbl(off)
    clr_bits(a, R.D1CRTC_CONTROL, 1)
    a.lbl(end)
    a.move(WS(0x48), Imm(0))
    a.eot()
    return a


def t_enable_crtc_memreq():
    a = Asm('EnableCRTCMemReq', 2, 1, 4)
    zext(a, 0, PS(0, B0))
    regblock_by(a, WS(0), CRTC2_OFF)
    off, end = a.new(), a.new()
    a.compare(PS(0, B8), Imm(0))
    a.jump('eq', off)
    clr_bits(a, R.D1CRTC_CONTROL, 1 << 8)      # DISP_READ_REQUEST_DISABLE = 0
    a.jump('always', end)
    a.lbl(off)
    set_bits(a, R.D1CRTC_CONTROL, 1 << 8)
    a.lbl(end)
    a.move(WS(0x48), Imm(0))
    a.eot()
    return a


def t_blank_crtc():
    a = Asm('BlankCRTC', 1, 1, 8)
    zext(a, 0, PS(0, B0))
    regblock_by(a, WS(0), CRTC2_OFF)
    off, end = a.new(), a.new()
    a.compare(PS(0, B8), Imm(0))
    a.jump('eq', off)
    set_bits(a, R.D1CRTC_BLANK_CONTROL, 1 << 8)    # CRTC_BLANK_DATA_EN
    a.jump('always', end)
    a.lbl(off)
    clr_bits(a, R.D1CRTC_BLANK_CONTROL, 1 << 8)
    a.lbl(end)
    # black colour: B/Cb [9:0]? -> modelled as 10-bit components, R/Cr in [29:20], G/Y in [19:10]
    zext(a, 1, PS(0, W16)); a.shr(WS(1), 6); a.shl(WS(1), 20)      # R/Cr
    zext(a, 2, PS(1, W0)); a.shr(WS(2), 6); a.shl(WS(2), 10)       # G/Y
    zext(a, 3, PS(1, W16)); a.shr(WS(3), 6)                        # B/Cb
    a.or_(WS(1), WS(2)); a.or_(WS(1), WS(3))
    a.move(REG(R.D1CRTC_BLACK_COLOR), WS(1))
    a.move(WS(0x48), Imm(0))
    a.eot()
    return a


def t_set_overscan():
    a = Asm('SetCRTC_OverScan', 1, 1, 12)
    zext(a, 0, PS(2, B0))
    regblock_by(a, WS(0), CRTC2_OFF)
    zext(a, 1, PS(0, W0)); zext(a, 2, PS(0, W16)); a.shl(WS(2), 16); a.or_(WS(2), WS(1))   # left<<16 | right
    a.move(REG(R.D1MODE_EXT_OVERSCAN_LEFT_RIGHT), WS(2))
    zext(a, 3, PS(1, W0)); zext(a, 4, PS(1, W16)); a.shl(WS(4), 16); a.or_(WS(4), WS(3))   # top<<16 | bottom
    a.move(REG(R.D1MODE_EXT_OVERSCAN_TOP_BOTTOM), WS(4))
    a.move(WS(0x48), Imm(0))
    a.eot()
    return a


def t_enable_scaler():
    a = Asm('EnableScaler', 1, 1, 4)
    zext(a, 0, PS(0, B0))
    regblock_by(a, WS(0), CRTC2_OFF)
    off, end = a.new(), a.new()
    a.compare(PS(0, B8), Imm(0))
    a.jump('eq', off)
    a.move(REG(R.D1SCL_SCALER_ENABLE), Imm(1))
    a.jump('always', end)
    a.lbl(off)
    a.move(REG(R.D1SCL_SCALER_ENABLE), Imm(0))
    a.lbl(end)
    a.move(REG(R.D1SCL_UPDATE), Imm(0))
    a.move(WS(0x48), Imm(0))
    a.eot()
    return a


def t_enable_graph_surfaces():
    a = Asm('EnableGraphSurfaces', 1, 1, 8)
    # surface 2 -> D2GRPH, anything else D1GRPH
    a.move(WS(0), Imm(0))
    a.move(WS(0, B0), PS(1, B0))
    a.move(WS(1), Imm(0))
    L = a.new()
    a.compare(WS(0), Imm(2))
    a.jump('ne', L)
    a.move(WS(1), Imm(1))
    a.lbl(L)
    regblock_by(a, WS(1), CRTC2_OFF)
    zext(a, 2, PS(0, W0)); zext(a, 3, PS(0, W16))     # height, width
    a.move(REG(R.D1GRPH_SURFACE_OFFSET_X), Imm(0))
    a.move(REG(R.D1GRPH_SURFACE_OFFSET_Y), Imm(0))
    a.move(REG(R.D1GRPH_X_START), Imm(0))
    a.move(REG(R.D1GRPH_Y_START), Imm(0))
    a.move(REG(R.D1GRPH_X_END), WS(3))
    a.move(REG(R.D1GRPH_Y_END), WS(2))
    a.move(REG(R.D1GRPH_ENABLE), Imm(1))
    a.move(WS(0x48), Imm(0))
    a.eot()
    return a


def t_update_crtc_dbl():
    a = Asm('UpdateCRTC_DoubleBufferRegisters', 1, 1, 4)
    zext(a, 0, PS(0, B0))
    regblock_by(a, WS(0), CRTC2_OFF)
    lock, end = a.new(), a.new()
    a.compare(PS(0, B8), Imm(0))
    a.jump('eq', lock)
    a.move(REG(R.D1CRTC_MASTER_UPDATE_LOCK), Imm(0))      # ATOM_ENABLE: double-buffer latch on
    a.jump('always', end)
    a.lbl(lock)
    a.move(REG(R.D1CRTC_MASTER_UPDATE_LOCK), Imm(1))      # ATOM_DISABLE: hold updates
    a.lbl(end)
    a.move(WS(0x48), Imm(0))
    a.eot()
    return a


def t_select_crtc_source():
    a = Asm('SelectCRTC_Source', 1, 1, 4)
    zext(a, 0, PS(0, B0))      # crtc
    zext(a, 1, PS(0, B8))      # device index
    cases = [(DEV_IDX['CRT1'], 'dacA'), (DEV_IDX['DFP1'], 'tmdsA'), (DEV_IDX['CRT2'], 'dacB'),
             (DEV_IDX['TV1'], 'dacB'), (DEV_IDX['CV'], 'dacB'),
             (DEV_IDX['LCD1'], 'lvtma'), (DEV_IDX['DFP3'], 'lvtma')]
    a.switch(WS(1), cases)
    a.jump('always', 'done')
    for lab, reg in (('dacA', R.DACA_SOURCE_SELECT), ('tmdsA', R.TMDSA_SOURCE_SELECT),
                     ('dacB', R.DACB_SOURCE_SELECT), ('lvtma', R.LVTMA_SOURCE_SELECT)):
        a.lbl(lab)
        a.move(REG(reg), WS(0))
        a.jump('always', 'done')
    a.lbl('done')
    a.eot()
    return a


def pll_regs(n):
    if n == 0:
        return dict(rdsrc=R.EXT1_PPLL_REF_DIV_SRC, rd=R.EXT1_PPLL_REF_DIV, lock=R.EXT1_PPLL_UPDATE_LOCK,
                    upd=R.EXT1_PPLL_UPDATE_CNTL, fb=R.EXT1_PPLL_FB_DIV, pdsrc=R.EXT1_PPLL_POST_DIV_SRC,
                    pd=R.EXT1_PPLL_POST_DIV, ecntl=R.EXT1_PPLL_CNTL, cntl=R.P1PLL_CNTL, ss=R.P1PLL_INT_SS_CNTL)
    return dict(rdsrc=R.EXT2_PPLL_REF_DIV_SRC, rd=R.EXT2_PPLL_REF_DIV, lock=R.EXT2_PPLL_UPDATE_LOCK,
                upd=R.EXT2_PPLL_UPDATE_CNTL, fb=R.EXT2_PPLL_FB_DIV, pdsrc=R.EXT2_PPLL_POST_DIV_SRC,
                pd=R.EXT2_PPLL_POST_DIV, ecntl=R.EXT2_PPLL_CNTL, cntl=R.P2PLL_CNTL, ss=R.P2PLL_INT_SS_CNTL)


def t_set_pixel_clock():
    """SET_PIXEL_CLOCK_PARAMETERS_V2 (frev 1, crev 2)"""
    a = Asm('SetPixelClock', 1, 2, 12)
    zext(a, 0, PS(0, W0))     # pclk (10 kHz)
    zext(a, 1, PS(0, W16))    # ref div
    zext(a, 2, PS(1, W0))     # fb div
    zext(a, 3, PS(1, B16))    # post div
    zext(a, 4, PS(1, B24))    # frac fb div
    zext(a, 5, PS(2, B0))     # ppll
    zext(a, 6, PS(2, B8))     # ref div src
    zext(a, 7, PS(2, B16))    # crtc
    for n in (0, 1):
        pr = pll_regs(n)
        lab, nxt = 'pll%d' % n, 'chk%d' % (n + 1)
        a.lbl('chk%d' % n)
        a.compare(WS(5), Imm(n))
        a.jump('ne', nxt)
        # disabled?
        a.compare(WS(0), Imm(0))
        a.jump('ne', lab)
        a.move(REG(pr['cntl']), Imm(3))          # RESET | POWER_DOWN
        a.jump('always', 'route')
        a.lbl(lab)
        a.move(REG(pr['cntl']), Imm(1))          # hold in reset while reprogramming
        a.move(REG(pr['lock']), Imm(1))
        a.move(REG(pr['rdsrc']), WS(6))
        a.move(REG(pr['rd']), WS(1))
        a.move(WS(8), WS(4)); a.shl(WS(8), 16); a.or_(WS(8), WS(2))
        a.move(REG(pr['fb']), WS(8))             # FB_DIV | frac << 16
        a.move(REG(pr['pdsrc']), Imm(1))
        a.move(REG(pr['pd']), WS(3))
        a.move(REG(pr['upd']), Imm(1))
        a.move(REG(pr['lock']), Imm(0))
        a.delay_us(10)
        a.move(REG(pr['cntl']), Imm(0))          # run
        a.delay_us(50)
        a.jump('always', 'route')
    a.lbl('chk2')
    a.lbl('route')
    # route the PPLL to the CRTC: PCLK_CRTCn_CNTL = ppll index
    a.compare(WS(7), Imm(0))
    a.jump('ne', 'c2')
    a.move(REG(R.PCLK_CRTC1_CNTL), WS(5))
    a.jump('always', 'end')
    a.lbl('c2')
    a.move(REG(R.PCLK_CRTC2_CNTL), WS(5))
    a.lbl('end')
    a.eot()
    return a


def t_get_pixel_clock():
    """PIXEL_CLOCK_PARAMETERS_LAST in: ucPpll(PS[1].B0); out: usPixelClock PS[0].W0"""
    a = Asm('GetPixelClock', 1, 1, 12)
    for n in (0, 1):
        pr = pll_regs(n)
        a.compare(PS(2, B0), Imm(n))
        a.jump('ne', 'n%d' % (n + 1))
        a.move(WS(0), REG(pr['rd']))
        a.move(WS(1), REG(pr['fb']))
        a.and_(WS(1), Imm(0xffff))
        a.move(WS(2), REG(pr['pd']))
        a.jump('always', 'calc')
        a.lbl('n%d' % (n + 1))
    a.move(WS(0), Imm(1)); a.move(WS(1), Imm(0)); a.move(WS(2), Imm(1))
    a.lbl('calc')
    # pclk = REF * fb / (ref_div * post)
    a.mul(WS(1), Imm(REF_CLK_10KHZ))
    a.move(WS(3), WS(WS_QUOTIENT))
    a.mul(WS(0), WS(2))
    a.move(WS(4), WS(WS_QUOTIENT))
    a.compare(WS(4), Imm(0))
    a.jump('eq', 'zero')
    a.div(WS(3), WS(4))
    a.move(WS(5), WS(WS_QUOTIENT))
    a.move(PS(0, W0), WS(5, W0))
    a.eot()
    a.lbl('zero')
    a.move(PS(0, W0), Imm(0))
    a.eot()
    return a


def t_compute_pll():
    """COMPUTE_MEMORY_ENGINE_PLL_PARAMETERS: PS0 ulClock, PS1: B0 action (1 mem, 2 eng), out B16 fb, B24 post"""
    a = Asm('ComputeMemoryEnginePLL', 1, 1, 8)
    a.move(WS(1), Imm(1))                 # post divider: memory = 1
    a.compare(PS(1, B0), Imm(2))
    a.jump('ne', 'go')
    a.move(WS(1), Imm(2))                 # engine = 2
    a.lbl('go')
    a.move(WS(0), PS(0))
    a.mul(WS(0), WS(1))
    a.move(WS(2), WS(WS_QUOTIENT))
    a.add(WS(2), Imm(REF_CLK_10KHZ // 2))
    a.div(WS(2), Imm(REF_CLK_10KHZ))
    a.move(WS(3), WS(WS_QUOTIENT))         # fb div
    a.mul(WS(3), Imm(REF_CLK_10KHZ))
    a.move(WS(4), WS(WS_QUOTIENT))
    a.div(WS(4), WS(1))
    a.move(PS(0), WS(WS_QUOTIENT))         # achieved clock
    a.move(PS(1, B16), WS(3, B0))
    a.move(PS(1, B24), WS(1, B0))
    a.eot()
    return a


def t_set_engine_clock():
    a = Asm('SetEngineClock', 1, 1, 4)
    a.move(PS(1), PS(0))                   # callee args = PS[1..]
    a.move(PS(2), Imm(2))                  # action = engine
    a.call(CMD['ComputeMemoryEnginePLL'])
    zext(a, 0, PS(2, B16))                 # fb
    zext(a, 1, PS(2, B24))                 # post
    a.move(PS(0), PS(1))                   # report achieved clock
    # CG_SPLL_FUNC_CNTL: [0] reset [1] sleep [8:2] ref div [23:16] post_div-1
    a.sub(WS(1), Imm(1)); a.shl(WS(1), 16)
    a.or_(WS(1), Imm(1 | (1 << 2)))
    a.move(REG(R.CG_SPLL_FUNC_CNTL), WS(1))    # reset asserted, ref_div = 1
    a.shl(WS(0), 2)
    a.move(REG(R.CG_SPLL_FUNC_CNTL_3), WS(0))  # FB_DIV << 2
    a.delay_us(10)
    a.and_(REG(R.CG_SPLL_FUNC_CNTL), Imm(0xfffffffe))   # release reset
    a.move(WS(2), Imm(1000))
    a.lbl('poll')                         # wait SPLL_CHG_STATUS (bit 1) clear
    a.test(REG(R.CG_SPLL_STATUS), Imm(2))
    a.jump('eq', 'done')
    a.delay_us(10)
    a.sub(WS(2), Imm(1))
    a.compare(WS(2), Imm(0))
    a.jump('ne', 'poll')
    a.lbl('done')
    a.eot()
    return a


def t_set_memory_clock():
    a = Asm('SetMemoryClock', 1, 1, 4)
    a.move(PS(1), PS(0))
    a.move(PS(2), Imm(1))                  # action = memory
    a.call(CMD['ComputeMemoryEnginePLL'])
    zext(a, 0, PS(2, B16))
    zext(a, 1, PS(2, B24))
    a.move(PS(0), PS(1))
    a.sub(WS(1), Imm(1)); a.shl(WS(1), 16)
    a.or_(WS(1), Imm(1 | (1 << 2)))
    a.move(REG(R.MPLL_FUNC_CNTL), WS(1))
    a.shl(WS(0), 2)
    a.move(REG(R.MPLL_FUNC_CNTL_2), WS(0))
    a.delay_us(10)
    a.and_(REG(R.MPLL_FUNC_CNTL), Imm(0xfffffffe))
    a.move(WS(2), Imm(1000))
    a.lbl('poll')
    a.test(REG(R.MPLL_STATUS), Imm(2))
    a.jump('eq', 'done')
    a.delay_us(10)
    a.sub(WS(2), Imm(1))
    a.compare(WS(2), Imm(0))
    a.jump('ne', 'poll')
    a.lbl('done')
    a.eot()
    return a


def _get_clock(name, fcntl, fcntl3, post_shift_in_fcntl=16):
    a = Asm(name, 1, 1, 4)
    a.move(WS(0), REG(fcntl3)); a.shr(WS(0), 2); a.and_(WS(0), Imm(0xff))        # fb
    a.move(WS(1), REG(fcntl)); a.shr(WS(1), 16); a.and_(WS(1), Imm(0xff)); a.add(WS(1), Imm(1))
    a.mul(WS(0), Imm(REF_CLK_10KHZ))
    a.move(WS(2), WS(WS_QUOTIENT))
    a.div(WS(2), WS(1))
    a.move(PS(0), WS(WS_QUOTIENT))
    a.eot()
    return a


def t_dac_encoder(which):
    """DAC1/DAC2EncoderControl: PS0 pclk W0, standard B16, action B24"""
    en, pd, fo = ((R.DACA_ENABLE, R.DACA_POWERDOWN, R.DACA_FORCE_OUTPUT_CNTL) if which == 1 else
                  (R.DACB_ENABLE, R.DACB_POWERDOWN, R.DACB_FORCE_OUTPUT_CNTL))
    a = Asm('DAC%dEncoderControl' % which, 1, 1, 4)
    a.switch(PS(0, B24), [(0, 'off'), (1, 'on'), (7, 'init')])
    a.eot()
    a.lbl('off')
    a.move(REG(en), Imm(0))
    a.eot()
    a.lbl('on')
    a.move(REG(fo), Imm(0))
    a.move(REG(en), Imm(1))
    a.eot()
    a.lbl('init')
    a.move(REG(fo), Imm(0))
    a.move(REG(en), Imm(0))
    a.move(REG(pd), Imm(0x01010101))
    a.eot()
    return a


def t_dac_output(which):
    pd = R.DACA_POWERDOWN if which == 1 else R.DACB_POWERDOWN
    a = Asm('DAC%dOutputControl' % which, 1, 1, 4)
    a.compare(PS(0, B0), Imm(0))
    a.jump('eq', 'off')
    a.move(REG(pd), Imm(0))
    a.eot()
    a.lbl('off')
    a.move(REG(pd), Imm(0x01010101))
    a.eot()
    return a


def t_tmds_encoder(name, lvtma):
    """TMDS1 (TMDSA) / TMDS2 (LVTMA in TMDS mode) EncoderControl, LVDS_ENCODER_CONTROL_PARAMETERS_V2 layout.
    PS0: pclk W0, misc B16, action B24"""
    off = LVTMA_OFF if lvtma else 0
    cn = R.TMDSA_CNTL + off
    a = Asm(name, 1, 2, 8)
    a.switch(PS(0, B24), [(0, 'off'), (1, 'on')])
    a.eot()                                                 # init: nothing to do
    a.lbl('off')
    a.move(REG(cn), Imm(0))
    a.eot()
    a.lbl('on')
    a.move(REG(R.TMDSA_BIT_DEPTH_CONTROL + off), Imm(0))    # 24bpp, no dither
    a.move(REG(R.TMDSA_COLOR_FORMAT + off), Imm(0))
    a.move(REG(R.TMDSA_DCBALANCER_CONTROL + off), Imm(1))
    a.move(REG(R.TMDSA_DATA_SYNCHRONIZATION + off), Imm(0x101))   # DSINTERNAL | DSEN, then pulse
    a.delay_us(5)
    a.move(REG(R.TMDSA_DATA_SYNCHRONIZATION + off), Imm(0x1))
    a.move(WS(0), Imm(1))                                   # TMDS_EN
    a.move(WS(1), Imm(0)); a.move(WS(1, B0), PS(0, B16))
    a.test(WS(1), Imm(0x8))                                 # HDMI type
    a.jump('eq', 'dvi')
    a.or_(WS(0), Imm(1 << 8))                               # TMDS_HDMI_EN
    a.lbl('dvi')
    a.test(WS(1), Imm(0x1))                                 # dual link
    a.jump('eq', 'sl')
    a.or_(WS(0), Imm(1 << 4))                               # TMDS_DUAL_LINK
    a.lbl('sl')
    a.move(REG(cn), WS(0))
    a.eot()
    return a


def t_tmds_output(name, lvtma):
    """TMDSAOutputControl / LVTMAOutputControl: PS0 B0 action (1 enable, 0 disable; LCD actions ignored)"""
    off = LVTMA_OFF if lvtma else 0
    a = Asm(name, 1, 1, 4)
    a.switch(PS(0, B0), [(0, 'off'), (1, 'on')])
    a.eot()
    a.lbl('off')
    a.move(REG(R.TMDSA_TRANSMITTER_ENABLE + off), Imm(0))
    a.move(REG(R.TMDSA_CLOCK_ENABLE + off), Imm(0))
    a.eot()
    a.lbl('on')
    a.move(REG(R.TMDSA_TRANSMITTER_CONTROL + off), Imm(0))
    a.move(REG(R.TMDSA_CLOCK_ENABLE + off), Imm(1))
    a.move(REG(R.TMDSA_TRANSMITTER_ENABLE + off), Imm(0x1f))
    a.eot()
    return a


def t_lvtma_transmitter():
    """LVTMATransmitterControl (slot DIG2TransmitterControl) v1.3: PS0 pclk W0, config B16, action B24"""
    a = Asm('LVTMATransmitterControl', 1, 3, 8)
    a.switch(PS(0, B24), [(0, 'off'), (1, 'on'), (7, 'init')])
    a.eot()
    a.lbl('off')
    a.move(REG(R.LVTMA_TRANSMITTER_ENABLE), Imm(0))
    a.and_(REG(R.LVTMA_CNTL), Imm(0xfffffffe))
    a.eot()
    a.lbl('init')
    a.move(REG(R.LVTMA_TRANSMITTER_CONTROL), Imm(0))
    a.eot()
    a.lbl('on')
    a.or_(REG(R.LVTMA_CNTL), Imm(1))
    a.move(REG(R.LVTMA_CLOCK_ENABLE), Imm(1))
    a.move(REG(R.LVTMA_TRANSMITTER_ENABLE), Imm(0x1f))
    a.eot()
    return a


def t_dac_load_detect():
    """DAC_LOAD_DETECTION_PARAMETERS: PS0 deviceID W0, dacType B16 (0 A / 1 B), misc B24.
    Result is reported through BIOS_0_SCRATCH CRT1/CRT2 colour bits like a real BIOS."""
    a = Asm('DAC_LoadDetection', 1, 2, 4)
    zext(a, 5, PS(0, B16))
    regblock_by(a, WS(5), DAC_B_OFF)
    a.move(REG(R.DACA_ENABLE), Imm(1))
    a.move(REG(R.DACA_POWERDOWN), Imm(0))
    a.move(REG(R.DACA_COMPARATOR_ENABLE), Imm(1))
    a.delay_ms(1)
    a.move(WS(0), REG(R.DACA_COMPARATOR_OUTPUT))
    a.and_(WS(0), Imm(7))
    a.move(REG(R.DACA_COMPARATOR_ENABLE), Imm(0))
    a.move(WS(0x48), Imm(0))
    a.compare(WS(5), Imm(0))
    a.jump('ne', 'dacb')
    a.and_(REG(R.BIOS_0_SCRATCH), Imm(~0x3 & 0xffffffff))
    a.compare(WS(0), Imm(0))
    a.jump('eq', 'end')
    a.or_(REG(R.BIOS_0_SCRATCH), Imm(ATOM_S0_CRT1_COLOR))
    a.jump('always', 'end')
    a.lbl('dacb')
    a.and_(REG(R.BIOS_0_SCRATCH), Imm(~0x300 & 0xffffffff))
    a.compare(WS(0), Imm(0))
    a.jump('eq', 'end')
    a.or_(REG(R.BIOS_0_SCRATCH), Imm(ATOM_S0_CRT2_COLOR))
    a.lbl('end')
    a.eot()
    return a


def t_adjust_display_pll():
    a = Asm('AdjustDisplayPll', 1, 1, 8)
    a.eot()       # adjusted clock == requested clock (PS0.W0 untouched)
    return a


def t_i2c_unsupported(name, ps):
    a = Asm(name, 1, 1, ps)
    a.move(PS(0, B8), Imm(2))     # ucStatus = HW_ASSISTED_I2C_STATUS_FAILURE: HW engine not modelled
    a.eot()
    return a


def t_stub(name, frev=1, crev=1, ps=4):
    a = Asm(name, frev, crev, ps)
    a.eot()
    return a


def t_asic_registers_init():
    a = Asm('ASIC_RegistersInit', 1, 1, 0)
    for i in range(8):
        a.move(REG(R.BIOS_0_SCRATCH + 4 * i), Imm(0))
    a.eot()
    return a


def t_mc_init(vram_mb):
    a = Asm('MemoryControllerInit', 1, 1, 0)
    top = max(vram_mb // 16, 1) - 1          # FB_LOCATION in 16 MiB units: [15:0] bottom, [31:16] top
    a.move(REG(R.MC_VM_FB_LOCATION), Imm(top << 16))
    a.move(REG(R.MC_VM_AGP_BOT), Imm(0x0fffffff))     # AGP aperture disabled (bot > top)
    a.move(REG(R.MC_VM_AGP_TOP), Imm(0))
    a.eot()
    return a


def t_asic_init():
    """ASIC_Init: PS0 default sclk, PS1 default mclk (10 kHz)."""
    a = Asm('ASIC_Init', 1, 1, 8)
    a.call(CMD['ASIC_RegistersInit'])
    a.call(CMD['MemoryControllerInit'])
    # SetEngineClock/SetMemoryClock take their target at PS[2] (callee window = PS + 2 dwords)
    a.move(PS(2), PS(0))
    a.call(CMD['SetEngineClock'])
    a.move(PS(2), PS(1))
    a.call(CMD['SetMemoryClock'])
    a.move(REG(R.GENERAL_PWRMGT), Imm(0))
    a.eot()
    return a


def build_cmd_tables(vram_mb):
    T = {}
    def add(name, asm):
        T[CMD[name]] = asm
    add('ASIC_Init', t_asic_init())
    add('ASIC_RegistersInit', t_asic_registers_init())
    add('MemoryControllerInit', t_mc_init(vram_mb))
    add('SetEngineClock', t_set_engine_clock())
    add('SetMemoryClock', t_set_memory_clock())
    add('ComputeMemoryEnginePLL', t_compute_pll())
    add('GetEngineClock', _get_clock('GetEngineClock', R.CG_SPLL_FUNC_CNTL, R.CG_SPLL_FUNC_CNTL_3))
    add('GetMemoryClock', _get_clock('GetMemoryClock', R.MPLL_FUNC_CNTL, R.MPLL_FUNC_CNTL_2))
    add('SetPixelClock', t_set_pixel_clock())
    add('GetPixelClock', t_get_pixel_clock())
    add('AdjustDisplayPll', t_adjust_display_pll())
    add('EnableCRTC', t_enable_crtc())
    add('EnableCRTCMemReq', t_enable_crtc_memreq())
    add('BlankCRTC', t_blank_crtc())
    add('SetCRTC_Timing', t_set_crtc_timing())
    add('SetCRTC_UsingDTDTiming', t_set_crtc_dtd())
    add('SetCRTC_OverScan', t_set_overscan())
    add('EnableScaler', t_enable_scaler())
    add('SelectCRTC_Source', t_select_crtc_source())
    add('EnableGraphSurfaces', t_enable_graph_surfaces())
    add('UpdateCRTC_DoubleBufferRegisters', t_update_crtc_dbl())
    add('DAC1EncoderControl', t_dac_encoder(1))
    add('DAC2EncoderControl', t_dac_encoder(2))
    add('DAC1OutputControl', t_dac_output(1))
    add('DAC2OutputControl', t_dac_output(2))
    add('DAC_LoadDetection', t_dac_load_detect())
    add('TMDS1EncoderControl', t_tmds_encoder('TMDS1EncoderControl', False))
    add('TMDS2EncoderControl', t_tmds_encoder('TMDS2EncoderControl', True))
    add('TMDSAOutputControl', t_tmds_output('TMDSAOutputControl', False))
    add('LVTMAOutputControl', t_tmds_output('LVTMAOutputControl', True))
    add('LVTMATransmitterControl', t_lvtma_transmitter())
    add('ProcessI2cChannelTransaction', t_i2c_unsupported('ProcessI2cChannelTransaction', 8))
    add('WriteOneByteToHWAssistedI2C', t_i2c_unsupported('WriteOneByteToHWAssistedI2C', 4))
    add('ReadHWAssistedI2CStatus', t_i2c_unsupported('ReadHWAssistedI2CStatus', 4))
    add('DynamicClockGating', t_stub('DynamicClockGating'))
    add('SetVoltage', t_stub('SetVoltage', 1, 1, 4))
    add('EnableSpreadSpectrumOnPPLL', t_stub('EnableSpreadSpectrumOnPPLL', 1, 2, 16))
    add('GetDisplaySurfaceSize', t_stub('GetDisplaySurfaceSize'))
    add('SpeedFanControl', t_stub('SpeedFanControl'))
    return T


# --------------------------------------------------------------------------
# Data tables
# --------------------------------------------------------------------------
def thdr(size, frev, crev):
    return struct.pack('<HBB', size, frev, crev)


def dtable(frev, crev, body):
    return thdr(4 + len(body), frev, crev) + bytes(body)


def d_firmware_info():
    body = struct.pack('<10I', 0x00010000,                     # ulFirmwareRevision
                       ENGINE_CLK_10KHZ, MEMORY_CLK_10KHZ,     # defaults
                       ENGINE_CLK_10KHZ, MEMORY_CLK_10KHZ,     # driver targets
                       200000, 150000, 133300,                  # max SPLL / MPLL / PPLL outputs
                       ENGINE_CLK_10KHZ, MEMORY_CLK_10KHZ)      # ASIC max
    body += struct.pack('<BBHHH', 120, 0, 1200, 0, 0)           # maxtemp, minBL, VDDC mV, LCD pll out min/max
    body += struct.pack('<II', ENGINE_CLK_10KHZ, 64800)         # 3D engine clock, min pixel PLL out (32 bit)
    body += struct.pack('<10H',
                        2700, 6750, 40000,                       # eng PLL in min/max, out min
                        2700, 6750, 40000,                       # mem PLL in min/max, out min
                        40000,                                   # max pixel clock (400 MHz)
                        200, 4000, 64800)                        # pixel PLL in min/max, out min (16 bit copy)
    body += struct.pack('<HHHBBB', 0, REF_CLK_10KHZ, 0, 0, 0, 0)  # capability, ref clk, RTS loc/size, design id, memmod id
    return dtable(1, 4, body)


DDC_BASES = [0x7e40, 0x7e50, 0x7e60, 0x7e00]   # HW I2C engine line n -> GPIO block (MASK +0, A +4, EN +8, Y +0xc)


def ddc_id(line):
    """ucAccess: HW engine id 1 in [6:4], line mux = line+1 in [3:0] (Apple's RV630HwI2cProxy::isSupported
    wants bit 4 set and (id & 0xf) in 1..4); bit 7 (HW_Capable) stays clear so radeon bit-bangs the GPIO."""
    return 0x10 | (line + 1)


def d_gpio_i2c():
    ent = b''
    for line, base in enumerate(DDC_BASES):
        ent += struct.pack('<8H', base >> 2, (base + 8) >> 2, (base + 12) >> 2, (base + 4) >> 2,
                           base >> 2, (base + 8) >> 2, (base + 12) >> 2, (base + 4) >> 2)
        ent += bytes([ddc_id(line)])
        ent += bytes([0, 0, 0, 0, 8, 8, 8, 8])  # clk shifts 0, data shifts 8
        ent += b'\0\0'
    return dtable(1, 2, ent)


def d_gpio_pin_lut():
    ent = struct.pack('<HBB', R.DC_GPIO_HPD_A >> 2, 0, 0x0b)     # HPD1
    ent += struct.pack('<HBB', R.DC_GPIO_HPD_A >> 2, 8, 0x0c)    # HPD2
    return dtable(1, 1, ent)


def d_vram_usage(vram_mb):
    kb = 64
    start = (vram_mb << 20) - (kb << 10)
    return dtable(1, 3, struct.pack('<IHH', start, kb, 0))


def d_powerplay():
    """ATOM_PPLIB_POWERPLAYTABLE2, fixed-size ("v1") state array: what Apple's PowerPlay library
    (PP_Tables_*) and radeon's parse_power_table_4_5 (frev 4/5) both read.  Two states: boot/low and performance."""
    n_states, st_size, ck_size, nc_size = 2, 4, 16, 24
    st_off = 0x28
    ck_off = st_off + n_states * st_size
    nc_off = ck_off + 2 * ck_size
    total = nc_off + 2 * nc_size
    b = bytearray()
    b += struct.pack('<BBBBB', 2, n_states, st_size, ck_size, nc_size)       # +4 DataRevision .. +8 NonClockSize
    b += struct.pack('<HHH', st_off, ck_off, nc_off)                          # +9 state/clock/nonclock arrays
    # usTableSize = sizeof(ATOM_PPLIB_POWERPLAYTABLE2) (the fixed header incl. common header), NOT the whole table:
    # Lion's PP_Tables parser treats > 0x2d as 'has VCE table offset' and > 0x41 as 'has clock/voltage dependency
    # tables' and then dereferences NULL arrays (kernel panic in getValidClk) when they are absent.
    b += struct.pack('<HHH', 0, 0, st_off)                                    # backbias, voltage time, usTableSize
    b += struct.pack('<I', 0x2)                                               # ulPlatformCaps: POWERPLAY
    b += bytes(8)                                                             # sThermalController: none
    b += struct.pack('<HH', ck_off, nc_off)                                   # boot clock / non-clock info offsets
    b += struct.pack('<BH', 0, 0)                                             # POWERPLAYTABLE2: custom thermal policy
    b = bytes(b)
    assert 4 + len(b) == st_off, len(b)
    out = b
    out += bytes([0, 1, 1, 1, 1, 2, 2, 2][:0])
    out += bytes([0, 0, 0, 0]) + bytes([1, 1, 1, 1])                           # states: [nonclock, clk x3]
    def clk(sclk, mclk, vddc):
        return struct.pack('<HBHBHHHI', sclk & 0xffff, sclk >> 16, mclk & 0xffff, mclk >> 16, vddc, 0, 0, 0)
    out += clk(40000, 50000, 1000) + clk(ENGINE_CLK_10KHZ, MEMORY_CLK_10KHZ, 1200)
    def nc(cls, caps):
        return struct.pack('<HBBIBHII', cls, 0, 0, caps, 0, 0, 0, 0) + bytes(5)
    out += nc(0x0009, 15 << 3) + nc(0x0105, 15 << 3)                           # BOOT|UI_BATTERY ; UI_PERFORMANCE|3DPERF, 16 lanes
    assert len(out) + 4 == total, (len(out) + 4, total)
    return dtable(5, 1, out)


def d_vram_info():
    tim = struct.pack('<IHHBBBBBBBBBBBBBB', MEMORY_CLK_10KHZ, 0, 0, 7, 3, 16, 24, 40, 8, 8, 8, 4, 6, 2, 0, 0, 0) + b'\0\0'
    assert len(tim) == 24, len(tim)
    memfmt = struct.pack('<IHH', 0, 0, 0) + bytes([0x30, 0x01, 12, 9, 8, 0, 1, 0, 0, 0, 0, 0]) + tim * 5
    assert len(memfmt) == 140
    mod = struct.pack('<IHHHBBBBBB', 0x00000000, 156, 0, 0, 0, 8, 0, 0, 0, 0) + memfmt
    assert len(mod) == 156, len(mod)
    body = struct.pack('<HHH', 0, 0, 0) + bytes(9) + bytes([1]) + mod
    return dtable(1, 3, body)


def d_supported_devices():
    n = 16
    conn = [b'\0\0'] * n
    # asConnInfo: ucConnectorInfo (hi nibble type, lo nibble DAC), ucI2cId
    conn[DEV_IDX['CRT1']] = bytes([(2 << 4) | 0, ddc_id(0)])      # DVI-I, DAC A, DDC1
    conn[DEV_IDX['DFP1']] = bytes([(2 << 4) | 0, ddc_id(0)])
    conn[DEV_IDX['CRT2']] = bytes([(1 << 4) | 1, ddc_id(1)])      # VGA, DAC B, DDC2
    dev = ATOM_DEVICE_CRT1 | ATOM_DEVICE_DFP1 | ATOM_DEVICE_CRT2
    body = struct.pack('<H', dev) + b''.join(conn) + bytes([0xff] * n)
    return dtable(2, 1, body)


def objid(typ, enum, oid):
    return (typ << 12) | (enum << 8) | oid


def d_object_header():
    GPU = objid(1, 1, 0)
    ENC_DAC1 = objid(2, 1, 0x15)      # ENCODER_OBJECT_ID_INTERNAL_KLDSCP_DAC1
    ENC_DAC2 = objid(2, 1, 0x16)
    ENC_TMDS1 = objid(2, 1, 0x13)     # ENCODER_OBJECT_ID_INTERNAL_KLDSCP_TMDS1
    CON_DVI = objid(3, 1, 0x01)       # CONNECTOR_OBJECT_ID_SINGLE_LINK_DVI_I
    CON_VGA = objid(3, 1, 0x05)       # CONNECTOR_OBJECT_ID_VGA
    HDR = 4 + 12                      # header: 4 + 6 u16
    paths = [(ATOM_DEVICE_CRT1, CON_DVI, [ENC_DAC1]), (ATOM_DEVICE_DFP1, CON_DVI, [ENC_TMDS1]),
             (ATOM_DEVICE_CRT2, CON_VGA, [ENC_DAC2])]
    pt = bytes([len(paths), 0, 0, 0])
    for tag, con, encs in paths:
        pt += struct.pack('<HHHH', tag, 8 + 2 * len(encs), con, GPU) + b''.join(struct.pack('<H', e) for e in encs)
    # records
    def i2c_rec(i2c_id): return bytes([1, 4, i2c_id, 0])
    def hpd_rec(gpio_id): return bytes([2, 4, gpio_id, 1])
    def devtag_rec(devs):
        r = bytes([4, 4 + 8 * len(devs), len(devs), 0])
        for d in devs:
            r += struct.pack('<IHH', 0, d, 0)
        return r
    end = bytes([0xff, 0])
    blob = bytearray()
    def put(b):
        off = len(blob); blob.extend(b); return off
    # layout sections: connector table, router table, encoder table, path table; srcdst + records after
    def srcdst(src, dst):
        return bytes([len(src)]) + b''.join(struct.pack('<H', s) for s in src) + \
               bytes([len(dst)]) + b''.join(struct.pack('<H', d) for d in dst)
    recs = {}
    sd = {}
    recs[CON_DVI] = i2c_rec(ddc_id(0)) + hpd_rec(0x0b) + devtag_rec([ATOM_DEVICE_CRT1, ATOM_DEVICE_DFP1]) + end
    recs[CON_VGA] = i2c_rec(ddc_id(1)) + devtag_rec([ATOM_DEVICE_CRT2]) + end
    for e in (ENC_DAC1, ENC_DAC2, ENC_TMDS1):
        recs[e] = end
    sd[CON_DVI] = srcdst([ENC_DAC1, ENC_TMDS1], [])
    sd[CON_VGA] = srcdst([ENC_DAC2], [])
    sd[ENC_DAC1] = srcdst([GPU], [CON_DVI])
    sd[ENC_TMDS1] = srcdst([GPU], [CON_DVI])
    sd[ENC_DAC2] = srcdst([GPU], [CON_VGA])
    cons = [CON_DVI, CON_VGA]
    encs = [ENC_DAC1, ENC_TMDS1, ENC_DAC2]
    ntabs = 4 + 8 * len(cons) + 4 + 4 + 8 * len(encs) + len(pt)
    # compute offsets
    con_off = HDR
    rtr_off = con_off + 4 + 8 * len(cons)
    enc_off = rtr_off + 4
    path_off = enc_off + 4 + 8 * len(encs)
    pos = path_off + len(pt)
    area = bytearray()
    ref = {}
    for oid in cons + encs:
        ref[oid] = (pos + len(area),)
        area += sd[oid]
        ref[oid] = (ref[oid][0], pos + len(area))
        area += recs[oid]
    def objtab(ids):
        t = bytes([len(ids), 0, 0, 0])
        for o in ids:
            t += struct.pack('<HHHH', o, ref[o][0], ref[o][1], 0)
        return t
    body = struct.pack('<HHHHHH', ATOM_DEVICE_CRT1 | ATOM_DEVICE_DFP1 | ATOM_DEVICE_CRT2,
                       con_off, rtr_off, enc_off, 0, path_off)
    body += objtab(cons) + bytes([0, 0, 0, 0]) + objtab(encs) + pt + bytes(area)
    return dtable(1, 2, body)


def d_iio():
    return dtable(1, 1, bytes([0, 0, 0]))


# --------------------------------------------------------------------------
# ROM assembly
# --------------------------------------------------------------------------
CHIPS = {'rv630': dict(device=0x9588, name='RV630', board='ATI Radeon HD 2600 XT',
                       part='113-B20201-100', ver='BK-ATI VER011.008.000.003.029532')}


def build_rom(chip='rv630', vram_mb=256, subsys=(0x1002, 0x9588), rom_kb=64):
    ci = CHIPS[chip]
    img = bytearray(rom_kb * 1024)

    def put(off, data):
        img[off:off + len(data)] = data

    # --- legacy header
    put(0x00, b'\x55\xaa')
    blocks = min(rom_kb * 2, 255)                 # size byte in 512 byte blocks (max 127.5 KiB; QEMU pads to the pow2 BAR size)
    img[2] = blocks
    put(0x03, b'\xe9' + struct.pack('<h', 0x80 - 6))   # jmp init stub
    put(0x18, struct.pack('<H', 0xb0))            # PCIR offset
    put(0x1e, b'IBM VGA Compatible\0')
    put(0x30, b' 761295520')
    put(0x40, b'\0')
    put(0x44, b'ATOMBIOS\0'[:4])
    # 0x48: pointer to ATOM_ROM_HEADER
    atom_hdr = 0x100
    put(0x48, struct.pack('<H', atom_hdr))
    # x86 init stub: xor ax,ax ; retf  (nothing to POST: device model has no legacy VGA BIOS)
    put(0x80, b'\x31\xc0\xcb')
    # 0x6e: byte offset of the BIOS name string (Lion's ATI2600Controller::getBIOSInfo strncpy's 32 bytes
    # from rom+rom[0x6e]; 0 => kIOReturnNoResources and the controller never starts)
    put(0x6e, bytes([0x90]))
    put(0x90, b'ATI Radeon HD 2600 XT\0')
    # --- PCIR (PCI 2.3 data structure, revision 0)
    put(0xb0, b'PCIR' + struct.pack('<HHHHBBBBHHBBH', 0x1002, ci['device'], 0, 0x18, 0, 0x00, 0x00, 0x03,
                                    blocks, 0, 0, 0x80, 0))
    # --- strings
    msg = ('\r\n\r\nKiloScale %s XT GDDR4 %dM 800e/1100m\r\n' % (ci['name'], vram_mb)).encode()
    strs = bytearray()
    msg_off = 0x200
    put(msg_off, msg + b'\0')
    p = msg_off + len(msg) + 1
    for s in (ci['board'], ci['part'], ci['ver'], 'ATOMBIOS BK-ATI VER011.008',
              'KiloScale synthetic VBIOS (mkatom.py)', '113-KILO-2600XT'):
        put(p, s.encode() + b'\0')
        p += len(s) + 1
    # --- tables
    pos = 0x400
    def alloc(blob, align=2):
        nonlocal pos
        pos = (pos + align - 1) & ~(align - 1)
        off = pos
        put(off, blob)
        pos += len(blob)
        return off

    cmds = build_cmd_tables(vram_mb)
    cmd_off = {}
    for idx in sorted(cmds):
        cmd_off[idx] = alloc(cmds[idx].build())
    data_off = {}
    for name, blob in (('FirmwareInfo', d_firmware_info()), ('GPIO_I2C_Info', d_gpio_i2c()),
                       ('GPIO_Pin_LUT', d_gpio_pin_lut()), ('VRAM_UsageByFirmware', d_vram_usage(vram_mb)),
                       ('PowerPlayInfo', d_powerplay()), ('VRAM_Info', d_vram_info()),
                       ('SupportedDevicesInfo', d_supported_devices()), ('Object_Header', d_object_header()),
                       ('IndirectIOAccess', d_iio())):
        data_off[DATA[name]] = alloc(blob)
    nc, nd = len(CMD_NAMES), len(DATA_NAMES)
    mct = thdr(4 + 2 * nc, 1, 1) + b''.join(struct.pack('<H', cmd_off.get(i, 0)) for i in range(nc))
    mdt = thdr(4 + 2 * nd, 1, 1) + b''.join(struct.pack('<H', data_off.get(i, 0)) for i in range(nd))
    mct_off = alloc(mct)
    mdt_off = alloc(mdt)
    assert pos < len(img) - 16, 'ROM too small'
    # --- ATOM_ROM_HEADER
    h = thdr(0x24, 1, 1) + b'ATOM'
    h += struct.pack('<11H', 0, 0, 0, 0, msg_off, 0, 0, 0, subsys[0], subsys[1], 0xb0)
    h += struct.pack('<HH', mct_off, mdt_off) + bytes([0, 0])
    assert len(h) == 0x24
    put(atom_hdr, h)
    # checksum: byte sum of the whole image == 0
    img[-1] = (-sum(img[:-1])) & 0xff
    return bytes(img)


def main():
    ap = argparse.ArgumentParser(description='Generate a synthetic AtomBIOS PCI option ROM')
    ap.add_argument('-o', '--output', required=True)
    ap.add_argument('--chip', default='rv630', choices=sorted(CHIPS))
    ap.add_argument('--vram-mb', type=int, default=256)
    ap.add_argument('--subsys', default='1002:9588', help='subsystem vendor:device (hex)')
    ap.add_argument('--rom-kb', type=int, default=64)
    args = ap.parse_args()
    sv, sd = (int(x, 16) for x in args.subsys.split(':'))
    rom = build_rom(args.chip, args.vram_mb, (sv, sd), args.rom_kb)
    with open(args.output, 'wb') as f:
        f.write(rom)
    print('wrote %s (%d bytes)' % (args.output, len(rom)))


if __name__ == '__main__':
    main()
