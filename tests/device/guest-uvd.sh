#!/usr/bin/env bash
# Device-owner UVD test: radeon with UVD enabled on the r600 device, vainfo, then a VA-API H.264 decode.
R=${R:-/results}
cd "$R" || exit 1
source /repo/.build/uvd-paths.sh
[ -f /repo/.build/uvd-flags.sh ] && source /repo/.build/uvd-flags.sh
export XDG_RUNTIME_DIR=/tmp/xdg; mkdir -p $XDG_RUNTIME_DIR; chmod 700 $XDG_RUNTIME_DIR
modprobe -v radeon uvd=1 >modprobe.txt 2>&1
sleep 3
dmesg | grep -i 'uvd\|radeon' >dmesg-uvd.txt
ls /dev/dri >dri.txt 2>&1
export LIBVA_DRIVER_NAME=r600
$VAINFO >vainfo.txt 2>&1
CLIP=${CLIP:-/repo/guest/work/video/main-640x360.mp4}
LIBVA_MESSAGING_LEVEL=2 R600_DEBUG=${R600_DEBUG:-} timeout 60 $FFMPEG -loglevel debug -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -i $CLIP -f null - >ffmpeg-vaapi.txt 2>&1
echo "ffmpeg rc=$?" >>ffmpeg-vaapi.txt
if [ -n "$GDBBT" ]; then LIBVA_MESSAGING_LEVEL=2 timeout 120 $GDB -batch -ex run -ex bt -ex 'info registers rip' --args $FFMPEG -threads 1 -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -i $CLIP -f null - >gdb-bt.txt 2>&1; fi
ulimit -c 0
if [ -n "$MPVTEST" ]; then LIBVA_MESSAGING_LEVEL=2 timeout 90 $MPV --no-config --hwdec=vaapi-copy --vo=null --ao=null --frames=20 --msg-level=all=v $CLIP >mpv.txt 2>&1; echo "mpv rc=$?" >>mpv.txt; fi
dmesg >dmesg-full.txt
touch READY
echo done >DONE
