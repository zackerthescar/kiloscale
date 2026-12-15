#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Boot a Mac guest in a given GPU mode, wait for ssh, collect diagnostics, shut down.
#
#   guest/mac/collect.sh [sl|lion] [mode]     mode: 0 (-vga std, default) | 1 (r600 only) | 2 (std + r600)
#   env: WAIT=300 (s to wait for ssh) SETTLE=20 (s after ssh before collecting) EXTRA_CMDS="cmd;cmd"
#        EPHEMERAL=0 to persist guest changes (default 1: -snapshot, base images untouched)
#        QEMU=path (override binary) NOSHUTDOWN=1 (leave VM running)
# Output: guest/work/mac-results/<ts>-<os>-r600<mode>/ {ioreg.txt kextstat.txt system.log dmesg.txt
#         ioreg-display.txt sysprof-displays.txt qemu.log screen.png ...}
# Guest access: user kiloscale, key guest/work/ssh/id_rsa (see docs/guest-mac-notes.md); ssh needs legacy
# algorithms for the old OpenSSH in 10.6/10.7.
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OSN=${1:-sl}; MODE=${2:-0}
# pick a free host port unless SSH_PORT is given, so concurrent runs never collide
PORT=${SSH_PORT:-$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')}
TS=$(date +%Y%m%d-%H%M%S)
OUT=$ROOT/guest/work/mac-results/$TS-$OSN-r600$MODE-$$
mkdir -p "$OUT"
SSH=(ssh -i "$ROOT/guest/work/ssh/id_rsa" -p "$PORT" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
     -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa
     -o KexAlgorithms=+diffie-hellman-group1-sha1,diffie-hellman-group14-sha1
     -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR kiloscale@127.0.0.1)
g() { "${SSH[@]}" "$@"; }

cd "$ROOT"
QMP=$OUT/qmp.sock
export QMP
SSH_PORT=$PORT OSNAME=$OSN R600=$MODE EPHEMERAL=${EPHEMERAL:-1} bash "$HERE/run.sh" > "$OUT/qemu.log" 2>&1 &
QPID=$!
trap 'kill $QPID 2>/dev/null' EXIT

shot() { python3 - "$QMP" "$1" <<'PY'
import sys; sys.path.insert(0, "guest/common")
import qmp
try:
    q = qmp.QMP(sys.argv[1], timeout=5); q.screendump(sys.argv[2]); q.f.close(); q.s.close()
except Exception as e:
    print("screendump failed:", e)
PY
}

echo "waiting for ssh on :$PORT (up to ${WAIT:-300}s)..." >&2
up=0
for ((i = 0; i < ${WAIT:-300}; i += 5)); do
    kill -0 $QPID 2>/dev/null || { echo "qemu exited early" >&2; break; }
    if g true 2>/dev/null; then up=1; break; fi
    sleep 5
done
if [ $up = 1 ]; then
    sleep "${SETTLE:-20}"
    g 'sw_vers; uname -a; date' > "$OUT/info.txt" 2>&1
    g 'ioreg -l -w0' > "$OUT/ioreg.txt" 2>&1
    g 'ioreg -l -w0 -r -c IOPCIDevice' > "$OUT/ioreg-pci.txt" 2>&1
    g 'ioreg -l -w0 -r -c IOFramebuffer; ioreg -l -w0 -r -c IOAccelerator' > "$OUT/ioreg-display.txt" 2>&1
    g 'kextstat' > "$OUT/kextstat.txt" 2>&1
    g 'cat /var/log/system.log' > "$OUT/system.log" 2>&1
    g 'sudo -n dmesg' > "$OUT/dmesg.txt" 2>&1
    g 'system_profiler SPDisplaysDataType SPPCIDataType' > "$OUT/sysprof-displays.txt" 2>&1
    g 'ls -la /Library/Logs/DiagnosticReports /Library/Logs/CrashReporter 2>/dev/null; sudo -n cat /Library/Logs/DiagnosticReports/*.crash /Library/Logs/DiagnosticReports/*.panic 2>/dev/null' > "$OUT/crashes.txt" 2>&1
    [ -n "${PUSH_TAR:-}" ] && g "cd /Users/kiloscale && tar xzf -" < "$PUSH_TAR" > "$OUT/push.txt" 2>&1
    [ -n "${EXTRA_CMDS:-}" ] && g "$EXTRA_CMDS" > "$OUT/extra.txt" 2>&1
    echo "ssh collected" >&2
else
    echo "ssh never came up" >&2
    echo "ssh timeout" > "$OUT/FAILED"
fi
if [ -n "${STABLE_CHECK:-}" ] && [ $up = 1 ]; then
    # an idle desktop must give a stable picture: two screenshots STABLE_GAP seconds apart must be identical
    shot "$OUT/screen-a.png"; sleep "${STABLE_GAP:-10}"; shot "$OUT/screen-b.png"
    if cmp -s "$OUT/screen-a.png" "$OUT/screen-b.png"; then echo "stable picture" >&2; echo stable > "$OUT/STABLE"
    else echo "UNSTABLE picture (screens differ while idle)" >&2; echo unstable > "$OUT/UNSTABLE"; fi
fi
shot "$OUT/screen.png"
if [ -z "${NOSHUTDOWN:-}" ]; then
    [ $up = 1 ] && g 'sudo -n shutdown -h now' >/dev/null 2>&1
    for ((i = 0; i < 60; i += 2)); do kill -0 $QPID 2>/dev/null || break; sleep 2; done
    kill -0 $QPID 2>/dev/null && { python3 - "$QMP" <<'PY'
import sys; sys.path.insert(0, "guest/common")
import qmp
qmp.QMP(sys.argv[1], timeout=5).quit()
PY
    }
fi
trap - EXIT
echo "results: $OUT" >&2
echo "$OUT"
[ $up = 1 ]
