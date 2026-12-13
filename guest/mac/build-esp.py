#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Fetch a pinned OpenCorePkg, generate config.plist, build a GPT+FAT32 ESP image.

Usage: build-esp.py [--os sl|lion] [--r600] [--arch64|--arch32] [--picker Builtin|External]
Output: guest/images/opencore-<os>[-r600].img   (cache: .build/guest-mac/dl)
Needs mkfs.vfat + mtools (nix develop).  No root, no loop mounts.
"""
import argparse
import hashlib
import os
import plistlib
import shutil
import subprocess
import sys
import urllib.request
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(HERE, "config"))
sys.path.insert(0, os.path.join(ROOT, "guest", "common"))
import oc_config  # noqa: E402
import gptimg  # noqa: E402

OC_VERSION = "1.0.8"
OC_URL = ("https://github.com/acidanthera/OpenCorePkg/releases/download/%s/"
          "OpenCore-%s-RELEASE.zip" % (OC_VERSION, OC_VERSION))
OC_SHA256 = "2011e8b7216ecb2645d97ea710df965947edd406846e92050b9bc4190be6d27b"
CACHE = os.path.join(ROOT, ".build", "guest-mac")
# Apple's HfsPlus.efi (OcBinaryData; the Legacy build avoids RDRAND, absent on Penryn) handles HFS+ compression (Lion BaseSystem kernelcache);
# OpenHfsPlus.efi does not.
OCBD_SHA = "c97da35bc2e0f3905c70a99c9e0ff22435cbf0a7"
HFS_URL = ("https://raw.githubusercontent.com/acidanthera/OcBinaryData/%s/Drivers/HfsPlusLegacy.efi"
           % OCBD_SHA)
HFS_SHA256 = "a7185433aacf677268ccfd339b8adc27fa07f19149500a78d08bf79670c82c37"
ESP_MB = 128


def fetch():
    os.makedirs(CACHE, exist_ok=True)
    zp = os.path.join(CACHE, "OpenCore-%s-RELEASE.zip" % OC_VERSION)
    if not os.path.exists(zp):
        print("fetching", OC_URL)
        urllib.request.urlretrieve(OC_URL, zp)
    h = hashlib.sha256(open(zp, "rb").read()).hexdigest()
    if h != OC_SHA256:
        sys.exit("OpenCore zip hash mismatch: %s" % h)
    return zp


def fetch_hfsplus():
    p = os.path.join(CACHE, "HfsPlusLegacy-%s.efi" % OCBD_SHA[:8])
    if not os.path.exists(p):
        print("fetching", HFS_URL)
        urllib.request.urlretrieve(HFS_URL, p)
    if hashlib.sha256(open(p, "rb").read()).hexdigest() != HFS_SHA256:
        sys.exit("HfsPlus.efi hash mismatch")
    return p


def run(*a, **k):
    subprocess.run(a, check=True, **k)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--os", choices=["sl", "lion"], default="sl")
    ap.add_argument("--r600", action="store_true", help="inject r600 DeviceProperties")
    ap.add_argument("--rom", default=os.path.join(ROOT, ".build", "r600.rom"),
                    help="VBIOS injected as ATY,bin_image with --r600 (default .build/r600.rom)")
    ap.add_argument("--arch32", action="store_true", help="force i386 kernel")
    ap.add_argument("--picker", default="Builtin")
    ap.add_argument("--timeout", type=int, default=0)
    ap.add_argument("--boot-args", default=None)
    ap.add_argument("--smbios", default="MacPro3,1")
    ap.add_argument("--hfs", choices=["apple", "open"], default=None,
                    help="HFS+ driver (default: apple for lion, open for sl)")
    ap.add_argument("-o", "--output")
    a = ap.parse_args()

    zp = fetch()
    z = zipfile.ZipFile(zp)
    sample = plistlib.loads(z.read("Docs/Sample.plist"))
    ba = a.boot_args or ("-v keepsyms=1 debug=0x100 %s" %
                         ("arch=i386" if a.arch32 else "arch=x86_64"))
    cfg = oc_config.build(sample, os_name=a.os, boot_args=ba, r600=a.r600, rom_path=(a.rom if a.r600 and os.path.exists(a.rom) else None),
                          picker=a.picker, timeout=a.timeout, smbios=a.smbios)

    stage = os.path.join(CACHE, "esp-%s" % a.os)
    shutil.rmtree(stage, ignore_errors=True)
    oc = os.path.join(stage, "EFI", "OC")
    for d in ("Drivers", "Kexts", "ACPI", "Tools", "Resources"):
        os.makedirs(os.path.join(oc, d))
    os.makedirs(os.path.join(stage, "EFI", "BOOT"))
    for name in ("EFI/BOOT/BOOTx64.efi", "EFI/OC/OpenCore.efi"):
        with open(os.path.join(stage, name), "wb") as f:
            f.write(z.read("X64/" + name))
    hfs = a.hfs or ("apple" if a.os == "lion" else "open")
    drivers = ["OpenHfsPlus.efi" if hfs == "open" else "HfsPlusLegacy.efi", "OpenRuntime.efi"]
    for d in drivers:
        with open(os.path.join(oc, "Drivers", d), "wb") as f:
            f.write(z.read("X64/EFI/OC/Drivers/" + d) if d != "HfsPlusLegacy.efi"
                    else open(fetch_hfsplus(), "rb").read())
    cfg["UEFI"]["Drivers"] = [{"Path": d, "Enabled": True, "Arguments": "", "Comment": "",
                               "LoadEarly": False} for d in drivers]
    if a.picker != "Builtin":
        for n in z.namelist():
            if n.startswith("X64/EFI/OC/Resources/") and not n.endswith("/"):
                dst = os.path.join(stage, n[4:])
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                open(dst, "wb").write(z.read(n))
        cfg["UEFI"]["Drivers"].append({"Path": "OpenCanopy.efi", "Enabled": True,
                                       "Arguments": "", "Comment": "", "LoadEarly": False})
        open(os.path.join(oc, "Drivers", "OpenCanopy.efi"), "wb").write(
            z.read("X64/EFI/OC/Drivers/OpenCanopy.efi"))
    # Tools: OpenShell is handy for debugging in the picker
    open(os.path.join(oc, "Tools", "OpenShell.efi"), "wb").write(
        z.read("X64/EFI/OC/Tools/OpenShell.efi"))
    cfg["Misc"]["Tools"] = [{"Path": "OpenShell.efi", "Name": "OpenShell", "Enabled": True,
                             "Arguments": "", "Comment": "", "Flavour": "Auto",
                             "RealPath": False, "TextMode": False}]
    oc_config.dump(cfg, os.path.join(oc, "config.plist"))

    suffix = a.os + ("-r600" if a.r600 else "")
    out = a.output or os.path.join(ROOT, "guest", "images", "opencore-%s.img" % suffix)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    fat = os.path.join(CACHE, "esp-%s.fat" % a.os)
    if os.path.exists(fat):
        os.remove(fat)
    with open(fat, "wb") as f:
        f.truncate(ESP_MB << 20)
    run("mkfs.vfat", "-F", "32", "-n", "OPENCORE", fat, stdout=subprocess.DEVNULL)
    run("mcopy", "-i", fat, "-s", os.path.join(stage, "EFI"), "::")
    gptimg.build_gpt(out, [(gptimg.TYPE_ESP, "EFI", fat, None)])
    os.remove(fat)
    print("wrote", out)


if __name__ == "__main__":
    main()
