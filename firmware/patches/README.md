# 上游 Mu-Silicium 补丁记录

本目录保存了构建阶段使用的上游 `Mu-Silicium` 依赖版本清单（[`upstream.json`](upstream.json)）以及顶层补丁的校验元数据（[`validation.json`](validation.json)）。

实际用于 OPD2407 构建的 `Mu_Basecore` 补丁和新增头文件已直接保存在 [`../source-patches/Mu_Basecore/`](../source-patches/Mu_Basecore/) 中；本目录记录的是来自上游工程快照的三处顶层 `mu` 补丁与一处 GCC 15 编译修复，供复现完整上游环境时参考。

## 上游补丁说明

| 补丁名称 | 适用范围 | 改动目的 |
|---|---|---|
| `mu-sec-stack-base.patch` | 顶层 `mu` 仓库 | 在清理栈内存后，向 `SecEntry` 传递栈起始地址而非结束地址 |
| `mu-framebuffer-stride.patch` | 顶层 `mu` 仓库 | 支持独立的 `PixelsPerScanLine` 步长、增加边界检查，并将控制台光标移出 display carveout |
| `mu-sec-display-preserve.patch` | 顶层 `mu` 仓库 | 移除输出版本信息前无条件清空整个 display carveout 的操作 |
| `mu-basecore-gcc15-efirom.patch` | `Mu_Basecore` | 修复 GCC 15 下编译 `EfiRom` 时的 `const` 正确性报错 |

此外，在完整构建过程中，上游 `Mu_Basecore` 还会应用 `mu/Resources/MuPatches/` 自带的标准补丁：`Auth-Service.patch`、`Boot-Manager.patch`、`Timer.patch` 与 `Usb-Bus.patch`，各补丁的校验和及子模块固定 commit 均列于 [`upstream.json`](upstream.json)。
