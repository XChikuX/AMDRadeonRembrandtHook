# AMDRadeonRembrandtHook

[English](README.md)

## 这是什么？

一个让 AMD Rembrandt 核显在黑苹果上工作的实验性 [Lilu](https://github.com/acidanthera/Lilu) 插件。

## 它能做什么？

给 Apple 的 `AMDRadeonX6000` 驱动打补丁，处理 Rembrandt 的 PCI 匹配、VBIOS、固件、SMU 和 framebuffer。目标是点亮屏幕并实现 Metal 加速。

## 我能使用吗？

面向搭载以下 AMD Ryzen 处理器、且核显 PCI ID 为 `1002:1681` 或 `1002:164d` 的 Rembrandt 设备：

- Ryzen 7：`6800H`、`6800HS`、`6800U`、`7735HS`、`7735U`
- Ryzen 9：`6900HS`、`6900HX`、`6980HS`、`6980HX`
- Ryzen 5：`6600H`、`6600HS`、`6600U`、`7535HS`、`7535U`
- Ryzen 3：`7335U`

以上 CPU 型号用于识别显卡显示名称，不代表每种机型都已经测试。其他 PCI ID 匹配的 Rembrandt CPU 会使用通用名称 `AMD Radeon Graphics (Rembrandt)`。Ryzen 7 6800HS 机器已观察到 Metal 加速；项目仍处于实验阶段，其他 CPU 和 macOS 版本需要验证。插件允许在 macOS Big Sur 至 Tahoe 加载，但不代表这些版本都已验证。

## 如何使用？

1. 让集显驱动内屏：在 BIOS 或笔记本的显卡设置中选择混合模式。带显示切换器（MUX）的笔记本不要使用仅独显模式（华硕称为 Ultimate）。如果混合模式不行，再试仅集显模式。
2. 混合模式笔记本在最初测试时，不要让 macOS 接触独显：停用驱动它的 kext，例如 NootRX（找不到独显时会内核崩溃），以及 RadeonSensor、SMCRadeonGPU 这类会自行扫描 AMD 显卡的传感器 kext。如果独显是 AMD 的，目前请使用仅集显模式：kext 的寄存器辅助代码会使用找到的第一个 AMD 显示设备，而可见的 AMD 独显通常排在前面。`disable-gpu` DeviceProperty 只有在有 Lilu 插件（例如 WhateverGreen）处理它时才能屏蔽独显。如果之前屏蔽过集显，记得删掉那条 `disable-gpu`。
3. 把 `Lilu.kext` 和 `AMDRadeonRembrandtHook.kext` 放进 `EFI/OC/Kexts`，在 OpenCore 的 `Kernel -> Add` 中启用，Lilu 放在前面。
4. 加上启动参数 `-v`，启动后在串口或内核日志中搜索 `AMDRadeonRembrandtHook`。kext 也会写入 `/private/var/log/AMDRadeonRembrandtHook-kernel.log`，启动参数 `-rmbnodisklog` 可以关闭。
5. 第一次启动会自动写入一次性 NVRAM 测试标记，所以这次启动如果失败，下次启动会跳过补丁。想再测一次，就在重启前删除 NVRAM 中的 `7C436110-AB2A-4BBB-A880-FE41995C9F82:AMDRadeonRembrandtHookTest`。确认 kext 没问题后，可以在 macOS 中设置为一直启用：

   ```sh
   sudo nvram '7C436110-AB2A-4BBB-A880-FE41995C9F82:AMDRadeonRembrandtHookEnabled=%01'
   ```

记得留一份能正常启动的 EFI 备用。机器还需要通过 ACPI `VFCT` 表提供本机 VBIOS，否则日志会显示 `ACPI VFCT table unavailable` 或 `No VBIOS for GPU`。

kext 能识别 ATOM 格式时，会给 VBIOS 补上缺失的 PSP 和 VRAM 表。内存位宽取自 VBIOS，预留显存（UMA）大小从显卡寄存器读取。任一项读不到时，会记录 `Memory parameters unavailable` 并且不发布 VBIOS；没有可以手动覆盖的属性。

## 如何自行构建？

```sh
./prepare.sh
./build-macos.sh   # macOS
./build-linux.sh   # Linux
```

构建好的 kext 在 `build/AMDRadeonRembrandtHook.kext`。Linux 下需要 Clang 21 和 Apple cctools `ld64` 链接器：默认从 `upstream/cctools/bin/x86_64-apple-darwin19-ld` 查找，也可以用 `CCTOOLS_LD` 指定路径。`prepare.sh` 只拉取 cctools-port 源码，不会构建链接器。

## 致谢

- [Acidanthera](https://github.com/acidanthera)：Lilu、OpenCore 和 MacKernelSDK。
- [RembrandtGfx](https://github.com/caoshiyuan0211-blip/winmax2-2022-6800u-hackintosh) 和 [Radeonized](https://github.com/FranciumOS-org/Radeonized)：Rembrandt 相关研究。
- [660m-Metal](https://github.com/rthh21/660m-Metal)：ATOM VBIOS 补表研究。
- [NootedRed](https://github.com/ChefKissInc/NootedRed)：AMD 核显相关研究。
- [cctools-port](https://github.com/tpoechtrager/cctools-port) 及 Linux AMDGPU 贡献者。
