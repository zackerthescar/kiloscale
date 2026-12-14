# Vulkan Video H.264 decode (src/vk/r600vk_video.c)

API: `src/common/r600_uvd.h` (`r600vk_video_get_caps/create/decode_h264/reset/destroy`).

## Design
* Private `VkDevice` on the renderer's physical device (decode queue family; the renderer's device only has
  graphics/compute queues) - no change to r600vk.c. Needs only `rv->inst/phys/cfg/host`.
  Extensions: VK_KHR_video_queue, _decode_queue, _decode_h264; sync2.
* The Vulkan session is created lazily on the first picture (profile / interlace layout only known then);
  recreated if the coded size changes. Baseline/extended map to Main, 4:2:0 8-bit only.
* One array image (17 layers, NV12, DPB==output "coincide") = DPB pool indexed by `dpb_idx`.
  Refs listed in `pic->refs` that were never decoded in this session are skipped.
* SPS/PPS are synthesised from the UVD fields (sps_id=pps_id=0) and a new `VkVideoSessionParameters` is
  created whenever seq/pps bytes differ from the previous picture. Scaling lists: PPS lists are passed as
  all-present (UVD already resolves fall-back), 8x8 list i uses `scaling_list_8x8[i&1]`.
* Bitstream = whole `pic->bitstream` copied to a host-visible buffer, slice offsets point at the start codes.
* `is_intra` is derived by peeking `slice_type` of each slice.
* Output: vkCmdCopyImageToBuffer (both planes) -> host buffer -> `r600_surface_tile` (bpp 1 / bpp 2) over the
  existing guest surface content (read via read_gpu_mem so alignment padding and the other field survive) ->
  VRAM memcpy + `r600vk_dirty` + `vram_written`, or `write_gpu_mem` for GART. Field targets (`target.field`)
  replace only that parity's lines.

## Hard-won facts (NVIDIA 620.x)
* H.264 StdVideoDecodeH264ReferenceInfo: a **frame** has top_field_flag = bottom_field_flag = 0 (both set is
  invalid; the validation layer says "reconstructed picture is a field"). With both set B-frames decoded wrong
  (direct/bipred) while I/P looked fine.
* gaps_in_frame_num flag left 0. Image usage must be masked to DPB|DST|TRANSFER_SRC.
* Validation: run `VALIDATE=1 test_h264 ...` (uses R600VK_CFG_VALIDATION on the shared instance).

## Test
`tests/vk/video/run_h264.sh` (meson test `vk_video_h264`, needs ffmpeg): generates x264 clips (main/high, B-frames,
b-pyramid+MMCO, multi-ref, baseline, multi-slice, custom scaling matrices, MBAFF; 320x240 and 1280x720), runs
`test_h264` which includes a minimal host H.264 parser (SPS/PPS/slice header, POC type 0/2, DPB sliding window +
MMCO 1-6) and decodes into linear / 1D / 2D tiled fake VRAM, untiles and compares to ffmpeg output.
Result: bit-exact on every picture in all three layouts.

## Not covered / TODO
True PAFF field pictures (x264 cannot make them) and `target.field` partial writes are implemented but untested;
long-term refs untested by clips; 4:2:2/10-bit unsupported (UVD1 anyway). Decode is synchronous per call.
