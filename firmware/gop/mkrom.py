#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Append the UEFI GOP driver as a second (code type 3) image to the AtomBIOS ROM.

usage: mkrom.py --atombios r600-atombios.rom --efi r600gop.efi -o r600.rom
The legacy image stays first and byte-identical except for the PCIR 'last
image' bit (cleared) and its checksum byte (re-balanced).
"""
import argparse
import struct

BLK = 512


def build(atom, efi, subsystem=11):
    atom = bytearray(atom)
    assert atom[0:2] == b'\x55\xaa'
    pcir = struct.unpack_from('<H', atom, 0x18)[0]
    assert atom[pcir:pcir + 4] == b'PCIR'
    vendor, device = struct.unpack_from('<HH', atom, pcir + 4)
    img1_len = atom[2] * BLK
    assert img1_len == len(atom) or len(atom) % BLK == 0
    img1_len = min(img1_len, len(atom)) or len(atom)
    atom = atom[:img1_len] if img1_len < len(atom) else atom
    # image 1 is no longer the last one
    atom[pcir + 0x15] &= 0x7f
    atom[-1] = 0
    atom[-1] = (-sum(atom)) & 0xff

    pcir2 = 0x20
    efi_off = 0x40
    n = efi_off + len(efi)
    n = (n + BLK - 1) // BLK * BLK
    blocks = n // BLK
    img = bytearray(n)
    img[0:2] = b'\x55\xaa'
    struct.pack_into('<HHHHHH', img, 2, blocks, 0x0EF1, 0, subsystem, 0x8664, 0)
    # 0x0e..0x15 reserved; EfiImageHeaderOffset @0x16, PcirOffset @0x18
    struct.pack_into('<HH', img, 0x16, efi_off, pcir2)
    img[pcir2:pcir2 + 4] = b'PCIR'
    struct.pack_into('<HHHHBBBBHHBBH', img, pcir2 + 4, vendor, device, 0, 0x18, 0,
                     0x00, 0x00, 0x03, blocks, 0, 3, 0x80, 0)
    img[efi_off:efi_off + len(efi)] = efi
    out = bytes(atom) + bytes(img)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--atombios', required=True)
    ap.add_argument('--efi', required=True)
    ap.add_argument('-o', '--output', required=True)
    a = ap.parse_args()
    rom = build(open(a.atombios, 'rb').read(), open(a.efi, 'rb').read())
    open(a.output, 'wb').write(rom)
    print('wrote %s (%d bytes)' % (a.output, len(rom)))


if __name__ == '__main__':
    main()
