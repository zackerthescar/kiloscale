#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Convert the Apple installer DMGs into GPT-wrapped raw disks bootable via OpenCore.

 sl:   Snow_Leopard_10_6_3.dmg          -> guest/images/sl-install.gpt.img
 lion: InstallMacOSX.dmg (pkg->ESD.dmg) -> guest/images/lion-base.gpt.img (BaseSystem)
                                           guest/images/lion-esd.gpt.img  (InstallESD, holds Packages)
Originals are never modified.  Work dir: .build/guest-mac.  Needs dmg2img, 7z, xar.
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "guest", "common"))
import gptimg  # noqa: E402

W = os.path.join(ROOT, ".build", "guest-mac")
IMG = os.path.join(ROOT, "guest", "images")


def sh(*a, **k):
    print("+", " ".join(a))
    subprocess.run(a, check=True, **k)


def sl():
    out = os.path.join(IMG, "sl-install.gpt.img")
    raw = os.path.join(IMG, "sl-install.img")
    if not os.path.exists(raw):
        sh("dmg2img", os.path.join(ROOT, "Snow_Leopard_10_6_3.dmg"), raw)
    gptimg.build_gpt(out, [(gptimg.TYPE_HFSPLUS, "Mac OS X Install DVD", raw, None)])
    print("wrote", out)


def lion():
    d = os.path.join(W, "lion")
    os.makedirs(d, exist_ok=True)
    pkg = os.path.join(d, "Install Mac OS X", "InstallMacOSX.pkg")
    if not os.path.exists(pkg):
        sh("7z", "x", "-y", "-o" + d, os.path.join(ROOT, "InstallMacOSX.dmg"),
           "Install Mac OS X/InstallMacOSX.pkg")
    esd = os.path.join(d, "InstallMacOSX.pkg", "InstallESD.dmg")
    if not os.path.exists(esd):
        sh("xar", "-xf", pkg, "InstallMacOSX.pkg/InstallESD.dmg", cwd=d)
    esdraw = os.path.join(d, "esd.hfs")   # InstallESD.dmg is APM-wrapped: keep only the HFS+ partition
    if not os.path.exists(esdraw):
        apm = os.path.join(d, "esd-apm.img")
        sh("dmg2img", esd, apm)
        sh("7z", "x", "-y", "-o" + os.path.join(d, "esdapm"), apm, "disk image.hfs")
        os.replace(os.path.join(d, "esdapm", "disk image.hfs"), esdraw)
        os.remove(apm)
    base = os.path.join(d, "base.hfs")
    if not os.path.exists(base):
        sh("7z", "x", "-y", "-o" + os.path.join(d, "esd"), esd,
           "Mac OS X Install ESD/BaseSystem.dmg")
        apm = os.path.join(d, "base-apm.img")
        sh("dmg2img", os.path.join(d, "esd", "Mac OS X Install ESD", "BaseSystem.dmg"), apm)
        sh("7z", "x", "-y", "-o" + os.path.join(d, "apm"), apm, "disk image.hfs")
        os.replace(os.path.join(d, "apm", "disk image.hfs"), base)
        os.remove(apm)
    gptimg.build_gpt(os.path.join(IMG, "lion-base.gpt.img"),
                     [(gptimg.TYPE_HFSPLUS, "Mac OS X Base System", base, None)])
    gptimg.build_gpt(os.path.join(IMG, "lion-esd.gpt.img"),
                     [(gptimg.TYPE_HFSPLUS, "Mac OS X Install ESD", esdraw, None)])
    print("wrote lion-base.gpt.img lion-esd.gpt.img")


if __name__ == "__main__":
    os.makedirs(IMG, exist_ok=True)
    which = sys.argv[1:] or ["sl", "lion"]
    for w in which:
        {"sl": sl, "lion": lion}[w]()
