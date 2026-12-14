# Linux debug guest (guest/linux)

NixOS guest (kernel 6.18, radeon module, linux-firmware incl. R600/RV630 pfp/me/rlc, Mesa 26.3 with r600_dri,
mesa-demos, kmscube, modetest (libdrm), vulkaninfo, pciutils, strace, gdb, radeontop, umr, weston, cage, X).
nixpkgs is pinned to the root `flake.lock` (default.nix reads it); no flake in guest/linux (untracked files
are invisible to flakes, and the lead owns flake.nix).

## Layout
* `default.nix` - `nix build -f guest/linux/default.nix [--argstr arch i686]` -> bundle {kernel, initrd, cmdline, bin/run-virtiofsd-qemu}
* `configuration.nix` - NixOS config (qemu-vm.nix based: tmpfs root, /nix/store via virtiofs, no disk image)
* `run.sh` - runner; `tests/basic.sh` - in-guest test script; guest/work/ (git-ignored) holds outputs and GC-root links.

## run.sh
```
guest/linux/run.sh                          # interactive serial console (autologin root), -vga std
R600=1 guest/linux/run.sh                   # -vga none -device r600[,romfile=$ROM | .build/r600.rom if present]
TEST=guest/linux/tests/basic.sh [R600=1] guest/linux/run.sh   # headless; ~25 s; results in guest/work/results/<ts>/ (+ results/latest)
```
Env: QEMU (default .build/qemu-build/qemu-system-x86_64), ROM, GPU_OPTS (e.g. `,vram_mb=512`), MEM, SMP, KVM=0 (TCG),
CMDLINE_EXTRA, BLACKLIST=0, SSH_PORT (hostfwd 127.0.0.1:2222->22, root, empty password), TIMEOUT, EXTRA_QEMU,
ARCH=i686. QMP socket: guest/work/run-<ts>/qmp.sock. Serial log: results/<ts>/serial.log; the exact qemu
command line is saved to qemu-cmdline.txt.
The guest mounts the repo read-only at /repo and the results dir at /results (virtiofs; needs shared-memory
backend `memory-backend-memfd`, already wired). Test scripts get run by systemd unit `kilo-test`
(cmdline `kilo.test=/repo/<path>`), which powers off afterwards. Drop extra checks in `tests/extra.sh`.
radeon is blacklisted on the cmdline by default (`modprobe.blacklist=radeon`); tests modprobe it by hand.
Cmdline also has `drm.debug=0x1e log_buf_len=16M radeon.modeset=1`.

## Status (2026-12-13)
* `-vga std`: boots to login in ~8 s; basic.sh passes (lspci, dmesg, llvmpipe eglinfo).
* `-device r600` (no ROM yet): lspci sees `1002:9588` RV630 XT (BAR0 256M pref64, BAR2 64K, ROM BAR 128K virtual),
  radeon binds and fails:
  ```
  radeon 0000:00:08.0: ... initializing kernel modesetting (RV630 0x1002:0x9588 0x1AF4:0x1100 0x00).
  [drm:radeon_device_init [radeon]] *ERROR* Unable to find PCI I/O BAR
  radeon 0000:00:08.0: No more images in PCI ROM
  radeon 0000:00:08.0: Expecting atombios for R600 GPU
  radeon 0000:00:08.0: Fatal error during GPU init  /  probe ... failed with error -22
  ```
  => device needs the I/O BAR (BAR4, 256 B) and a ROM. lspci also shows no PCIe/MSI capabilities yet.
  radeon requires an I/O BAR: it searches for a BAR with IORESOURCE_IO (r600: `rdev->rio_mem` needs it).
* i686 variant: `ARCH=i686` (2046 MiB RAM cap in 32-bit NixOS); NOT working yet: the i686 closure builds from source (no cache) and a dependency failed to build (2026-12-13). Low priority; an x86_64 guest can also run 32-bit userland tests.

## Parallel runs / screenshots
run.sh picks a free SSH port (printed; saved to results/ssh-port) unless SSH_PORT is set; run/result dirs carry the pid. Guest tests request a screendump by `touch /results/<n>.req`; qmp-screendump.py (started by run.sh) writes results/<n>.ppm and <n>.done. tests/gl.sh uses it (kmscube, cage+glxgears). Build i686 with `nice -n19 nix build ...`.

## piglit
`TEST=guest/linux/tests/piglit.sh [R600=1] [PIGLIT_TESTS="regex regex"] [PIGLIT_PROFILE=quick] [PIGLIT_PLATFORM=gbm|glx|...] [PIGLIT_TEST_TIMEOUT=60] [PIGLIT_TIMEOUT=1500] [PIGLIT_JOBS=1] guest/linux/run.sh`
(PIGLIT_* env is forwarded to the guest via kilo.env.* cmdline args). Runs under cage/Xwayland (glx) by default. Test names use `@`
as separator (`spec@ext_framebuffer_object@fbo-clear`); `/` in your patterns is converted; patterns are unanchored regexes.
Output: results/<run>/piglit-summary.txt (counts, then FAIL/CRASH/TIMEOUT/WARN/INCOMPLETE names, also from partial runs),
piglit-results/, piglit-log.txt, piglit-env.txt (renderer). Default list = quick sanity (glsl vs/fs basics, GL 1.50 geometry basics,
fbo clear/blit/3d, texture rg/swizzle). run.sh now always runs `nix build` (no-op when current); NOBUILD=1 skips it.
vulkan-cts exists in nixpkgs but GL deqp (glcts) does not; not added.

## 3D triage log (running table)
Reference = llvmpipe (-vga std), `R600=1` = RV630 emulated through r600vk. Default piglit sanity list (60 tests), 120 s per-test timeout.

| date (build) | llvmpipe | r600 | notes |
|---|---|---|---|
| 2026-12-13 after GS stream-out/RGB565/mip/cube (build 19:42) | 59 pass / 1 skip | 11 pass / 42 fail / 5 timeout / 2 skip | GS: 34 xfb-count tests still 0 invocations (STRMOUT_BUFFER_UPDATE ignored by CP?), primitive-id-in now passes |
| 2026-12-13 after RECTLIST fix (vulkan) | 59 pass / 1 skip | 10 pass / 43 fail / 5 timeout / 2 skip | GS (41 tests: stream-out ignored), RGB565, depth/stencil, 3D/mipmap |
| 2026-12-13 HEAD 6b12fb0 | 59 pass / 1 skip | 0 pass / 55 fail / 3 timeout / 2 skip | glxgears renders; piglit FBO readback returns 0 |

| # | symptom | owner | repro / evidence | status |
|---|---|---|---|---|
| 1 | RECTLIST (prim 17, 3 verts) covers only half the target (clear leaves lower-right triangle) | vulkan | `PIGLIT_TESTS='shaders/glsl-fs-exp2$'` run, draw #18, ppm dump | mailed 2026-12-13 |
| 2 | glReadPixels staging blit (render into GART buffer, 1x1 sample of FBO) reads back 0 | vulkan (or device GART write-back) | same run, draw #21 | mailed 2026-12-13 |
| 1b | RECTLIST + readback | vulkan | -- | FIXED (same bug), verified: glsl-fs-exp2 passes |
| 4 | GS stream-out ('MEM_STREAM0 ignored'), GS draws not visible: 41 piglit geometry tests | shader/vulkan | results/20261213-113348-1367648 | mailed |
| 5 | RGB565 clear wrong channels; depth/stencil blit; fbo-3d; mipmaps; format timeouts | vulkan | results/20261213-071853-1362306 | mailed |
| 3 | kmscube exit with flips pending -> guest kernel NULL deref in rs600_page_flip (radeon_flip_work_func; fb removed before flip work ran) | guest kernel race, exposed by slow flips | tests/tri-kms.sh | open, low |

Harness notes: kmscube needs stdin open (`sleep N | kmscube`), piglit names use `@`, `QEMU_D=unimp,guest_errors`
-> results/qemu.log, `R600_DUMP=1` -> results/shaders (disassemble with `.build/guest-linux-tests/tests/isa/r600isa-replay -d`),
`R600VK_TRACE=1 R600VK_DUMP_DIR=dir` -> per-draw ppm dumps + draw trace in qemu.log.
