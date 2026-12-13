# KiloScale architecture

KiloScale emulates an ATI/AMD **R600-family** GPU (first target: **RV630, Radeon HD 2600 XT,
PCI 1002:9588**, the Mac Pro 2008 BTO card) as a QEMU PCI device, running guests under KVM on an
x86_64 Linux host. GPU work is executed on the host GPU via **Vulkan**: R600 shader microcode is
translated to SPIR-V, R600 pipeline state is mapped to Vulkan pipelines.

First-class guests: **Mac OS X 10.6 Snow Leopard and 10.7 Lion** (x86, 32/64-bit kernels),
booted with **OpenCore** (chainloader + kext/property injection) on OVMF. A **Linux guest with the
open-source `radeon` KMS driver + Mesa `r600` gallium driver** is the primary *debug* guest: it is
source-available, logs everything, and exercises the same hardware paths the Mac drivers
(`ATI2600Controller.kext`, `ATIRadeonX2000.kext`, `ATIFramebuffer.kext`) use.

In spirit this mirrors projects like *ptolemy* (HLE of a GPU with host-GPU backend), but we do
not write a CPU emulator: QEMU/KVM supplies the machine.

## Repository layout

| Path | Owner | Contents |
|---|---|---|
| `flake.nix` | lead | packages `qemu-r600`, `atombios-rom`; dev shell |
| `scripts/integrate-qemu.sh`, `scripts/qemu-dev.sh` | lead | drop `src/` into `qemu/hw/display/r600`; incremental build in `.build/` |
| `src/meson.build` | lead | QEMU-side meson glue (lists come from component dirs) |
| `src/common/` | lead (append-only by others, coordinate) | headers shared by all components (`r600_common.h`, register defs `r600d.h`) |
| `src/qemu/` | **device** | the QEMU PCI device: PCI/BARs, MMIO register file, MC/GART, display (CRTC/scanout/cursor/I2C-DDC/HPD), IH interrupts, CP ring/PM4, DMA ring, fences, state tracking → calls into `src/vk` |
| `src/isa/` | **shader** | QEMU-independent R600/R700 shader ISA decoder, disassembler, SPIR-V emitter |
| `src/vk/` | **vulkan** | QEMU-independent Vulkan renderer: pipelines, resources, tiling, draws, blits, readback |
| `tests/` + root `meson.build` | each component owns `tests/<component>/` | standalone unit tests for `src/isa`, `src/vk` (no QEMU) |
| `tools/atombios/` | **atombios** | Python generator for a synthetic AtomBIOS VBIOS ROM (PCI option ROM) |
| `guest/` | **guest** | OpenCore EFI build, config.plist, disk-image tooling, run scripts, Linux test guest |
| `docs/` | everyone | design notes, register/hardware references, findings |

Rules: QEMU-independent code (`src/isa`, `src/vk`, `src/common`) must not include QEMU headers.
C11, QEMU coding style (4-space indent, `snake_case`, `/* */` comments), GPL-2.0-or-later.

## Build

```
nix develop                 # shell with QEMU deps, Vulkan SDK bits, guest tools
scripts/qemu-dev.sh         # incremental: .build/qemu-build/qemu-system-x86_64 (symlinks src/)
nix build .#qemu-r600       # hermetic build
meson setup .build/tests && ninja -C .build/tests test   # standalone unit tests
```
`-device r600` adds the GPU. ROM: `-device r600,romfile=<path to r600-atombios.rom>`.

## Device model (src/qemu)

* PCI 1002:9588, subsystem 106b:xxxx configurable (Apple), class 0x0300.
  BAR0: VRAM aperture (64-bit prefetchable, default 256 MiB, `vram_mb` property).
  BAR2: MMIO register file, 64 KiB (R600 has registers up to 0xFFFF in the BAR; indirect
  `MM_INDEX/MM_DATA` at 0x0/0x4 reaches the rest). BAR4: I/O 256 B (MM_INDEX/MM_DATA alias).
  ROM BAR: AtomBIOS image from `tools/atombios`. MSI capability; PCIe capability (R600 is PCIe).
* Register file: a sparse array of 32-bit registers with per-register read/write hooks; unknown
  accesses are logged (trace events + `-d unimp`) so we can learn what Mac drivers touch.
* GPU address space: MC_VM_FB_LOCATION (VRAM), MC_VM_AGP_*, and PCIE GART
  (VM_CONTEXT0_* page table in VRAM/system RAM). One helper `r600_gpu_addr_to_host()` /
  `r600_gpu_read/write()` resolves GPU VA → VRAM offset or guest-physical (DMA) address.
* Display: D1/D2 CRTC + D1GRPH surface registers drive a QEMU `QemuConsole`; scanout reads VRAM
  (linear or tiled surfaces → detile on CPU at first, Vulkan later). Hardware cursor. DDC via
  emulated I2C (EDID from QEMU's edid-generate). HPD, VBLANK interrupts.
* Interrupts: IH ring (IH_RB_BASE/WPTR writeback) in system memory, MSI/INTx.
* CP: ring buffer (CP_RB_BASE/CNTL/RPTR/WPTR, RPTR writeback), PM4 type-0/2/3 packets, IBs
  (INDIRECT_BUFFER), ME/PFP/RLC microcode upload accepted and ignored (we HLE the CP).
  Runs on a dedicated thread; guest memory via `dma_memory_read/write` / address_space helpers.
* Fences: SCRATCH regs + writeback, EVENT_WRITE / EVENT_WRITE_EOP (memory write + IRQ), MEM_WRITE,
  WAIT_REG_MEM, SURFACE_SYNC (no-op after flushing Vulkan work as needed).
* DMA engine ring (R6xx/R7xx async DMA) for copies.
* 3D: SET_CONTEXT_REG / SET_CONFIG_REG / SET_ALU_CONST / SET_RESOURCE / SET_SAMPLER / SET_LOOP_CONST
  update a shadow of GPU state; DRAW_INDEX / DRAW_INDEX_AUTO / DRAW_INDEX_IMMD snapshot that state
  into an `r600_draw` (see `src/vk/r600vk.h`) and hand it to the renderer.

## Shader translation contract (src/isa → src/vk)

API in `src/isa/r600isa.h` (owned by the shader agent, reviewed by the vulkan agent):

* Input: chip class, stage (VS, PS, GS/ES later, plus the *fetch shader* called from VS via
  `CF_CALL_FS`), the raw dwords of the CF program (read from GPU memory at `SQ_PGM_START_*` << 8),
  a resolver callback to fetch more dwords (clauses live at CF-relative addresses; the fetch shader
  is a separate program at `SQ_PGM_START_FS`), and a **shader key** holding all state the translation
  depends on (export formats/semantics, PS input mapping from `SPI_PS_INPUT_CNTL_*`/`SPI_VS_OUT_ID_*`,
  texture resource dimensions, `SQ_PGM_RESOURCES_*` GPR counts, etc.).
* Output: SPIR-V words + a **binding table** (array of {set, binding, kind, hw_slot}) + interface
  info (VS output locations, PS color exports, uses of position/point size/kill/depth export).
* Memory: all buffer reads (vertex fetch, kcache constant buffers, buffer texture fetch) use
  `PhysicalStorageBuffer64` (buffer device address) pointers read from a per-draw **DrawInfo**
  block whose address is the only push constant (`uint64_t draw_info`). Layout of DrawInfo is
  defined in `src/vk/r600_drawinfo.h` (shared, std430, versioned). Constant-file constants
  (`SQ_ALU_CONSTANT*` registers) are copied inline into DrawInfo.
* Textures/samplers: separate `texture*D` and `sampler` descriptors in set 0, binding numbers
  chosen by the translator and reported in the binding table; the backend builds descriptor set
  layouts from the table. Image dimensionality/sampled type comes from the shader key.
* The translator is pure (no Vulkan calls) and must be unit-testable offline with
  `spirv-val`.

## Vulkan renderer (src/vk)

API in `src/vk/r600vk.h`. Headless Vulkan 1.3 device (prefers discrete GPU; host has an RTX 4090
and an AMD iGPU), required features: bufferDeviceAddress, descriptorIndexing, dynamicRendering,
synchronization2, scalarBlockLayout, shaderInt64, `VK_EXT_external_memory_host` (optional fast
path). Memory model baseline: guest VRAM is a QEMU RAM block; the renderer imports it as a
VkBuffer via external host memory if available, otherwise mirrors it with dirty tracking. GART
(system-RAM) ranges referenced by a draw are copied into an upload ring. Render targets/textures
are VkImages cached by (GPU address, format, tiling, size) and kept coherent with VRAM bytes
(detile/tile compute passes; R600 1D/2D macro-tiling and the array modes in `CB_COLORn_INFO`).
The renderer must never call into QEMU; it gets callbacks (`read_gpu_mem`, `vram_ptr`, …).

## Guests (guest/)

* OVMF (from nixpkgs) + OpenCore (pinned release) ESP image built reproducibly.
* Snow Leopard 10.6.3 retail DMG and Lion `InstallMacOSX.dmg` (repo root, git-ignored) are
  converted to raw installer disks; installs go to qcow2 under `guest/images/` (git-ignored).
* OpenCore config: Penryn-class CPU for 10.6, SMBIOS MacPro3,1 / iMac8,1, `DeviceProperties`
  for the GPU (ATY,* personality, `@0,compatible` etc.), quirks for QEMU.
* Bring-up order: (1) Mac guests boot/install on std-vga; (2) Linux guest validates the R600 model
  with radeon KMS + Mesa r600; (3) Mac guests on `-device r600`.

## Bring-up milestones

1. M0 build: `-device r600` appears in the guest's PCI tree. ✅ when lspci in Linux shows 1002:9588.
2. M1 KMS: Linux radeon loads, parses our AtomBIOS, sets a mode, fbcon visible via our scanout.
3. M2 CP: radeon ring test, IB test, fences, IRQs pass; DMA ring test passes.
4. M3 3D: Mesa r600 `glxgears` / piglit basics render via Vulkan.
5. M4 Mac 2D: ATI2600Controller attaches, desktop at native resolution through our CRTC.
6. M5 Mac QE/CI: ATIRadeonX2000 accelerator up, Quartz Extreme/Core Image working.
