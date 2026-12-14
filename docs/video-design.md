# Video acceleration (UVD) design - research spike

Status: design only (no code). Author: device agent, 2026-12-14. Sources read: Linux 6.18
`drivers/gpu/drm/radeon/{radeon_uvd.c,uvd_v1_0.c,r600d.h}` (copies in `.build/ref/linux-6.18.67`),
Apple `ATIRadeonX2000.kext` / `ATIRadeonX2000VADriver.bundle` (SL + Lion, `guest/work/kexts/`),
`vulkaninfo` on the host (RTX 4090, driver 620.x). Mesa's `radeon_uvd.c` is NOT in the tree - the
message struct details marked *[verify]* must be checked against Mesa before coding.

## 1. How UVD 1.0 (RV610/RV630/RV670/RV620) is driven

**Block.** UVD is a separate engine with its own embedded CPU ("VCPU", ARC-like) running AMD firmware
(`radeon/R600_uvd.bin` for RV6xx - proprietary, not available to us and not needed: see section 4) plus
fixed-function bitstream/IDCT/loop-filter hardware. The driver never programs the fixed function
hardware; it only boots the VCPU and talks to the firmware through a ring and a few mailbox registers.

**Registers** (dword index `reg>>2` of the MMIO space; all in `r600d.h`, 0xef00-0xf6f4):
`UVD_GPCOM_VCPU_CMD 0xef0c / DATA0 0xef10 / DATA1 0xef14` (mailbox), `UVD_ENGINE_CNTL 0xef18`,
`UVD_NO_OP 0xeffc`, `UVD_SEMA_{ADDR_LOW,ADDR_HIGH,CMD} 0xef00..` + `UVD_SEMA_CNTL 0xf400`,
`UVD_LMI_*` (memory interface/swap/ext40 address), `UVD_VCPU_CACHE_OFFSET/SIZE{0,1,2}`
(firmware / stack+heap / per-session windows inside the "VCPU BO"), `UVD_VCPU_CNTL 0xf660`
(bit 9 = run), `UVD_SOFT_RESET 0xf680`, ring: `UVD_RBC_RB_BASE/RPTR/WPTR/CNTL`, `UVD_RBC_IB_BASE/IB_SIZE`,
`UVD_STATUS 0xf6bc` (bit 1 = VCPU alive), `UVD_CONTEXT_ID 0xf6f4` (ring-test scratch).

**Bring-up** (`radeon_uvd_init`, `uvd_v1_0_resume/init/start`): allocate a VRAM BO = firmware +
200 KiB stack + 256 KiB heap + 50 KiB * handles; copy the firmware into it; program the cache windows
(window0 = firmware, window1 = stack+heap, window2 = sessions); release `UVD_SOFT_RESET`, set
`UVD_VCPU_CNTL.run`; poll `UVD_STATUS & 2` (the firmware sets it when it boots, up to ~10x100 ms);
program the ring (base, size, `UVD_RBC_RB_CNTL=0x11010101`); ring test = write `0xCAFEDEAD` to
`UVD_CONTEXT_ID` through the ring and read it back; then an IB test creates + destroys a dummy session.

**Ring / IB format.** The ring and the IBs contain only type-0 register-write packets
(`PACKET0(reg, count)`) to the UVD registers (the kernel CS parser accepts exactly: GPCOM_VCPU_DATA0/1,
GPCOM_VCPU_CMD, ENGINE_CNTL, NO_OP). A "command" is the triple `DATA0 = buffer address (low)`,
`DATA1 = buffer address (high)`, `CMD = (type << 1)`; the buffer type is `cmd>>1`:
`0` message buffer (>= 2 KiB), `1` DPB buffer (opaque firmware work area, >= 32 MiB class),
`2` decoding target (output image, NV12), `3` feedback buffer, `0x100` bitstream. IBs are padded to 16
dwords with NO_OP. Fences are emitted by the kernel as `DATA0 = fence gpu addr, DATA1 = seq, CMD = 0`
(firmware writes `seq` to the address) followed by `DATA0=DATA1=0, CMD = 2` (firmware raises the UVD
interrupt, IH source id 124 on r6xx).

**Message buffer** (64-byte aligned, little-endian dwords; kernel checks `msg[0..]`):
`msg[0]` size, `msg[1]` type (0 create, 1 decode, 2 destroy), `msg[2]` stream handle, `msg[3]` status
feedback number, `msg[4]` stream type (0 H.264, 1 VC-1, 3 MPEG-2, 4 MPEG-4; UVD1 hardware: H.264 and VC-1
only), create: `msg[5]` flags, `msg[6]` asic id, `msg[7]` width, `msg[8]` height; decode (see
`radeon_uvd_cs_msg_decode`): `msg[6]` width, `msg[7]` height, `msg[9]` dpb_size, `msg[28]` target pitch,
followed by DPB/target surface description (pitch, tiling mode, array mode, luma/chroma offsets for
top/bottom field) and then a codec-specific block (H.264: profile/level, sps/pps flag fields, 4x4/8x8
scaling lists, num_ref_frames, ref_frame_list[16], frame_num_list[16], field_order_cnt_list[16][2],
decoded_pic_idx, curr_pic_id ...) *[verify against Mesa `struct ruvd_msg`]*. The message does NOT contain
SPS/PPS bytes: it contains parsed fields. The slice data comes separately in the bitstream buffer
(Mesa/VDPAU frontends prefix each slice with a `00 00 01` start code; UVD wants slice NAL payloads).
Reference handling: the *firmware* owns the DPB; the driver only gives it the DPB buffer, the
ref-frame index list and the decoded picture index. Output: NV12 in the decoding-target buffer, tiled
according to `dt_tiling_mode/dt_array_mode` (1D or 2D tiled thin1 on r6xx, or linear).

**Mesa** (`gallium/drivers/radeon/radeon_uvd.c`, used by the r600 pipe driver for VDPAU/VA-API):
builds exactly the above: one IB per picture = [msg cmd, dpb cmd, dt cmd, feedback cmd, bitstream
cmd(s), engine cntl], creates/destroys sessions, keeps `dec->msg/fb` buffers and a DPB BO per decoder,
copies parsed H.264/VC-1 parameters into the message, handles field pictures and the 2D tiling config
(`db_surf_tile_config` etc. from `GB_TILING_CONFIG`). *Risk*: recent Mesa releases removed/limited UVD
for r600; the version in `guest/linux` must be checked (`nix eval nixpkgs#mesa.version`, and whether
`libvdpau_r600.so` / `r600_drv_video.so` is built) - if absent the Linux guest needs a Mesa build that
still has `radeon_uvd.c` (Mesa <= 24.x has it).

## 2. Can the Mac guests use it?

Yes, both. `ATIRadeonX2000.kext` (SL and Lion) contains the full RV6xx UVD stack: `_Cail_RV6xx_UvdInit`,
`_Cail_RV6xx_SetupUvdCacheWindowsAndFwv`, `_Cail_RV6xx_SetUvdVclkDclk`, `_Cail_RV6XX_UVD_SoftReset`,
`ATIRadeonX2000UVDHWEngine`, `AMDR7xxUVDRing/Channel`, `AMDR730/770UVDHWEngine`, `ATIR600DVDContext`.
`ATIRadeonX2000VADriver.bundle` exports `_AMDAVD_CreateUVDDecodeSession`, `_AMDAVD_DestroyUVDDecodeSession`,
`_AMDAVD_H264_UVDDecodePicture`, `_AMDAVD_MPEG2_UVDDecodePicture`, `_AMDAVD_MPEG2VLD_UVDDecodePicture`,
`UvdCommand::buildUvdCommand`, `SetDecodeMessageFields`, `AssignQuantParam(uvd_msg_s*, avc_pic_parameter_set_t*,
avc_seq_parameter_set_t*)` - i.e. Apple builds the same `uvd_msg` structure (same firmware, so the same
layout) from AVC SPS/PPS. Hardware H.264 decode is used by QuickTime/VDA/QuickTime X via
VideoDecodeAcceleration (`VDADecoder`) -> AppleGVA -> `ATIRadeonX2000VADriver`. So the guest-side
requirement is just the same HLE UVD device; the Mac-specific unknowns are (a) whether VDA selects the
UVD path for this board (GVA checks a supported-device list + `UVDVersion` from `AMDRV630Hardware::getUVDVersion`,
plus the firmware blob inside the kext which the kext loads itself - same as Linux), (b) Apple's use of
IH source ids and the "AMDSPU/AVD" semaphores, (c) MPEG-2/VC-1 paths (Apple does MPEG-2 on UVD1 partly with
shaders - `AvdMpeg2DataProcessor` uses R600 shaders for IDCT/MC; H.264 is the only fully-UVD path).
The existing notes (`docs/mac-driver-notes.md` sec 10) say "leave UVD regs as storage"; nothing blocks
turning them into the HLE below.

## 3. Host side: Vulkan Video on the RTX 4090

`vulkaninfo`: `VK_KHR_video_queue`, `video_decode_queue`, `video_decode_h264` (rev 9), `h265`, `av1`, `vp9`,
`video_maintenance1/2` present. Mapping for H.264 (the only codec UVD1 + NVIDIA both accelerate):
* UVD session create (`stream_type=0`, width/height, profile from the first decode msg) -> `vkCreateVideoSessionKHR`
  (`VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR`, max DPB slots = num_ref_frames+1, NV12) + session parameters.
* UVD message fields -> `StdVideoH264SequenceParameterSet` / `PictureParameterSet` (profile/level, chroma_format,
  bit depths, log2_max_frame_num, poc type, num_ref_frames, frame_mbs_only, direct_8x8, entropy mode, weighted
  pred, deblocking flags, scaling lists, 8x8 transform...) - must be *reconstructed* from the parsed message
  (no raw SPS/PPS), build a new `VkVideoSessionParametersKHR` when the content changes (cache by hash).
* `VkVideoDecodeH264PictureInfoKHR` (`StdVideoDecodeH264PictureInfo`: frame_num, idr flag, POC, field/bottom flags)
  + `pSliceOffsets` found by scanning the guest bitstream buffer for `00 00 01` (NVIDIA expects the start codes
  in the bitstream buffer; slice NAL headers are in the stream).
* DPB: the UVD DPB buffer (type 1) is firmware-private -> we never need its contents; keep the DPB on the host as
  a pool of `VkImage`s indexed by the message's ref list (`decoded_pic_idx`, `ref_frame_list`) with
  `VkVideoReferenceSlotInfoKHR` + `StdVideoDecodeH264ReferenceInfo` (FrameNum, POC pair).
* Output: decode into a `VK_IMAGE_USAGE_VIDEO_DECODE_DST` NV12 image, copy (or decode with coincide) to a linear
  staging buffer, then write into the guest's decoding-target buffer (VRAM or GART address from the DT cmd) in the
  tiling given by the message (array mode 1D/2D thin1, bpp 1 luma + 2 chroma, offsets/pitch from msg) using the
  existing `r600_surface_tile` (src/vk/r600_tiling.c; add an 8-bit R8 / 16-bit RG8 surface type), mark the pages
  dirty (`r600vk_dirty`) so the renderer/display see them. Field pictures (top/bottom) = two decodes into the same
  frame with interleaved offsets.
* Synchronisation: decode is a queue operation on the video decode queue family; wait on a timeline value in the
  CP/UVD thread before the UVD fence (`CMD=0` write + trap) becomes visible (same pattern as the 3D async fence).
Not supported by NVIDIA/Vulkan: VC-1, MPEG-2, MPEG-4 part 2 -> fall back to software or "unsupported" (guest sees
create failure). Alternative host decoder: libavcodec (software) fed with synthesised SPS/PPS NALs - broader
codecs but needs NAL synthesis too; keep as fallback after Vulkan works.

## 4. Device model (HLE of the UVD firmware)

Do NOT emulate the VCPU. Implement in `src/qemu/r600_uvd.c`:
1. Registers 0xef00-0xf6f4 as storage with the behaviours the drivers poll: `UVD_STATUS` bit1 when
   `UVD_VCPU_CNTL.run` is set after reset release (Mac polls the same bit via `_Cail_RV6xx_UvdInit`),
   `UVD_SOFT_RESET`, `UVD_CGC_GATE`, `UVD_LMI_*`, `UVD_MASTINT_EN` and a UVD interrupt (IH id 124) line.
   Accept (ignore) whatever the firmware image contains: the driver copies it into VRAM and we never execute it.
2. Ring `UVD_RBC_RB_*` consumed by a worker like the CP/DMA threads: only type-0 packets; track
   DATA0/DATA1/CMD triples; `UVD_RBC_IB_BASE/SIZE` IB execution (kernel IB test, Mesa IBs).
3. Mailbox commands: msg (type 0 create/decode/destroy -> session table keyed by `msg[2]`), DPB/DT/feedback/bitstream
   addresses collected until the decode message is complete (the IB ends with `UVD_ENGINE_CNTL=1`... *[verify
   trigger: decode starts at ENGINE_CNTL write or at the last cmd]*), fence (`CMD 0`: write seq) + trap (`CMD 2`).
4. Feedback buffer: write the status record (size, status 0=OK, "decoded"/error flags; Mesa polls it for
   `PIPE_VIDEO...` completion) at the feedback address.
5. Save/restore: sessions are recreated lazily from the next create message; quiesce like the CP (`r600_gpu_quiesce`).

## 5. Estimate and milestones

| M | Deliverable | Effort |
|---|---|---|
| M0 | Environment: Linux guest Mesa with r600 UVD (`vdpauinfo`/`vainfo` show H.264 on "r600"); capture one `mpv --hwdec=vdpau` run's UVD IBs + messages (extend R600_WATCH style logging) | 1 d |
| M1 | `r600_uvd.c`: regs/ring/IB/fence/IRQ/mailbox, kernel `uvd_v1_0` boot + ring test + IB test pass (`radeon` dmesg 'UVD initialized successfully', drop `radeon.uvd=0`) | 2 d |
| M2 | Message parsing (create/decode/destroy, H.264 fields) + dump to files; unit test with captured messages | 2 d |
| M3 | Vulkan Video H.264 decode in `r600vk` (session/params from fields, slice-offset scan, DPB pool, NV12 out) tested standalone with captured messages + bitstreams against ffmpeg reference frames | 4-5 d |
| M4 | Output into guest DT buffer with tiling, feedback buffer, fence/IRQ; `mpv --hwdec=vdpau` plays an H.264 clip in the Linux guest | 2 d |
| M5 | Mac: same device, run QuickTime/VDA H.264 on SL/Lion, fix Apple-specific message/IRQ differences | 3-5 d (high uncertainty) |
| M6 | Optional: field pictures/interlaced, 4:2:0 only, CABAC/CAVLC, FMO/ASO not needed; software fallback (libavcodec) for VC-1/MPEG-2 | 3 d |

Total to Linux playback: ~11-13 working days; Mac adds a week. 

## 6. Recommendation

Go, but in this order: (1) M0 first (cheap) - it also tells whether Mesa in the Linux guest can drive UVD at all,
which decides the test vehicle; (2) HLE UVD device (M1-M2) with message logging - this alone unblocks Mac
bring-up questions (does VDA open a session? what does Apple's `uvd_msg_s` look like?) because both OSes run the
same firmware protocol; (3) Vulkan Video H.264 only (M3/M4); skip VC-1/MPEG-2 initially. Keep `radeon.uvd=0` as
the default until M1 passes. Main risks: Mesa dropping r600 UVD (check version), reconstructing SPS/PPS from
the parsed message (some syntax elements, e.g. VUI/frame cropping/poc type 1 offsets, are not in the message -
fine for decoding, wrong only for exotic streams), and Vulkan Video start-code/slice-offset expectations.
UVD is an isolated block (new files only, registers currently plain storage), so it can run in parallel with
the Mac display/3D work.
