# MediaTek MT6765 / MT6762 Android 17 GKI 6.18 通用内核云编译仓库

[English](README.md) | **简体中文**

面向 MediaTek MT6765 / MT6762 平台设备（Android 17 / GKI `6.18` `android17-6`）的多设备外围驱动内核与 GitHub Actions 自动云编译仓库。

## 分支结构

- **`main` 分支（当前分支）**：仅保留通用的可复用 GitHub Actions 云编译工作流（[`.github/workflows/build-kernel.yml`](.github/workflows/build-kernel.yml)）、仓库说明文档与开源许可文件，**不包含任何内核源代码**。
- **独立设备分支**（如 [`C4`](../../tree/C4) 分支）：每台已适配设备在各自独立分支中维护完整、自包含的外围驱动源码、设备树、只读 `/vendor/` 覆盖脚本，以及调用 `main` 公共工作流的轻量入口文件 `.github/workflows/build-kernel.yml`。

## 已适配设备

| 设备 | 处理器平台 | 对应分支 | 目标 GKI KMI 版本 | 当前状态 |
| :--- | :--- | :--- | :--- | :--- |
| **KeenPlus C4** | MediaTek MT6762 / MT6765 (Helio P22) | [`C4`](../../tree/C4) | `6.18.39-android17-6` (`kg6`) | 维护中 — 69/69 外围模块完全对齐 GKI ABI，支持直接替换预构建 GKI 内核 |

各设备的详细硬件适配表、本地编译步骤、预构建 GKI 换核方法（`tools/wrap_prebuilt_gki.py`）与刷机命令，请查看对应设备分支下的说明文档（如 [`C4/README_zh.md`](../../blob/C4/README_zh.md)）。

## 核心设计原则

1. **纯净官方预构建 GKI 内核（`boot_a.img`）**：编译时直接从 Google Android CI（`ci.android.com`）拉取未经修改的官方 GKI `Image`，仅外包轻量 ARM64 Zstd 引导壳以兼容联发科 LK 32 MiB `boot` 分区；ramdisk 为纯净的 `/init -> /system/bin/init`，源码树中不包含任何 KernelSU 或 Root 二进制。
2. **100% 外围 GKI 模块（`vendor_boot_a.img`）**：所有 SoC 与板级驱动均采用外围编译，并通过 5 重严格 GKI 合规门禁（精确 KMI 符号 CRC、仅允许 `abi_symbollist.raw` 白名单、零 `CONFIG_MODULE_SIG_PROTECT` 名称冲突、零 `KSYM_FLAG_PROTECTED` 导出、完整 `MODVERSIONS`），可直接替换任意同 KMI 且子版本 `>= 6.18.39` 的官方或第三方预构建 GKI 内核，无需重编 `vendor_boot_a.img`。
3. **一键云编译与可选 TWRP 源码集成**：任意设备分支默认构建纯净无 TWRP 的 `boot_a.img`、`vendor_boot_a.img`、`vbmeta_a.img`；勾选 `build_twrp: true` 并填写 `twrp_device_tree_url`（默认指向 KeenPlus C4 设备树仓库，支持填写任意自定义 `.git` 地址）即可在云端从源码编译 TWRP，额外产出 `vendor_boot_a_twrp.img` 与 `vbmeta_a_twrp.img`。

## 云编译使用方式

1. 打开本仓库的 **Actions** 页面。
2. 选择 **Build MT6765 Android 17 GKI 6.18 Images**（位于 `main` 分支）或对应设备工作流（如 `C4` 分支的 **Build KeenPlus C4 (GKI 6.18)**）。
3. 点击 **Run workflow** 并按需配置参数：
   - `device_branch`：目标设备分支（例如 `C4`）。
   - `build_twrp`：是否同时从源码编译 TWRP 并额外生成 `vendor_boot_a_twrp.img` + `vbmeta_a_twrp.img`（默认 `false`，仅构建纯净原厂 Recovery 版）。
   - `twrp_device_tree_url`：TWRP 设备树 `.git` 仓库地址（默认 `https://github.com/coolzyd9107/twrp_device_tree_keenplus_c4.git`，可自定义填写其它设备的 `.git` 地址）。
   - `release_tag`：可选填的 GitHub Release 标签（例如 `c4-r1`）。

## 适配新设备分支

1. 基于 `main` 创建新设备分支（例如 `git checkout -b <设备名> main`）。
2. 添加该设备的 `device.env`、`build.sh`、`dts/`、`drivers/`、`tools/` 以及指向 `coolzyd9107/android_common_kernel_6.18_for_mt6765/.github/workflows/build-kernel.yml@main` 的轻量调用工作流。
3. 保留 `LICENSE`、`COPYING`、`LICENSES/` 与 `NOTICE`，并按新增驱动情况同步补充协议说明。

## 开源协议

本仓库主体遵循与 Linux 内核及 AOSP Android Common Kernel 一致的 **GNU 通用公共许可证第 2 版（`GPL-2.0-only`）**；构建脚本、云编译工作流、AOSP 打包工具及部分双许可驱动分别按各文件头部的 SPDX 声明遵循对应开源协议（`Apache-2.0`、`MIT`、`BSD-3-Clause`、`BSD-2-Clause`、`0BSD`）。

- [`LICENSE`](LICENSE) — GNU General Public License v2.0 完整文本
- [`COPYING`](COPYING) — Linux 内核标准许可声明
- [`LICENSES/`](LICENSES) — 本仓库涉及的全部 SPDX 开源协议与例外条款全文
- [`NOTICE`](NOTICE) — 第三方版权归属与各组件开源协议明细
