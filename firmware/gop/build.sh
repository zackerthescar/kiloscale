#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Regenerate the combined option ROM (AtomBIOS + EFI GOP) at .build/r600-full.rom
# from the current tools/atombios/mkatom.py and firmware/gop/r600gop.c.
#   firmware/gop/build.sh [mkatom args, e.g. --vram-mb 512]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$ROOT/.build/gop
mkdir -p "$OUT"
GNUEFI=${GNUEFI:-$(nix build --no-link --print-out-paths nixpkgs#gnu-efi)}
make -B -C "$ROOT/firmware/gop" GNUEFI="$GNUEFI" OUT="$OUT" >/dev/null
python3 "$ROOT/tools/atombios/mkatom.py" -o "$OUT/atom.rom" "$@" >/dev/null
python3 "$ROOT/firmware/gop/mkrom.py" --atombios "$OUT/atom.rom" --efi "$OUT/r600gop.efi" \
    -o "$ROOT/.build/r600-full.rom"
