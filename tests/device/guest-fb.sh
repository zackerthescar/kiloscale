#!/usr/bin/env bash
# Device-owner test (runs inside the Linux debug guest): load radeon, draw on fbcon,
# signal the host (READY) so it can take a QMP screendump, then finish.
R=${R:-/results}
cd "$R" || exit 1
modprobe -v radeon uvd=0 >modprobe.txt 2>&1
sleep 3
for i in 1 2 3 4 5; do echo "KiloScale R600 fbcon line $i" >/dev/kmsg; done
dmesg >dmesg-full.txt
cat /proc/interrupts >interrupts.txt
cat /sys/class/drm/card0/device/irq >irq.txt 2>&1
ls /sys/class/graphics >fb.txt 2>&1
touch READY
sleep ${HOLD:-12}
dmesg >dmesg-full2.txt
cat /proc/interrupts >interrupts2.txt
echo done >DONE
