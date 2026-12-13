#!/usr/bin/env bash
# Runs inside the guest. Output dir: /results (virtiofs, host: guest/work/results/<ts>/).
# Env: KILO_R600=1 when the r600 device is present.
R=${R:-/results}
cd "$R" || exit 1
export XDG_RUNTIME_DIR=/tmp/xdg; mkdir -p $XDG_RUNTIME_DIR; chmod 700 $XDG_RUNTIME_DIR
run() { local n=$1; shift; echo "== $n: $*"; timeout "${T:-60}" "$@" >"$R/$n.txt" 2>&1; echo "rc=$?" >>"$R/$n.txt"; }
uname -a >uname.txt
cat /proc/cmdline >cmdline.txt
run lspci lspci -nnvv
run lsmod lsmod
if lspci -nn | grep -qi '1002:'; then
    run modprobe-radeon modprobe -v radeon
    sleep 3
fi
dmesg >dmesg-full.txt
dmesg | grep -iE 'radeon|r600|atom|1002:|0000:00:09' >dmesg-radeon.txt
ls -l /dev/dri /sys/class/drm >dri.txt 2>&1
run modetest modetest -M radeon
run modetest-any modetest
ls -l /run/opengl-driver/lib/dri/ >dri-drivers.txt 2>&1
run glxinfo-surfaceless eglinfo -B
run eglinfo-gbm env EGL_PLATFORM=surfaceless eglinfo -B
run vulkaninfo vulkaninfo --summary
for c in /sys/class/drm/card*; do echo "$c: $(cat $c/device/vendor $c/device/device 2>&1 | tr '\n' ' ')"; done >cards.txt
# user extension point
[ -x /repo/guest/linux/tests/extra.sh ] && R=$R bash /repo/guest/linux/tests/extra.sh
echo done >"$R/DONE"
