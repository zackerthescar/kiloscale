# Mac OS X ATI driver notes (SL 10.6.3 ATI kexts 6.1.0 / x86_64 slice)

Owner: atombios. Method: `rizin` (`nix develop -c rizin -a x86 -b 64 <macho>`; the fat binaries are used directly, first slice = x86_64) on
`guest/work/kexts/sl/Macintosh HD/System/Library/Extensions/{ATI2600Controller,ATIFramebuffer,ATISupport}.kext/Contents/MacOS/*`.
Symbols are NOT stripped (C++ names). Addresses below are x86_64 **vaddrs** in the named binary (`C`=ATI2600Controller,
`F`=ATIFramebuffer, `S`=ATISupport). Everything here is static analysis only - nothing has been run against our device yet.
Lion (7.3.2) kexts not analysed yet.

## 1. Architecture (who does what)

* `ATI2600Controller` contains `RV630SharedController` (display/gamma/cursor/DAC/TV/HPD/interrupts, direct register programming), ATI's
  PowerPlay library (PP_*, PHM_*, PECI_*, PEM_*) and "MCIL" glue. It is the only module that touches the HW directly except through ATOM.
* `ATISupport` contains the **ATOM interpreter** (`ParseTable/CallTable/ProcessMove...`, 0x18e6c ParseTable, 0x2e040 CallTable) wrapped
  by `AtomBiosProxy` (S: 0x12fe8..0x13fbc) and `ATIController` base; also EDID, HDCP, gamma classes.
* `ATIFramebuffer` = IOFramebuffer glue + the per-codename personalities (`HypoprionInfo::createInfo`, F:0x9460 ...) with **hard-coded
  connector tables**. RV630 desktop = `ATY,Hypoprion` (`IONameMatch`), mobile = `ATY,Lamna`.

## 2. How the VBIOS is obtained  (C: `ATI2600Controller::readATOMBIOS` 0x1e0fa, `accessROM` 0x1ddaa)

1. Property `ATY,bin_image` (OSData) on the provider (`[this+0x190]` = PCI nub): if present its bytes ARE the VBIOS (any size, no checks).
   OpenCore `DeviceProperties` can supply it.
2. Otherwise **register ROM read** (NOT the PCI expansion ROM BAR):
   * `accessROM(0)` enable sequence (just accept these writes in the device): `0x1600=0x14030302`; save+clear GPIOPAD mask/A/EN
     (`0x1798`, `0x179c`, `0x17a0`, `&= 0xfff7f8ff`); `0x1604` RMW (`&0xf3ffffff|0x04000000`); `0x161c=0`; `0x1620=0x9f`; `0x1618=0x40004`; `0x161c=0`;
     restore `0x1604` and the GPIO regs; again clear bits; (disable at the end: `0x1600=0x14030300`, restore GPIO regs).
   * Then `0xA8` (**ROM_INDEX**) <- byte offset, `0xAC` (**ROM_DATA**) -> dword at that offset. First dword read at offset 0 must have low
     16 bits == `0xAA55`; if so it allocates **0x20000 bytes** and copies `[0,0x20000)` dword by dword (index written every time, no auto-increment
     needed); `biosSize` is always 0x20000 (so 64 KiB ROM images read as 128 KiB with zeroes/garbage in the upper half; harmless:
     all table offsets are < 0x2000).
   * The first test (`cmp byte [ptr],0x55; jz skip`) means: if an image is already present and starts with 0x55 it is not re-read.
   => **device agent: implement ROM_INDEX 0xA8 / ROM_DATA 0xAC** (BAR2 MMIO) backed by the same ROM image used for the PCI ROM BAR.
   Lion additionally has `readEfiRom/readPciRom/readRegRom/readVramRom` (per string names): PCI ROM BAR works there.
3. The proxy then runs `AtomBiosProxy::initializeASIC(image, services)` (S:0x13410: registers the 16 callbacks readReg/writeReg/PLL/MC/PCI/
   delay/alloc..., fetches DataMasterTable via `GetDataMasterTablePointer` -> FirmwareInfo (like Linux `atom_asic_init`: PS0=defsclk,
   PS1=defmclk) and executes table 0 = **ASIC_Init**), then `registerControllerInfo` (S:0x12fe8).
   Both `ATOM_ROM_HEADER` pointers (0x48, +0x1e, +0x20) and the master tables are used as in Linux; no CRC/part-number/version checks were found in
   these paths (the only ROM string checks seen are in the PCI/ROM read: `0xAA55`).

## 3. ATOM command tables Apple executes (slot -> caller)

From `AtomBiosProxy` (S) - all go through `ParseTable(index, params)`:

| slot | table | caller / notes |
|---|---|---|
| 0x00 | ASIC_Init | initializeASIC |
| 0x04 | DIGxEncoderControl | `digitalEncoderControl(...)` (generic overload; RV630 never needed in Linux) |
| 0x0a / 0x0b | SetEngineClock / SetMemoryClock | PowerPlay (`PP_AtomCtrl_SetEngineClock/SetMemoryClock`) + controller `hwProgramSystemClock/MemoryClock` |
| 0x0c | SetPixelClock | `AtomBiosProxy::setPixelClock(_PIXEL_CLOCK_PARAMETERS_V5*)` copies **0x10 bytes** of a V5 struct (crev 5 layout); used by `ATI2600Controller::hwProgramPpllUsingBios` (C:0x5a58) |
| 0x11 | AdjustDisplayPll | adjustDisplayPll |
| 0x18 / 0x19 | DAC1/DAC2EncoderControl | dacEncoderControl |
| 0x2a | SelectCRTC_Source | selectCrtcSource (2 overloads: v1 and v2 layouts) |
| 0x2f / 0x30 | GetMemoryClock / GetEngineClock | getMemoryClock/getEngineClock (PS buffer of 0x80 bytes) |
| 0x39 | SpeedFanControl | `hwMiscSetup` (C:0x28e0) |
| 0x41 | EnableSpreadSpectrumOnPPLL | enableSpreadSpectrumOnPpll |
| 0x44 / 0x45 | DAC1/DAC2OutputControl | dacOutputControl |
| 0x4a / 0x4b | DIG1/DIG2EncoderControl | digitalEncoderControl |
| 0x4c / 0x4d | DIG1/DIG2TransmitterControl (=UNIPHY/LVTMA) | uniphy/digitalTransmitterControl |
| 0x4e / 0x4f | ProcessAuxChannelTransaction / DPEncoderService | DP only |
| any | `MCIL_ExecBiosTable` (C:0x1a464) -> `callMainParser(idx)`; `MCIL_QueryTableRevision` (C:0x1a3a1) | PowerPlay library: reads `frev` (+2) and `crev` (+3) from the **command table header** of any slot |

Notes for `mkatom.py` (all already satisfied unless stated): slots 0x0a/0x0b/0x0c/0x11/0x18/0x19/0x2a/0x2f/0x30/0x39/0x41/0x44/0x45 exist.
**Resolved (see 9a)**: on R600 Apple does NOT run SetPixelClock: `hwProgramPpllUsingBios` and `hwSetCrtcToPixelClock` are empty stubs. (Old note follows.) Apple's `SetPixelClock` struct is the V5 layout (ucCRTC, usPixelClock, ucRefDiv, usFbDiv, ulFbDivDecFrac, ucPostDiv, ucMiscInfo, ucTransmitterID,
ucEncoderMode, ucPpll); our table is crev 2 (V2). The caller presumably picks the layout from `getCommandTableVersion` (S:0x130e8 returns frev/crev
of the slot) - UNVERIFIED which layouts it supports. If macOS programs pixel clocks wrongly, add a crev 5 SetPixelClock (V5/V6: dwords PS0 =
crtc|pclk<<8..) - needs a trace of what the device sees (writes to 0x400..0x45c).
The 0x4a-0x4d (DIG/UNIPHY) slots are intentionally empty; if macOS calls them on RV630 the call fails with "CMD Table Execution has failed!" - watch the log.

## 4. ATOM data tables Apple reads

* `FirmwareInfo` (data idx 4): via `getFirmwareInfoPointer` (S:0x1317c): clocks (+8/+0xc), ref clock, PLL limits. Present (crev 4).
* `PowerPlayInfo` (idx 15 = 0xF): `PP_Tables_*`/`getPowerPlayTable` (C:0x4333c) fetches it with `PECI_RetrieveBiosDataTable(15)` and treats it as
  **`ATOM_PPLIB_POWERPLAYTABLE2`** with the *fixed-size state array* ("v1"): `+5 ucNumStates, +6 ucStateEntrySize, +7 ucClockInfoSize, +8 ucNonClockSize,
  +9 usStateArrayOffset, +0xb usClockInfoArrayOffset, +0xd usNonClockInfoArrayOffset, ..., +0x13 usTableSize (must be >= 0x28 = sizeof TABLE2),
  +0x21 usBootClockInfoOffset, +0x23 usBootNonClockInfoOffset`; entry i = `table + stateArr + i*stateEntrySize` (byte0 = non-clock index, rest = clock indices);
  non-clock: classification u16 @0 (bits: UI 0-2, BOOT 0x8, THERMAL 0x10 ...), caps u32 @4 (bit0.., bits[7:3]+1 = PCIe lanes, bits[11:8] reduced-refresh index);
  R600 clock info 16 bytes. Asserts (log only; `PP_BreakOnAssert`): exactly one BOOT state; at least one optimal-performance state; boot offsets aligned/inside arrays.
  **Our old frev 2.1 R600 table would have been rejected** -> mkatom.py now emits frev 5 crev 1 PPLIB (2 states: boot|battery, performance) which radeon
  also parses (`parse_power_table_4_5`). It can also be overridden by IORegistry property `PP_PhmSoftPowerPlayTable` (>0x25 bytes).
* `VoltageObjectInfo`, `ASIC_ProfilingInfo`, `IntegratedSystemInfo`, `ASIC_InternalSS_Info` (PPLL spread spectrum), `MC_InitParameter`/`VRAM_Info`:
  accessed by the PP library (`PP_AtomCtrl_*` in C ~0x40f74-0x43414: reference clock, voltage tables/GPIO, MClK range, DRAM timings, SS assignments);
  failures print "Could not find Voltage Table in BIOS", "VBIOS is missing ASIC profile table, but variable voltage is in use" - only relevant when the PP
  state needs variable voltage (ours has none: `usVDDC` set, no voltage-control caps). Not provided; absent == "no voltage control".
* `GPIO_I2C_Info`, `Object_Header`, `SupportedDevicesInfo`: **not used for connector discovery** (see 5); IDs inside are still matched by
  `RV630HwI2cProxy::isSupported`.
* `LCD_Info` (`AtomBiosProxy::createLVDSInfo(Edid*, uint*)`): only for LVDS panels.
* `getVramBufferSize` (S:0x13d48) returns the constant 0x4100 and `getDpcdCommandTable` base+0x3e00: not ROM dependent.

## 5. Connectors are hard-coded (F: HypoprionInfo::createInfo 0x9460, table `CONNECTORS_0xfca0`)

`PlatformParameters` for codename `Hypoprion`: `+3` = 2 connectors, each pointing into a 20-byte entry (5 dwords):

```
0xfca0: 00000002 00000040 00000009 00010100 00000012     conn0: type 2 ... , DDC/I2C id 0x12
0xfcb4: 00001000 00000016 000000c4 00020010 00000011     conn1: type 0x1000 ..., DDC/I2C id 0x11
```
The last dword matches our `GPIO_I2C_Info` ucAccess ids (0x11..0x14, line = id-1). So with Hypoprion the EDID of connector 0 is read on HW-I2C line 1
(0x12 -> GPIO block 0x7e50) and connector 1 on line 0 (0x11 -> 0x7e40). The AtomBIOS Object table is not consulted. **Device must answer EDID on
both line 0 (0x7e40) and line 1 (0x7e50)** (or at least the one the display is attached to; attach the same EDID to both for the first boot).
The `ATY,Hypoprion` node name is produced by OpenCore device properties (`@0,name`/`ATY,Hypoprion`) or the controller; per guest-mac notes the
controller match is native, so no property is needed for the match.

## 6. HW I2C engine (EDID reads)  (C: `RV630HwI2cProxy` 0xe156..0x10200)

`isSupported(id)`: `(id & 0x10) != 0 && ((id & 0xf) - 1) <= 3` -> lines 0..3. EDID path `readEdid(id, speed, Edid*)` -> `doReadEDID` (0xe64e):

```
setupStatus(line n, speed s)           ; prescale = (2700 << s) / 10
  GPIO blocks cleared (give pads to the engine):  line0: 0x7e40,0x7e44,0x7e48 = 0 ; line1: 0x7e50/54/58 ; line2: 0x7e60/64/68 ; line3: 0x7e00/04/08
  0x7d4c|0x7d54|0x7d5c|0x7db4 (per line) = (prescale << 16) | 2 ;   0x7d50|0x7d58|0x7d60|0x7dbc = 0x30000000
  0x7d30 = 0 ; 0x7d30 = (n << 8) ; 0x7d38 |= 2 ; 0x7d34 = 0
doReadEDID:
  0x7d30 = (0x7d30 & 0xffcff8ff) | (n << 8) | 0x100000
  0x7d38 |= 2 ; 0x7d34 = (0x7d34 & ~3) | 1
  0x7d64 = 0x11100 ; 0x7d68 = 0x803001
  for blk in 0..numBlocks-1 (1 + extensions from byte 126 of block 0, max 4):
     doReadEdidBlock(blk):
       0x7d74 = 0x8000a000            ; FIFO: INDEX_WRITE, index 0, byte 0xA0 (write address)
       0x7d74 = 0x80010000 | (blk << 15)   ; index 1, byte = blk*128 (EDID offset)  [(blk<<7)<<8]
       0x7d74 = 0x8002a100            ; index 2, byte 0xA1 (read address)
       0x7d30 |= 1                    ; GO
       poll 0x7d3c bit2 (DONE) for <= max(timeout,50) us: any OTHER bit set in 0x7d3c = error (0xe00002ca)
       0x7d38 = (0x7d38 & 0x4444) | 2 ; ack
       0x7d74 = 0x80030001            ; index 3 (read pointer to the received data)
       128 x read 0x7d74 -> byte = (value >> 8) & 0xff  (auto-increment per read)
  0x7d30 |= 2 ; 1us ; 0x7d30 = saved
```
(`readBytes/writeBytes/readOneByte/writeOneByte` use the same engine for DDC/CI/HDCP/fan; not needed for first light.)
=> Minimal emulation: FIFO of dwords at 0x7d74 with index pointer; on GO(0x7d30 bit0) fetch 128 bytes at offset `FIFO[1]` from the EDID of line n,
store as FIFO bytes starting at index 3, set 0x7d3c bit2 (DONE) with no other bits; reading 0x7d74 returns `byte<<8` and increments.
If the line has no monitor set a NACK bit (e.g. 0x7d3c bit1) -> the driver reports an error and treats it as disconnected.

## 7. Direct register programming outside ATOM (seen so far)

`ATI2600Controller::hwMiscSetup` (C:0x28e0), called from initializeHardware after ASIC init:
`0x6414=0xffffffff, 0x6410=0x3f003f` (D1 cursor position/size), `0x6c14/0x6c10` same for D2, `0x2c00=0x8f300101` (read back), `0x28a8=0x700`,
reads `0x3e18, 0x3e00, 0x7edc`, `SpeedFanControl` table, then `0x6548/0x6d48/0x654c/0x6d4c/0x6564/0x656c/0x6568/0x6570` (D1/D2 priority
marks A/B and line-buffer regs) all = computed watermark, ring buffer init, `hwInitializeDCLK`. Display programming (`hwSetCrtc*`,
`hwProgramDisplay*`, `hwSetDisplaySurface`, `hwProgramPpllUsingBios`, `hwProgramDisplayClockSource` which RMWs `0x538`) is done by the
controller directly, i.e. **macOS does NOT run SetCRTC_Timing/EnableCRTC through ATOM**; only PLL/DAC/SelectCRTC_Source go via ATOM (table 3).
The device agent's unknown-register log is the right tool for the rest; these names give the first map (`hwInitializeAddresses` C:0x25ee,
`hwSetDisplaySurface` 0x3e42, `hwProgramDisplayStart` 0x3b70, `hwProgramDisplayScaler` 0x4d0e, `hwSetCrtcOn/Off` 0x424c/0x5050, `setDisplayMode` 0x517c).

## 8. Properties / EFI expectations (strings)

* Controller reads: `ATY,bin_image`, `ATY,memsize`, `ATY,vram_base`, `ATY,RevID`, `ATY,MCLK`, `ATY,SCLK`, `ATY,PP_STATUS`, `ATY,Settings`,
  `AAPL,aux-power-connected`, `VRAM,totalsize`; `hwReadEFIHardwareSettings` (C:0x36e8) calls `Utilities::getRegistryProperty` (EFI-provided clocks/memory info).
  These are optional: nothing in the init path was found that fails if they are absent (not yet verified at runtime).
* Framebuffer personality properties: `ATY,Config`, `ATY,ActiveFlags`, `ATY,ControlFlags`, `ATY,DeviceConfig`, `ATY,PlatformInfo`, `ATY,EFIOrientation`,
  `AAPL,boot-display`, `AAPL,vram-memory`, `AAPL,slot-name`, `display-connect-flags`, `display-power-sequence`, `display-type`, `IOFB*` keys,
  `CFG_*` tuning keys (hundreds, all optional defaults).
* **EFI GOP/EFI driver in the option ROM: not required** by these kexts (they take over hardware via registers and ATOM; no GOP/EFI image
  inspection found; `ATY,EFIOrientation` etc. only describe how EFI left the display). The GOP matters only for firmware-stage output
  (OpenCore picker/boot.efi progress): keep a std-vga/virtio GOP as the console until the Mac driver takes over.

## 9a. Pixel clocks are programmed directly (V5 SetPixelClock question closed) and Lion differences

* `ATI2600Controller::hwProgramPpllUsingBios` (C:0x5a58) and `hwSetCrtcToPixelClock` (C:0x5a5e) are `push rbp; leave; ret` stubs on RV630.
  `hwProgramPixelClock(crtc,khz)` -> `hwProgramVClk1/2` (C:0x6afe / 0x665c) program PPLL1/PPLL2 **directly** (RMW sequences, byte offsets):
  PPLL1: R `0x450 (P1PLL_CNTL), 0x448, 0x43c, 0x430, 0x404`; W `0x450`, `0x400=1`, SS via `0x45c` (`hwProgramPllSpreadSpectrum`, clear bit0),
  `0x480=0x10000` (PCLK_CRTC1_CNTL), `0x438=1`. PPLL2: R `0x454, 0x444, 0x434, 0x414`, W `0x454`, `0x410=1`, `0x44c=0x159f8704`, `0x414`, `0x434`, `0x444`,
  `0x46c`, `0x454=1` with IODelay between steps. `hwProgramDisplayClockSource` RMWs `0x538`.
  => PLL registers can be plain storage; nothing polls a lock bit that was seen (the controller sleeps via IODelay). Our ATOM `SetPixelClock` is therefore unused by macOS 10.6.
* Lion 7.3.2 `readATOMBIOS` (C:0x1be20) allocates **0x10000 bytes** and tries, in order, `readEfiRom` (registry `ATY,bin_image`), `readVramRom`
  (ROM image left in VRAM by EFI), `readPciRom` (maps the expansion ROM BAR: sets bit0 of PCI config 0x30, copies up to the mapped size, requires bytes `55 AA`),
  `readRegRom` (ROM_INDEX 0xA8/ROM_DATA 0xAC, requires dword 0 low16 == 0xAA55, 64 KiB) and finally publishes the result as property `ATY,bin_image`.
  Our 64 KiB ROM is exactly what Lion reads. `readPalladiumRom` exists too (SPI ROM).
* Lion `HypoprionInfo::createInfo` (C:0x1c628): same two connectors (16-byte entries at 0x20f60: `{2,0x40,9,0x12000100}`, `{0x1000,0x16,0xc4,0x11010010}`, and a third unused entry
  `{0x200,0x14,0x80,0x11020100}`): DDC ids 0x12 / 0x11 again. HW I2C proxy is unchanged (`RV630HwI2cProxy::*` at C:0xe3ce..0x10582). Lion adds
  `RV630DacA/DacBConnection` (DAC calibration with eFuse + `CFG_DAC*` golden settings, `calibrate()`, `sense()`), `RV630HpdRxInterrupt` and `RV630TvConnection` classes:
  DAC sensing/calibration therefore touches DACA/DACB calibration registers - add them to the unknown-register watch list (DACA/B `0x78xx/0x7axx`, eFuse via `readSpareEfuseWord`).

## 10. Accelerator: `ATIRadeonX2000.kext` (SL 6.1.0 x86_64; Lion X2000 + X3000 not yet) - how it drives the GPU

Classes (symbols present, 6613 of them): `AMDRV6xxHardware`/`AMDRV630Hardware` (HW layer), `ATIRRadeonX2000HW{Registers,Ring,Gart,Memory,StateShadow,...}`,
`AMDR6xxCommandsRing`, `R600BltMgr/R600BltDevice/R600BltRegs` (blit engine on the 3D pipe), `IOATIR600{Accelerator,Surface,GLContext,2DContext,...}`,
`ATIR600OCDContext` (OpenCL/"OCD" streams), `ATIR600DVDContext`/`AMDR6xxUVD` (video), `R600AddrLib` (tiling). Register accessors take **dword indices**
(byte offset/4) through `ATIRRadeonX2000HWRegisters::read/write`; the constants below are converted to byte offsets.

**CP / ring** (`AMDR6xxCommandsRing`, X:0x6982c..0x69b4a)
* Ring size **0x10000 bytes** (64 KiB), alignment 0x10. `CP_RB_CNTL`(0xC104) value = `(log2(size/8)-3?) | 0x100f00` (BLKSZ=0xf in [13:8] plus bit 20).
* RPTR writeback ENABLE: `CP_RB_RPTR_ADDR`(0xC10C) = (wb_gpu_addr + ring.wbOffset) & ~3, `CP_RB_RPTR_ADDR_HI`(0xC110)=0, `CP_RB_CNTL &= ~0x08000000` (RB_NO_UPDATE=0).
  Disable: `CP_RB_CNTL |= 0x08000000`.
* Reset/program pointers: `CP_RB_CNTL |= 0x80000000` (RB_RPTR_WR_ENA); `CP_RB_RPTR_WR`(0xC108)=v; `CP_RB_WPTR`(0xC114)=v; `CP_RB_CNTL &= 0x7fffffff`; read back
  `CP_RB_RPTR`(0x8700) and compare. WPTR advance = write `CP_RB_WPTR`; the driver also keeps a tail write-back (`ATIRRadeonX2000HWRing::syncTailWriteback`).
* ME: `AMDRV6xxHardware::startME/haltME` write `CP_ME_CNTL`(0x86D8) then `IODelay(50000 us)`. Microcode: `AMDRV630Hardware::loadPM4UCode` (X:0x67c7a) / `loadPFPMicrocode`
  (0x67bf6) stream the per-chip tables (`*_UCODE::aPM4_Microcode`, `AMDR6XX_UCODE::aRLC_Ucode`) through `CP_ME_RAM_WADDR/DATA`(0xC15C/0xC160) and `CP_PFP_UCODE_ADDR/DATA`(0xC150/0xC154): **accept and ignore** (HLE CP).
* `ME_INITIALIZE` = type-3 op 0x44, 7 dwords (header `0xC0054400`), fields differ from Linux (built from `getATIChipConfigBit`, HW contexts, ...): ignore payload.
* Packets seen as immediates in the kext (type-3 opcodes): NOP 0x10, SET_PREDICATION 0x20, PRED_EXEC 0x23, CONTEXT_CONTROL 0x28, INDEX_TYPE 0x2a, DRAW_INDEX 0x2b,
  DRAW_INDEX_AUTO 0x2d, DRAW_INDEX_IMMD 0x2e, NUM_INSTANCES 0x2f, INDIRECT_BUFFER 0x32, MEM_SEMAPHORE 0x39, WAIT_REG_MEM 0x3c, MEM_WRITE 0x3d, **CP_DMA 0x41**,
  SURFACE_SYNC 0x43, ME_INITIALIZE 0x44, COND_WRITE 0x45, EVENT_WRITE 0x46, EVENT_WRITE_EOP 0x47, SET_CONFIG_REG 0x68, SET_CONTEXT_REG 0x69, SET_ALU_CONST 0x6a,
  SET_BOOL_CONST 0x6b, SET_LOOP_CONST 0x6c, SET_RESOURCE 0x6d, SET_SAMPLER 0x6e, SET_CTL_CONST 0x6f, SURFACE_BASE_UPDATE 0x73 (static scan of the text segment; a few unknown
  values 0x12/0x1f/0x25/0x3f/0x40/0x48-0x4a/0x62/0x66/0x74 are probably false positives). Type-0 packets are used for single registers
  (e.g. fence/scratch, HDP flush `0x5480` with data 0xdeadbeef, `WAIT_UNTIL`(0x8040)=0x20000 = 3D idle-clean after `VGT_EVENT_INITIATOR`(0x28a90)=0x16 CACHE_FLUSH_AND_INV).
  => HLE must handle all of the above (same semantic as the Linux packets); the packet *list* is a superset of what Linux radeon needs only by MEM_SEMAPHORE/CP_DMA/COND_WRITE/SURFACE_BASE_UPDATE/PRED_EXEC.

**Fences / interrupts**
* Fences are **scratch-register timestamps with write-back**: `enableScratchRegisterWriteback` (X:0x63dee) zeroes `SCRATCH_REG0..7`(0x8500..0x851c), programs `SCRATCH_ADDR`(0x8544) and sets
  `SCRATCH_UMSK`(0x8540)=0xff; timestamps are emitted as a type-0 write to `SCRATCH_REG0` (0x8500) in the ring (`writeTimestampToCommandsRing`, `initializeTimestampRegisters`); the CPU
  polls the writeback slot (and/or the register). **No CP interrupt registers (CP_INT_CNTL 0xC124 etc.) and no IH registers appear in the accelerator** - it never needs an interrupt
  from the CP. `OCDMemoryProtection::updateTimestamp` and `ATIR600GLContext::process_SetFence` use the same mechanism.
* The only IH ring user is the display controller code (`ATI2600Controller`: `RV630SharedController::createHWInterrupts`, IH regs 0x3e00/0x3e18 read in `hwMiscSetup`, ring records `ivRingRecord`,
  `advanceRingBufferPointer`), i.e. the **IH ring must work for vblank/HPD interrupts** (same layout as Linux `r600_irq`) - MSI via `hwRearmMSIInterrupt` (C:0xd6ca/0xecde).

**Memory / GART** (`AMDRV6xxHardware::initialize*Regs`, X:0x62fd4..0x638a2) - same registers as Linux `r600_pcie_gart_enable` (dword->byte):
`MC_VM_FB_LOCATION`(0x2180), system aperture `0x2184..0x2198` (low/high/default), AGP regs zeroed, L1 TLB control `0x2234..0x2240`/`0x219c..0x21fc` (MC_VM_L1_TLB*), VM_L2_CNTL (0x1400..), `VM_CONTEXT0_CNTL`(0x1410),
`VM_CONTEXT0_PAGE_TABLE_START/END/BASE`(0x155c/0x157c/0x153c) written 0 / aperture range, protection-fault default regs, `HDP_NONSURFACE_BASE/INFO/SIZE`(0x2c04..0x2c0c), `HDP_HOST_PATH_CNTL`(0x2c00),
TLB flush via `VM_CONTEXT0_REQUEST_RESPONSE`(0x1470)=1 in `invalidateAllTLBsAndCaches` (X:0x62940), `HDP_MEM_COHERENCY_FLUSH_CNTL`(0x5480)/`HDP_REG_COHERENCY_FLUSH_CNTL`(0x54a0) for flushes.
`ATIRRadeonX2000HWGart::fillGartEntries64` writes 64-bit PTEs (system pages, `flushAndInvalidateCaches`). Surfaces: `R600AddrLib` computes 1D/2D tiled layouts, HTile for depth;
tiling config read from `GB_TILING_CONFIG`(0x98f0) (`readHWGBTilingConfig`), `HDP_TILING_CONFIG`(0x2f3c), `DCP_TILING_CONFIG`(0x6ca0), `DMA_TILING_CONFIG`(0x3ec8) (all appear in the kext).
Scanout: `D1/D2GRPH_PRIMARY/SECONDARY_SURFACE_ADDRESS(+_HIGH)` 0x6110/0x6118(0x6914/0x691c), `R600_D1GRPH_SWAP_CONTROL` 0x610c.

**2D / blit paths**
* There is **no 2D engine / DMA ring on RV630**: `AMDR7xxDRMDMA*` exist only for RV7xx. 2D (`IOATIR6002DContext`), Quartz/blits and stretch use **`R600BltMgr`/`R600BltDevice`
  = 3D pipeline rectangles** (`R600BltRegs`: SetupAndWriteColor/Depth/Tex/Samplers, `InitContextRegs`, SetSqPgmExportsPs, alpha blend, ROPs, scissors, clip rects) with built-in
  copy/fill shaders, plus `CP_DMA` (`R600BltDevice::WriteCpDmaPacket`, X:0x84b60) for linear buffer copies and `FlushInvalidateDstCachesAndWaitTimestamp`.
  => the Vulkan renderer needs a working fixed-function blit path *from PM4 state*, not just Mesa-style draws; CP_DMA copies (src/dst in VRAM or GART) must be emulated.
* Video: `AMDR6xxUVD`/`ATIR600DVDContext`/`IDCT` (UVD ring, `UVD_*` 0xef0c..0xf6f4 regs, `AMDRV630Hardware::getUVDVersion`): not needed for first light - leave UVD regs as storage.

**GL shaders**: `ATIRadeonX2000GLDriver.bundle` contains its own shader compiler (strings: `VertexShaderCompiles`, `GeometryShaderCompiles`, `FragmentShaderCompiles`,
`DUMP_HW_ISA`): it emits **R600 HW ISA in user space** into GPU buffers; the kernel part (`ATIR600GLContext::process_*`, `AMDR6xxRegisterTracker`, `AMDR6xxStateShadow::writePM4LoadPacket`)
translates Apple's stream format into PM4 with state tracking/shadowing (LOAD packets, `SET_*` and draw packets above). So the shader translator in `src/isa` sees ordinary CF/ALU/TEX/VTX
programs (to be catalogued by tracing real shaders: GL driver features beyond Mesa r600, e.g. GS, predicate/loop constructs, LDS none on R600).

### Device must implement (checklist, derived from the above)
1. ROM_INDEX 0xA8 / ROM_DATA 0xAC (+ accept 0x1600/0x1604/0x1618/0x161c/0x1620/0x1798/0x179c/0x17a0 writes).
2. HW I2C engine per section 6, EDID on lines 0 and 1.
3. Plain-storage PLL regs 0x400-0x46c, 0x480/0x484, 0x538; DAC A/B enable/calibration/sense regs and `BIOS_*_SCRATCH`.
4. CP: ring 64 KiB, `CP_RB_CNTL` RB_NO_UPDATE/RPTR_WR_ENA semantic, RPTR writeback address, `CP_RB_RPTR_WR`, `CP_RB_WPTR`, `CP_ME_CNTL`, UCODE upload regs accepted; ME_INITIALIZE tolerated.
5. Scratch write-back: `SCRATCH_UMSK`/`SCRATCH_ADDR`/`SCRATCH_REG0..7`: type-0 writes to `SCRATCH_REG0` in the ring must be mirrored to the writeback address (`ADDR<<8 + 4*i`) when masked on.
6. PM4: all packets in the list above incl. MEM_SEMAPHORE, CP_DMA (VRAM/GART src & dst), COND_WRITE, SURFACE_BASE_UPDATE, PRED_EXEC/SET_PREDICATION, WAIT_REG_MEM on scratch/GRBM regs, EVENT_WRITE_EOP; type-0 `WAIT_UNTIL`; HDP flush write.
7. GART/VM exactly like Linux `r600_pcie_gart_enable` (+ `VM_CONTEXT0_REQUEST_RESPONSE`), 64-bit PTEs, HDP_NONSURFACE.
8. IH ring + MSI for display interrupts (vblank, HPD); no CP interrupts required by Apple.
9. Status regs polled: `GRBM_STATUS`(0x8010), `SRBM_STATUS`(0xe50), `GRBM_SOFT_RESET`(0x8020), `CP_RB_RPTR`(0x8700), `CP_STAT`; idle must read as idle (`hwIsEngineIdle` reads 0xe50 and 0xe020?).
10. Tiling config regs `GB_TILING_CONFIG`/`HDP_TILING_CONFIG`/`DCP_TILING_CONFIG`/`CC_RB_BACKEND_DISABLE`(0x98f4)/`CC_GC_SHADER_PIPE_CONFIG`(0x8950): return RV630-like values (4 pipes? see Linux `r600_gpu_init` for RV630: 4 pipes, 3 SIMDs... `max_pipes`).

## 10b. Lion (10.7) `ATIRadeonX2000.kext` vs SL

Lion's kext is a re-factored, much larger binary (7166 symbols vs 3916): classes `ATIRadeonX2000AMDRV6xxHardware`, `...AMDR6xxPM4Engine/PM4Channel`, `HWChannel/CommandPool`, `AMDPM4CommandsUtility`,
`AMDHWSemaphore`, `AMDSPUContext` (OpenCL "SPU"), `AMDDVDContext`, UVD/VCE engines, plus Evergreen/SI parts (`SiBltMgr`, `R800BltMgr`, `EgBasedAddrLib`). Differences relevant to us:
* Fences still use timestamps written by `AMDR6xxPM4Channel::writeTimestampToCommandsRing`/`PM4Engine::initializeTimestampRegisters` (same scratch scheme), **but** Lion also uses **EOP timestamp
  interrupts**: `ATIRadeonX2000::registerForEOPtimestampInterrupt/setEOPtimestampInterruptState`, `AMDPM4CommandsUtility::buildEventWriteEOPCommand`, `HWChannel::timeStampEnableInterruptAndSleep` /
  `waitForTimestamp` (sleeps on the interrupt instead of spinning) => the CP EOP interrupt (IH source id 181, `EVENT_WRITE_EOP` with INT_SEL) **must be delivered via the IH ring + MSI under Lion**; also an SPU interrupt for OpenCL.
* `getMEInitISync2DTo3D/3DTo2D`, `getMEQCmdQueueSelIndex`, `writeQSCRegMemTimeout`, `getCoherCntrValue` = new ME_INITIALIZE / CP_COHER / queue-timeout knobs: tolerate the writes.
* `AMDHWSemaphore` = MEM_SEMAPHORE signal/wait between engines/rings (RV630 only has the one ring).
* `ATIRadeonX2000::pagingWithDMA/pagingDepthWithDMA`: VRAM<->system paging uses CP_DMA (no DRM DMA ring on R6xx).
* SL's `IOATIR600*` GL/2D contexts keep the same `process_*` token set (see 12) - Lion keeps `ATIR600GLContext::process_SetFence`.

## 12. GL driver / shader feature list for the shader agent (ISA translator)

Evidence: `ATIRadeonX2000GLDriver` (SL) is a 8.4 MB, mostly stripped userspace driver with its own compiler front-end (ARB-asm style strings `!!EXTgeometryshader`, `GS_INSTANCE_ID`,
IR block names `LOOP_HEADER/LOOP_FOOTER/JUMP_TABLE/JUMP_TABLE_FOOTER/CALL_BLOCK/CF_INDEX`, `VertexShaderCompiles/GeometryShaderCompiles/FragmentShaderCompiles`, debug `DUMP_HW_ISA`) that emits
R600 HW ISA directly into GPU buffers; plus the kernel stream processor `ATIR600GLContext::process_*` (tokens: BindShader, VertexArray/NoVertexArray/EmbeddedVertexData, DrawBuffer, Clear,
FramebufferBlit, CopyTexSubImage, StretchTex2Tex, GenerateMipmaps, FSAAResolve, Compress/Expand (colour/depth compression: CMASK/FMASK/HTILE), ZDecompressAndFlush, SetTransformFeedback, UpdateSOBuffer,
PixelObjectDraw/Read, SetFence). The in-kernel blitter loads its own ISA (`R600BltShaderLibrary::LoadShaders/SetupR600Shaders`: Clear/ExportZ/Resolve/Stretch pixel shaders and fetch/vertex
shaders) **by CPU-writing them into VRAM** and pointing `SQ_PGM_START_*` at them.
Therefore the translator must handle (inference from the R600 ISA + the IR constructs above; confirm by dumping shader buffers at runtime):
1. All three program kinds VS / PS / **GS (+ ES/GS ring exports, `EMIT_VERTEX`/`CUT_VERTEX`/`EMIT_CUT_VERTEX`, `MEM_RING` writes, GS_INSTANCE_ID input)** and the separate **fetch shader** reached through `CALL_FS` (VTX clauses with semantic ids).
2. Control flow: ALU / ALU_PUSH_BEFORE / ALU_POP_AFTER / POP2_AFTER / ALU_CONTINUE / ALU_BREAK / ALU_ELSE_AFTER, JUMP / ELSE / POP, LOOP_START / LOOP_START_DX10 / LOOP_START_NO_AL / LOOP_END / LOOP_CONTINUE / LOOP_BREAK
   (using loop constants `SQ_LOOP_CONST_*`), **CALL / RETURN (subroutines, `CALL_BLOCK`)**, jump tables (switch lowered to compare+JUMP chains), predicated execution (PRED_SET* ALU ops + push/pop), and the branch stack (`SQ_STACK_RESOURCE_MGMT`).
3. ALU: full vector/trans units (x,y,z,w,t slots with packed groups, literals ALU_LITERAL, PV/PS previous-vector/scalar sources, `LAST` bit, bank swizzle `BS`), const cache banks (KCACHE0/1, 4 lines x 16 consts, `ALU_CONST_CACHE_*`), **relative/indexed addressing** (AR register, `SET_CF_IDX0/1` `CF_INDEX`, MOVA_INT/MOVA_FLOOR, indexed GPR `index_mode`), clamp/abs/neg modifiers, output modifiers (`OMOD`), `KILLxx`, `PRED_SETxx`, `MULADD/MULADD_D2/M2/M4`, `MAX_DX10/MIN_DX10`, `DOT4`/`CUBE`/`INTERP_*` (PS inputs via `INTERP_XY/ZW` in older ISA), `FLT_TO_INT/INT_TO_FLT`, `EXP_IEEE/LOG_IEEE/RECIP*/RECIPSQRT*/SQRT/SIN/COS`, integer ops on R6xx (`ADD_INT`, `AND_INT`, `SETxx_INT`, `MULLO_INT`, `LSHL/LSHR/ASHR` t-slot).
4. TEX clause: `SAMPLE`, `SAMPLE_L`, `SAMPLE_LB`, `SAMPLE_C` (shadow), `SAMPLE_C_L`, `SAMPLE_G` (explicit gradients), `LD` (texel fetch), `GET_TEXTURE_RESINFO`, `GET_GRADIENTS_H/V`, `SET_GRADIENTS_H/V`, `GET_COMP_TEX_LOD`, `SET_TEXTURE_OFFSETS`, coordinate-normalisation flags, texture offsets, 1D/2D/3D/cube/array resources; VTX clause: `FETCH` (mega-fetch, data formats incl. normalised/scaled/int, endian swap), `SEMANTIC` fetch, `GET_BUFFER_RESINFO`, buffer (texture-buffer) fetches.
5. Export: `EXPORT`/`EXPORT_DONE` to pixel (colour 0-7, depth `Z`, stencil-ref/mask on R6xx?), position (60-63), param (0-31), point size / edge flag / viewport & layer selects, and **stream-out** (`MEM_STREAM0-3`, `MEM_STREAM*_BUF*`, `SET_TRANSFORM_FEEDBACK` tokens, `VGT_STRMOUT_*` regs / `STRMOUT_BUFFER_UPDATE`).
6. Fixed-function interplay the kernel emits itself: alpha test/kill, fog is shader-side; colour/depth compression (CMASK/FMASK/HTILE + `Compress/Expand/ZDecompressAndFlush`), MSAA resolve shader (`SelectResolvePs`), multiple render targets, depth export (`SelectExportZPs`), sRGB gamma (`EnableGammaCorrection`).
Priority for first light on SL: fetch shader + VS/PS ALU/TEX/VTX/EXPORT with ALU_PUSH_BEFORE/JUMP/ELSE/POP, LOOP_*; then GS/stream-out (Core Image/Quartz Extreme should not need them).

## 11. TODO / questions for the next pass

* Lion `ATIRadeonX2000`/`X3000` differences; whether Lion's X2000 uses CP interrupts.
* Verify at runtime: exact ring-size encoding in `CP_RB_CNTL`, RPTR/scratch writeback addresses, the PPLL2 `0x44c=0x159f8704` write.
* Interrupt setup (`createHWInterrupts`, `RV630McilInterrupt::initializeGpio` -> HPD GPIO polarity/`DC_GPIO_HPD_*`), `hwGetHpdConfig` (C:0x13a34).
* Enumerate GL shader features by dumping real shader buffers once the device logs `SQ_PGM_START_*`.


## 13. SL bring-up findings (dynamic, verified on SL 10.6.3 in QEMU)

1. **ATI2600Controller start needs `ATY,bin_image`** (OSData, >=64 KiB, starts 55 AA) in DeviceProperties of the r600 PCI node; ATIRadeonX2000::initCAIL bails out without it (stop() then derefs an unset member -> secondary panic).
2. **BARs must be 32-bit** (BAR0 prefetchable 256M below 4G): `mapPCISubRange(BAR0)` fails above 4 GiB and the caller ignores the error -> NULL deref in RV630SharedController::initializeResources.
3. **Framebuffer stubs come from EFI-style PCI properties**: ATIController::start -> getEFIProperties walks the device properties; each `@N,<prop>` (N<=5, sequential from @0) creates an IOFBStub child (IOPlatformDevice) named by `@N,name`. ATIFramebuffer matches by IONameMatch `ATY,<codename>` (Hypoprion_Personality for RV630, IOProviderClass IOPlatformDevice). Needed: `@0,name`/`@1,name` = "ATY,Hypoprion\0", `@N,device_type` = "display\0". `@1` alone gives nothing.
4. **Hypoprion CONNECTORS table** (ATIFramebuffer __TEXT const 0xfca0, 20-byte entries `{type, connection-mask, ?, flags, ddc-id}`): #0 mask 0x40 = LVDS internal panel (DDC 0x12), #1 mask 0x16 = TV|TMDS|DAC (DVI-I, DDC 0x11). Connection mask bit -> class: 1 TV, 2 TMDS(A)/LVTMA, 4 DAC, 6 LVDS, 7 HDTV (RV630ConnectionFactory::createConnection @0xc874). The LVDS panel path drives the LVTMA power sequencer: needs reg 0x4dc low 6 bits != 0 (time base = 27 MHz / (reg & 0x3f)) and 0x7af8 bit4 (PWRSEQ done) - no timeout on that poll. Alternative personality `ATY,Lamna` (2x DVI-I, DDC 0x11/0x12) is untested beyond the ROM bug below.
5. **PLL registers are read as if POSTed** (getVClk divides by reg(0x43c|0x444)&0x7f -> divide error if 0): defaults PPLL1 0x404=1, 0x430=0x280000, 0x43c=8, 0x450=0; PPLL2 0x414=1, 0x434=0x280000, 0x444=8, 0x454=0; DCLK post 0x468/0x46c=8; 0x538=0. hwProgramVClk1 polls 0x450 bits 21:20 (0x300000) for PLL lock (10000 x 10us) - always report locked. (This corrects section 9a "no lock polling".)
6. **ATOM header sizes are BYTES for Apple's interpreter** (_ParseTable allocates ws+0x20 bytes, WS[n] at 4*n; PS window = header ps bytes, `sub ptr, ps&0x7c` on nested call_table). mkatom.py now emits ws = 4*(max WS idx+1); atomdis.py validates it. Declaring dwords overflowed a kalloc block (zone corruption panic in IOMalloc from PowerPlay -> table 60 ComputeMemoryEnginePLL).
7. **Display path**: ATIFramebuffer modeset (EDID via HW I2C) uses D1GRPH_CONTROL=0x00400002 (32bpp, ARRAY_MODE=4 2D tiled thin1), pitch in pixels, surface at VRAM offset 0x60000, and programs HDP surface registers (0x2c14..0x2c24, second set 0x2c2c..0x2c3c) so that CPU linear writes through BAR0 land tiled; the scanout therefore must de-tile with the same layout (device display model task). GB_TILING_CONFIG=4 (4 pipes, 4 banks).
8. **CP bring-up seen with WindowServer**: ME halt, PFP ucode (0xc150/0xc154), ME ucode (0xc15c/0xc160, 4603 words), ring regs (0xc100/0xc104/0xc10c/0xc110/0xc108), SCRATCH_UMSK/ADDR, ME start, then WPTR kicks (0xc114) with SCRATCH_REG0 timestamps from CP packets.

9. **Lion (10.7.5) additions**: (a) `ATI2600Controller::getBIOSInfo` needs a non-zero byte at option-ROM offset 0x6e = offset of the BIOS name string (strncpy 32); mkatom writes 0x90 -> "ATI Radeon HD 2600 XT". (b) PowerPlayInfo `usTableSize` must be the fixed-header size (0x28): Lion's PP_Tables parser reads VCE/dependency tables when it is >0x2d/>0x41 and NULL-derefs (getValidClk). (c) The DC LUT write port auto-increments `DC_LUT_RW_INDEX` (setPaletteEntry polls it with no sane timeout). (d) `CailCheckH2PBridge` scans all 256x256 bus/devfn reading the first 16 config bytes looking for an ATI/AMD host bridge (class 06/00/00): ~1M config reads (slow with tracing), harmless. (e) With these, Lion attaches `ATI2600Controller@1` -> `ATY,Hypoprion@0` (AtiFbStub) -> `ATIFramebuffer` -> `AppleDisplay`, `ATIRadeonX2000` accelerator; WindowServer runs but window contexts fail until the CP executes opcode **0x3F** (R7xx-style INDIRECT_BUFFER, 3 dw: base lo, base hi, size) - Lion submits its command buffers through it (SL uses only 0x32).

10. **HDP surface windows (SL, decoded from `ATI2600Controller::hwSetDisplaySurface` @0x3e42 / `hwDisableSurface` @0x3f92)**: window N = 0x18*N, N = CRTC index (CRTC1 -> 0, CRTC2 -> 1). For surface (addr, pitch_px, height_aligned, array_mode, log2Bpp) from `hwGetSurfaceTilingAndAlignment` (callback into AMD's address library; 1280x800x32 gives mode 4 = 2D_TILED_THIN1):
   `0x2c1c+0x18N` OFFSET = addr>>8; `0x2c14` LOWER = addr>>8; `0x2c18` UPPER = (addr + ((pitch*height)<<log2Bpp) - 1)>>8; `0x2c24` SIZE = (((pitch*height)>>6)-1)<<10 | ((pitch>>3)-1) (0x00f9fc9f for 1280x800); `0x2c20` INFO = ((array_mode*2)&0x1e) | (log2Bpp<<7) (0x108 = mode 4, 32bpp). Disable: LOWER/UPPER/OFFSET = 0, INFO &= 0x1e. Window 1 in the traces (VRAM 0x8000000, 1280x800x4) is the CRTC2 surface, not a texture buffer; Apple programs no other windows, so ordinary textures/render targets are never CPU-detiled by the HDP.
