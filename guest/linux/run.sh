#!/usr/bin/env bash
# KiloScale Linux debug guest runner.
#
#   guest/linux/run.sh                  interactive serial console on stdio, -vga std
#   R600=1 guest/linux/run.sh           add -device r600 (ROM: .build/r600.rom if present)
#   TEST=guest/linux/tests/basic.sh guest/linux/run.sh
#                                       non-interactive: boot, run script in guest, collect
#                                       results in guest/work/results/<ts>/, power off
# Env: QEMU=<binary>  R600=1  ROM=<file>  MEM=4G SMP=4  CMDLINE_EXTRA="radeon.dpm=1"
#      BLACKLIST=0 (let udev autoload radeon; default blacklists, tests modprobe)  SSH_PORT=<auto-picked free port, printed and saved to results/ssh-port>  TIMEOUT=300  VRAM_MB=256
#      GPU_OPTS=",vram_mb=512"  EXTRA_QEMU="..." (raw extra qemu args)
#      SCOPE=0 disables the systemd-run memory cap scope (MEMMAX=8G default)
#      ARCH=x86_64 (i686 guest: see docs/guest-linux-notes.md)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
work=$root/guest/work ARCH=${ARCH:-x86_64}
DEFMEM=4G; [ "$ARCH" = i686 ] && DEFMEM=2046M
mkdir -p "$work"

bundle=$work/linux-guest-$ARCH
if [ ! -e "$bundle/kernel" ] || [ -z "${NOBUILD:-}" ]; then  # nix build is a no-op when up to date
    echo "building guest ($ARCH)..." >&2
    nix build -f "$here/default.nix" --argstr arch "$ARCH" --out-link "$bundle"
fi

QEMU=${QEMU:-}
if [ -z "$QEMU" ]; then
    if [ -x "$root/.build/qemu-build/qemu-system-x86_64" ]; then QEMU=$root/.build/qemu-build/qemu-system-x86_64
    else QEMU=$(command -v qemu-system-x86_64); fi
fi

# free ssh port unless given
SSH_PORT=${SSH_PORT:-$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1])')}
ts=$(date +%Y%m%d-%H%M%S)-$$
run=$work/run-$ts; mkdir -p "$run"
results=$work/results/$ts
mkdir -p "$results"; ln -sfn "$results" "$work/results/latest"
serial=$results/serial.log
qmp=$run/qmp-shot.sock   # used by qmp-screendump.py
qmp_user=$run/qmp.sock   # for humans/agents (also $run/hmp.sock)

cmdline=$(cat "$bundle/cmdline")
[ "${BLACKLIST:-1}" = 1 ] && cmdline="$cmdline modprobe.blacklist=radeon"  # tests modprobe it by hand
[ -n "${TEST:-}" ] && cmdline="$cmdline kilo.test=/repo/${TEST#$root/}"
[ -n "${R600:-}" ] && cmdline="$cmdline kilo.r600=1"
# PIGLIT_* env forwarded as kilo.env.NAME=value (spaces -> %)
for v in $(compgen -v PIGLIT_); do cmdline="$cmdline kilo.env.$v=$(printf %s "${!v}" | tr " " "%")"; done
cmdline="$cmdline radeon.uvd=0 ${CMDLINE_EXTRA:-}"

args=(-machine "q35,accel=kvm:tcg" -cpu host -m "${MEM:-$DEFMEM}" -smp "${SMP:-4}"
      -object "memory-backend-memfd,id=mem0,size=${MEM:-$DEFMEM},share=on" -machine memory-backend=mem0
      -name kilo-guest -display none
      -kernel "$bundle/kernel" -initrd "$bundle/initrd" -append "$cmdline"
      -device virtio-rng-pci
      -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$SSH_PORT-:22" -device virtio-net-pci,netdev=n0
      -qmp "unix:$qmp,server=on,wait=off" -chardev "socket,id=qmpu,path=$qmp_user,server=on,wait=off" -mon chardev=qmpu,mode=control -chardev "socket,id=hmpu,path=$run/hmp.sock,server=on,wait=off" -mon chardev=hmpu,mode=readline
      -usb -device usb-tablet
      -chardev "socket,id=nix-store,path=$run/vfs/nix-store" -device vhost-user-fs-pci,chardev=nix-store,tag=nix-store
      -chardev "socket,id=results,path=$run/vfs/results"     -device vhost-user-fs-pci,chardev=results,tag=results
      -chardev "socket,id=repo,path=$run/vfs/repo"           -device vhost-user-fs-pci,chardev=repo,tag=repo
      -chardev "socket,id=shared,path=$run/vfs/shared" -device vhost-user-fs-pci,chardev=shared,tag=shared
      -chardev "socket,id=xchg,path=$run/vfs/xchg" -device vhost-user-fs-pci,chardev=xchg,tag=xchg)
[ "${KVM:-1}" = 0 ] && args[1]="q35,accel=tcg" && args[3]="max"

if [ -n "${R600:-}" ]; then
    rom=${ROM:-}
    for c in "$root/.build/r600-full.rom" "$root/.build/r600.rom"; do if [ -z "$rom" ] && [ -f "$c" ]; then rom=$c; fi; done
    dev="r600${rom:+,romfile=$rom}${GPU_OPTS:-}"
    args+=(-vga none -device "$dev")
else
    args+=(-vga std)
fi
if [ -n "${TEST:-}" ]; then args+=(-serial "file:$serial"); else args+=(-serial mon:stdio); fi
# QEMU_D="unimp,guest_errors" -> qemu -d flags logged to results/qemu.log; R600_DUMP=1 -> R600_SHADER_DUMP=results/shaders
[ -n "${QEMU_D:-}" ] && args+=(-d "$QEMU_D" -D "$results/qemu.log")
if [ -n "${R600_DUMP:-}" ]; then mkdir -p "$results/shaders"; export R600_SHADER_DUMP=$results/shaders; fi
# shellcheck disable=SC2206
args+=(${EXTRA_QEMU:-})

echo "qmp: $qmp_user  hmp: $run/hmp.sock" >&2; echo "$qmp_user" >"$results/qmp-path"; echo "ssh: root@127.0.0.1 -p $SSH_PORT" >&2; echo "$SSH_PORT" >"$results/ssh-port"; echo "qemu: $QEMU" >&2; echo "results: $results" >&2
printf '%q ' "$QEMU" "${args[@]}" >"$results/qemu-cmdline.txt"

# host-side helper: guest requests screenshots by creating /results/<n>.req
python3 "$here/qmp-screendump.py" "$qmp" "$results" &
shot=$!
trap 'kill $shot 2>/dev/null || true' EXIT
mkdir -p "$run/vfs" "$run/shared" "$run/xchg"
export NIX_VIRTIOFS_DIR=$run/vfs
# lead's rule: every VM in its own memory-capped scope so a runaway QEMU is OOM-killed alone
scope=()
if [ "${SCOPE:-1}" != 0 ] && command -v systemd-run >/dev/null; then
    scope=(systemd-run --user --scope --quiet -p "MemoryMax=${MEMMAX:-8G}" -p MemorySwapMax=0 --unit="guest-linux-$$")
fi
"${scope[@]}" timeout "${TIMEOUT:-300}" "$bundle/bin/run-virtiofsd-qemu" \
    --virtiofs-paths "nix-store:/nix/store:always:readonly" "results:$results:auto:readwrite" "repo:$root:auto:readonly" "shared:$run/shared:auto:readwrite" "xchg:$run/xchg:auto:readwrite" \
    -- "$QEMU" "${args[@]}" 2>"$results/host-stderr.log" || echo "qemu exited rc=$?" >&2
if [ -n "${TEST:-}" ]; then
    [ -e "$results/DONE" ] && echo "test finished OK: $results" >&2 || { echo "test did NOT complete; see $serial" >&2; exit 1; }
fi
