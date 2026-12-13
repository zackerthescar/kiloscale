# guest-mac notes (Mac OS X 10.6 / 10.7 under QEMU/KVM + OVMF + OpenCore)

Owner: guest-mac. Tooling lives in `guest/mac/` and `guest/common/`; media in `guest/images/`
(git-ignored); extracted Apple kexts in `guest/work/kexts/<os>/` (git-ignored).

## Quick start

```
nix develop
python3 guest/mac/mk-installers.py sl lion      # DMG -> GPT-wrapped raw installer disks (once)
INSTALL=1 guest/mac/run-sl.sh                   # boot the installer (OpenCore picker -> "Mac OS X Install DVD")
guest/mac/run-sl.sh                             # boot the installed system (default picker entry)
R600=1 guest/mac/run-sl.sh                      # same, with `-device r600` instead of `-vga std`
```
`run.sh` knobs: `INSTALL=1 R600=1 ROMFILE= MEM= SMP= VNC= SNAP= EXTRA= ARCH=`. QMP socket:
`guest/images/<os>.qmp`; `guest/common/qmp.py` is a tiny client (screendump -> PNG, keys, abs mouse).

## What the tooling does

* `build-esp.py`: fetches pinned **OpenCorePkg 1.0.8 RELEASE** (sha256 checked, cached in
  `.build/guest-mac`), generates `config.plist` from the release's own `Docs/Sample.plist` plus our
  overrides (`guest/mac/config/oc_config.py`, plistlib only), builds a GPT+FAT32 ESP image with
  mkfs.vfat/mtools (no root). Output `guest/images/opencore-<os>[-r600].img`.
  `--r600` adds the draft DeviceProperties (see below). `--picker External` adds OpenCanopy.
* `mk-installers.py`: `Snow_Leopard_10_6_3.dmg` is a whole-volume HFS+ (no partition map): wrapped in GPT.
  `InstallMacOSX.dmg` -> `InstallMacOSX.pkg` (HFS+ extract with 7z) -> `InstallESD.dmg` (xar) ->
  `BaseSystem.dmg` + ESD volume; both are APM-wrapped so the HFS+ partition is extracted and re-wrapped in GPT.
  Originals are never touched.
* Drivers: SL uses `OpenHfsPlus.efi`; Lion needs Apple's **`HfsPlusLegacy.efi`** from OcBinaryData
  (pinned commit; the Lion BaseSystem `kernelcache` is HFS+-compressed/fragmented and OpenHfsPlus fails with
  "Read error 0x3"). Do NOT use `HfsPlus.efi` (non-Legacy): it uses RDRAND, absent on Penryn, and hangs OVMF at start.

## Findings / gotchas (all verified)

* **OVMF low-memory is fragmented** (SEC page tables ACPI_NVS at 0x800000, BS_Data 0x900000-0x177FFFF).
  boot.efi of 10.6/10.7 allocates the kext/driver blob contiguously from 0x76c000 and dies with
  `Error allocating ... Could not allocate driver module memory`. Fix: `Booter/Quirks/AllowRelocationBlock=true`
  (+ ProvideCustomSlide, RebuildAppleMemoryMap, SetupVirtualMap, SyncRuntimePermissions, AvoidRuntimeDefrag,
  EnableSafeModeSlide). With that SL 10.6.3 and Lion 10.7 BaseSystem both boot to GUI.
* OpenCore picker needs `UEFI/Input/KeySupport=true` (+ AppleEvent Builtin) to see OVMF keyboard input; the
  first keypress after boot is sometimes swallowed - send a dummy `shift` and hold keys >=0.15 s.
* CPU: `-cpu Penryn,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,kvm=on`; SMBIOS MacPro3,1 (OC PlatformInfo
  Automatic/Generic, SpoofVendor). `isa-applesmc` with the OSK works; no kexts injected.
* **SL 10.6.3 with `-smp 4` panicked at boot** ("Spinlock acquisition timed out ... IOAHCIBlockStorage",
  xnu-1504.3.12 locks_i386.c); `-smp 2` boots. Default SMP is 2. (Install itself ran fine at 4.)
* Input: usb-tablet (EHCI) works but the guest HID driver stretches the pointer range:
  `guest_px = 1.177*req_px - 91.4` (x), `1.178*req_px - 69.6` (y) at 1024x768. `qmp.py` has `DEFAULT_CAL`.
  The keyboard shows the "Keyboard Setup Assistant" on first login (USB kbd not identified) - just close it.
* Display: no native driver for bochs/std VGA; macOS runs on the EFI GOP framebuffer (1024x768 via OC
  `UEFI/Output/Resolution`). The DVD installer needs no GPU at all.
* Network: e1000-82545em + user networking works in both (SL Software Update reached Apple).
* Disk Utility (SL) lists disks in a different order after partitioning - re-check before erasing; the 135 MB
  disk is our ESP.
* Lion offline install: BaseSystem's "Reinstall Mac OS X" insists on downloading from Apple. Workaround used:
  boot Base System with the ESD disk attached, `ln -s "/Volumes/Mac OS X Install ESD/Packages"
  /System/Installation/Packages` and run
  `installer -verbose -pkg /System/Installation/Packages/OSInstall.mpkg -target "/Volumes/Macintosh HD"`
  from Terminal.

## ATI driver data (extracted from the installed/installer images)

Layout: `guest/work/kexts/sl/Macintosh HD/System/Library/Extensions/` (10.6.3, ATI kexts 6.1.0) and
`guest/work/kexts/lion/Mac OS X Base System/System/Library/Extensions/` (10.7.x, ATI kexts 7.3.2; GL driver bundles
are not part of BaseSystem - taken from the installed Lion). Extracted: ATI*Controller.kext, ATIFramebuffer.kext,
ATIRadeonX1000/X2000/X3000(.kext, GA.plugin, GLDriver/VADriver bundles where present), ATISupport.kext,
AppleGraphicsControl, IOGraphicsFamily, IONDRVSupport, AppleIntelGMA*, GeForce* (SL). No AMDSupport in either.
All Mach-O binaries are fat (i386+x86_64) and **uncompressed** (usable directly for RE).

### Does 1002:9588 match natively? Yes - three-layer match

1. `ATI2600Controller.kext` (IOFramebuffer category, probe score 65000): `IONameMatch = [pci1002,9588, pci1002,9583]`
   -> **HD 2600 XT 0x9588 matches by name, no IOPCIMatch**. (IONameMatch against the PCI nub name `pci1002,9588`;
   subsystem ids are irrelevant). 10.6: personality only; 10.7 adds default `aty_config`/`aty_properties` and
   per-codename blocks `ATY,Hypoprion` and `ATY,Lamna`.
2. `ATIRadeonX2000.kext` (IOAccelerator): `IOPCIMatch` contains `0x95881002` (also 9583, 9581, 94xx RV610/RV670,
   9501 etc.). Needs IOGraphicsFamily, **IONDRVSupport**, IOPCIFamily. GA plugin `ATIRadeonX2000GA.plugin`,
   GL `ATIRadeonX2000GLDriver.bundle` (SL; Lion has X3000 for HD3000/4000 and X2000 for HD2000), VA driver
   `ATIRadeonX2000VADriver.bundle`. `ATISupport.kext` matches `IOPCIMatch 0x00001002&0x0000FFFF` (any ATI device).
3. `ATIFramebuffer.kext` personalities (IOProviderClass=IOPlatformDevice, `IONameMatch = ATY,<codename>`): the
   *controller* publishes display child nodes whose `name`/`@N,name` is `ATY,<codename>`; for RV630 the codenames are
   **`ATY,Hypoprion`** (desktop; TV-out CFG_TV* tables, PowerPlay R600 thresholds) and **`ATY,Lamna`** (mobile;
   CFG_LAC* LVDS flags). Desktop HD 2600 XT => Hypoprion. SL ATIFramebuffer has 25 personalities
   (Alopias..Zonalis); Lion ships a single generic `Framebuffer` personality inside ATIFramebuffer plus the
   per-codename data in each controller.

### Properties the controller reads (strings in ATI2600Controller)

`ATY,bin_image` (EFI-provided VBIOS; also reads PCI ROM / registers / VRAM / palladium ROM - Lion: `readEfiRom`,
`readPciRom`, `readRegRom`, `readVramRom`), `ATY,Rom#`, `ATY,memsize`, `VRAM,totalsize`, `ATY,vram_base`,
`ATY,RevID`, `ATY,MCLK`, `ATY,SCLK`, `ATY,PP_STATUS`, `ATY,Settings`, `AAPL,aux-power-connected`,
`display-connect-flags`, `display-power-sequence`, `AAPL,IOColorTransform`, `readPowerPlayTableFromRegistry`,
EDID via HW-assisted I2C (`ReadEDIDFromHWAssistedI2C`). The VBIOS (AtomBIOS image, see tools/atombios) must therefore be
reachable by one of: PCI expansion ROM (preferred: `-device r600,romfile=`), `ATY,bin_image` injected via
DeviceProperties (OpenCore can inject only small blobs; real Macs get it from EFI), or register-ROM read
(`ROM_INDEX/ROM_DATA`, SPI). Controller class is `RV630SharedController` / `RV630McilProxy` (MCIL = ATI's
"micro-code interface layer" around AtomBIOS tables).

### DeviceProperties draft (config flag `--r600`, `oc_config.r600_device_properties`)

PciRoot path is a placeholder `PciRoot(0x0)/Pci(0x4,0x0)` - run.sh places the device at `addr=0x4` on the q35 root
bus. Keys: `model`, `device_type=ATY,RV630`, `name=display`, `ATY,DeviceID/VendorID`, `ATY,EFIVersion`,
`VRAM,totalsize`, `AAPL,slot-name`. Still to decide once the device exists: `@0,name=ATY,Hypoprion`,
`@0,display-connect-flags`, `ATY,bin_image` if no option ROM. These are drafts, untested against a real r600 device.

### 10.6.3 vs 10.7: version summary

| | 10.6.3 (10D575, xnu-1504.3.12) | 10.7 BaseSystem |
|---|---|---|
| ATI kexts | 6.1.0 (X2000 IOSourceVersion 1.6.10.32) | 7.3.2 (X2000 7.32.12) |
| HD2000 | X2000 + ATI2400/2600/3800Controller | same, + ATI4600/4800/5000/6000 |
| kernel | 32/64-bit (`arch=`), default x86_64 on MacPro3,1 | 64-bit |

## Automation / r600 modes (verified)

* `R600=1` r600 only, `R600=2` `-vga std` stays as boot console + r600 at slot 0x4; both use
  `.build/qemu-build/qemu-system-x86_64` and `.build/r600.rom` (`python3 tools/atombios/mkatom.py -o .build/r600.rom`,
  must be >= 64 KiB). The ESP is regenerated on every run; with `--r600` the DeviceProperties for
  `PciRoot(0x0)/Pci(0x4,0x0)` include `ATY,bin_image` = the ROM bytes.
* PCI slots are pinned (VGA 0x1, EHCI 0x2, e1000 0x3, r600 0x4). Without this the e1000 moved when the r600 was
  added, macOS saw a new NIC and ssh port-forwarding silently stopped working.
* SSH: user `kiloscale`, password `kiloscale`, passwordless sudo, Remote Login on, key `guest/work/ssh/id_rsa`
  (RSA: the OpenSSH in 10.6/10.7 is too old for ed25519). Host forwards: SL 2222, Lion 2223. Modern ssh needs
  `-o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa -o KexAlgorithms=+diffie-hellman-group14-sha1`.
* `guest/mac/collect.sh sl|lion [0|1|2]` boots a mode (picker auto-boots after 3 s), waits for ssh, collects
  ioreg / kextstat / system.log / dmesg / system_profiler / crash reports / screenshot into
  `guest/work/mac-results/<ts>-<os>-r600<mode>/`, shuts down. SL boots to ssh in ~40-60 s.
* Result with the current device (`20261213-063144-sl-r6002`): ATISupport, **ATI2600Controller** and
  **ATIRadeonX2000** kexts load and match the device (`ATY,intrev=21`, system_profiler shows
  "ATI Radeon HD 2600 XT, 256 MB, 0x9588"); no ATIFramebuffer `display@N` children yet (device work).
* Snapshots (`qemu-img snapshot -l guest/images/sl.qcow2`): `clean-install`, `ssh-ready`; matching
  `OVMF_VARS-sl.clean.fd`, `OVMF_VARS-sl.ssh-ready.fd`.

## Lion status / how it was installed

* Installer boots (BaseSystem + ESD) and `OSInstall.mpkg` can be run from Terminal (see above).
* The UEFI HFS+ drivers (both) do **not replay the HFS+ journal**: files written in the installer environment are
  invisible to boot.efi until the volume is cleanly unmounted or journaling is disabled
  (`diskutil disableJournal`). Also boot.efi needs `/Library/Preferences/SystemConfiguration/com.apple.Boot.plist`
  with `Kernel Cache` = `\System\Library\Caches\com.apple.kext.caches\Startup\kernelcache` (the installer's
  26 MB kernelcache from the Recovery HD works; a `kextcache`-built one from the installer environment did not).
* After those fixes Lion 10.7.5 boots the kernel and launchd from Macintosh HD but hangs at "Waiting for DSMOS":
  the CLI-installed tree is incomplete (e.g. `Dont Steal Mac OS X.kext/Contents/Info.plist`,
  `com.apple.kextd.plist` missing although receipts exist). Cause not yet found (suspect small
  HFS+-compressed files written by the installer environment, or a truncated Essentials payload). Open item.

## Status

* ESP + OpenCore picker: done. SL 10.6.3: installed to `guest/images/sl.qcow2` (user `kiloscale`/`kiloscale`),
  boots to desktop, qcow2 internal snapshot `clean-install` (+ `OVMF_VARS-sl.clean.fd`).
* Lion: see bottom of this file / mail report for install state.
