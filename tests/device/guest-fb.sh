#!/usr/bin/env bash
# Device-owner test (runs inside the Linux debug guest): load radeon, exercise
# modeset/vblank IRQs, signal the host (READY) for a screendump, then finish.
R=${R:-/results}
cd "$R" || exit 1
modprobe -v radeon uvd=${UVD:-0} >modprobe.txt 2>&1
sleep 3
for i in 1 2 3 4 5; do echo "KiloScale R600 fbcon line $i" >/dev/kmsg; done
cat /proc/interrupts >interrupts.txt
lspci -vvv -s 00:08.0 >lspci-after.txt 2>&1
mount -t debugfs none /sys/kernel/debug 2>/dev/null
cat /sys/kernel/debug/dri/0/radeon_fence_info >fence_info.txt 2>&1
ls /sys/kernel/debug/dri/0/ >debugfs_ls.txt 2>&1
timeout 8 modetest -M radeon -s 49@44:1280x800 -v >modetest-vsync.txt 2>&1
cat /proc/interrupts >interrupts2.txt
cat /sys/kernel/debug/dri/0/radeon_fence_info >fence_info2.txt 2>&1
dmesg >dmesg-full.txt
touch READY
sleep ${HOLD:-8}
echo done >DONE
