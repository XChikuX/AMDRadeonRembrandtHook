# iGPU + dGPU on the Zephyrus G14 (2022): analysis of AMDRadeonRembrandtHook

Snapshot: 2026-12-10, repo at `84ebd04`, macOS 26.7.3 (25G342), Ryzen 9 6900HS (Radeon 680M, `1002:1681`),
Radeon RX 6700S (Navi 23) driven by NootRX 1.0.0, ASUS GPU mode = Ultimate.

## 1. What the machine looks like today (measured)

| Item | Observed |
|---|---|
| dGPU | `3:0:0` (`GPP0/SWUS/SWDS/VGA`), shown as `1002:73FF` rev `c2` (its real ID is `1002:73EF`, per VFCT), model "AMD Radeon RX 6700S". OpenCore DeviceProperties inject `device-id=FF730000`, `PP_PhmSoftPowerPlayTable`, `agdpmod=pikera`. |
| VFCT | BIOS 312 and 319 both carry two VBIOS images: dGPU `03:00.0 1002:73EF` and iGPU `07:00.0 1002:1681` (44,544 bytes each). |
| dGPU HWLibs | HWServices nub says `LoadPlugIn = "Load6810"` → `AMDRadeonX6810HWLibs` is loaded. |
| iGPU | **Absent.** `GP17` (bus 7) has functions 1–6 (HDMI audio `1002:1640`, PSP, XHCI0/1, ACP, HDA) but no function 0. |
| Why | OpenCore config sets `disable-gpu = true` on `PciRoot(0x0)/Pci(0x8,0x1)/Pci(0x0,0x0)` (the 680M). (Read from `~/.Trash/EFI/OC/config.plist`; its boot-args match live NVRAM exactly, so it is very likely the live config. The live EFI was not mounted.) Whether the BIOS also hides the iGPU in Ultimate mode can't be told while `disable-gpu` is set. |
| This kext | **Not installed / not loaded.** No `build/` or `upstream/` in the repo either. |
| Lilu plugins touching AMD | NootRX, RadeonSensor, SMCRadeonGPU. No WhateverGreen. |
| SMBIOS | MacPro7,1 (fine for multiple GPUs; no gmux expected). |

## 2. How Apple's X6000 stack picks a HWLibs plugin (measured on 25G342)

`AMDRadeonX6000HWServices.kext/Contents/PlugIns/` contains seven libraries: X6000, X6100, X6200, X6300, X6700,
X6800, X6810. Each plugin matches `IOPropertyMatch { LoadPlugIn = "LoadNNNN" }` on the HWServices nub.
`AMDRadeonX6000_AMDRadeonHWServicesNavi::getMatchProperty()` returns a default of `"Load6000"` (`"Load6000Sim"` with
`-amd_simnow`). It then walks a 9-entry `ProjectNameTable` of `{ "ATY,<codename>", "LoadNNNN" }`:
Henbury→6810, Belknap→6800, Carswell/Sunbeam→6300, Ikaheka→6200, Keelback/Python→6700, Adder/Boa→6100.

The hooked symbols exist in more than one plugin:

| Symbol the hook patches | X6000 | X6100–X6700 | X6800 | X6810 |
|---|---|---|---|---|
| `_gc_10_3_4_*_ucode` (Navi 23 CP/RLC firmware descriptors) | ✔ | – | – | ✔ |
| `_dmcub_dcn31_get_fw_constrant`, `_psp_asic_type_init` | ✔ | – | ✔ | ✔ |
| `_smu_sw_init`, `_psp_tmr_init`, `_PEM_ExcuteEventChain`, `_ttlSetDeviceCapabilityEntry`, `_vm_10_1_get_uma_physical_fb_offset`, `_gc_10_3_initialize_registers` | ✔ | ✔ | ✔ | ✔ |

The hook only registers `com.apple.kext.AMDRadeonX6000HWLibs`, so every HWLibs patch takes effect only if the
Rembrandt device ends up on `Load6000`.

**NootRX overrides this selector without checking the device** (from its public source, `HWLibs.cpp`):
`wrapGetMatchProperty()` returns `"Load6800"` if its single global dGPU is Navi 21 and `"Load6810"` otherwise. It never looks
at `this`. With NootRX loaded, **the iGPU would also get `Load6810`**, so it would never reach the patched X6000HWLibs.
If the patches were moved to X6810HWLibs instead, they would hit the dGPU.

## 3. Every hook, classified for a two-GPU system

Legend: **S** = scoped to the Rembrandt device already · **G-ok** = global but harmless/neutral to the dGPU ·
**G-bad** = global and would break or degrade the dGPU · **N** = collides with a NootRX hook.

### Kernel / IOKit

| Hook | File | Class | Notes |
|---|---|---|---|
| `IOPCIDevice::extendedConfigRead8/16/32` → spoof `1681/164d`→`73FF`, rev `02/0b/c8`→`c7` | `Hooks/Kexts/IOPCIFamily/PciConfigHooks.cpp` | S (by ID) | Side effect: any code that reads config space through this path sees the iGPU as `0x73FF`. NootRX selects "first `0x73xx` device in Lilu's `videoExternal` list" by reading config space, so it could grab the iGPU. That depends on enumeration order and on whether Lilu's read goes through the hooked path. Must be verified. |
| `IOPCIDevice::getResources` → VBIOS/VFCT prep | same | S | Checks `device == rembrandtDevice`. |
| PCI publish notifier, accelerator-matched notifier (`model`, `ATY,*`) | `Hooks/Kernel/GpuInterruptStartup.cpp` | S | Checks provider. |
| `IOCatalogue::addDrivers` (adds `0x16811002 0x164d1002` to Navi23 personalities) | `Hooks/Kernel/DriverMatchingHooks.cpp` | G-ok, **N** | NootRX routes the same function with `routeMultipleLong`, and so does this hook. Chaining two long routes on one function needs a boot-log check. |
| `OSKext::start` (kext scan) | `Hooks/Kernel/KextLoadHooks.cpp` | G-ok | |
| `IOPMrootDomain::updatePreventSystemSleepList` (drops `IONDRVFramebuffer`) | `Hooks/Kernel/SystemPowerHooks.cpp` | G-ok | |
| `cs_validate_page/range` → patches `AMDRadeonX6000MTLDriver` code (and the dyld shared cache at fixed offset `0x1125cedc`) | `Hooks/Bundles/AMDRadeonX6000MTLDriver/MetalSwizzleHooks.cpp` | **G-bad**, **N** | Both GPUs use the same userland Metal driver, so the dGPU's address-swizzle math would change too. The shared-cache offset is build-specific (fails closed via pattern check). NootRX also long-routes `cs_validate_page`. |
| AppleUSBXHCI interrupter-target byte patch | `Hooks/Kexts/IOUSBHostFamily/AppleUSBXHCI/XhciInterruptHooks.cpp` | G (not GPU) | 680M takes the generic pattern path, which patches every xHCI controller. The 660M path only accepts the 25G229/25G332 UUIDs, not 25G342. |
| USB4 NHI power | `Hardware/USB4/*` | n/a | Independent of GPU mode. |
| `AppleIntelPanel::setDisplay` brightness curve | `Hooks/Kexts/AppleBacklight/AppleBacklightPanelHooks.cpp` | G-ok | |

### AMDRadeonX6000HWLibs (isolated only if the iGPU alone uses this plugin)

| Hook | Class inside the library |
|---|---|
| `_gc_10_3_4_{me,pfp,ce,mec,mec_jt,rlc,srlist*,rlc_lx6_*}` descriptors overwritten with Yellow Carp firmware | **G-bad** (every Navi 23 user of the library loads YC microcode) |
| `_psp_tmr_init` (TOC swapped to YC), `_psp_np_fw_load_capability_check` (types 30–32 forced off), `_psp_power_down_event` (teardown + engine halt/reset) | **G-bad** |
| `_psp_ring_create` (writes PSP mailbox via `mmio*`) | **G-bad** |
| `_psp_asic_type_init` (MP0 13.x → 11.0.11) | effectively S (only rewrites MP0 13) |
| `_gc_get_hw_version` (10.3.3 → 10.3.4) | effectively S |
| `_execute_register_golden_settings`, `_gc_10_3_initialize_registers` → `applyGcGolden()` via `mmio*` | **G-bad** |
| `_smu_sw_init/_smu_hw_init/_smu_hw_exit/_smu_sw_exit` replaced by stubs that talk SMU13 via `mmio*` | **G-bad** (no SMU init for any other device) |
| `_pcie_ip_sw_init`→0, `_PEM_ExcuteEventChain` (skips `EnableDynamicStateManagement`), `_Phw_CommonDynamicState_ApplyClocksAdjustRules`→1 | **G-bad** (kills DPM for others) |
| `_ttlSetDeviceCapabilityEntry` (internal rev forced 0), `_vm_10_1_get_uma_physical_fb_offset` (marks VM as UMA) | **G-bad** |
| `_vbs_hw_init`, `_psp_power_up_event` (VBIOS re-POST on wake) | G (single global `vbios` pointer) |

### AMDRadeonX6000Framebuffer (one image shared by both GPUs)

| Hook | Class |
|---|---|
| Byte patches: HDMI 340 MHz, pipe count 4 (`patchFramebufferCapabilities`) | G (probably harmless on Navi 23, unverified) |
| IH write-pointer NOP + `clflush` (`InterruptRingHooks.cpp`) | G-ok-ish |
| `AmdAsicInfoNavi2::populateDeviceInfo` → device `0x73FF`, rev 0 | **G-bad**, **N** (NootRX returns a constant enumerated revision for every Navi 2x AsicInfo) |
| `AmdAsicInfoNavi2::populateXGmiConfig` → FB base/top/offset from `mmio*` | **G-bad** (wrong memory layout on dGPU) |
| `AmdDalHelper::dalAtomRead/WriteRegister32`, `dalAtomExecCmdTable` (DCN 3.0.x → 3.1 remap, PHY writes dropped, cmd table 77 skipped) | **G-bad** |
| `AmdRegisterAccess::hwReadReg32/readValidateReg32/writeReg32` | **G-bad** |
| `AmdRadeonFramebuffer::get/setAttributeForConnection` (brightness) — "panel" = first FB at location `0` | **G-bad** (dGPU also has FB@0) |
| `AmdRadeonFramebuffer::connectFlags` (hide non-native aspect modes on FB@0) | G |
| `AmdFbPresenter::*` (tracking + auto `enableTransactions`) | G |
| DisplayStream hook at hardcoded `0xc14fb83 - 0xbfe6000` | G, build-specific (fails closed) |
| `AmdRadeonController::establishBootDisplay` + replay thread; writes `1` to `AGDC base + 0x6914` | G; offset = `AppleGraphicsDeviceControl::sWindowServerReady` in the 25G342 on-disk binary, but it's raw base+offset, not a symbol lookup |
| `openBootFramebuffer`, `removeVideoCapabilities` (first Navi23 accelerator; strips `IOGVA*` for 3 min) | **G-bad** (could strip the dGPU's video decode caps) |
| `messageAccelerator` wait, `createControllerCoreServices` logging | G-ok |

### AMDRadeonX6000 accelerator (one image shared by both GPUs)

| Hook | Class |
|---|---|
| `updateHWInfoClocks` (fill defaults if 0) | G-ok |
| `shouldAllocScanoutDcc` → 0 | G (dGPU loses DCC scanout; perf) |
| `submitKIQFrame` skipped while global `gKiqSleepSkip` | **G-bad** |
| `AMDGFX10KIQHWChannel::startKIQ` fully replaced (queue reset + GART restore via `mmio*`) | **G-bad** |
| `AMDHWMemory::adjustVRAMAddress` replaced (UMA translation) | **G-bad** (risky) |
| `powerUpHWEngines`, `startHWEngines` replaced (tolerate engine 1 failure) | **G-bad** |
| `AMDRTHardware::getHWChannel` forces engine 1 | **G-bad** (dGPU's second SDMA unused) |
| `AMDGFX10SDMAEngine::reset`, `resetHardware` + `syncSdmaAddrConfig` via `mmio*` | **G-bad** |

### Device-selection helpers (root problem for anything `mmio*`/VRAM)

`Hardware/Rembrandt/GpuMmio.cpp::mapRegisterAperture` and `Memory/VramAccess.cpp::findVramAperture` walk all
`IOPCIDevice`s, take the **first** with vendor `0x1002` and display class, and then `break` whether or not it had the
expected BAR. With both GPUs present, all `mmioRead/mmioWrite`, GART save/restore, DMUB inbox, SMU mailbox,
golden-register guard, DMUB watcher, panel-link watcher, backlight PWM and DP AUX code may hit the **dGPU's**
registers and VRAM. If the dGPU is found first, nothing maps at all (all reads return `0xffffffff`).
The hook already captures the right device in `GpuInterruptStartup.cpp` (`rembrandtDevice`). These helpers should
use it.

## 4. Bugs worth fixing regardless of hybrid

Status after checking 25G342: item 1 blocks a Standard-mode first boot; the others don't block a first boot.

1. `GpuMmio.cpp` / `VramAccess.cpp` device selection (above). Bind to `rembrandtDevice`.
   **Blocks a Standard-mode first boot.** Both helpers take the first AMD display device IOKit returns, then stop.
   In Standard mode the dGPU (bus 3) is published before the iGPU (bus 7), so any visible dGPU nub wins, even one with
   no driver. Then:
   - the register map fails (the dGPU's BAR5 is 1 MB, not 512 KB), so every SMU/PSP/golden-register access becomes a no-op;
   - the VRAM helper maps the dGPU's 256 MiB BAR0 for the iGPU's GART.
   Without a code change, only Eco (dGPU off, absent from PCI) avoids it.
2. `DisplayRecoveryHooks.cpp`: replace `agdcAddress + 0x6914` with
   `solveSymbol(..., "__ZN26AppleGraphicsDeviceControl18sWindowServerReadyE")`, which is exported in 25G342. Skip the write if it isn't found.
   On 25G342 the offset matches `sWindowServerReady`, so this is robustness for future builds.
3. `src/KmodInfo.c` declares version `"0.1.1"`; `Info.plist`/`Makefile` say `0.1.2`. Cosmetic.
4. `KernelLog::startNvramLogging`: every persisted log line schedules an NVRAM write and a forced sync, up to once per
   second, for the life of the system. That is SPI-flash wear. Rate-limit it or stop after boot settles. Long-term use only.
5. `KextLoadHooks.cpp` registers `AMDRadeonX6000HWServices` (index 3) but never installs anything for it. Cosmetic.
6. Build-specific constants, checked against 25G342:
   - all 95 symbols the hooks resolve exist (kernel, Framebuffer, accelerator, X6000HWLibs, AppleBacklight, IOPCIFamily);
   - the Metal patch's target bytes sit at `dyld_shared_cache_x86_64h.03 + 0x1125cedc` as expected;
   - the interrupt-ring (2 hits, prologues intact), pipe-count and pipe-capability patterns are present;
   - `setupBootWatermarks` is 0x36a bytes; the code's 0x36e range still covers it;
   - **DisplayStream fails closed**: the framebuffer's System-KC layout moved, and the offset no longer lands on the function.
     It only affects external USB-C displays on the iGPU;
   - **xHCI, 680M path:** the generic patterns find 5 of the 7 interrupter targets (they miss `data` and `tdsize`). This
     build's AppleUSBXHCI (UUID `1ADBC3DE…`) is identical to 25G332 and matches the verified 660M site list in full;
     that list is the fix if USB misbehaves on the 680M.
7. `README` documented `rmb-vram-size-mb`/`rmb-memory-width` overrides that the code stopped reading in `6ac3bd8`. Fixed in the README.
8. **No real GPU sensors for the 680M** (static analysis, not run on hardware).
   - Apple's accelerator fills its `PerformanceStatistics` in `AMDRadeonX6000_AMDHardware::samplePMStatistics()`. That
     covers "Temperature(C)", "Core Clock(MHz)", "Memory Clock(MHz)", "GPU Activity(%)", "Total Power(W)" and the fan values.
     It measures nothing itself: it zeroes a 0x804-byte reply and sends one request (command 0xA6) through vtable slot
     0x238 of the object at `this+0x18`, then publishes the reply's fields only if that call succeeds.
   - `SmuHooks.cpp` replaces `_smu_sw_init/_smu_hw_init/_smu_hw_exit/_smu_sw_exit` without calling the originals and fills
     the 21-entry SMU operation table with stubs that return 0. The PowerPlay hooks also skip dynamic state management.
     The kext's only SMU messages are 0x02, 0x1a and 0x11, and nothing in it reads a temperature.
   - So nothing can supply a real reading: expect 0 or missing values. Not traced end to end: which SMU operation the 0xA6
     request reaches through HWServices and PowerPlay.
   - A real temperature needs an operation that reads the Rembrandt SMU 13 metrics table (it has a GFX temperature) and
     answers that query. AMD Power Gadget draws a temperature line only for a GPU whose accelerator reports a value above 0.
   - The dGPU isn't affected: it loads `Load6810` (X6810HWLibs), and these routes exist only in X6000HWLibs (section 2;
     Stage 3 item 2 keeps it that way).

## 5. Roadmap

### Stage 0 — prep (mostly done)
- Back up the working EFI. Add a second OpenCore config or USB stick for experiments.
- Done: ACPI dumps for BIOS 312 and 319, VFCT included (section 1). The dGPU has no `ATRM` method; VFCT carries its image.
- Done: the kext builds (`./prepare.sh && ./build-macos.sh`). Rebuild from the branch you test.

### Stage 1 — first boot: the iGPU as the only AMD GPU macOS sees
The current code works only when the iGPU is the sole AMD display device macOS can see (section 4 item 1). Two ways:
- **Eco, set from Windows (no code change).** In Armoury Crate choose Eco: the MUX goes to hybrid and the dGPU is off and
  absent from PCI.
  - The dumped VFCT places the iGPU at `07:00.0`, but it was taken with the dGPU present. A different bus in Eco shows up
    as `No VBIOS for GPU` in the log.
  - Setting Eco from macOS with AsusSMC 1.4.7 needs the dGPU unclaimed first (see Stage 2), so Windows is the simple way.
- **Standard, after fixing section 4 item 1.** Then the dGPU may stay visible, provided no Apple driver claims it.
  On the dGPU path `PciRoot(0x0)/Pci(0x1,0x1)/Pci(0x0,0x0)/Pci(0x0,0x0)/Pci(0x0,0x0)`, remove the injected
  `device-id` (73FF):
  - its real ID 73EF is in none of Apple's AMD personalities (the X6000 framebuffer, accelerator and HWServices list
    73FF, not 73EF), so no Apple GPU driver attaches;
  - `AMDSupport` still attaches, because it matches every AMD display device by class.
- In both cases, in config.plist:
  - remove `disable-gpu` from the iGPU path `PciRoot(0x0)/Pci(0x8,0x1)/Pci(0x0,0x0)`;
  - don't rely on `disable-gpu` to hide the dGPU. Lilu applies it in `DeviceInfo::processSwitchOff()`, which only a
    plugin calls, and in this kext set only NootRX does (that is what hides the iGPU today). It is also a one-time
    terminate at boot, so a rescan brings the device back;
  - **disable NootRX**: it panics ("Failed to find a compatible GPU") when no `0x73xx` device is visible, or it could take
    the iGPU as its Navi 23, since this hook spoofs config space;
  - disable RadeonSensor and SMCRadeonGPU as a precaution: RadeonSensor scans AMD GPUs itself and could start polling
    the iGPU once it looks like a Navi 23 (unverified risk).
- Add `AMDRadeonRembrandtHook.kext` after Lilu and boot `-v`. The one-time NVRAM test flag makes a failed first boot
  recover by itself: the next boot skips the hooks.
- Check:
  - `ioreg -r -c AMDRadeonX6000_AMDRadeonHWServicesNavi -l | grep LoadPlugIn` shows **`Load6000`** (with `Load6810`,
    none of the HWLibs hooks applied);
  - the `IOPCI`, `VBIOS`, `Firmware`, `PSP TMR`, `SMU`, `DAL` lines in `/private/var/log/AMDRadeonRembrandtHook-kernel.log`;
  - especially `Memory parameters unavailable`: the UMA-size register is the one VBIOS input that couldn't be checked
    with the iGPU hidden, and no property overrides it;
  - expected, not a failure: the 680M reports no real temperature, clocks or power (section 4 item 8).
- Record the enumerated revision and `LoadPlugIn` the iGPU naturally gets. Stage 3 needs them.
- Already verified for this boot:
  - the 680M VBIOS passes every `Vbios.cpp` check (ROM, PCIR, ATOM, master table, checksum);
  - it lacks PSP and VRAM_Info tables, which the kext adds;
  - its memory width reads as 128 bits (LPDDR5, 2 × 64);
  - section 4 item 6 lists the build-specific results.

### Stage 2 — dGPU powered off at runtime
- iGPU drives the panel; the dGPU is switched off with the ASUS eject route (section 7e) or `_PR3` (branch
  `feat/dgpu-power`). NootRX stays off: with Eco set it panics at boot.
- Fix the `_PTS`/`_WAK` renames (section 6) before testing sleep with the dGPU off.
- Stock macOS won't power the parked dGPU down by itself, but the firmware provides two full power-cut paths a kext
  can drive (section 7). "Parked" still leaves the dGPU's HDMI-audio function (`3:0:1`, `AppleGFXHDAEGController`) and the
  two internal switch bridges (`SWUS`/`SWDS`) attached in macOS. Detach them before cutting power, because power is cut at
  the `GPP0` root port and that whole subtree disappears.

### Stage 3 — make the hook device-scoped (code)
1. Bind all `mmio*`/VRAM helpers to `rembrandtDevice`.
2. HWLibs isolation: register `AMDRadeonX6000HWServices` and route `HWServicesNavi::getMatchProperty`. Return `"Load6000"`
   when `this`'s provider is the Rembrandt device, otherwise call through (to NootRX's wrapper). The Rembrandt wrapper
   must be the outermost route, so load order matters. Then all HWLibs patches stay inside X6000HWLibs, and the dGPU
   keeps X6810HWLibs untouched.
3. Framebuffer + accelerator: gate every wrapper on the owning device (`this` → controller/accelerator → provider
   `IOPCIDevice`). Call straight through for anything else. Hooks that NootRX also overrides globally
   (`getEnumeratedRevisionNumber`) need a Rembrandt wrapper on top that answers only for the iGPU.
4. "Panel" detection: FB@0 **and** provider == Rembrandt.
5. Global flags (`gKiqSleepSkip`, `savedController`, `activePsp`, `vbios`) become per-device or Rembrandt-only.
6. Metal swizzle: a userland patch to a shared driver can't be per-device. Find what value it zeroes (likely a
   pipe/bank XOR derived from the address config; this is a hypothesis) and supply the Rembrandt-correct value from
   the kernel side instead.
7. Make sure NootRX can't latch onto the iGPU. Keep the spoof out of the path NootRX reads, or ensure the dGPU wins enumeration.

### Stage 4 — both GPUs live
- iGPU: internal panel. dGPU: whatever outputs are wired to it (verify the HDMI / Type-C wiring on GA402R), plus Metal
  for apps that let you choose a GPU. There is no automatic PRIME/Optimus-style offload on macOS. With MacPro7,1, GPUs
  are peers.
- Idle power-off while the dGPU's driver is loaded needs a policy layer. One way is to quiesce Apple's driver, then BACO
  (`AMDRadeonX6810HWLibs` ships `PEM_*BACO*` action chains, `EnterBACOTable`, 176 `_smu_11*` symbols) or the `_PR3`
  cut. Without that, the dGPU stays powered while its driver is attached.

## 6. Hardware/firmware notes
- ASUS modes: Ultimate (MUX → dGPU), Standard (panel on iGPU, dGPU on), Eco (dGPU off, gone from PCI), Optimized (auto).
- **Correction:** only the MUX needs a reboot. Eco ↔ Standard is a runtime firmware call (WMI `DEVS 0x00090020`, section 7),
  which any kext can make through `\_SB.ATKD.WMNB` (AsusSMC already talks to ATKD). The MUX (`DEVS 0x00090016`) goes
  through an SMI and applies at the next boot (asus-wmi ABI doc: "On switch a reboot is required").
- **Your OpenCore "DGPU _PTS → ZPTS / _WAK → ZWAK" patches rename the root `\_PTS` and `\_WAK`**, not a dGPU method. The
  find bytes `_PTS\x01`/`_WAK\x01` match the root methods in BIOS 312. The 319 dump, taken under OpenCore, shows root `ZPTS`/`ZWAK`.
  Nothing in `EFI/OC/ACPI` re-adds them. So every sleep and wake skips `EC0S/EC0W`, `TPTS`, `SPTS/SWAK`, `MPTS/MWAK`,
  `NPTS/NWAK`. The `SSDT-PTSWAK.dsl` in `~/Downloads/SSDTTime/Scripts` is labelled for a Flow X13 GV301 and isn't in the EFI.

## 7. dGPU power-off: what the firmware provides (verified from your BIOS 319 tables)

Source: `~/Downloads/SSDTTime/Results/OEM319/` (verified to be this machine: the live ACPI plane has
`GPP0/SWUS/SWDS/VGA/EDP1`, and `EDP1` only exists via SSDT6). Disassembled with a small AML decoder (no macOS `iasl` on this machine).
The relevant methods are identical in the 312 and 319 DSDTs.

### 7a. `_PR3` D3cold on the root port (SSDT6) — what Linux uses
```
Scope(\_SB.PCI0.GPP0) {
    PowerResource(M237, 0, 0) {             // the real one; SWUS/SWDS have dummy M237s that only flip M239
        _STA: Return(M239)
        _ON:  if ((UMAF & 1) == 0) { EC0.WEBC(7,0,0); if (M239 == 0) M241(1); M239 = 1 }   // no-op in Eco
        _OFF: if (GPCE == 2) Return;  if (M239 == 1) M241(0);  EC0.WEBC(8,0,0);  M239 = 0
    }
    _PR0/_PR2/_PR3 = {M237}, _S0W = 4
    _DSD: HotPlugSupportInD3 = 1, FundamentalDeviceResetTriggeredOnD3ToD0 = 1
}
```
`M241` (SSDT7) is AMD's GPP power-sequencing routine: link disable via the root port's Link Control (`0x68` bit 4),
`ALIB` calls, and link-training waits.

Linux (amdgpu_device.c, read from source): it skips the dGPU-internal ATI switch (`SWDS`→`SWUS`), then sets
`has_pr3 = pci_pr3_present(link_partner)` on the root port, i.e. `GPP0`. `amdgpu_device_detect_runtime_pm_mode()` picks
PX (ATPX, only if not "hybrid") → **BOCO** (`has_pr3`) → BACO as a last resort. On this machine Linux would use
**BOCO**: a full power cut through `GPP0.M237`, not BACO. ATPX exists too (SSDT5).

### 7b. ASUS eject/insert (DSDT `WMNB` + SSDT6 `_EJ0`) — Eco mode at runtime
- **Off:** `WMNB DEVS 0x00090020, 1` → `SUMA(1)`: `WOSR=1, GPCE=1`, `Notify(GPP0.SWUS.SWDS.VGA, 3)` (Eject Request).
  `WAT1` then polls `WOSR` for ≤20 s (200 × 100 ms). The OS must remove the device and evaluate `VGA._EJ0(1)`, which
  (when `GPCE==1`) does `M241(0)`, `GPP0.M237.M239=0`, `WOSR=0`, and sets bit 0 of `M249/M250` register `0x13B31004`.
  On success `UMAF |= 1`. UMAF lives in CMOS (I/O `0x72/0x73`, index `0x7D+`), so it **persists across reboot**: this is Eco mode.
  On timeout it notifies ATK `0xBC` and the call returns 0 (failure) at once. On success WMNB then runs `Sleep(7000)`,
  which ACPICA caps at 2 s.
- **On:** `DEVS 0x00090020, 0` → `FGON` (GPIO `0x07`/`0x0C` power-rail sequence, wait for GPIO `0x9A`) → `SHGM(1)`: clear bit 0
  of `0x13B31004`, `UMAF &= 2`, `GPCE=2`, `Notify(VGA, 1)` (Device Check). `WAT2` waits ≤20 s for bus-1 config space
  to read non-`FFFFFFFF`, then `RBRS` restores bridge config. While `GPCE==2`, `M237._OFF` refuses.
- **Linux handler** (acpiphp_glue.c, read from source): `ACPI_NOTIFY_EJECT_REQUEST` → `acpiphp_disable_and_eject_slot` →
  `disable_slot` (`pci_stop_and_remove_bus_device` on every function of the slot) → `acpi_evaluate_ej0`.
  `ACPI_NOTIFY_DEVICE_CHECK` → `acpiphp_rescan_slot`, and if anything changed, `acpiphp_check_bridge(parent)`.
  `asus-wmi` `dgpu_disable_store` only issues the `DEVS` call, and refuses while the MUX reads dGPU mode.
  `supergfxctl` unbinds and removes the PCI device before writing `dgpu_disable=1`, and rescans after writing `0`.

### 7c. What macOS offers (verified on 26.7.3)
- ACPI notifications reach the ACPI node as `kIOACPIMessageDeviceNotification` (`IOACPITypes.h`; delivery path verified in 7e). A kext can register
  interest on `IOACPIPlane:/_SB/PCI0@0/GPP0@10001/SWUS@0/SWDS@0/VGA@0` and evaluate `_EJ0` on that node, or `WMNB` on the
  `ATKD` node, with `IOACPIPlatformDevice::evaluateObject`. That call takes only names of up to 4 characters (7e), and power
  resources such as `M237` get no node in the ACPI plane, so `GPP0.M237._OFF` needs ACPICA's `AcpiEvaluateObject` itself,
  as the `_PR3` module on `feat/dgpu-power` does.
- `IOPCIDevice::kernelRequestProbe(kIOPCIProbeOptionEject = 0x00100000 | kIOPCIProbeOptionNeedsScan = 0x00200000)` and
  `IOPCIBridge::kernelRequestProbe` are in the SDK headers. IOPCIFamily knows `IOPCIEjectable` / `IOPCIHotPlug` /
  `PCIHotplugCapable`. GFX0 carries none of them today. Whether macOS cleanly tears the stack down and re-enumerates after
  power returns is **not verified**.
- Power is cut at `GPP0`, so the whole subtree (`SWUS`, `SWDS`, VGA, HDAU) goes away, not just the VGA function.
  Detaching only VGA would leave the bridges and the HDMI-audio driver reading `FFFFFFFF`. That is an inference; test it.

### 7d. Choosing a path for Stage 2 (dGPU parked, no graphics driver)
| | `_PR3` (`GPP0.M237._OFF/_ON`) | ASUS eject (`DEVS 0x00090020`) |
|---|---|---|
| Persistence | none (back on at reboot) | **persists in CMOS** (Eco); Windows/Armoury Crate will see Eco |
| Latency | link-down sequence only | eject wait ends ~100 ms after `_EJ0` (≤20 s if it never runs), then a 2 s AML sleep (needs its own thread) |
| OS duties | detach subtree, then `_OFF`; `_ON`, then rescan `GPP0` | detach subtree, evaluate `VGA._EJ0` within 20 s; after `DEVS 0` wait for Device Check, then rescan |
| Same as | Linux BOCO / Windows runtime D3cold | Linux `dgpu_disable` / Armoury Crate Eco |

### 7e. ASUS eject route on macOS: verified implementation facts
Sources: disassembly of AppleACPIPlatform 6.1, IOACPIFamily, IOPCIFamily and the loaded AsusSMC on 26.7.3 (25G342);
Apple's open-source IOPCIFamily; Linux `asus-wmi.c`/`asus-wmi.h`; ACPICA `dsopcode.c`; BIOS 319 tables (sections 7a/7b).

**Notify delivery works as needed.**
- AppleACPIPlatform installs one handler: `AcpiInstallNotifyHandler(ACPI_ROOT_OBJECT, 3 = ACPI_ALL_NOTIFY, acpiNotifyHandler)`.
  So *system* notifies (0x00–0x7F), including Eject Request 0x03 and Device Check 0x01, are delivered too, not only device notifies.
- `acpiNotifyHandler` maps the handle to its `IOACPIPlatformDevice`, then `dispatchACPINotify(device, value)` calls
  `device->messageClients(kIOACPIMessageDeviceNotification /*0xE0028010*/, &value, 4)`. Nothing filters on the value.
  `registerInterest(gIOGeneralInterest, …)` on `IOACPIPlane:/_SB/PCI0@0/GPP0@10001/SWUS@0/SWDS@0/VGA@0` therefore
  receives it, with `messageArgument` → a `UInt32` notify code and `argSize == 4`.
- ACPICA queues notify dispatch with `AcpiOsExecute` → `thread_call_enter`, so the handler runs on a thread call,
  not on the thread that is inside `WMNB`.
- Debug aid: boot-arg `acpi=0x400` sets `gAppleACPIPlatformFlags` bit 0x400, which makes AppleACPIPlatform `kprintf`
  "Device Notify 0x%x handle = %p (%s)" for every notify. `kprintf` needs a serial/debug console.

**`_EJ0` can run while `WMNB` is still waiting.**
- `IOACPIPlatformDevice::evaluateObject` (IOACPIFamily) tail-calls `AppleACPIPlatformExpert::evaluateObject`, which
  calls `AcpiEvaluateObject(node's handle, name, …)` without any Apple-level lock.
- That wrapper refuses names longer than 4 characters: it calls `getLength()` on the name and returns `kIOReturnBadArgument`
  (0xE00002C2) above 4. So `\_SB.GPCE` or `M237._OFF` can't go through it.
  - Evaluate a 4-character name on the node that owns it. ACPICA looks a relative name up without searching upward, so the
    object must be a direct child of that node. `GPCE` is `Name (GPCE, Zero)` in `Scope (_SB)`, so read it on
    `IOACPIPlane:/_SB`; evaluate `_EJ0` on the VGA node.
  - `validateObject` has no length check (it calls `AcpiGetHandle` directly), so a path can pass `validateObject` and still
    fail `evaluateObject`.
  - Apple's own `\_SB.LPS0` call skips the wrapper and calls `AcpiEvaluateObject` directly.
- Apple's ACPICA releases the interpreter during AML `Sleep()`: `AcpiExSystemDoSleep` → `AcpiExExitInterpreter` → `IOSleep` → `AcpiExEnterInterpreter`.
  So while `WMNB → SUMA → WAT1` sleeps in 100 ms steps, another thread can evaluate `VGA._EJ0`.
- The same function clamps every AML `Sleep()` to 2 s (`min(ms, 0x7D0)`, upstream ACPICA's `ACPI_MAX_SLEEP`), so the
  firmware's `Sleep(7000)` after a successful switch lasts 2 s.
- `WMNB` is `Serialized`. Any other `WMNB` call blocks until the whole switch finishes: typically 2–4 s; worst case
  ~20 s off (no `_EJ0`) and ~42 s on (link and `RBRS` timeouts).
  That includes AsusSMC's keyboard-backlight/DSTS calls and a DSTS from your own notify handler.
  **Never call `WMNB` on the notify path**: it would block until SUMA times out. Run `DEVS` on its own thread.

**WMNB calling convention.**
- `WMNB(Arg0 = 0, Arg1 = method ID, Arg2 = buffer)` begins with `CreateDWordField(Arg2, 0x00…0x10, IIA0…IIA4)`.
  The buffer must be **≥ 20 bytes**, or ACPICA raises `AE_AML_BUFFER_LIMIT` ("exceeds size of target Buffer",
  `dsopcode.c`) and the method aborts. Linux sends `struct bios_args` = 6 DWORDs (24 bytes).
- Upstream AsusSMC sends 8 bytes (`struct wmi_args { arg0; arg1; }`), which fails on this firmware. The loaded AsusSMC 1.4.5
  (UUID 475842DD…, with `asussmccharge`/`wmifix5`) sends 24 bytes (`OSData::withBytes(…, 0x18)`).
- ATKD `_UID` is `"ATK"`, so the status method is DSTS `0x53545344`, the same one Linux picks. A return of `0xFFFFFFFE` means unsupported.
- **DSTS 0x00090020:** `0x00010001` = dGPU disabled (Eco), `0x00010000` = enabled.
- **DSTS 0x00090016 (MUX):** returns `0x00010000 | AEDS` after an SMI. Bit 0 = 1 means hybrid, 0 means dGPU/Ultimate. asus-wmi reads it
  the same way: presence `0x10000`, status `0x1`, unknown `0x2`.
- **DEVS 0x00090020 = 1:** returns 1 on success (after `Sleep(7000)`, capped at 2 s), 0 if nobody evaluated `_EJ0` within 20 s.
- **DEVS 0x00090020 = 0:** returns 1 on success, 2 if the GPU didn't come back within 20 s.
- **The firmware does not check the MUX** before 0x00090020 (asus-wmi checks it in the driver). In Ultimate the dGPU
  drives the panel, so refuse unless DSTS 0x00090016 bit 0 == 1.
- The handler also flips an EC mode byte `CFML` (refreshed by EC query `_QD9`) between 2 and 8 with EC command 0x11.
  On the off path that write comes *before* `SUMA` and isn't undone if the eject times out. On the on path it comes after `FGON`.
- The firmware also lets the MUX be switched to Ultimate (`DEVS 0x00090016 = 0`) while Eco is set. asus-wmi refuses that
  combination, and any macOS tool that exposes the MUX should too.

**Off sequence** (Linux acpiphp order, adapted):
1. Refuse in Ultimate (MUX bit 0 == 0) and while a graphics driver is attached to the dGPU.
2. Detach the IOKit subtree *before* calling DEVS (supergfxctl removes the PCI device first too):
   - set `IOPCIEjectable` on the top device below `GPP0` (`SWUS`) and call
     `kernelRequestProbe(kIOPCIProbeOptionEject | kIOPCIProbeOptionDone)`;
   - IOPCIFamily marks it ejected, rescans `GPP0`, marks the subtree dead and `terminate()`s each nub asynchronously, so wait until they're gone;
   - only `pci=` with `kIOPCIConfiguratorNoTerminate` suppresses that, and it isn't set by default.
3. Register interest on the VGA ACPI node, then call DEVS 0x00090020 = 1 from a worker thread.
4. On notify 0x03, evaluate `VGA._EJ0(1)` from a thread. `_EJ0` acts only while `GPCE == 1` (set by SUMA):
   - `M241(0)`: link disable and power-down at `GPP0`;
   - `GPP0.M237.M239 = 0` and `WOSR = 0`;
   - sets bit 0 of SMN `0x13B31004` (AMD CPM `CpmWriteSmnRegister`).
5. DEVS returns 1 about 2 s later: `WAT1` exits ~100 ms after `_EJ0`, and the `Sleep(7000)` is capped at 2 s.
   `UMAF` bit 0 is now set in CMOS.
6. If DEVS returns 0 (no `_EJ0` in time), power was never cut. Rescan `GPP0` to bring back the devices detached in step 2.

**On sequence.**
1. DEVS 0x00090020 = 0 runs this chain, then `Sleep(7000)` (2 s after ACPICA's cap) → returns 1:
   - `FGON`: GPIO sequence on pins 0x07/0x0C, waits for 0x9A;
   - `SHGM(1)`: clears the SMN bit, `UMAF &= 2`, `GPCE = 2`, `Notify(VGA, 1)`;
   - `WAT2`: clears `GPP0`'s Link Disable and polls bus 1 for ≤20 s;
   - `RBRS`: ≤20 s more.
2. Rescan from the root port with `gpp0Nub->kernelRequestProbe(kIOPCIProbeOptionNeedsScan | kIOPCIProbeOptionDone)`.
   `NeedsScan` only clears the bridge's "scanned" state, so it works on a non-hotplug bridge. Log the Device Check (0x01);
   rescanning after DEVS returns avoids racing `RBRS`.

**Re-insert risks.**
- **BAR size.** `RBRS` programs the dGPU's Resizable BAR (ext-cap 0x15) to the largest size the card advertises.
  - This boot had BAR0 = 256 MiB, and `GPP0`'s prefetchable window is exactly 258.0 MiB (BAR0 + 2 MiB BAR2), with no headroom.
  - With the OpenCore "IOPCIIsHotplugPort" patch, IOPCIFamily doesn't treat `GPP0` as hotplug, even though its slot reports
    Hot-Plug Capable (`IOPCIExpressSlotCapabilities` 0x425C0). So it reserves no padding, and the rescan may fail to place BAR0.
  - Mitigation to test: save ReBAR Control (extended config 0x208/0x210 on bus 3, device 0) before the eject, and write it back
    through the root port's `extendedConfigWrite32` after DEVS returns, before rescanning.
  - For a parked dGPU this only leaves a BAR unassigned.
- **Stale power-resource state.**
  - `_EJ0` clears `M239` without `_OFF`'s EC command `WEBC(8)`, and `SHGM` never sets `M239` back.
  - After re-insert, `GPP0.M237._STA` reads 0 while the GPU is powered.
  - `M237._ON` would rerun `M241(1)` and send `WEBC(7)`. An ACPI-compliant OSPM turns `_PR0` resources on before using a device;
    whether that's benign here needs a test.
  - The generic `_PR3` module on branch `feat/dgpu-power` (`debug.dgpu_power`) would report 0 after an ASUS re-insert,
    so don't drive both mechanisms at once.

**Persistence and boot.**
- `UMAF` lives in battery-backed CMOS (I/O 0x72/0x73, byte 0x7F bits 2–3), so the firmware's Eco flag survives reboot.
- `VGA._STA` returns 0 while `GPP0`'s Link Disable is set, and `M237._ON` does nothing while `UMAF` bit 0 is set.
- macOS publishes no ACPI-plane node for a device whose `_STA` returns 0 at boot: `I2CA._STA` always returns 0 and `I2CA` is
  absent from the plane, while `I2CB` (0x0F) is present. So after a boot in Eco there is no VGA node, and with it no notify
  interest and no `_EJ0` through `evaluateObject` until the next reboot.
  - An "off" after an "on" in such a boot needs `AcpiEvaluateObject` with the absolute path. Lilu can resolve it.
    AppleACPIPlatform also exports it as a global symbol (`OSBundleCompatibleVersion` 6.1), but linking against it is untested.
- **NootRX panics at boot if it finds no 0x73xx GPU** (its source). Before rebooting in Eco, disable NootRX or re-enable the dGPU.
- If "off" must not survive a reboot, re-enable the dGPU in the kext's restart/shutdown handler, not at boot.
  NootRX looks for the GPU when Lilu starts, before any boot-time code could run `DEVS = 0`, and PCI enumeration has
  already happened by then. A panic or forced power-off skips that handler, so Eco can still persist.

**Sleep and wake.**
- AppleACPIPlatform has its own reference-counted ACPI power-resource engine: `AppleACPIPowerResource`, plus
  `IOACPIPlatformExpert::setDevicePowerState` with states D0–D3cold. It maps PCI D3 through `_S0W`;
  `GPP0`/`SWUS`/`SWDS` have `_S0W = 4`, i.e. D3cold.
- It calls `setPCIBridgePowerState` around S3.
- IOPCIFamily (open source) only evaluates `_PS0`/`_PS3`/`RPS3`. Neither component evaluates `_EJ0`.
- While Eco is set, `M237._ON` is a no-op, so a wake can't re-power the dGPU through `M237`.
- Untested: what S3 resume does to the powered-off dGPU.

**Still needs hardware:**
- clean teardown of `AppleGFXHDAEGController` and the two `IOPCI2PCIBridge`s on eject;
- the rescan after `RBRS`;
- S3 with the dGPU off.
- NootRX source headers carry a license term forbidding use with AI. Nothing from NootRX's code is reused here; only its
  observable behaviour is described.
