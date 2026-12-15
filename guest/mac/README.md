# guest/mac - Mac OS X 10.6 / 10.7 guests for KiloScale

Everything runs inside `nix develop`. Images live in `guest/images/` (git-ignored). Details/gotchas:
`docs/guest-mac-notes.md`.

| Task | Command |
|---|---|
| Convert installers (once) | `python3 guest/mac/mk-installers.py sl lion` |
| Boot installed SL / Lion | `guest/mac/run-sl.sh` / `guest/mac/run-lion.sh` (picker auto-boots after 3 s) |
| Boot an installer | `INSTALL=1 guest/mac/run-sl.sh` (Lion: pick the **"Mac OS X Install ESD"** entry, `SMP=1`) |
| With our GPU as 2nd card | `R600=2 guest/mac/run-sl.sh` (`-vga std` stays the console, r600 @ slot 4) |
| r600 as the only display | `R600=1 guest/mac/run-sl.sh` (combined AtomBIOS+GOP ROM `.build/r600-full.rom`) |
| Automated run + diagnostics | `guest/mac/collect.sh sl\|lion [0\|1\|2]` -> `guest/work/mac-results/<ts>-<os>-r600<mode>/` |
| Monitor resolution | `RES=2560x1440 R600=1 guest/mac/run-sl.sh` (tested 2560x1440 on SL + Lion) |
| Other QEMU binary / ROM | `QEMU=path ROMFILE=path R600=1 ...` |
| Throw-away run | `EPHEMERAL=1 ...` (adds `-snapshot`; collect.sh default) |
| Roll back a guest | `qemu-img snapshot -a clean-install guest/images/sl.qcow2` (+ `OVMF_VARS-<os>.clean.fd`) |
| Screenshot / keys / mouse | `guest/common/qmp.py` (`QMP(sock).screendump(png)`, `.press("ret")`, `.type("text\n")`, `.click(x, y)`) |
| ssh into a running guest | `ssh -i guest/work/ssh/id_rsa -p 2222 (sl) / 2223 (lion) -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa -o KexAlgorithms=+diffie-hellman-group14-sha1 kiloscale@127.0.0.1` |
| Rebuild OpenCore ESP only | `python3 guest/mac/build-esp.py --os sl [--r600 --rom .build/r600-full.rom] [--boot-args "..."]` |

Guests: user `kiloscale`, password `kiloscale`, passwordless sudo, Remote Login on.
Env knobs of `run.sh`: `INSTALL R600 ROMFILE QEMU MEM SMP(sl=2, lion=1) BOOT_ARGS PICKER_TIMEOUT EPHEMERAL REBUILD_ESP SNAP EXTRA VNC SSH_PORT`.
PCI slots are pinned (VGA 1, EHCI 2, e1000 3, r600 4). Do not run two VMs on the same qcow2 (write lock); use
`EPHEMERAL=1` or an overlay (`qemu-img create -b ... -F qcow2`).

Extracted Apple ATI kexts for reverse engineering: `guest/work/kexts/{sl,lion,lion-installed}/`.
