# AMDRadeonRembrandtHook

[简体中文](README_zh-CN.md)

## What is this?

An experimental [Lilu](https://github.com/acidanthera/Lilu) plugin for AMD Rembrandt iGPUs on Hackintosh.

## What can it do?

It patches Apple's `AMDRadeonX6000` driver stack for Rembrandt, including PCI matching, VBIOS from ACPI VFCT, firmware, SMU and framebuffer hooks. The goal is native display output and Metal acceleration.

## Can I use it?

This project targets Rembrandt integrated graphics with PCI IDs `1002:1681` or `1002:164d` in these AMD Ryzen processors:

- Ryzen 7: `6800H`, `6800HS`, `6800U`, `7735HS`, `7735U`
- Ryzen 9: `6900HS`, `6900HX`, `6980HS`, `6980HX`
- Ryzen 5: `6600H`, `6600HS`, `6600U`, `7535HS`, `7535U`
- Ryzen 3: `7335U`

These CPU models are recognized for GPU name display; the list is not a claim that each machine has been tested. Other Rembrandt CPUs with a matching PCI ID use the generic name `AMD Radeon Graphics (Rembrandt)`. Metal acceleration has been observed on a Ryzen 7 6800HS system; the project remains experimental, and other CPUs and macOS versions need verification. The plugin declares macOS Big Sur through Tahoe, which is not a compatibility guarantee.

## How do I use it?

1. Make the iGPU drive the internal panel: select hybrid graphics mode in the BIOS or the laptop's graphics settings. On laptops with a display MUX, leave the dGPU-only mode (ASUS calls it Ultimate). If hybrid mode does not work, try iGPU-only mode.
2. On a hybrid laptop, keep macOS away from the discrete GPU for the first tests. Disable any kext that drives it, such as NootRX, which panics when it cannot find its GPU, and GPU sensor kexts such as RadeonSensor and SMCRadeonGPU, which scan AMD GPUs on their own. If the discrete GPU is an AMD one, use iGPU-only mode for now: the kext's register helpers take the first AMD display device they find, and a visible AMD dGPU usually comes first. A `disable-gpu` DeviceProperty does not hide it unless a Lilu plugin applies it, such as WhateverGreen. If you had hidden the iGPU, remove that `disable-gpu` entry.
3. Add `Lilu.kext` and `AMDRadeonRembrandtHook.kext` to `EFI/OC/Kexts`, and enable them in OpenCore's `Kernel -> Add`, with Lilu first.
4. Boot with verbose logging (`-v`) and check the serial or kernel log for `AMDRadeonRembrandtHook`. The kext also writes `/private/var/log/AMDRadeonRembrandtHook-kernel.log`; the boot argument `-rmbnodisklog` turns that off.
5. The first boot automatically consumes a one-time NVRAM test flag, so if that boot fails, the next one starts without the hooks. To test again, delete `7C436110-AB2A-4BBB-A880-FE41995C9F82:AMDRadeonRembrandtHookTest` from NVRAM before rebooting. Once you have verified that the kext works, enable it persistently from macOS:

   ```sh
   sudo nvram '7C436110-AB2A-4BBB-A880-FE41995C9F82:AMDRadeonRembrandtHookEnabled=%01'
   ```

Keep a working EFI available for recovery. The machine must expose its own VBIOS through the ACPI `VFCT` table; otherwise the log reports `ACPI VFCT table unavailable` or `No VBIOS for GPU`.

The kext adds missing PSP and VRAM tables to the VBIOS when it recognizes the ATOM layout. It takes the memory width from the VBIOS and the UMA size from a GPU register. If either cannot be read, it logs `Memory parameters unavailable` and does not publish the VBIOS; no property overrides them.

## How can I build it myself?

```sh
./prepare.sh
./build-macos.sh   # macOS
./build-linux.sh   # Linux
```

The kext is written to `build/AMDRadeonRembrandtHook.kext`. Linux requires Clang 21 and an Apple cctools `ld64` linker at `upstream/cctools/bin/x86_64-apple-darwin19-ld`, or a path supplied via `CCTOOLS_LD`. `prepare.sh` fetches cctools-port source but does not build the linker.

## Acknowledgments

- [Acidanthera](https://github.com/acidanthera) for Lilu, OpenCore and MacKernelSDK.
- [RembrandtGfx](https://github.com/caoshiyuan0211-blip/winmax2-2022-6800u-hackintosh) and [Radeonized](https://github.com/FranciumOS-org/Radeonized) for Rembrandt research.
- [660m-Metal](https://github.com/rthh21/660m-Metal) for ATOM VBIOS compatibility table research.
- [NootedRed](https://github.com/ChefKissInc/NootedRed) for AMD iGPU research.
- [cctools-port](https://github.com/tpoechtrager/cctools-port) and the Linux AMDGPU contributors.
