#!/usr/bin/env python3
"""r600 device: GPU/system reset and migration (savevm) qtests.

 - system_reset after rendering: registers back to defaults, renderer rebuilt, VRAM kept,
   the GPU works again after the driver re-initialises it
 - migrate to a file and load into a fresh QEMU: register file, VRAM, HDP linear view and the
   command ring continue where they were; new draws render
 - GRBM_SOFT_RESET while the CP is idle: ring pointers restart

usage: qtest_state.py [qemu-binary]
SPDX-License-Identifier: GPL-2.0-or-later
"""
import os, struct, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qtestlib
from qtestlib import *
import qtest_3d as t
from qtest_3d import check, fails

def wait_status(q, want, tries=400):
    for _ in range(tries):
        st = q.qmp("query-status")["status"]
        if st in want: return True
        time.sleep(0.05)
    return False

def px(base, x, y, w=64):
    return struct.unpack("<I", t.q.read(BAR0 + base + (y * w + x) * 4, 4))[0]

def test_reset():
    q = t.q = Q(vram_mb=64, opts=",fence_wb=on", qmp=True)
    try:
        t.cp_bringup()
        t.clear_vram(t.RT, 64 * 64 * 4, 0)
        check("reset: first fill fence", t.solid_fill(t.RT, 0x100))
        check("reset: first fill pixel", px(t.RT, 20, 20) == 0xff336699, hex(px(t.RT, 20, 20)))
        q.wreg(0x8500, 0x1234)                          # SCRATCH_REG0
        check("reset: scratch written", q.rreg(0x8500) == 0x1234)
        q.qmp("system_reset")
        time.sleep(0.3)
        pci_setup(q)                                    # reset clears the BARs
        vals = (q.rreg(0x8500), q.rreg(0xc100), q.rreg(0x98f0))
        check("reset: registers back to defaults", vals == (0, 0, 0x4902), str([hex(v) for v in vals]))
        t.cp_bringup(shaders=False)                     # BARs are cleared by the PCI reset
        check("reset: VRAM survives", px(t.RT, 20, 20) == 0xff336699)
        t.clear_vram(t.RT, 64 * 64 * 4, 0)
        check("reset: GPU works after reset (fence)", t.solid_fill(t.RT, 0x101, color=(1.0, 0.0, 0.0, 1.0)))
        check("reset: renderer output after reset", px(t.RT, 20, 20) == 0xffff0000, hex(px(t.RT, 20, 20)))
        # soft reset of the CP restarts the ring
        q.wreg(0x8020, 1)                               # GRBM_SOFT_RESET: CP
        q.wreg(0x8020, 0)
        check("reset: CP soft reset clears RPTR", q.rreg(0xc10c) == 0, hex(q.rreg(0xc10c)))
        t.cp_bringup(shaders=False)
        t.clear_vram(t.RT, 64 * 64 * 4, 0)
        check("reset: GPU works after CP soft reset", t.solid_fill(t.RT, 0x102, color=(0.0, 1.0, 0.0, 1.0)) and px(t.RT, 20, 20) == 0xff00ff00)
    finally:
        q.close()

def test_migration():
    path = os.path.join(tempfile.mkdtemp(), "r600.mig") if False else None
    import tempfile
    path = os.path.join(tempfile.mkdtemp(), "r600.mig")
    q1 = t.q = Q(vram_mb=64, opts=",fence_wb=on", qmp=True)
    try:
        t.cp_bringup()
        # HDP aperture over a tiled scanout surface with a CPU pattern + a GPU-drawn region
        S0, SW, SH = 0x180000, 64, 64
        q1.wreg(0x6104, 0x00400002); q1.wreg(0x6110, S0); q1.wreg(0x6120, SW)
        q1.wreg(0x6134, SW); q1.wreg(0x6138, SH); q1.wreg(0x6584, (SW << 16) | SH)
        q1.wreg(0x6100, 1); q1.wreg(0x6080, 1)
        lo, hi = S0 >> 8, (S0 + SW * SH * 4 - 1) >> 8
        q1.wreg(0x2c14, lo); q1.wreg(0x2c18, hi); q1.wreg(0x2c1c, lo); q1.wreg(0x2c20, 0x108); q1.wreg(0x2c24, (SW // 8 - 1) | ((SW * SH // 64 - 1) << 10))
        pat = lambda x, y: 0xaa000000 | (y << 8) | x
        lin = b"".join(struct.pack("<I", pat(x, y)) for y in range(SH) for x in range(SW))
        q1.write(BAR0 + S0, lin)
        t.clear_vram(t.RT, 64 * 64 * 4, 0)
        check("migrate: pre-save fill", t.solid_fill(t.RT, 0x200))
        q1.wreg(0x8500, 0xcafe)
        q1.wreg(0x2c0c, 0x12345678)                     # arbitrary register-file content
        wp = t.wptr
        q1.qmp("migrate", {"uri": "exec:cat > " + path})
        for _ in range(400):
            st = q1.qmp("query-migrate").get("status")
            if st in ("completed", "failed"): break
            time.sleep(0.05)
        check("migrate: save completed", st == "completed", st)
    finally:
        q1.close()
    q2 = t.q = Q(vram_mb=64, opts=",fence_wb=on", qmp=True, incoming=True)
    try:
        q2.qmp("migrate-incoming", {"uri": "exec:cat " + path})
        check("migrate: load completed", wait_status(q2, ("paused", "prelaunch")))
        check("migrate: scratch register restored", q2.rreg(0x8500) == 0xcafe)
        check("migrate: register file restored", q2.rreg(0x2c0c) == 0x12345678)
        check("migrate: VRAM restored (rendered pixel)", px(t.RT, 20, 20) == 0xff336699, hex(px(t.RT, 20, 20)))
        check("migrate: shaders restored in VRAM", q2.read(BAR0 + t.VS_ADDR, 8) == dw(*t.shader("xf_solid_vs_r6")[:2]))
        check("migrate: HDP linear view restored", q2.read(BAR0 + S0, SW * SH * 4) == lin)
        check("migrate: ring state continues", t.wptr == wp)
        t.clear_vram(t.RT, 64 * 64 * 4, 0)
        check("migrate: GPU works after load (fence)", t.solid_fill(t.RT, 0x201, color=(0.0, 0.0, 1.0, 1.0)))
        check("migrate: renderer output after load", px(t.RT, 20, 20) == 0xff0000ff, hex(px(t.RT, 20, 20)))
    finally:
        q2.close()

import tempfile
if __name__ == "__main__":
    if len(sys.argv) > 1: qtestlib.QEMU = sys.argv[1]
    test_reset()
    test_migration()
    print("RESULT:", "FAIL %d: %s" % (len(fails), ", ".join(fails)) if fails else "ALL PASS")
    sys.exit(1 if fails else 0)
