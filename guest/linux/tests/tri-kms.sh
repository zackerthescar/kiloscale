#!/usr/bin/env bash
R=${R:-/results}; cd $R
dmesg -w >$R/dmesg-live.txt 2>&1 &
modprobe radeon; sleep 3
for i in $(seq 60); do grep -qx connected /sys/class/drm/card*-*/status 2>/dev/null && break; sleep 1; done; sleep 3; cat /sys/class/drm/card*-*/status >status.txt
ls -l /dev/dri >dri.txt; modetest -M radeon -c >modetest.txt 2>&1
(sleep 40 | timeout -s INT 10 kmscube -D /dev/dri/card0 >kmscube.txt 2>&1; echo "kmscube rc=$?" >>kmscube.txt)
sleep 2
dmesg | grep -vE 'drm:drm_|\[drm:radeon_' >dmesg-gpu.txt
echo done >$R/DONE
