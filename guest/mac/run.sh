#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Boot a Mac OS X guest under QEMU/KVM + OVMF + OpenCore.  Use via run-sl.sh / run-lion.sh.
#
#   OSNAME=sl|lion         (set by wrappers)
#   INSTALL=1              attach the installer disk(s)
#   PCI slots are pinned (VGA 0x1, EHCI 0x2, e1000 0x3, r600 0x4) so macOS network/device identity is stable across modes.
#   R600=1                 r600 device only (no -vga std); R600=2: -vga std stays as boot console and
#                          the r600 is a second GPU.  Both use the device agent's
#                          .build/qemu-build/qemu-system-x86_64.
#   ROMFILE=path           r600 option ROM (default R600=1: .build/r600-full.rom | .build/gop/r600.rom | .build/r600.rom;
#                          R600=2: .build/r600.rom)
#   SSH_PORT=2222|2223     host port forwarded to guest :22 (sl|lion)
#   ARCH=x86_64|i386       kernel arch (selects opencore-<os>[-arch32].img; default x86_64)
#   MEM=4G SMP=2 DISK=path VNC=:7 (unix socket if VNC=unix) HEADLESS=1 (default)
#   BOOT_ARGS="..."        override OpenCore boot-args (default "-v keepsyms=1 debug=0x100 arch=<ARCH>")
#   PICKER_TIMEOUT=N       OpenCore picker timeout in s (default 3 = auto-boot default entry; 0 with INSTALL=1)
#   MEMORY_MAX=8G NO_SCOPE=1  QEMU runs under `systemd-run --user --scope -p MemoryMax=8G -p MemorySwapMax=0`
#   EPHEMERAL=1            run with -snapshot: nothing is written to the disk images (collect.sh default)
#   REBUILD_ESP=0          reuse the existing ESP image instead of regenerating it
#   SNAP=name              start with -loadvm name (qcow2 internal snapshot)
#   EXTRA="..."            extra qemu args
# Runtime files: guest/images/<os>.qcow2, OVMF_VARS-<os>.fd, QMP socket guest/images/<os>.qmp
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
IMG=$ROOT/guest/images
OSNAME=${OSNAME:?}
: "${OVMF_FD:?run inside nix develop}"
MEM=${MEM:-4G}; SMP=${SMP:-$([ "$OSNAME" = lion ] && echo 1 || echo 2)}  # SL 10.6.3 panics with 4, Lion hung the installer with 2
DISK=${DISK:-$IMG/$OSNAME.qcow2}
VARS=$IMG/OVMF_VARS-$OSNAME.fd
QMP=${QMP:-$IMG/$OSNAME.qmp}
OSK="ourhardworkbythesewordsguardedpleasedontsteal(c)AppleComputerInc"

if [ "${R600:-0}" != 0 ]; then
    QEMU=${QEMU:-$ROOT/.build/qemu-build/qemu-system-x86_64}
    ESP=$IMG/opencore-$OSNAME-r600.img
    R600ARG=--r600
    # default ROM: R600=1 -> combined AtomBIOS+UEFI GOP image (r600 console for OVMF/OpenCore/boot);
    # R600=2 -> plain AtomBIOS (the -vga std device stays the console)
    if [ -z "${ROMFILE:-}" ]; then
        if [ "$R600" = 1 ]; then cands=("$ROOT/.build/r600-full.rom" "$ROOT/.build/gop/r600.rom" "$ROOT/.build/r600.rom")
        else cands=("$ROOT/.build/r600.rom"); fi
        for c in "${cands[@]}"; do [ -f "$c" ] && { ROMFILE=$c; break; }; done
    fi
else
    QEMU=${QEMU:-qemu-system-x86_64}
    ESP=$IMG/opencore-$OSNAME.img
    R600ARG=
fi
[ -f "$ESP" ] && [ "${REBUILD_ESP:-1}" = 0 ] || python3 "$HERE/build-esp.py" --os "$OSNAME" ${R600ARG:+$R600ARG ${ROMFILE:+--rom $ROMFILE}} ${BOOT_ARGS:+--boot-args "$BOOT_ARGS"} --timeout "${PICKER_TIMEOUT:-$([ "${INSTALL:-0}" = 1 ] && echo 0 || echo 3)}" $([ "${ARCH:-x86_64}" = i386 ] && echo --arch32)
[ -f "$DISK" ] || qemu-img create -f qcow2 "$DISK" 60G
[ -f "$VARS" ] || cp "$OVMF_FD/OVMF_VARS.fd" "$VARS" && chmod u+w "$VARS"

args=(
  -enable-kvm -machine q35,accel=kvm
  -cpu Penryn,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,kvm=on
  -smp "$SMP",cores="$SMP" -m "$MEM"
  -global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off
  -device isa-applesmc,osk="$OSK"
  -smbios type=2
  -drive if=pflash,format=raw,readonly=on,file="$OVMF_FD/OVMF_CODE.fd"
  -drive if=pflash,format=raw,file="$VARS"
  -drive if=none,id=esp,format=raw,file="$ESP"
  -device ide-hd,drive=esp,bus=ide.0,bootindex=0
  -drive if=none,id=hd0,format=qcow2,file="$DISK",discard=unmap
  -device ide-hd,drive=hd0,bus=ide.1,bootindex=1
  -device usb-ehci,id=ehci,addr=0x2 -device usb-kbd,bus=ehci.0 -device usb-tablet,bus=ehci.0
  -netdev user,id=n0,hostfwd=tcp:127.0.0.1:${SSH_PORT:-$([ "$OSNAME" = sl ] && echo 2222 || echo 2223)}-:22 -device e1000-82545em,netdev=n0,addr=0x3
  -qmp unix:"$QMP",server,nowait
  -monitor none -serial "file:$IMG/$OSNAME.serial.log"
)
if [ "${INSTALL:-0}" = 1 ]; then
  case $OSNAME in
    sl) args+=(-drive if=none,id=inst,format=raw,file="$IMG/sl-install.gpt.img",snapshot=on
               -device ide-hd,drive=inst,bus=ide.2,bootindex=2) ;;
    lion) args+=(-drive if=none,id=inst,format=raw,file="$IMG/lion-base.gpt.img",snapshot=on
                 -device ide-hd,drive=inst,bus=ide.2,bootindex=2
                 -drive if=none,id=esd,format=raw,file="$IMG/lion-esd.gpt.img",snapshot=on
                 -device ide-hd,drive=esd,bus=ide.3) ;;
  esac
fi
if [ "${R600:-0}" != 0 ]; then
  [ -f "${ROMFILE:-}" ] || ROMFILE=
  # RES=WxH: monitor EDID with that preferred 60 Hz mode on the dual-link connector only (ddc_mask=2), so the
  # guest sees exactly one display (the one we scan out)
  if [ -n "${RES:-}" ]; then
    RW=${RES%x*}; RH=${RES#*x}
    R600_DEVPROPS="${R600_DEVPROPS:-},xres=$RW,yres=$RH,xmax=$RW,ymax=$RH,refresh_rate=60000,ddc_mask=2"
  fi
  args+=(-device "r600,addr=0x4${ROMFILE:+,romfile=$ROMFILE}${R600_DEVPROPS:-}")
  [ "${R600}" = 2 ] && args+=(-vga none -device VGA,addr=0x1) || args+=(-vga none)
else
  args+=(-vga none -device VGA,addr=0x1)
fi
if [ "${EPHEMERAL:-0}" = 1 ]; then args+=(-snapshot); fi   # discard all disk writes (also lets runs coexist with overlays on the same base)
if [ "${VNC:-}" ]; then args+=(-vnc "$VNC"); fi
args+=(-display "${DISPLAY_OPT:-none}")
[ "${SNAP:-}" ] && args+=(-loadvm "$SNAP")
# shellcheck disable=SC2206
args+=(${EXTRA:-})
echo "$QEMU ${args[*]}" >&2
# Lead's rule: every VM runs in its own memory-capped scope so a runaway QEMU is OOM-killed alone.
if [ "${NO_SCOPE:-0}" != 1 ] && command -v systemd-run >/dev/null; then
  exec systemd-run --user --scope --quiet -p MemoryMax="${MEMORY_MAX:-8G}" -p MemorySwapMax=0 \
       --unit="guestmac-$OSNAME-$$" "$QEMU" "${args[@]}"
fi
exec "$QEMU" "${args[@]}"
