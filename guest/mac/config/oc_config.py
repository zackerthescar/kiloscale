# SPDX-License-Identifier: GPL-2.0-or-later
"""OpenCore config.plist generator for KiloScale Mac guests (QEMU/OVMF).

The plist is built from OpenCore's own Docs/Sample.plist (so every key
required by the pinned release exists) with the overrides below applied.
"""
import copy
import plistlib

# Stable fake identity; NOT a real Apple serial.
SERIAL = "KS6000000000"
MLB = "KS60000000000000A"
SYS_UUID = "6B1B05CA-1E5C-4B1D-8000-000000000042"
ROM = bytes.fromhex("112233445566")

# Only look at HFS+/APFS volumes on SATA/ATAPI/USB so the OpenCore ESP (FAT) is not offered as a boot entry
# ('OPENCORE'): with a fresh NVRAM that entry would otherwise be the default and the picker would not
# auto-boot macOS.  0x1 FS lock | 0x2 device lock | 0x100 APFS | 0x200 HFS | 0x10000 SATA | 0x100000 ATAPI | 0x200000 USB
SCAN_POLICY = 0x1 | 0x2 | 0x100 | 0x200 | 0x10000 | 0x100000 | 0x200000

# --- r600 device placement -------------------------------------------------
# PciRoot path of the emulated r600 on the q35 machine.  The device is put on
# the root bus (bus 0) at slot 0x04 by run scripts, i.e. PciRoot(0x0)/Pci(0x4,0x0).
# If the device sits behind a root port (pcie-root-port at 0x1c.x) the path
# is PciRoot(0x0)/Pci(0x1C,0x0)/Pci(0x0,0x0).  Keep in sync with run-*.sh.
R600_PCI_PATH = "PciRoot(0x0)/Pci(0x4,0x0)"


def r600_device_properties(model="RV630", rom_path=None):
    """DeviceProperties an Apple ATI2600 stack expects (see docs/guest-mac-notes.md).

    The real MacPro3,1 firmware injects these for the HD 2600 XT; on QEMU the
    ATI driver otherwise has no EFI-provided identity.  Values are DRAFT.
    """
    props = {
        R600_PCI_PATH: {
            "model": b"ATI Radeon HD 2600 XT",
            "device_type": b"ATY,RV630",
            "name": b"display",
            "ATY,DeviceID": (0x9588).to_bytes(2, "little"),
            "ATY,VendorID": (0x1002).to_bytes(2, "little"),
            "ATY,Copyright": b"Copyright AMD Inc. All Rights Reserved. 2005-2007",
            "ATY,EFIVersion": b"01.00.3000",
            "VRAM,totalsize": (256 << 20).to_bytes(4, "little"),
            "AAPL,slot-name": b"Slot-1",
            "hda-gfx": b"onboard-1",
        }
    }
    # Mac EFI injects per-head display names; ATIFramebuffer personalities match IONameMatch "ATY,<codename>"
    # (desktop RV630 = Hypoprion; verified by the atombios agent: this is what makes ATIFramebuffer attach).
    for n in (0, 1):
        props[R600_PCI_PATH]["@%d,name" % n] = b"ATY,Hypoprion\0"
        props[R600_PCI_PATH]["@%d,device_type" % n] = b"display\0"
    # ATIRadeonX2000 init needs the VBIOS as ATY,bin_image (verified by atombios agent: SL boots to
    # desktop with -device r600 + -vga std only with it).  Build: python3 tools/atombios/mkatom.py -o .build/r600.rom
    if rom_path:
        with open(rom_path, "rb") as f:
            # a combined option ROM (AtomBIOS + UEFI GOP image): the AtomBIOS is the first 64 KiB
            props[R600_PCI_PATH]["ATY,bin_image"] = f.read(64 * 1024)
    return props


def build(sample, *, os_name, boot_args, arch64=True, r600=False, rom_path=None, picker="Builtin",
          resolution="1024x768@32", timeout=0, smbios="MacPro3,1", debug=True):
    c = copy.deepcopy(sample)

    # --- Booter: OVMF is a "real" UEFI with its own memory map
    c["Booter"]["Quirks"].update({
        "AllowRelocationBlock": True,
        "AvoidRuntimeDefrag": True,
        "DevirtualiseMmio": False,
        "EnableSafeModeSlide": True,
        "EnableWriteUnprotector": False,
        "ProvideCustomSlide": True,
        "RebuildAppleMemoryMap": True,
        "SetupVirtualMap": True,
        "SyncRuntimePermissions": True,
    })

    # --- Kernel: Penryn guests have no XCPM, no kexts needed (isa-applesmc)
    c["Kernel"]["Add"] = []
    c["Kernel"]["Quirks"].update({
        "DisableIoMapper": True,
        "PanicNoKextDump": True,
        "PowerTimeoutKernelPanic": True,
        "ProvideCurrentCpuInfo": True,
        "AppleXcpmCfgLock": False,
        "AppleCpuPmCfgLock": False,
    })

    # --- Misc
    b = c["Misc"]["Boot"]
    b.update({"PickerMode": picker, "ShowPicker": True, "Timeout": timeout,
              "HideAuxiliary": False, "PollAppleHotKeys": False,
              "PickerAttributes": 1 if picker == "External" else 0,
              "ConsoleAttributes": 0})
    c["Misc"]["Debug"].update({"DisableWatchDog": True, "Target": 67 if debug else 0,
                               "DisplayLevel": 0x80000042 if debug else 0x80000002,
                               "AppleDebug": debug, "ApplePanic": debug})
    c["Misc"]["Security"].update({"AllowSetDefault": True, "BlacklistAppleUpdate": True,
                                  "ScanPolicy": SCAN_POLICY, "SecureBootModel": "Disabled",
                                  "Vault": "Optional", "DmgLoading": "Any"})
    c["Misc"]["Entries"] = []
    c["Misc"]["Tools"] = []

    # --- NVRAM
    guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
    nv = c["NVRAM"]
    nv["Add"] = {guid: {"boot-args": boot_args,
                        "csr-active-config": b"\x00\x00\x00\x00",
                        "prev-lang:kbd": b"en-US:0", "run-efi-updater": "No"}}
    nv["Delete"] = {guid: ["boot-args"]}
    nv["LegacyOverwrite"] = False
    nv["WriteFlash"] = True

    # --- PlatformInfo
    pi = c["PlatformInfo"]
    pi["Automatic"] = True
    pi["UpdateDataHub"] = True
    pi["UpdateNVRAM"] = True
    pi["UpdateSMBIOS"] = True
    pi["UpdateSMBIOSMode"] = "Create"
    pi["UseRawUuidEncoding"] = False
    pi["CustomMemory"] = False
    g = pi["Generic"]
    g.update({"SystemProductName": smbios, "SystemSerialNumber": SERIAL,
              "MLB": MLB, "SystemUUID": SYS_UUID, "ROM": ROM,
              "SpoofVendor": True, "AdviseFeatures": False, "MaxBIOSVersion": False})

    # --- UEFI
    u = c["UEFI"]
    u["Drivers"] = [
        {"Path": "OpenRuntime.efi", "Enabled": True, "Arguments": "", "Comment": "", "LoadEarly": False},
        {"Path": "OpenHfsPlus.efi", "Enabled": True, "Arguments": "", "Comment": "", "LoadEarly": False},
    ]
    u["Output"].update({"Resolution": resolution, "ProvideConsoleGop": True,
                        "TextRenderer": "BuiltinGraphics", "ClearScreenOnModeSwitch": False,
                        "DirectGopRendering": False, "ReconnectGraphicsOnConnect": False,
                        "ReconnectOnResChange": False, "SanitiseClearScreen": False,
                        "IgnoreTextInGraphics": False, "ReplaceTabWithSpace": False,
                        "ConsoleMode": "", "UIScale": 0, "GopPassThrough": "Disabled"})
    u["Quirks"].update({"RequestBootVarRouting": True, "UnblockFsConnect": False,
                        "ReleaseUsbOwnership": False})
    u["Audio"]["AudioSupport"] = False
    u["APFS"]["EnableJumpstart"] = False
    u["Input"].update({"KeySupport": True, "KeyForgetThreshold": 5, "PointerSupport": False})
    u["AppleInput"]["AppleEvent"] = "Builtin"
    u["ConnectDrivers"] = True

    # --- DeviceProperties
    c["DeviceProperties"]["Add"] = r600_device_properties(rom_path=rom_path) if r600 else {}
    c["DeviceProperties"]["Delete"] = {}
    return c


def dump(cfg, path):
    with open(path, "wb") as f:
        plistlib.dump(cfg, f, sort_keys=True)
