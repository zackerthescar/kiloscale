# KiloScale device (src/qemu) notes

Owner: device. Status as of milestone 1.

## Files
| file | content |
|---|---|
| `r600.c` | PCI device (1002:9588, PCIe+MSI+PM caps, BAR0 VRAM 64-bit pref, BAR2 64K MMIO, BAR4 IO alias of first 256 B), register file dispatch, IRQ delivery |
| `r600_mc.c` | MC_VM_FB_LOCATION window + PCIE GART (VM_CONTEXT0, 64-bit PTEs: bit0 valid, bit1 system) -> `r600_gpu_read/write/copy` |
| `r600_ih.c` | IH ring (IH_RB_*, WPTR writeback, 16-byte vectors) |
| `r600_cp.c` | GPU thread: PM4 type0/2/3 + IBs, fences, DMA ring |
| `r600_draw.c` | 3D state capture hook (stub until src/vk/r600vk.h) |
| `r600_display.c` | D1/D2 CRTC, GRPH scanout, cursor, vblank timers/IRQ, GPIO DDC (EDID), HPD |
| `src/common/r600d.h` | register offsets/bits (`R6_` prefix = Linux r600d.h v6.6 names; `AVIVO_*` from xf86-video-ati) |

## Device properties
`vram_mb` (256, pow2), `heads` (1|2 consoles), `ddc_mask` (bit i: GPIO block 0x7e30+0x10*i reaches the monitor, default 0xf),
`hpd_mask` (default 0x3f), `dce3` (false: RV630/RV610 are DCE2; RV620/635/670 are DCE3), `debug` (bit0 reg trace, 1 CP, 2 irq,
3 display, 4 mc, 5 dma; printed with qemu_log so pass `-d unimp` or any `-d`), EDID props (`xres`,`yres`,...), `romfile`,
`x-pci-sub-vendor-id`/`x-pci-sub-device-id`.

## Hardware findings
* RV630 is **DCE2**, not DCE3: `DISP_INTERRUPT_STATUS` is 0x7edc (+CONTINUE 0x7ee8), HPD uses `DC_HOT_PLUG_DETECTn_*`
  (0x7d00/0x7d10/0x7d24, INT_STATUS +4, INT_CONTROL +8). DCE3 layout is selectable with `dce3=on`.
* MC regs are the R600 set (MC_VM_FB_LOCATION 0x2180, VM_CONTEXT0_PAGE_TABLE_BASE 0x1574/START 0x1594/END 0x15b4).
* Linux radeon: CP ring size = 8<<RB_BUFSZ bytes, RPTR/WPTR in dwords; IH ring bytes = 4<<RB_SIZE; DMA ring bytes = 4<<RB_SIZE,
  pointers in bytes. All ring/wb addresses are GPU (MC) addresses, i.e. GART VAs for system memory.
* Non-event fences use CP_INT_STATUS write (RB_INT_STAT) -> IH src 176; event fences use EVENT_WRITE_EOP -> src 181.
* RV630 radeon does not start the DMA ring (no ring-3 fence driver); DMA engine is exercised by `tests/device/qtest_device.py`.
* Vblank IRQs are level-ish in hardware: the vector is queued once per ack (status OCCURRED, ack = write bit4 of Dx_VBLANK_STATUS).
* UVD (RV630 has one) is not emulated: use `radeon.uvd=0` in the Linux guest, otherwise probe waits ~12 s on UVD timeouts
  ("failed initializing UVD", non-fatal).
* PCI: device is PCIe-only (QEMU hybrid devices would lose the PCIe cap); on a legacy bus it still works without the cap.

## Tests
* `python3 tests/device/qtest_device.py [qemu]` - qtest, no guest: PCI/BARs, regs, PM4 ring/IB/fence/shadow, CP_DMA through GART,
  IH vectors, DMA ring write/copy/fence/trap, CRTC/DDC/HPD basics. All pass.
* `TEST=tests/device/guest-fb.sh R600=1 guest/linux/run.sh` - Linux radeon KMS: ring test, IB test, EDID modes, fbcon scanout
  (QMP/HMP screendump shows the console), vblank + page flip through IH/MSI.

## Not yet done
tiled scanout (detile), 8bpp/64bpp scanout, legacy VGA, HW I2C engine, D2 vline irq, UVD, renderer hook, HDMI/audio regs,
migration (device is not migratable), RS780/RV770 register-address variants (`chip_family` is only stored).

## Update: 3D / Mac bring-up notes
* BARs are **32-bit by default** (`bar64=on` for 64-bit): Snow Leopard's IOPCIFamily cannot map BAR0 above 4 GiB
  (`mapPCISubRange(BAR0)` failed -> NULL deref in ATI2600Controller::initializeResources). Linux radeon works with either.
* ROM_INDEX/ROM_DATA (0xA8/0xAC): byte index, dword read, auto-increment, backed by `romfile`.
* DDC lines (Apple numbering): line0 0x7e40, line1 0x7e50, line2 0x7e60, line3 0x7e00 (MASK/A/EN/Y at +0/4/8/0xc, clk bit0, data bit8);
  `ddc_mask` bit n = monitor reachable on line n. HW I2C engine (0x7d30..0x7d74): FIFO model, see `r600_display.c`.
* GART: the Mac kext programs the RV770-numbered page-table registers (0x153c/0x155c/0x157c); both sets are honoured.
* 3D: `accel=on` (default). DRAW_* snapshot -> `r600vk_draw` on the GPU thread; EOP fence -> `r600vk_sync_gart`; CP_DMA/DMA copies ->
  `r600vk_wait_idle`; CPU writes to VRAM are fanned out from the KVM dirty bitmap (DIRTY_MEMORY_VGA) to `r600vk_dirty` and to the display;
  display try-locks the renderer and calls `r600vk_sync(scanout)`. Debug env: `R600_DUMP_PPM=path` (dump scanout via r600vk),
  `R600VK_TRACE=1`, `R600VK_DUMP_DIR`. `debug=0x40` traces renderer calls with ms timestamps.
* Register trace for reverse engineering: `-device r600,debug=1 -d unimp -D log` prints every register read/write (`r600 <ms>: rd/wr 0x... = ...`).
* SL status: ATI2600Controller loads (after 32-bit BARs); ATIRadeonX2000 then panics (NULL deref) after reading CONFIG_MEMSIZE, APER_SIZE,
  D1GRPH_PRIMARY and the unknown register 0x5564 -> being analysed by atombios.
