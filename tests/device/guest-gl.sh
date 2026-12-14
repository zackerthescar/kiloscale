#!/usr/bin/env bash
# Device-owner GL test: cage + glxgears (or $GLCMD) on the r600 KMS device; READY after HOLD secs for a screendump.
R=${R:-/results}
cd "$R" || exit 1
export XDG_RUNTIME_DIR=/tmp/xdg; mkdir -p $XDG_RUNTIME_DIR; chmod 700 $XDG_RUNTIME_DIR
modprobe -v radeon uvd=0 >modprobe.txt 2>&1
sleep 3
( timeout ${GLTIME:-45} cage -- ${GLCMD:-env vblank_mode=0 glxgears} >cage.txt 2>&1; echo "cage rc=$?" >>cage.txt ) &
cp=$!
sleep ${GLWAIT:-30}
touch READY
wait $cp
dmesg >dmesg-full.txt
cat /proc/interrupts >interrupts.txt
echo done >DONE
