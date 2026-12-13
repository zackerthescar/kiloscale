#!/usr/bin/env python3
"""Shared helpers for the qtest-based r600 device tests (libqtest text protocol).
SPDX-License-Identifier: GPL-2.0-or-later
"""
import os, socket, struct, subprocess, sys, tempfile, time

QEMU = os.environ.get("QEMU") or os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "../../.build/qemu-build/qemu-system-x86_64")
BAR0, BAR2 = 0x80000000, 0xfe000000

class Q:
    def __init__(self, vram_mb=64, opts=""):
        self.vram_mb = vram_mb
        self.opts = opts + os.environ.get("R600_GPU_OPTS", "")
        self.dir = tempfile.mkdtemp()
        sock = self.dir + "/q.sock"
        self.srv = socket.socket(socket.AF_UNIX); self.srv.bind(sock); self.srv.listen(1)
        self.p = subprocess.Popen([QEMU, "-machine", "pc", "-accel", "qtest", "-m", "64",
            "-display", "none", "-qtest", "unix:" + sock, "-qtest-log", "/dev/null",
            "-device", f"r600,addr=4,vram_mb={self.vram_mb},debug=0" + self.opts,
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

def pkt3(op, n): return (3 << 30) | ((n - 1) << 16) | (op << 8)
def pkt0(reg, n): return ((n - 1) << 16) | (reg >> 2)
def dw(*v): return b"".join(struct.pack("<I", x & 0xffffffff) for x in v)
def f32(x): return struct.unpack("<I", struct.pack("<f", x))[0]

def wait_for(fn, t=5.0):
    end = time.time() + t
    while time.time() < end:
        v = fn()
        if v: return v
        time.sleep(0.01)
    return fn()

def pci_setup(q):
    q.cfg_w(0x10, BAR0); q.cfg_w(0x18, BAR2); q.cfg_w(4, 0x7)
