#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Point the PE base-relocation data directory at the real .reloc section and
recompute nothing else (objcopy 2.46 leaves it at a stale RVA)."""
import struct
import sys

p = sys.argv[1]
d = bytearray(open(p, 'rb').read())
pe = struct.unpack_from('<I', d, 0x3c)[0]
nsec = struct.unpack_from('<H', d, pe + 6)[0]
optsz = struct.unpack_from('<H', d, pe + 20)[0]
opt = pe + 24
dd = opt + 112
sec = opt + optsz
for i in range(nsec):
    o = sec + 40 * i
    name = d[o:o + 8].rstrip(b'\0')
    vsize, va = struct.unpack_from('<II', d, o + 8)
    if name == b'.reloc':
        struct.pack_into('<II', d, dd + 5 * 8, va, 0)   # empty directory: image is self-relocating (gnu-efi crt0)
        break
else:
    raise SystemExit('no .reloc')
open(p, 'wb').write(d)
