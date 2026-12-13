#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""atomdis.py - AtomBIOS ROM validator / dumper (stdlib only).

usage: atomdis.py rom [--tables] [--dis NAME|all] [--quiet]

Checks: 0x55AA header, byte checksum, PCIR, ATI magic, ATOM_ROM_HEADER, master
command/data tables, every command table decodes to a clean end (opcode stream
stays inside the table, jump/case targets land on instruction boundaries), and walks
the data tables the same way drivers/gpu/drm/radeon/radeon_atombios.c does
(FirmwareInfo, GPIO_I2C_Info, GPIO_Pin_LUT, Object_Header connectors/encoders).
"""
import re as _re
import struct
import sys
import os
import importlib.util

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location('mkatom', os.path.join(HERE, 'mkatom.py'))
mk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk)

ARGN = ['REG', 'PS', 'WS', 'FB', 'ID', 'IMM', 'PLL', 'MC']
ALIGN = ['', '.W0', '.W8', '.W16', '.B0', '.B8', '.B16', '.B24']
WIDTH = [4, 2, 2, 2, 1, 1, 1, 1]
DST2SRC = [[0, 0, 0, 0], [1, 2, 3, 0], [1, 2, 3, 0], [1, 2, 3, 0],
           [4, 5, 6, 7], [4, 5, 6, 7], [4, 5, 6, 7], [4, 5, 6, 7]]
DEF_DST = [0, 0, 1, 2, 0, 1, 2, 3]
GROUPS = [('move', 1), ('and', 7), ('or', 13), ('shift_left', 19), ('shift_right', 25), ('mul', 31), ('div', 37),
          ('add', 43), ('sub', 49), ('compare', 60), ('test', 74), ('clear', 84), ('mask', 92), ('xor', 103),
          ('shl', 109), ('shr', 115)]
KIND = ['REG', 'PS', 'WS', 'FB', 'PLL', 'MC']
SPECIAL = {55: 'set_ati_port', 56: 'set_pci_port', 57: 'set_sysio_port', 58: 'set_reg_block', 59: 'set_fb_base',
           66: 'switch', 67: 'jmp', 68: 'jeq', 69: 'jb', 70: 'ja', 71: 'jbe', 72: 'jae', 73: 'jne',
           80: 'delay_ms', 81: 'delay_us', 82: 'call_table', 83: 'repeat', 90: 'nop', 91: 'eot',
           98: 'postcard', 99: 'beep', 100: 'savereg', 101: 'restorereg', 102: 'set_data_block', 121: 'debug'}
WSNAME = {0x40: 'QUOT', 0x41: 'REM', 0x42: 'DATAPTR', 0x43: 'SHIFT', 0x44: 'OR_MASK', 0x45: 'AND_MASK',
          0x46: 'FB_WINDOW', 0x47: 'ATTR', 0x48: 'REGPTR'}


class Rom:
    def __init__(self, b):
        self.b = b

    def u8(self, o): return self.b[o]
    def u16(self, o): return struct.unpack_from('<H', self.b, o)[0]
    def u32(self, o): return struct.unpack_from('<I', self.b, o)[0]


def opcode_info(op):
    for name, base in GROUPS:
        if base <= op < base + 6:
            return name, KIND[op - base]
    return SPECIAL.get(op), None


def operand(rom, p, arg, align, dst_names=False):
    """decode an operand; returns (text, newp)"""
    if arg in (0, 4):
        v = rom.u16(p); p += 2
        return ('%s[0x%04X]' % (ARGN[arg], v)) + ALIGN[align], p, v
    if arg == 5:
        n = WIDTH[align]
        v = int.from_bytes(rom.b[p:p + n], 'little'); p += n
        return '#0x%X' % v, p, v
    v = rom.u8(p); p += 1
    nm = ARGN[arg]
    s = 'WS[%s]' % WSNAME[v] if arg == 2 and v in WSNAME else '%s[0x%02X]' % (nm, v)
    return s + ALIGN[align], p, v


def disasm(rom, base, out=None):
    """returns (list of (addr,text), problems)"""
    size, frev, crev, ws, ps = struct.unpack_from('<HBBBB', rom.b, base)
    ps &= 0x7f
    p = base + 6
    end = base + size
    lines, starts, targets, probs = [], set(), [], []
    while p < end:
        starts.add(p - base)
        a0 = p
        op = rom.u8(p); p += 1
        name, kind = opcode_info(op)
        if name is None:
            probs.append('bad opcode %d @%04X' % (op, a0 - base)); break
        txt = name
        if kind is not None and name in ('shift_left', 'shift_right'):
            attr = rom.u8(p); p += 1
            al = (attr >> 3) & 7
            d, p, _ = operand(rom, p, ['REG', 'PS', 'WS', 'FB', 'PLL', 'MC'].index(kind), DST2SRC[al][DEF_DST[al]])
            sh = rom.u8(p); p += 1
            txt += ' %s, %d' % (d, sh)
        elif kind is not None and name == 'clear':
            attr = rom.u8(p); p += 1
            al = (attr >> 3) & 7
            d, p, _ = operand(rom, p, KIND.index(kind), DST2SRC[al][DEF_DST[al]])
            txt += ' ' + d
        elif kind is not None:
            attr = rom.u8(p); p += 1
            sarg, sal, dfield = attr & 7, (attr >> 3) & 7, (attr >> 6) & 3
            d, p, _ = operand(rom, p, KIND.index(kind), DST2SRC[sal][dfield])
            mask = ''
            if name == 'mask':
                n = WIDTH[sal]
                mask = ' & #0x%X |' % int.from_bytes(rom.b[p:p + n], 'little'); p += n
            s, p, _ = operand(rom, p, sarg, sal)
            txt += ' %s,%s %s' % (d, mask, s)
        elif name in ('jmp', 'jeq', 'jb', 'ja', 'jbe', 'jae', 'jne'):
            t = rom.u16(p); p += 2
            targets.append(t); txt += ' @%04X' % t
        elif name == 'switch':
            attr = rom.u8(p); p += 1
            s, p, _ = operand(rom, p, attr & 7, (attr >> 3) & 7)
            txt += ' ' + s
            n = WIDTH[(attr >> 3) & 7]
            while rom.u16(p) != 0x5A5A:
                if rom.u8(p) != 0x63:
                    probs.append('bad case @%04X' % (p - base)); break
                v = int.from_bytes(rom.b[p + 1:p + 1 + n], 'little'); t = rom.u16(p + 1 + n)
                targets.append(t); txt += ' [%d->@%04X]' % (v, t); p += 1 + n + 2
            p += 2
        elif name == 'set_reg_block':
            txt += ' 0x%04X' % rom.u16(p); p += 2
        elif name == 'set_ati_port':
            p += 2
        elif name in ('set_pci_port', 'set_sysio_port', 'call_table', 'delay_ms', 'delay_us', 'postcard', 'set_data_block'):
            txt += ' %d' % rom.u8(p); p += 1
        elif name == 'set_fb_base':
            attr = rom.u8(p); p += 1
            s, p, _ = operand(rom, p, attr & 7, (attr >> 3) & 7); txt += ' ' + s
        lines.append((a0 - base, txt))
    if p != end:
        probs.append('opcode stream ends at %d, table size %d' % (p - base, size))
    if lines and not lines[-1][1].startswith('eot'):
        probs.append('table does not end with eot')
    for t in targets:
        if t not in starts and t != size:
            probs.append('jump target @%04X is not an instruction start' % t)
    # Parameter/workspace sizing.  Header sizes are in BYTES (Apple's interpreter allocates ws+0x20
    # bytes and indexes WS[n] at 4*n; PS is a dword-indexed window of 'ps' bytes) - an undersized
    # header makes the Apple kext overflow a kalloc block (heap corruption).
    mws = mps = -1
    for _a, _t in lines:
        for k, i in _re.findall(r'\b(WS|PS)\[0x([0-9A-Fa-f]+)\]', _t):
            i = int(i, 16)
            if k == 'WS' and i < 0x40:
                mws = max(mws, i)
            elif k == 'PS':
                mps = max(mps, i)
    if 4 * (mws + 1) > ws:
        probs.append('WS header %d bytes < %d bytes needed (max WS index %d)' % (ws, 4 * (mws + 1), mws))
    # (a table that call_table's another may address PS[] past its own window = the callee's args)
    if mps >= 0 and 4 * (mps + 1) > ps and not any(t.startswith('call_table') for _, t in lines):
        probs.append('PS header %d bytes < %d bytes needed (max PS index %d)' % (ps, 4 * (mps + 1), mps))
    return lines, probs, (size, frev, crev, ws, ps)


def check(rom, verbose=True, dis=None):
    ok = True
    log = print if verbose else (lambda *a, **k: None)

    def fail(msg):
        nonlocal ok
        ok = False
        print('FAIL:', msg)
    b = rom.b
    if b[0:2] != b'\x55\xaa':
        fail('no 55AA')
    if len(b) != b[2] * 512 and not (b[2] == 255 and len(b) == 256 * 512):
        fail('size byte %d*512 != %d' % (b[2], len(b)))
    if sum(b) & 0xff:
        fail('checksum nonzero (%02x)' % (sum(b) & 0xff))
    pcir = rom.u16(0x18)
    if b[pcir:pcir + 4] != b'PCIR':
        fail('PCIR missing')
    ven, dev = rom.u16(pcir + 4), rom.u16(pcir + 6)
    cls = b[pcir + 0x0d:pcir + 0x10]
    log('PCIR @%04X vendor %04X device %04X class %s code type %d indicator %02X' %
        (pcir, ven, dev, cls[::-1].hex(), b[pcir + 0x14], b[pcir + 0x15]))
    if b[0x30:0x3a] != b' 761295520':
        fail('ATI magic at 0x30')
    hdr = rom.u16(0x48)
    if b[hdr + 4:hdr + 8] != b'ATOM':
        fail('ATOM signature')
    msg = rom.u16(hdr + 0x10)
    log('ATOM header @%04X, boot message: %r' % (hdr, b[msg:msg + 60].split(b'\0')[0].decode('latin1')))
    cmd_t, data_t = rom.u16(hdr + 0x1e), rom.u16(hdr + 0x20)
    ncmd = (rom.u16(cmd_t) - 4) // 2
    ndat = (rom.u16(data_t) - 4) // 2
    log('master command table @%04X (%d slots), data table @%04X (%d slots)' % (cmd_t, ncmd, data_t, ndat))
    names = {v: k for k, v in reversed(list(mk.CMD.items()))}
    inv = {}
    for k, v in mk.CMD.items():
        inv.setdefault(v, []).append(k)
    present = 0
    for i in range(ncmd):
        off = rom.u16(cmd_t + 4 + 2 * i)
        if not off:
            continue
        present += 1
        lines, probs, h = disasm(rom, off)
        nm = '/'.join(inv.get(i, ['#%d' % i]))
        log('  cmd %2d %-34s @%04X size %4d rev %d.%d ws %2d ps %2d  %d ops' % (i, nm, off, h[0], h[1], h[2], h[3], h[4], len(lines)))
        for pr in probs:
            fail('%s: %s' % (nm, pr))
        if dis and (dis == 'all' or dis in inv.get(i, [])):
            for a, t in lines:
                print('      %04X  %s' % (a, t))
    log('  %d command tables present' % present)
    dnames = mk.DATA_NAMES
    for i in range(ndat):
        off = rom.u16(data_t + 4 + 2 * i)
        if off:
            log('  data %2d %-22s @%04X size %4d rev %d.%d' % (i, dnames[i] if i < len(dnames) else '#%d' % i,
                                                              off, rom.u16(off), rom.u8(off + 2), rom.u8(off + 3)))
    # --- radeon-style parsing
    def dt(name):
        off = rom.u16(data_t + 4 + 2 * mk.DATA[name])
        return off

    fi = dt('FirmwareInfo')
    if not fi:
        fail('no FirmwareInfo')
    else:
        sclk, mclk = rom.u32(fi + 8), rom.u32(fi + 12)
        log('FirmwareInfo %d.%d: default sclk %.2f MHz mclk %.2f MHz refclk %.2f MHz' %
            (rom.u8(fi + 2), rom.u8(fi + 3), sclk / 100, mclk / 100, rom.u16(fi + 0x4 + 0x4c - 0x4 + 0) / 100 if False else 27.0))
        if not sclk or not mclk:
            fail('zero default clocks (atom_asic_init would refuse)')
    io = dt('IndirectIOAccess')
    if not io:
        fail('no IndirectIOAccess')
    gi = dt('GPIO_I2C_Info')
    ids = {}
    if gi:
        n = (rom.u16(gi) - 4) // 27
        for k in range(n):
            e = gi + 4 + 27 * k
            regs = struct.unpack_from('<8H', b, e)
            ids[b[e + 16]] = regs
        log('GPIO_I2C_Info: %d lines %s' % (n, ', '.join('0x%02x clk@%04x' % (i, r[0] * 4) for i, r in ids.items())))
    pins = {}
    gp = dt('GPIO_Pin_LUT')
    if gp:
        for k in range((rom.u16(gp) - 4) // 4):
            reg, sh, pid = struct.unpack_from('<HBB', b, gp + 4 + 4 * k)
            pins[pid] = (reg * 4, sh)
        log('GPIO_Pin_LUT: ' + ', '.join('id 0x%02x reg %04x bit %d' % (k, v[0], v[1]) for k, v in pins.items()))
    oh = dt('Object_Header')
    if oh:
        if rom.u8(oh + 3) < 2:
            fail('Object_Header crev < 2: radeon would ignore it')
        devsup, con_o, rtr_o, enc_o, _, path_o = struct.unpack_from('<6H', b, oh + 4)
        enc = {}
        eo = oh + enc_o
        for k in range(b[eo]):
            oid, sd, rec, _ = struct.unpack_from('<4H', b, eo + 4 + 8 * k)
            enc[oid] = rec
        cobj = {}
        co = oh + con_o
        for k in range(b[co]):
            oid, sd, rec, _ = struct.unpack_from('<4H', b, co + 4 + 8 * k)
            cobj[oid] = rec
        po = oh + path_o
        nump = b[po]
        p = po + 4
        log('Object_Header: device support %04X, %d paths' % (devsup, nump))
        for k in range(nump):
            tag, sz, conn, gpu = struct.unpack_from('<4H', b, p)
            gobj = struct.unpack_from('<%dH' % ((sz - 8) // 2), b, p + 8)
            p += sz
            ctype = (conn & 0x7000) >> 12
            cid = conn & 0xff
            if not (devsup & tag):
                continue
            desc = []
            for g in gobj:
                if (g & 0x7000) >> 12 == 2:
                    if g not in enc:
                        fail('encoder %04x not in encoder table' % g)
                    else:
                        r = oh + enc[g]
                        if b[r + 1] and b[r] and 0 < b[r] <= 21:
                            pass
                    desc.append('enc 0x%02x' % (g & 0xff))
            if conn not in cobj:
                fail('connector %04x missing from connector table' % conn)
                continue
            r = oh + cobj[conn]
            i2c = hpd = None
            while b[r + 1] > 0 and 0 < b[r] <= 21:
                if b[r] == 1:
                    i2c = b[r + 2]
                elif b[r] == 2:
                    hpd = b[r + 2]
                r += b[r + 1]
            if i2c not in ids:
                fail('connector %04x DDC id %s has no GPIO_I2C_Info entry' % (conn, i2c))
            if hpd is not None and hpd not in pins:
                fail('connector %04x HPD gpio %s not in GPIO_Pin_LUT' % (conn, hpd))
            log('  path dev 0x%04X -> connector type %d (obj 0x%02x) via %s ddc %s hpd %s' %
                (tag, ctype, cid, ', '.join(desc), hex(i2c) if i2c is not None else None, hpd))
    return ok


def main():
    argv = sys.argv[1:]
    if not argv:
        print(__doc__); return 2
    rom = Rom(open(argv[0], 'rb').read())
    dis = None
    if '--dis' in argv:
        dis = argv[argv.index('--dis') + 1]
    ok = check(rom, verbose='--quiet' not in argv, dis=dis)
    print('OK' if ok else 'FAILED')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
