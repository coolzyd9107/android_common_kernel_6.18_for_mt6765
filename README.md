# Android 17 GKI 6.18 Common Kernel Build Hub for MediaTek MT6765 / MT6762

**English** | [简体中文](README_zh.md)

A multi-device Android 17 GKI 6.18 (`android17-6`) out-of-tree kernel build and packaging hub for MediaTek MT6765 / MT6762 devices.

## Branch Architecture

- **`main` branch (this branch)**: Contains **only** the shared reusable GitHub Actions cloud-build workflow ([`.github/workflows/build-kernel.yml`](.github/workflows/build-kernel.yml)), repository documentation, and open-source license files — **zero kernel source code**.
- **Per-device branches** (e.g., [`C4`](../../tree/C4)): Each supported MT6765 / MT6762 device maintains its complete, self-contained out-of-tree kernel module source tree, Device Tree source, vendor overlay scripts, and a thin caller `.github/workflows/build-kernel.yml` that invokes the reusable workflow on `main`.

## Supported Devices

| Device | SoC | Branch | GKI KMI Target | Status |
| :--- | :--- | :--- | :--- | :--- |
| **KeenPlus C4** | MediaTek MT6762 / MT6765 (Helio P22) | [`C4`](../../tree/C4) | `6.18.39-android17-6` (`kg6`) | Active — Full GKI ABI aligned (`69/69` OOT modules), prebuilt GKI swappable |

Refer to each device branch's documentation (e.g., [`C4/README.md`](../../blob/C4/README.md)) for hardware support matrices, local build commands, prebuilt GKI kernel swapping (`tools/wrap_prebuilt_gki.py`), and flashing instructions.

## Key Design Principles

1. **Unmodified Official GKI Kernel (`boot_a.img`)**: Fetches unmodified official Google prebuilt GKI `Image` binaries from Android CI (`ci.android.com`) at build time, wrapped for MediaTek LK 32 MiB `boot` partition compatibility, with a vanilla `/init -> /system/bin/init` ramdisk (zero KernelSU or root binaries included in source).
2. **100% Out-of-Tree GKI-Aligned Modules (`vendor_boot_a.img`)**: All SoC and board drivers are compiled out-of-tree and enforced by a 5-pillar GKI compliance gate (exact KMI CRC match, strict `abi_symbollist.raw` allowlist, zero `CONFIG_MODULE_SIG_PROTECT` name collisions, zero `KSYM_FLAG_PROTECTED` exports, and full `MODVERSIONS`), allowing newer `6.18.x-android17-6` (`x >= 39`) prebuilt GKI kernels to be swapped in without rebuilding `vendor_boot_a.img`.
3. **Automated Cloud Build & Optional TWRP Source Integration**: Every device branch calls `.github/workflows/build-kernel.yml@main` to build, verify, AVB-sign, and upload clean TWRP-free `boot_a.img`, `vendor_boot_a.img`, `vbmeta_a.img`, `SHA256SUMS.txt`, and `build-report.json`. Optionally set `build_twrp: true` (defaulting to the device's TWRP device tree repo, or any custom `.git` URL via `twrp_device_tree_url`) to compile TWRP from source and additionally emit `vendor_boot_a_twrp.img` and `vbmeta_a_twrp.img`.

## Cloud Build Usage

1. Open the repository's **Actions** tab.
2. Select **Build MT6765 Android 17 GKI 6.18 Images** (from `main`) or the device workflow (e.g., **Build KeenPlus C4 (GKI 6.18)** from `C4`).
3. Click **Run workflow** and configure:
   - `device_branch`: Target device branch (e.g., `C4`).
   - `build_twrp`: Set `true` to also compile TWRP from source and output `vendor_boot_a_twrp.img` + `vbmeta_a_twrp.img` (default `false`: clean stock-recovery images only).
   - `twrp_device_tree_url`: TWRP device tree `.git` repository URL (defaults to `https://github.com/coolzyd9107/twrp_device_tree_keenplus_c4.git`; optional custom `.git` URL supported).
   - `release_tag`: Optional GitHub Release tag (e.g., `c4-r1`).

## Adding a New Device Branch

1. Create a new branch from `main` (e.g., `git checkout -b <device_name> main`).
2. Add `device.env`, `build.sh`, `dts/`, `drivers/`, `tools/`, and a thin caller `.github/workflows/build-kernel.yml` referencing `coolzyd9107/android_common_kernel_6.18_for_mt6765/.github/workflows/build-kernel.yml@main`.
3. Keep `LICENSE`, `COPYING`, `LICENSES/`, and `NOTICE` intact and updated for any additional third-party drivers.

## License

This repository is primarily licensed under the **GNU General Public License v2.0 (`GPL-2.0-only`)**, consistent with the Linux kernel and Android Common Kernel. Build scripts, GitHub Actions workflows, AOSP packaging tools, and dual-licensed drivers carry their respective SPDX license headers (`Apache-2.0`, `MIT`, `BSD-3-Clause`, `BSD-2-Clause`, and `0BSD`).

- [`LICENSE`](LICENSE) — GNU General Public License v2.0 (canonical full text)
- [`COPYING`](COPYING) — Linux kernel licensing notice
- [`LICENSES/`](LICENSES) — Full texts for all SPDX licenses and exceptions used in this repository
- [`NOTICE`](NOTICE) — Third-party attributions and per-component license breakdown
