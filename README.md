# Android 17 GKI 6.18 Common Kernel Build Hub for MediaTek MT6765 / MT6762

> 面向 MediaTek MT6765 / MT6762 设备（Android 17 / GKI `6.18` `android17-6`）的多设备通用内核与云编译仓库。

## Repository Architecture / 分支结构

- **`main` branch (this branch)**: Intentionally contains **only** the shared reusable GitHub Actions cloud-build workflow ([`.github/workflows/build-kernel.yml`](.github/workflows/build-kernel.yml)), repository documentation, and open-source license files — **zero kernel source code**.
- **Per-device branches** (e.g., [`C4`](../../tree/C4)): Each supported MT6765 / MT6762 device maintains its complete, self-contained out-of-tree kernel module source tree, DTS, vendor overlay scripts, and a thin caller `.github/workflows/build-kernel.yml` that invokes the reusable workflow on `main`.

> **`main` 分支说明**：本分支仅保留通用的 GitHub Actions 云编译工作流（同时自动构建并 AVB 签名 `boot_a.img`、`vendor_boot_a.img` 和 `vbmeta_a.img`）、仓库文档与开源许可文件，不包含任何设备内核源代码；每台适配设备各自维护独立分支（如 `C4` 分支）。

## Supported Devices / 已适配设备

| Device / 设备 | SoC | Branch / 分支 | GKI KMI Target | Status / 状态 |
| :--- | :--- | :--- | :--- | :--- |
| **KeenPlus C4** | MediaTek MT6762 / MT6765 (Helio P22) | [`C4`](../../tree/C4) | `6.18.39-android17-6` (`kg6`) | Active — Full GKI ABI aligned (`69/69` OOT modules), prebuilt GKI swappable |

See each device branch's `README.md` (e.g., [`C4/README.md`](../../blob/C4/README.md)) for full hardware support matrices, local build commands, GKI kernel swapping (`tools/wrap_prebuilt_gki.py`), and flashing instructions.

## Key Design Principles / 核心特性

1. **Pure Official GKI Kernel (`boot_a.img`)**: Uses unmodified official Google prebuilt GKI `Image` binaries fetched at build time from Android CI (`ci.android.com`), wrapped for MediaTek LK 32 MiB `boot` partition compatibility, with a vanilla `/init -> /system/bin/init` ramdisk (zero KernelSU/root binaries bundled in source).
2. **100% Out-of-Tree GKI-Aligned Modules (`vendor_boot_a.img`)**: All SoC & board drivers are built strictly out-of-tree and verified against a 5-pillar GKI compliance gate (exact KMI CRC match, strict `abi_symbollist.raw` allowlist, zero `CONFIG_MODULE_SIG_PROTECT` name collisions, zero `KSYM_FLAG_PROTECTED` exports, full `MODVERSIONS`), allowing users to swap in newer `6.18.x-android17-6` (`x >= 39`) prebuilt GKI kernels without rebuilding `vendor_boot_a.img`.
3. **One-Click Cloud Build & Release**: Every device branch calls `.github/workflows/build-kernel.yml@main` to build, verify, AVB-sign, and upload `boot_a.img`, `vendor_boot_a.img`, `vbmeta_a.img`, `SHA256SUMS.txt`, and `build-report.json`.

## Cloud Build Usage / 云编译使用方式

1. Open the repository's **Actions** tab.
2. Select **Build MT6765 Android 17 GKI 6.18 Images** (from `main`) or the device branch workflow (e.g., **Build KeenPlus C4 (GKI 6.18)** from `C4`).
3. Click **Run workflow**, enter `device_branch` (e.g., `C4`), and optionally provide a `release_tag` (e.g., `c4-r1`) to publish a GitHub Release automatically.

## Adding a New Device Branch / 添加新设备分支

1. Create a new branch from `main` (e.g., `git checkout -b <device_name> main`).
2. Add `device.env`, `build.sh`, `dts/`, `drivers/`, `tools/`, and a thin caller `.github/workflows/build-kernel.yml` referencing `coolzyd9107/android_common_kernel_6.18_for_mt6765/.github/workflows/build-kernel.yml@main`.
3. Keep `LICENSE`, `COPYING`, `LICENSES/`, and `NOTICE` intact and up to date with any added driver licenses.

## License / 开源协议

This repository is primarily licensed under the **GNU General Public License v2.0 (`GPL-2.0-only`)**, consistent with the Linux kernel and Android Common Kernel. Individual build scripts, GitHub Actions workflows, AOSP packaging utilities, and dual-licensed kernel drivers carry their respective SPDX license headers (including `Apache-2.0`, `MIT`, `BSD-3-Clause`, `BSD-2-Clause`, and `0BSD`).

- [`LICENSE`](LICENSE) — GNU General Public License v2.0 (canonical full text)
- [`COPYING`](COPYING) — Linux kernel licensing notice
- [`LICENSES/`](LICENSES) — Full texts for all SPDX licenses and exceptions used in this repository (`GPL-2.0`, `Apache-2.0`, `MIT`, `BSD-3-Clause`, `BSD-2-Clause`, `0BSD`, `Linux-syscall-note`, `GCC-exception-2.0`)
- [`NOTICE`](NOTICE) — Third-party attributions and per-component license breakdown
