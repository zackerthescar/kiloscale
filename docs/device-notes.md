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
