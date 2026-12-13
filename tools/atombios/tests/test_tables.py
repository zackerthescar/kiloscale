#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Runs the generated AtomBIOS ROM through Linux's real atom.c interpreter (userspace build).

The kernel sources (GPL-2.0, not vendored) are fetched into .build/atomtest/ on first run.
Usage: python3 tools/atombios/tests/test_tables.py [-v]     (also works under pytest)
"""
import os
import re
import subprocess
import sys
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
sys.path.insert(0, os.path.join(HERE, '..'))
import mkatom as mk  # noqa: E402

WORK = os.path.join(ROOT, '.build', 'atomtest')
BASE = 'https://raw.githubusercontent.com/torvalds/linux/master/drivers/gpu/drm/radeon/'
KFILES = ['atom.c', 'atom.h', 'atom-bits.h', 'atom-types.h', 'atombios.h', 'ObjectID.h']
VERBOSE = '-v' in sys.argv


def build():
    os.makedirs(WORK, exist_ok=True)
    for f in KFILES:
        p = os.path.join(WORK, f)
        if not os.path.exists(p):
            urllib.request.urlretrieve(BASE + f, p)
    exe = os.path.join(WORK, 'atomtest')
    srcs = [os.path.join(HERE, 'harness.c'), os.path.join(WORK, 'atom.c')]
    if not os.path.exists(exe) or any(os.path.getmtime(s) > os.path.getmtime(exe) for s in srcs):
        subprocess.check_call(['gcc', '-g', '-O0', '-w', '-I', os.path.join(HERE, 'shim'), '-I', WORK,
                               '-o', exe] + srcs)
    return exe


class Run:
    def __init__(self, rom_path):
        self.exe = build()
        self.rom = rom_path

    def go(self, *cmds):
        s = ''
        for c in cmds:
            if isinstance(c, tuple):
                s += '%s %d %s\n' % (c[0], mk.CMD[c[0]], ' '.join('0x%x' % x for x in c[1:]))
            else:
                s += c + '\n'
        out = subprocess.run([self.exe, self.rom], input=s, capture_output=True, text=True, check=True).stdout
        if VERBOSE:
            print(out)
        return out

    @staticmethod
    def writes(out):
        return [(int(a, 16), int(b, 16)) for a, b in re.findall(r'^  W ([0-9a-f]+) <= ([0-9a-f]+)$', out, re.M)]


def timing_args(ht, hd, hss, hsw, vt, vd, vss, vsw, misc, crtc):
    return (ht | hd << 16, hss | hsw << 16, vt | vd << 16, vss | vsw << 16, misc | crtc << 16, 0)


def main():
    rom = os.path.join(WORK, 'test.rom')
    os.makedirs(WORK, exist_ok=True)
    open(rom, 'wb').write(mk.build_rom())
    r = Run(rom)
    n = 0

    def expect(cond, what):
        nonlocal n
        n += 1
        if not cond:
            print('FAIL:', what)
            sys.exit(1)

    # parse + ASIC_Init
    o = r.go('%A')
    expect('ATOM BIOS: KiloScale' in o and 'ret=0' in o, 'atom_parse + ASIC_Init returns 0')
    w = dict(Run.writes(o))
    expect(w[0x2180] == 0x000f0000 and w[0x600] & 1 == 0, 'ASIC_Init programs MC_VM_FB_LOCATION and releases SPLL reset')

    # 1024x768@60 on CRTC1
    o = r.go(('SetCRTC_Timing',) + timing_args(1344, 1024, 1048, 136, 806, 768, 771, 6, 0x6, 0))
    w = dict(Run.writes(o))
    expect(w[0x6000] == 1343 and w[0x6004] == (1344 << 16 | 1024), 'D1CRTC H_TOTAL / H_BLANK 1024x768')
    expect(w[0x6008] == (1048 | 1184 << 16) and w[0x600c] == 0x10000, 'H_SYNC_A start/end, neg polarity')
    expect(w[0x6020] == 805 and w[0x6024] == (806 << 16 | 768) and w[0x6028] == (771 | 777 << 16), 'V timing 1024x768')
    # 1920x1080@60 on CRTC2 (positive syncs)
    o = r.go(('SetCRTC_Timing',) + timing_args(2200, 1920, 2008, 44, 1125, 1080, 1084, 5, 0, 1))
    w = dict(Run.writes(o))
    expect(w[0x6800] == 2199 and w[0x6804] == (2200 << 16 | 1920) and w[0x6808] == (2008 | 2052 << 16), 'D2CRTC 1920x1080 H')
    expect(w[0x6820] == 1124 and w[0x6824] == (1125 << 16 | 1080) and w[0x680c] == 0 and w[0x682c] == 0, 'D2CRTC 1920x1080 V')
    # DTD path must give the same registers as SetCRTC_Timing
    a = Run.writes(r.go(('SetCRTC_Timing',) + timing_args(1344, 1024, 1048, 136, 806, 768, 771, 6, 0x6, 0)))
    b = Run.writes(r.go(('SetCRTC_UsingDTDTiming', 1024 | 320 << 16, 768 | 38 << 16, 24 | 136 << 16, 3 | 6 << 16, 6, 0)))
    expect(a == b, 'SetCRTC_UsingDTDTiming == SetCRTC_Timing')

    # enable / blank / memreq
    expect(Run.writes(r.go(('EnableCRTC', 0x100))) == [(0x6080, 1)], 'EnableCRTC D1')
    expect(Run.writes(r.go(('EnableCRTC', 0x101))) == [(0x6880, 1)], 'EnableCRTC D2')
    expect(Run.writes(r.go(('BlankCRTC', 0x100)))[0] == (0x6084, 0x100), 'BlankCRTC on')
    expect(Run.writes(r.go(('SelectCRTC_Source', 0x0001)))[:1] == [(0x7804, 1)], 'SelectCRTC_Source CRT1 <- CRTC1 (DACA)')
    expect(Run.writes(r.go(('SelectCRTC_Source', 0x0301)))[:1] == [(0x7884, 1)], 'SelectCRTC_Source DFP1 <- CRTC1 (TMDSA)')

    # pixel clock: PPLL1, 65 MHz
    o = r.go(('SetPixelClock', 6500 | 1 << 16, 0x6c | 0x10 << 16, 0 | 1 << 8 | 0 << 16))
    w = Run.writes(o)
    d = dict(w)
    expect(d[0x404] == 1 and d[0x430] == 0x6c and d[0x43c] == 0x10 and d[0x450] == 0 and d[0x480] == 0, 'SetPixelClock PPLL1')
    # clocks
    o = r.go(('SetEngineClock', 70000), ('GetEngineClock', 0))
    expect(re.findall(r'ps0=([0-9a-f]+)', o) == ['00011238', '00011238'], 'Set/GetEngineClock round trip (702 MHz)')
    # DAC load detection reports through BIOS_0_SCRATCH
    o = r.go('%R 7854 7', ('DAC_LoadDetection', 1), '%D 1724')
    expect('REG 1724 = 00000002' in o, 'DAC_LoadDetection A connected -> ATOM_S0_CRT1_COLOR')
    o = r.go('%R 7a54 0', '%R 1724 300', ('DAC_LoadDetection', 1 | 1 << 16), '%D 1724')
    expect('REG 1724 = 00000000' in o, 'DAC_LoadDetection B not connected -> cleared')
    print('%d checks passed' % n)


if __name__ == '__main__':
    main()


def test_tables():
    main()
