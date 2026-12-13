#!/usr/bin/env bash
# GL smoke test: kmscube on the DRM device, then cage + glxgears; screenshots via host QMP.
R=${R:-/results}
cd "$R" || exit 1
export XDG_RUNTIME_DIR=/tmp/xdg; mkdir -p $XDG_RUNTIME_DIR; chmod 700 $XDG_RUNTIME_DIR
shot() { touch "$R/$1.req"; for i in $(seq 100); do [ -e "$R/$1.done" ] && break; sleep 0.2; done; }
lspci -nn | grep -i -E 'vga|1002' >gpu.txt
if lspci -nn | grep -q '1002:'; then modprobe radeon; sleep 3; fi
dmesg | grep -iE 'radeon|r600|\[drm' >dmesg-gpu.txt
ls /dev/dri >dri.txt 2>&1
lspci -nn | grep -q '1002:' || export WLR_RENDERER_ALLOW_SOFTWARE=1 KMSCUBE_SW=1
shot before
# 1. kmscube (direct KMS/GBM), 8 s
# kmscube treats stdin EOF as 'user interrupted'; keep stdin open
( sleep 14 | timeout 12 kmscube -D /dev/dri/card0 >kmscube.txt 2>&1 ) &
kp=$!; sleep 6; shot kmscube; wait $kp; echo "kmscube rc=$?" >>kmscube.txt
# 2. cage (wlroots) running glxgears via Xwayland
( timeout 25 cage -- glxgears >cage.txt 2>&1; echo "cage rc=$?" >>cage.txt ) &
cp=$!; sleep 12; shot cage; wait $cp
env WAYLAND_DISPLAY= LIBGL_DEBUG=verbose timeout 20 glxinfo -B >glxinfo.txt 2>&1
dmesg >dmesg-full.txt
echo done >"$R/DONE"
