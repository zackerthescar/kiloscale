#!/usr/bin/env python3
"""qtest-based functional test of the KiloScale r600 device (no guest OS).

usage: qtest_device.py [path/to/qemu-system-x86_64]
Drives PCI config, the register file, the PM4 command processor, the DMA
engine, GART and the IH ring through libqtest's text protocol.
SPDX-License-Identifier: GPL-2.0-or-later
"""
import os, socket, struct, subprocess, sys, tempfile, time

QEMU = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    os.path.dirname(__file__), "../../.build/qemu-build/qemu-system-x86_64")
BAR0, BAR2 = 0x80000000, 0xfe000000
VRAM_MB = 64

class Q:
    def __init__(self):
        self.dir = tempfile.mkdtemp()
        sock = self.dir + "/q.sock"
        self.srv = socket.socket(socket.AF_UNIX); self.srv.bind(sock); self.srv.listen(1)
        self.p = subprocess.Popen([QEMU, "-machine", "pc", "-accel", "qtest", "-m", "64",
            "-display", "none", "-qtest", "unix:" + sock, "-qtest-log", "/dev/null",
            "-device", f"r600,addr=4,vram_mb={VRAM_MB},debug=0" + os.environ.get("R600_GPU_OPTS", ""),
            "-d", "unimp,guest_errors", "-D", self.dir + "/qemu.log", "-S"],
            stderr=subprocess.PIPE)
        self.srv.settimeout(20)
        self.c, _ = self.srv.accept()
        self.f = self.c.makefile("rw")
    def cmd(self, s):
        self.f.write(s + "\n"); self.f.flush()
        l = self.f.readline().split()
        assert l and l[0] == "OK", (s, l)
        return l[1] if len(l) > 1 else None
    def writel(self, a, v): self.cmd(f"writel 0x{a:x} 0x{v & 0xffffffff:x}")
    def readl(self, a): return int(self.cmd(f"readl 0x{a:x}"), 16)
    def write(self, a, data): self.cmd(f"write 0x{a:x} 0x{len(data):x} 0x{data.hex()}")
    def read(self, a, n): return bytes.fromhex(self.cmd(f"read 0x{a:x} 0x{n:x}")[2:])
    def outl(self, p, v): self.cmd(f"outl 0x{p:x} 0x{v:x}")
    def inl(self, p): return int(self.cmd(f"inl 0x{p:x}"), 16)
    def cfg_r(self, off, dev=4):
        self.outl(0xcf8, 0x80000000 | (dev << 11) | (off & 0xfc)); return self.inl(0xcfc)
    def cfg_w(self, off, v, dev=4):
        self.outl(0xcf8, 0x80000000 | (dev << 11) | (off & 0xfc)); self.outl(0xcfc, v)
    def close(self):
        try: self.cmd("quit") if False else None
        except Exception: pass
        self.p.terminate(); self.p.wait()
    # device helpers
    def rreg(self, r): return self.readl(BAR2 + r) if r < 0x10000 else self.mmr(r)
    def mmr(self, r):
        self.writel(BAR2 + 0, r); return self.readl(BAR2 + 4)
    def wreg(self, r, v):
        if r < 0x10000: self.writel(BAR2 + r, v)
        else: self.writel(BAR2 + 0, r); self.writel(BAR2 + 4, v)

def pkt3(op, n): return (3 << 30) | ((n - 1) << 16) | (op << 8)
def pkt0(reg, n): return ((n - 1) << 16) | (reg >> 2)
def dw(*v): return b"".join(struct.pack("<I", x & 0xffffffff) for x in v)
fails = []
def check(name, cond, extra=""):
    print(("PASS " if cond else "FAIL ") + name + (" " + extra if extra and not cond else ""))
    if not cond: fails.append(name)

def wait_for(fn, t=3.0):
    end = time.time() + t
    while time.time() < end:
        v = fn()
        if v: return v
        time.sleep(0.01)
    return fn()

ROMF = os.path.join(tempfile.mkdtemp(), "t.rom")
with open(ROMF, "wb") as f:
    f.write(b"\x55\xaa" + bytes(range(2, 256)) * 255 + b"\0" * 254)
os.environ["R600_GPU_OPTS"] = os.environ.get("R600_GPU_OPTS", "") + ",romfile=" + ROMF
q = Q()
try:
    # ---- PCI config ----
    ids = q.cfg_r(0)
    check("pci id 1002:9588", ids == 0x95881002, hex(ids))
    check("class VGA", (q.cfg_r(8) >> 8) == 0x030000, hex(q.cfg_r(8)))
    q.cfg_w(0x10, BAR0); q.cfg_w(0x18, BAR2)
    q.cfg_w(4, 0x7)
    check("BAR0 32bit prefetch", (q.cfg_r(0x10) & 0xf) == 0x8, hex(q.cfg_r(0x10)))
    check("BAR2 32bit", (q.cfg_r(0x18) & 0xf) == 0x0, hex(q.cfg_r(0x18)))
    check("BAR4 io", (q.cfg_r(0x20) & 1) == 1)

    # ---- register file ----
    memsz = q.rreg(0x5428)
    check("CONFIG_MEMSIZE", memsz == VRAM_MB << 20, hex(memsz))
    q.wreg(0x38, 0x12); q.wreg(0x3c, 0xabcd)
    check("pcie port idx/data", (q.rreg(0x38), q.rreg(0x3c)) == (0x12, 0xabcd))
    q.wreg(0x28000 + 0x1c, 0x1234)
    check("MM_INDEX high reg", q.mmr(0x28000 + 0x1c) == 0x1234)
    check("GRBM_STATUS idle", q.rreg(0x8010) & 0x80000000 == 0)

    # ---- VRAM + GFX ring ----
    vram = lambda off: BAR0 + off
    RING, RSZ = 0x100000, 4096
    q.wreg(0x8010 + 0, q.rreg(0x8010))  # no-op write to RO reg
    q.wreg(0xc104, 9)                    # RB_BUFSZ: 8<<9 = 4096 bytes
    q.wreg(0xc100, RING >> 8)
    q.wreg(0xc108, 0); q.wreg(0xc114, 0)
    q.wreg(0x86d8, 0xff)                 # un-halt ME
    q.wreg(0x8500, 0xCAFEDEAD)
    ring = dw(pkt3(0x68, 2), (0x8500 - 0x8000) >> 2, 0xDEADBEEF)
    q.write(vram(RING), ring)
    q.wreg(0xc114, len(ring) // 4)
    check("ring test (SET_CONFIG_REG scratch)",
          wait_for(lambda: q.rreg(0x8500) == 0xDEADBEEF), hex(q.rreg(0x8500)))
    check("CP_RB_RPTR advanced", wait_for(lambda: q.rreg(0x8700) == 3), hex(q.rreg(0x8700)))

    # scratch writeback to VRAM
    WB = 0x200000
    q.write(vram(WB), b"\0" * 64)
    q.wreg(0x8544, WB >> 8); q.wreg(0x8540, 0xff)
    q.wreg(0x8504, 0x11223344)
    check("scratch writeback", q.read(vram(WB + 4), 4) == dw(0x11223344))

    # ---- IB + MEM_WRITE + WAIT_REG_MEM + EVENT_WRITE_EOP fence ----
    IB = 0x110000; FENCE = 0x210000
    ib = (dw(pkt3(0x3d, 4), FENCE, 0 | (1 << 18), 0x55AA55AA, 0) +
          dw(pkt3(0x3c, 6), 0x13, FENCE, 0, 0x55AA55AA, 0xffffffff, 10) +
          dw(pkt3(0x47, 5), 0x14, FENCE + 8, (1 << 29) | (2 << 24), 0x1234, 0) +
          dw(pkt3(0x10, 1), 0))
    q.write(vram(IB), ib)
    rp = q.rreg(0x8700)
    q.write(vram(RING + rp * 4), dw(pkt3(0x32, 3), IB, 0, len(ib) // 4))
    q.wreg(0xc114, (rp + 4) & 0x3ff)
    check("IB: MEM_WRITE", wait_for(lambda: q.read(vram(FENCE), 4) == dw(0x55AA55AA)))
    check("IB: EVENT_WRITE_EOP data", wait_for(lambda: q.read(vram(FENCE + 8), 4) == dw(0x1234)))

    # ---- state shadowing ----
    rp = q.rreg(0x8700)
    q.write(vram(RING + rp * 4), dw(pkt3(0x69, 3), (0x28010 - 0x28000) >> 2, 0xAAAA0001, 0xBBBB0002) +
            dw(pkt3(0x6a, 3), 0, 0x3f800000, 0x40000000))
    q.wreg(0xc114, (rp + 8) & 0x3ff)
    check("SET_CONTEXT_REG shadow", wait_for(lambda: q.mmr(0x28010) == 0xAAAA0001 and q.mmr(0x28014) == 0xBBBB0002))
    check("SET_ALU_CONST shadow", wait_for(lambda: q.mmr(0x30000) == 0x3f800000))

    # ---- GART + IH ring + interrupt vectors ----
    PT = 0x300000      # page table in VRAM (GPU addr == vram off, FB loc 0)
    GART_START = 0x10000000
    sysram = 0x200000  # guest physical RAM page(s) for the IH ring
    npages = 16
    pt = b"".join(struct.pack("<Q", (sysram + i * 4096) | 3 | (1 << 5) | (1 << 6)) for i in range(npages))
    q.write(vram(PT), pt)
    q.wreg(0x1410, 1)                                   # VM_CONTEXT0_CNTL enable
    q.wreg(0x1574, PT >> 12)
    q.wreg(0x1594, GART_START >> 12)
    q.wreg(0x15b4, (GART_START + npages * 4096 - 1) >> 12)
    q.write(sysram, b"\0" * 4096)
    q.write(vram(0x400000), b"hello-gart\0\0\0\0\0\0")
    # CP_DMA copy VRAM -> GART (guest ram) through PM4
    rp = q.rreg(0x8700)
    q.write(vram(RING + rp * 4), dw(pkt3(0x41, 5), 0x400000, 0, GART_START + 0x100, 0, 16))
    q.wreg(0xc114, (rp + 6) & 0x3ff)
    check("CP_DMA vram->gart->guest ram", wait_for(lambda: q.read(sysram + 0x100, 10) == b"hello-gart"))

    # IH ring in GART page 4.. (guest ram sysram+0x4000)
    IH = GART_START + 0x4000
    q.write(sysram + 0x4000, b"\0" * 4096)
    q.wreg(0x3e00, (9 << 1) | 1)       # 4<<9 = 2048 bytes, enable (WPTR wb disabled)
    q.wreg(0x3e04, IH >> 8); q.wreg(0x3e08, 0); q.wreg(0x3e0c, 0)
    q.wreg(0x3e18, 0x01000001)         # IH_CNTL enable intr
    q.wreg(0xc124, (1 << 26) | (1 << 31))
    rp = q.rreg(0x8700)
    q.write(vram(RING + rp * 4), dw(pkt3(0x47, 5), 0x14, FENCE + 16, (1 << 29) | (1 << 24), 0x77, 0))
    q.wreg(0xc114, (rp + 6) & 0x3ff)
    check("EOP irq -> IH vector src_id 181",
          wait_for(lambda: struct.unpack("<I", q.read(sysram + 0x4000, 4))[0] == 181),
          q.read(sysram + 0x4000, 16).hex())
    check("IH_RB_WPTR advanced", q.rreg(0x3e0c) == 16, hex(q.rreg(0x3e0c)))
    q.wreg(0x3e08, 16)

    # ---- DMA engine ----
    DR = 0x120000; DDATA = 0x500000; DDST = 0x600000
    q.write(vram(DDATA), bytes(range(256)))
    q.wreg(0xd000, (8 << 1))           # 4<<8 = 1024 byte ring, disabled
    q.wreg(0xd004, DR >> 8)
    q.wreg(0xd008, 0); q.wreg(0xd00c, 0)
    q.wreg(0xd024, 1)
    q.wreg(0xd02c, 1)                  # TRAP_ENABLE
    q.wreg(0xd000, (8 << 1) | 1)
    dring = (dw((2 << 28) | 2, DDST + 0x1000, 0, 0xCAFEF00D, 0xBAADF00D) +
             dw((3 << 28) | 64, DDST, DDATA, 0) +
             dw((6 << 28), FENCE + 0x20, 0, 0x600D) +
             dw((7 << 28)))
    q.write(vram(DR), dring)
    q.wreg(0xd00c, len(dring))
    check("DMA write packet", wait_for(lambda: q.read(vram(DDST + 0x1000), 8) == dw(0xCAFEF00D, 0xBAADF00D)))
    check("DMA copy packet", wait_for(lambda: q.read(vram(DDST), 256) == bytes(range(256))))
    check("DMA fence packet", wait_for(lambda: q.read(vram(FENCE + 0x20), 4) == dw(0x600D)))
    check("DMA_RB_RPTR advanced", wait_for(lambda: q.rreg(0xd008) == len(dring)), hex(q.rreg(0xd008)))
    check("DMA trap -> IH src 224",
          wait_for(lambda: struct.unpack("<I", q.read(sysram + 0x4000 + 16, 4))[0] == 224),
          q.read(sysram + 0x4000, 32).hex())

    # ---- display regs ----
    q.wreg(0x6104, 2)                 # 32bpp ARGB8888
    q.wreg(0x6110, 0x0); q.wreg(0x6120, 640)
    q.wreg(0x6584, (640 << 16) | 480)
    q.wreg(0x6134, 640); q.wreg(0x6138, 480)
    q.wreg(0x6100, 1); q.wreg(0x6080, 1)
    check("CRTC enabled readback", q.rreg(0x6080) == 1)
    # HPD sense + DDC idle high
    check("DDC lines idle high", q.rreg(0x7e4c) & 0x101 == 0x101, hex(q.rreg(0x7e4c)))
    check("HPD1 sense", q.rreg(0x7d04) & 2 == 2, hex(q.rreg(0x7d04)))
    # ---- HW I2C engine: EDID read the way the Mac kext does it (docs/mac-driver-notes.md s6) ----
    q.wreg(0x7d30, 0); q.wreg(0x7d30, 0 << 8); q.wreg(0x7d34, 0)
    q.wreg(0x7d30, (q.rreg(0x7d30) & 0xffcff8ff) | 0x100000)
    q.wreg(0x7d34, (q.rreg(0x7d34) & ~3) | 1)
    q.wreg(0x7d64, 0x11100); q.wreg(0x7d68, 0x803001)
    q.wreg(0x7d74, 0x8000a000); q.wreg(0x7d74, 0x80010000); q.wreg(0x7d74, 0x8002a100)
    q.wreg(0x7d30, q.rreg(0x7d30) | 1)
    st = q.rreg(0x7d3c)
    check("HW I2C DONE, no error bits", st == 4, hex(st))
    q.wreg(0x7d38, 2)
    q.wreg(0x7d74, 0x80030001)
    edid = bytes((q.rreg(0x7d74) >> 8) & 0xff for _ in range(128))
    check("HW I2C EDID header", edid[:8] == bytes([0, 255, 255, 255, 255, 255, 255, 0]), edid[:8].hex())
    check("HW I2C EDID checksum", sum(edid) & 0xff == 0)
    # ROM_INDEX/ROM_DATA backed by the romfile (auto-increment)
    q.wreg(0xa8, 0)
    d0 = q.rreg(0xac); d1 = q.rreg(0xac)
    check("ROM_DATA dword0 = 55AA..", d0 & 0xffff == 0xaa55, hex(d0))
    check("ROM_DATA auto-increments", d1 == 0x07060504 + 0 or (d1 & 0xff) == 4, hex(d1))
    q.wreg(0xa8, 0x20000); check("ROM_DATA past end reads 0", q.rreg(0xac) == 0)
    # PCI ROM BAR (Lion path): enable via cfg 0x30 bit0 and read through the BAR
    q.cfg_w(0x30, 0xfffff800); sz = (~q.cfg_r(0x30) + 1) & 0xffffffff
    q.cfg_w(0x30, 0xfd000001)
    rb = bytes(q.read(0xfd000000, 4))
    check("PCI ROM BAR has 55AA", rb[:2] == b"\x55\xaa", rb.hex())
finally:
    q.close()
    log = open(q.dir + "/qemu.log").read()
    if log.strip():
        print("--- qemu log ---"); print(log[-1500:])
print("RESULT:", "FAIL %d: %s" % (len(fails), ", ".join(fails)) if fails else "ALL PASS")
sys.exit(1 if fails else 0)
