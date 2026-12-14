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
S=$(date +%s); LIBVA_MESSAGING_LEVEL=2 timeout 120 $FFMPEG -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -hwaccel_output_format vaapi -i $CLIP -frames:v ${NFRAMES:-8} -vf hwdownload,format=nv12 -f rawvideo -pix_fmt nv12 -y out.nv12 >ffmpeg-vaapi.txt 2>&1
echo "elapsed $(( $(date +%s) - S )) s" >>ffmpeg-vaapi.txt
echo "ffmpeg rc=$?" >>ffmpeg-vaapi.txt
if [ -n "$GDBBT" ]; then LIBVA_MESSAGING_LEVEL=2 timeout 120 $GDB -batch -ex run -ex bt -ex 'info registers rip' --args $FFMPEG -threads 1 -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -i $CLIP -f null - >gdb-bt.txt 2>&1; fi
ulimit -c 0
S=$(date +%s); LIBVA_MESSAGING_LEVEL=2 timeout 120 $MPV --no-config --hwdec=vaapi-copy --vo=null --ao=null --untimed --frames=${MPVFRAMES:-40} --msg-level=vd=v,ffmpeg=v,vaapi=v $CLIP >mpv.txt 2>&1; echo "mpv rc=$? elapsed $(( $(date +%s) - S )) s" >>mpv.txt
{ grep -q 'Using hardware decoding' mpv.txt && grep -q 'mpv rc=0' mpv.txt && echo 'PASS mpv --hwdec=vaapi-copy plays on UVD' || echo 'FAIL mpv hwdec'; grep -q 'ffmpeg rc=0' ffmpeg-vaapi.txt && echo 'PASS ffmpeg vaapi decode rc=0' || echo 'FAIL ffmpeg vaapi'; } >uvd-result.txt
dmesg >dmesg-full.txt
touch READY
echo done >DONE
