#!/bin/sh
# Generate H.264 clips with ffmpeg/x264 and decode them through r600vk_video (see test_h264.c).
# usage: run_h264.sh test_h264 ffmpeg [workdir]
set -e
T=$1; FF=$2; W=${3:-${MESON_BUILD_ROOT:-/tmp}/video-clips}
mkdir -p "$W"
gen() { # name size extra-x264 opts
  n=$1; s=$2; shift 2
  [ -f "$W/$n.h264" ] || "$FF" -v error -y -f lavfi -i "testsrc2=size=$s:rate=30" -frames:v ${FRAMES:-120} \
      -pix_fmt yuv420p -c:v libx264 "$@" -f h264 "$W/$n.h264"
  [ -f "$W/$n.nv12" ] || "$FF" -v error -y -i "$W/$n.h264" -fps_mode passthrough -pix_fmt nv12 -f rawvideo "$W/$n.nv12"
}
gen main_320 320x240 -profile:v main -bf 3 -refs 4
gen high_320 320x240 -profile:v high -bf 3 -refs 4 -x264-params b-pyramid=normal:8x8dct=1
gen high_720 1280x720 -profile:v high -bf 2 -refs 3
gen base_320 320x240 -profile:v baseline -refs 2
gen cqm_320 320x240 -profile:v high -bf 2 -x264-params cqm=jvt
gen slices_320 320x240 -profile:v high -x264-params slices=4:bframes=2
gen mbaff_320 320x240 -profile:v high -x264-params interlaced=1:tff=1
for c in base_320 cqm_320 slices_320; do "$T" "$W/$c.h264" "$W/$c.nv12" 320 240; done
"$T" "$W/mbaff_320.h264" "$W/mbaff_320.nv12" 320 240
"$T" "$W/main_320.h264" "$W/main_320.nv12" 320 240
"$T" "$W/high_320.h264" "$W/high_320.nv12" 320 240
FRAMES=60 "$T" "$W/high_720.h264" "$W/high_720.nv12" 1280 720
