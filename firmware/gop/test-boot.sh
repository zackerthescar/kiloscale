#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Smoke test: OVMF + r600 as the only display with the combined ROM; screendump via QMP.
#   OVMF_FD=<dir> ROM=<rom> OUT=<png/ppm base> firmware/gop/test-boot.sh [extra qemu args]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
W=${WORK:-$ROOT/.build/gop}
mkdir -p "$W"
cp "${OVMF_FD:?}/OVMF_VARS.fd" "$W/vars.fd"; chmod u+w "$W/vars.fd"
exec "${QEMU:-$ROOT/.build/qemu-build/qemu-system-x86_64}" -machine q35 -m 1G \
  -drive if=pflash,format=raw,readonly=on,file="$OVMF_FD/OVMF_CODE.fd" \
  -drive if=pflash,format=raw,file="$W/vars.fd" \
  -vga none -device "r600,addr=0x4,romfile=${ROM:-$W/r600.rom}" \
  -debugcon file:"$W/debug.log" -global isa-debugcon.iobase=0x402 \
  -qmp unix:"$W/qmp.sock",server,nowait -display none -serial file:"$W/serial.log" "$@"
