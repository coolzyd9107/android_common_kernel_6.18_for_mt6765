#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Prepare a KMI-identical kernel build directory ($GKI_ROOT/out) for out-of-tree modules.
set -euo pipefail

GKI_ROOT="${1:?Usage: prep_kdir.sh <GKI_ROOT> <device.env>}"
ENV_FILE="${2:?Usage: prep_kdir.sh <GKI_ROOT> <device.env>}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$ENV_FILE"

export ARCH=arm64
export LLVM=1
export KDIR="$GKI_ROOT/out"
export PATH="$GKI_ROOT/clang/$CLANG_VERSION/bin:$GKI_ROOT/rust/$RUST_VERSION/bin:$GKI_ROOT/ct/linux-x86/bin:$PATH"
export LIBCLANG_PATH="$GKI_ROOT/clang/$CLANG_VERSION/lib"
export KBUILD_GENDWARFKSYMS_STABLE=1
export PAHOLE="$(command -v pahole)"

cd "$GKI_ROOT"
echo "$GKI_IMAGE_SHA256  dist/Image" | sha256sum --quiet -c -
sed -n 's/^kernel_release=//p' dist/gki-info.txt > dist/kernel.release
release="$(cat dist/kernel.release)"
test -n "$release"

if [[ ! -s dist/config ]]; then
    common/scripts/extract-ikconfig dist/Image > dist/config
fi
mkdir -p "$KDIR" headers
tar xzf dist/kernel-headers.tar.gz -C headers --strip-components=1 kernel-headers/include/generated
cp dist/config "$KDIR/.config"
cp dist/abi_symbollist.raw "$KDIR/"

clang --version | head -n1
rustc --version
bindgen --version

make -C common O="$KDIR" KERNELRELEASE="$release" -j"$(nproc)" olddefconfig
# Host-environment probe symbols (userspace linker & host pahole version) do not affect
# kernel ABI/KMI or OOT module codegen; assert all remaining config entries match bit-for-bit.
HOST_PROBE_RE='^(# )?CONFIG_(CC_CAN_LINK|UAPI_HEADER_TEST|PAHOLE_VERSION)(=| )'
diff -u <(grep -Ev "$HOST_PROBE_RE" dist/config) <(grep -Ev "$HOST_PROBE_RE" "$KDIR/.config")
make -C common O="$KDIR" KERNELRELEASE="$release" -j"$(nproc)" modules_prepare

diff -u <(grep -Ev '^#define CONFIG_(CC_CAN_LINK|PAHOLE_VERSION) ' headers/include/generated/autoconf.h) \
        <(grep -Ev '^#define CONFIG_(CC_CAN_LINK|PAHOLE_VERSION) ' "$KDIR/include/generated/autoconf.h")
for h in utsrelease.h asm-offsets.h bounds.h; do
    diff -u "headers/include/generated/$h" "$KDIR/include/generated/$h"
done

cp dist/vmlinux.symvers "$KDIR/Module.symvers"
python3 "$SCRIPT_DIR/protected.py"
echo "KDIR prepared cleanly for $release"
