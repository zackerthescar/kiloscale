# UEFI GOP driver for the emulated R600 (firmware/gop)

* `r600gop.c`: gnu-efi (no libefi) driver-binding driver. Binds PCI 1002:94xx-97xx class 0x03,
  maps BAR0 (VRAM, linear framebuffer at VRAM offset 0) and BAR2 (MMIO via PciIo->Mem), installs
  EFI_GRAPHICS_OUTPUT_PROTOCOL (BGRA8888 = D1GRPH 32bpp ARGB8888 depth=2). Modes (limited by VRAM):
  1024x768 (default, mode 0), 800x600, 1280x800, 1280x1024, 1920x1080, 1280x720, 1440x900,
  1680x1050, 640x480. EDID block 0 is read by bit-banging GPIO DDC (lines 0x7e40/50/60/7e00, addr 0x50); its preferred detailed timing becomes mode 0 (QEMU's EDID: 1280x800), the fixed list follows. SetMode programs D1CRTC timing, D1GRPH_*
  (address = (MC_VM_FB_LOCATION & 0xffff) << 24, pitch = width aligned to 64 px), D1MODE_*
  viewport/desktop height, D1VGA off, DC_CRTC_MASTER_EN, D1CRTC_CONTROL|=1, unblank. Blt is CPU on BAR0.
  Debug: writes to I/O port 0x402 (`-debugcon file:x`).
* `mkrom.py`: appends the EFI image as ROM image #2 (PCIR code type 3, EFI header 0x0EF1,
  subsystem 11, machine 0x8664). The AtomBIOS image stays first and byte-identical except PCIR
  "last image" bit cleared (+ its checksum byte re-balanced).
* `fixpe.py`: objcopy 2.46 leaves the PE reloc directory pointing at the wrong RVA (OVMF then applied
  garbage relocations); the driver self-relocates via gnu-efi crt0, so the directory is emptied.
* `firmware/gop/build.sh` regenerates `.build/r600-full.rom` (mkatom.py + driver + mkrom.py).
* Build: `make -C firmware/gop GNUEFI=$(nix build --no-link --print-out-paths nixpkgs#gnu-efi)`
  -> `.build/gop/r600gop.efi`; ROM: `python3 firmware/gop/mkrom.py --atombios <atom.rom> --efi <efi> -o r600.rom`.
  Nix: `firmware/gop/default.nix` (r600-gop) and `rom.nix` (r600-rom).
* Test: `OVMF_FD=<dir> ROM=<rom> firmware/gop/test-boot.sh -enable-kvm -cpu host` (+QMP screendump).

## Gotchas found
* gnu-efi 4.0.2: macro is `HAVE_USE_MS_ABI` (not GNU_EFI_USE_MS_ABI); the crt0 calls the entry
  `_entry` with the SysV ABI (rdi/rsi), while all firmware callbacks must be ms_abi.
* Without `_entry` defined the linker made a lazy PLT stub that crt0's _relocate never fixes (jumped to garbage -> #UD at 0xE0000).
* OVMF under TCG takes >25 s to reach BDS; use KVM.

## Results
* OVMF + `-vga none -device r600,romfile=r600.rom`: driver loads, GOP on 1024x768 (then
  GraphicsConsole picks 1280x800), TianoCore logo + text console visible via QMP screendump.
* Same with guest/mac OpenCore ESP (opencore-sl-r600.img): OpenCore picker at 1024x768 visible,
  Snow Leopard verbose boot text visible on the r600 console.
