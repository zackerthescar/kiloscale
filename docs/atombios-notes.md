# AtomBIOS notes (tools/atombios)

`tools/atombios/mkatom.py -o r600-atombios.rom [--chip rv630] [--vram-mb 256] [--subsys 1002:9588] [--rom-kb 64]`
emits a synthetic **PCI option ROM** (64 KiB, byte-sum checksum 0) for an RV630 / HD 2600 XT (1002:9588).
`tools/atombios/atomdis.py rom [--dis NAME|all] [--quiet]` validates and disassembles it;
`tools/atombios/tests/test_tables.py` runs the tables through **Linux's real `atom.c`** (userspace build,
sources fetched into `.build/atomtest/`, not vendored) against a fake register file.

Status: all 39 command tables + 9 data tables below execute/parse cleanly under `atom.c`
(`python3 tools/atombios/tests/test_tables.py` -> 17 checks passed; `atomdis.py` -> OK).
Not yet exercised by the real radeon driver or Apple's interpreter (the port-2222 clash stopped me running the guest).

## Image layout

| Offset | Content |
|---|---|
| 0x0000 | `55 AA`, size/512 at [2], `E9` jump to init stub at 0x80 (`xor ax,ax; retf` - nothing to POST) |
| 0x0018 | u16 -> PCIR (0x00B0) ; 0x30 `" 761295520"` ATI magic (atom.c checks it) ; 0x48 u16 -> ATOM_ROM_HEADER (0x0100) |
| 0x00B0 | `PCIR` rev 0, vendor 1002, device 9588, class 03 00 00, code type 0 (x86), indicator 0x80 (last image) |
| 0x0100 | ATOM_ROM_HEADER (0x24 bytes): `ATOM`@+4, boot message ptr @+0x10, subsystem @+0x18/1A, PCI info @+0x1C, master command @+0x1E, master data @+0x20 |
| 0x0200 | strings: boot message (`KiloScale RV630 XT GDDR4 256M 800e/1100m`), board name, part no. `113-B20201-100`, `BK-ATI VER011.008...` |
| 0x0400.. | command tables, data tables, master command table (81 slots, `ATOM_MASTER_LIST_OF_COMMAND_TABLES` order), master data table (34 slots) |

Subsystem IDs come from `--subsys` (the QEMU device property overrides what the guest sees in PCI config; keep both equal for Mac).

## Bytecode conventions (verified against atom.c)

* `REG[n]` operands are **dword** indices (byte offset / 4). All "reg" values below are byte offsets in the BAR2 MMIO map.
* PS = parameter space: dword index into the caller's argument struct; sub-fields use `.W0/.W16/.B0/.B8/.B16/.B24`.
  Tables use WS (workspace) for scratch, and write `WS[0x48]` (REGPTR) to select a CRTC / DAC block
  (CRTC2 = +0x800 bytes, DACB = DACA+0x200, LVTMA = TMDSA+0x200); it is reset to 0 before returning.
* The interpreter writes register 0 specially (`val<<2`): the tables never touch reg 0.
* Nested `CALL_TABLE` uses `PS + own_ps_size/4` as callee params; only ASIC_Init -> {RegistersInit, MemoryControllerInit,
  SetEngineClock, SetMemoryClock} and Set{Engine,Memory}Clock -> ComputeMemoryEnginePLL nest, which match the `*_PS_ALLOCATION` structs Linux passes.
* **Status register polling** (`CG_SPLL_STATUS` 0x60c bit1, `MPLL_STATUS` 0x638 bit1): tables wait <= 1000 x 10 us for the bit to clear. Reading 0 satisfies them.
* Register definitions follow AVIVO/R6xx names from xf86-video-ati / radeon_reg.h (`AVIVO_*`). Where I could not confirm a real hardware
  layout (marked *model*) the table uses a simple, self-consistent encoding; the device agent may treat those writes as plain storage.

## Command tables (slot, name, rev, params, register semantics)

PS layouts are in struct order from `atombios.h`. "crtc" = ucCRTC (0/1). Offsets D2 = D1+0x800.

| # | Table (rev) | PS (bytes) | Semantics |
|---|---|---|---|
| 0 | **ASIC_Init** 1.1 | PS0 sclk, PS1 mclk (10 kHz) = FirmwareInfo defaults | calls ASIC_RegistersInit, MemoryControllerInit, SetEngineClock(PS0), SetMemoryClock(PS1), then `GENERAL_PWRMGT`(0x618)=0 |
| 2 | ASIC_RegistersInit 1.1 | - | `BIOS_0..7_SCRATCH` (0x1724..0x1740) = 0 |
| 5 | MemoryControllerInit 1.1 | - | `MC_VM_FB_LOCATION`(0x2180) = ((vram_mb/16)-1)<<16 (top in 16 MiB units, bottom 0); `MC_VM_AGP_BOT`(0x2188)=0x0fffffff, `MC_VM_AGP_TOP`(0x2184)=0 (AGP off) |
| 10 | **SetEngineClock** 1.1 | PS0 target (10 kHz) (+ callee window) | fb = round(clk*post/27 MHz), post=2: `CG_SPLL_FUNC_CNTL`(0x600) = RESET(1)\|REF_DIV(1)<<2\|(post-1)<<16, `CG_SPLL_FUNC_CNTL_3`(0x608)=fb<<2, 10us, clear RESET, poll `CG_SPLL_STATUS`. Returns achieved clock in PS0. *model* (bit positions) |
| 11 | **SetMemoryClock** 1.1 | PS0 | same with post=1, regs `MPLL_FUNC_CNTL`(0x630), `MPLL_FUNC_CNTL_2`(0x634)=fb<<2, status 0x638. *model* (0x630-0x638 are my choice) |
| 60 | ComputeMemoryEnginePLL 1.1 | PS0 clock in/out, PS1.B0 action (1 mem / 2 eng), out PS1.B16 FbDiv, PS1.B24 PostDiv | pure computation, ref 27 MHz |
| 47/48 | GetMemoryClock / GetEngineClock 1.1 | PS0 out (10 kHz) | reads the dividers back from the regs above |
| 12 | **SetPixelClock** 1.2 (`PIXEL_CLOCK_PARAMETERS_V2`) | PS0 pclk W0, refdiv W16; PS1 fbdiv W0, postdiv B16, frac B24; PS2 ppll B0, refdivsrc B8, crtc B16 | pclk==0: `P{1,2}PLL_CNTL`(0x450/0x454)=3 (reset+powerdown). Else CNTL=1 (reset), `EXTn_PPLL_UPDATE_LOCK`=1, `EXTn_PPLL_REF_DIV_SRC`, `_REF_DIV`, `_FB_DIV`=fb\|frac<<16, `_POST_DIV_SRC`=1, `_POST_DIV`, `_UPDATE_CNTL`=1, lock=0, 10us, CNTL=0 (run), 50us. Always routes: `PCLK_CRTC1_CNTL`(0x480)/`PCLK_CRTC2_CNTL`(0x484) = ppll index. PPLL1 regs 0x400..0x448, PPLL2 0x410..0x44c as in `radeon_reg.h` |
| 36 | GetPixelClock 1.1 | PS2.B0 ppll, PS0.W0 out | `27 MHz*fb/(ref_div*post_div)` from the EXTn regs |
| 17 | AdjustDisplayPll 1.1 | PS0.W0 | identity (no SS / no adjustment on RV630) |
| 39 | **SetCRTC_Timing** 1.1 (`SET_CRTC_TIMING_PARAMETERS`) | PS0 Htotal W0, Hdisp W16; PS1 HsyncStart W0, HsyncWidth W16; PS2/PS3 same for V; PS4 misc W0 (bit1 HSyncPol low, bit2 VSyncPol low, bit7 interlace), crtc B16, ovR B24; PS5 ovL B0, ovB B8, ovT B16 | `D1CRTC_H_TOTAL`=htot-1; `H_BLANK_START_END` = (hdisp+ovR) \| (htot-ovL)<<16; `H_SYNC_A` = start \| (start+width)<<16; `H_SYNC_A_CNTL` bit16 = HSync active-low; `H_SYNC_B`,`_CNTL`=0; same for V (`V_TOTAL`=vtot-1, `V_BLANK_START_END`, `V_SYNC_A`, `V_SYNC_A_CNTL`); `D1CRTC_INTERLACE_CONTROL`(0x6088) bit0 = interlace. Blank/sync start/end are **absolute counter values** (*model*). 1024x768 -> H_TOTAL 0x53f, H_BLANK 0x05400400, H_SYNC_A 0x04a00418 |
| 49 | SetCRTC_UsingDTDTiming 1.1 | `SET_CRTC_USING_DTD_TIMING_PARAMETERS` | converts (size, blanking, sync offset/width, border) to the above and writes identical registers (tested equal) |
| 40 | SetCRTC_OverScan 1.1 | PS0 right W0,left W16; PS1 bottom,top; PS2.B0 crtc | `D1MODE_EXT_OVERSCAN_LEFT_RIGHT`(0x6588)=left<<16\|right, `_TOP_BOTTOM`(0x658c)=top<<16\|bottom |
| 35 | **EnableCRTC** 1.1 | PS0 crtc B0, enable B8 | `D1CRTC_CONTROL`(0x6080) bit0 (CRTC_MASTER_EN) set/clear |
| 6 | **EnableCRTCMemReq** 2.1 | same | `D1CRTC_CONTROL` bit8 (DISP_READ_REQUEST_DISABLE) = !enable |
| 34 | **BlankCRTC** 1.1 | PS0 crtc, blanking B8; black colour R/Cr W16, PS1 G/Y W0, B/Cb W16 | `D1CRTC_BLANK_CONTROL`(0x6084) bit8 (CRTC_BLANK_DATA_EN); `D1CRTC_BLACK_COLOR`(0x6098) = R10<<20\|G10<<10\|B10 (*model*) |
| 33 | EnableScaler 1.1 | PS0 scaler B0, enable B8 | `D1SCL_SCALER_ENABLE`(0x6590) = (enable!=0); `D1SCL_UPDATE`(0x65cc)=0 |
| 42 | **SelectCRTC_Source** 1.1 | PS0 crtc B0, device index B8 (`ATOM_DEVICE_*_INDEX`) | writes crtc into `DACA_SOURCE_SELECT`(0x7804) [CRT1], `TMDSA_SOURCE_SELECT`(0x7884) [DFP1], `DACB_SOURCE_SELECT`(0x7a04) [CRT2/TV1/CV], `LVTMA_SOURCE_SELECT`(0x7a84) [LCD1/DFP3] |
| 43 | EnableGraphSurfaces 1.1 | PS0 height W0,width W16; PS1.B0 surface (2 -> D2, else D1) | `D1GRPH_SURFACE_OFFSET_X/Y`, `X_START/Y_START`=0, `X_END`=width, `Y_END`=height, `D1GRPH_ENABLE`(0x6100)=1 |
| 44 | UpdateCRTC_DoubleBufferRegisters 1.1 | PS0 crtc, enable B8 | `D1CRTC_MASTER_UPDATE_LOCK`(0x60e0) = !enable (enable=1 latches) |
| 24/25 | **DAC1/DAC2EncoderControl** 1.1 | PS0 pclk W0, standard B16, action B24 | action 0: `DACx_ENABLE`(0x7800 / 0x7a00)=0; 1: `DACx_FORCE_OUTPUT_CNTL`(0x783c/0x7a3c)=0, `DACx_ENABLE`=1; 7 (init): force=0, enable=0, `DACx_POWERDOWN`(0x7850/0x7a50)=0x01010101 |
| 68/69 | DAC1/DAC2OutputControl 1.1 | PS0.B0 action | enable: `DACx_POWERDOWN`=0; disable: 0x01010101 |
| 21 | **DAC_LoadDetection** 1.2 | PS0 deviceID W0, dacType B16 (0 A / 1 B) | ENABLE=1, POWERDOWN=0, `DACx_COMPARATOR_ENABLE`(+0x4c)=1, 1 ms, read `DACx_COMPARATOR_OUTPUT`(+0x54) & 7, COMPARATOR_ENABLE=0, then updates **BIOS_0_SCRATCH** (0x1724): A -> `ATOM_S0_CRT1_COLOR`(0x2) set iff (out&7)!=0 (CRT1 mask cleared first), B -> `ATOM_S0_CRT2_COLOR`(0x200). **Device agent: expose a load-sense value (bits[2:0] != 0 = monitor attached) in DACA/B comparator output regs** (*model* offsets 0x4c/0x54) |
| 30 | **TMDS1EncoderControl** (=TMDSAEncoderControl) 1.2 (`LVDS_ENCODER_CONTROL_PARAMETERS_V2`) | PS0 pclk W0, misc B16 (1 dual, 8 HDMI), action B24 | off: `TMDSA_CNTL`(0x7880)=0; on: BIT_DEPTH(0x7894)=0, COLOR_FORMAT(0x7888)=0, DCBALANCER(0x78d0)=1, DATA_SYNCHRONIZATION(0x78d8)=0x101 then 5us then 0x1, `TMDSA_CNTL` = 1 \| HDMI<<8 \| dual<<4 (*model*: bit 4/8) |
| 22 | TMDS2EncoderControl (=LVTMAEncoderControl) 1.2 | same | same on LVTMA regs (+0x200: 0x7a80...) |
| 66 | TMDSAOutputControl (=DFP1OutputControl) 1.1 | PS0.B0 action | on: `TMDSA_TRANSMITTER_CONTROL`(0x7910)=0, `TMDSA_CLOCK_ENABLE`(0x7900)=1, `TMDSA_TRANSMITTER_ENABLE`(0x7904)=0x1f; off: both 0 |
| 51 | LVTMAOutputControl (=DFP2OutputControl) 1.1 | same | same on LVTMA regs (0x7b00/04/10) |
| 77 | LVTMATransmitterControl (=DIG2TransmitterControl slot) 1.3 | PS0 pclk, config B16, action B24 | 0 off, 1 on (LVTMA_CNTL bit0, clock, transmitter 0x1f), 7 init |
| 54/55/56 | ProcessI2cChannelTransaction (=ReadEDIDFromHWAssistedI2C), WriteOneByteToHWAssistedI2C, ReadHWAssistedI2CStatus | | **unsupported**: set `ucStatus` (PS0.B8) = HW_ASSISTED_I2C_STATUS_FAILURE(2). The GPIO_I2C_Info lines are not HW-capable, so radeon/mac fall back to bit-banged DDC |
| 1,13(=DynamicClockGating),57,65,67 | GetDisplaySurfaceSize, EnableDispPowerGating, SpeedFanControl, EnableSpreadSpectrumOnPPLL, SetVoltage | | valid no-op tables (`EOT`) |

Absent on purpose (slot = 0): DIG1/DIG2EncoderControl, UNIPHYTransmitterControl (RV630 is DCE2: TMDSA/LVTMA/DAC1/DAC2; DIG/UNIPHY only exist
from RV620/RV635/RV670 - radeon never calls them for RV630), DVO*, TV/CV, LCD (no panel).
Tables the Linux driver never uses on R6xx (VRAM_BlockVenderDetection, MC training, ...) are absent as well; atom.c tolerates zero slots.

## Data tables

| Table | Rev | Content |
|---|---|---|
| FirmwareInfo | 1.4 | sclk 800 MHz, mclk 1100 MHz (10 kHz units 80000/110000), refclk 27 MHz (usReferenceClock=2700), PLL limits (pixel PLL in 2-40 MHz, out 648-1333 MHz, max pixel clock 400 MHz) |
| GPIO_I2C_Info | 1.2 | 4 DDC lines: line0 0x7e40, line1 0x7e50, line2 0x7e60, line3 0x7e00 (MASK +0, A +4, EN +8, Y +0xc; clk bit 0, data bit 8); ucAccess ids 0x11..0x14 (id-1 = Apple HW-I2C line, see docs/mac-driver-notes.md; HW_Capable bit clear so radeon bit-bangs) |
| GPIO_Pin_LUT | 1.1 | id 0x0b = HPD1 (`DC_GPIO_HPD_A` 0x7e94 bit 0), id 0x0c = HPD2 (bit 8) |
| VRAM_UsageByFirmware | 1.3 | 64 KiB at top of VRAM |
| PowerPlayInfo | 5.1 | ATOM_PPLIB_POWERPLAYTABLE2, fixed-size state array (Apple PP library + radeon parse_power_table_4_5): boot/battery state 400/500 MHz and performance state 800/1100 MHz, 16 lanes |
| VRAM_Info | 1.3 | one GDDR3-coded module with a 5-entry timing block (informational) |
| SupportedDevicesInfo | 2.1 | CRT1 + DFP1 on a DVI-I (DAC A, DDC1), CRT2 on VGA (DAC B, DDC2) |
| Object_Header | 1.2 | connectors: 0x3101 SINGLE_LINK_DVI_I (DDC id 0x10, HPD gpio 0x0b, devices CRT1+DFP1), 0x3105 VGA (DDC 0x11, CRT2); encoders KLDSCP_DAC1 0x2115, KLDSCP_TMDS1 0x2113, KLDSCP_DAC2 0x2116; 3 display paths. crev>=2 is required by radeon |
| IndirectIOAccess | 1.1 | empty (atom.c only requires it to exist) |

## What the device agent must implement for Linux radeon to light up

1. `atom_asic_init` (ASIC_Init) works against a plain register file: the PLL "status" regs may read 0.
2. DDC: emulate the `DC_GPIO_DDC` blocks (0x7e40/0x7e50/0x7e60/0x7e00; MASK/A/EN/Y; radeon bit-bangs I2C via these; clk bit 0, data bit 8). macOS instead uses the HW I2C engine and the ROM_INDEX/ROM_DATA regs: see docs/mac-driver-notes.md.
3. HPD: `DC_GPIO_HPD_A`(0x7e94) bit0/bit8 reads the plug state.
4. DAC load sense: comparator output regs (see DAC_LoadDetection) for VGA detection when DDC fails.
5. Display: everything radeon / Mac sets through these tables lands in `D1/D2CRTC_*`, `D1/D2GRPH_*`, `DACx_*`, `TMDSA_*`,
   `LVTMA_*`, `P{1,2}PLL`/`EXTn_PPLL` and `PCLK_CRTCn_CNTL`. Derive the mode from `H/V_TOTAL`, `*_BLANK_START_END`
   (active = start field) and the pixel PLL (`27 MHz*FB_DIV/(REF_DIV*POST_DIV)`), CRTC enable from `D1CRTC_CONTROL` bit0.

## Open items / caveats

* The pure-hardware bit meanings marked *model* are not taken from AMD register docs; cross-check against the R6xx 3D/display register
  reference once the Mac drivers show what they read back.
* Apple's kexts (ATI2600Controller) may rely on tables we do not provide (e.g. DIGTransmitterInfo, LCD_Info, VoltageObjectInfo, MC_InitParameter);
  add them once real traces show lookups.
* ROM is a legacy x86 image only (no EFI/GOP image); OVMF ignores legacy option ROMs, Linux and (with OpenCore props) macOS read the data tables only.
