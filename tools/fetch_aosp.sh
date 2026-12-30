#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Fetch pinned AOSP kernel/common and slim prebuilt toolchains into $GKI_ROOT.
set -euo pipefail

GKI_ROOT="${1:?Usage: fetch_aosp.sh <GKI_ROOT> <device.env>}"
ENV_FILE="${2:?Usage: fetch_aosp.sh <GKI_ROOT> <device.env>}"
source "$ENV_FILE"
mkdir -p "$GKI_ROOT"

fetch_git() {
    local dest="$1" primary="$2" fallback="$3" rev="$4" mode="${5:-full}"
    shift 5 || true
    if [[ -d "$dest/.git" ]] && [[ "$(git -C "$dest" rev-parse HEAD 2>/dev/null || true)" == "$rev" ]]; then
        echo "cached $(basename "$dest") @ ${rev:0:12}"
        return 0
    fi
    rm -rf "$dest"
    mkdir -p "$dest"
    git -C "$dest" init -q
    git -C "$dest" config advice.detachedHead false
    if [[ "$mode" == "cone" ]]; then
        git -C "$dest" sparse-checkout init --cone
        git -C "$dest" sparse-checkout set "$@"
    elif [[ "$mode" == "no-cone" ]]; then
        git -C "$dest" sparse-checkout init --no-cone
        git -C "$dest" sparse-checkout set "$@"
    fi
    local ok=0
    for repo in "$primary" "$fallback"; do
        [[ -n "$repo" ]] || continue
        git -C "$dest" remote remove origin 2>/dev/null || true
        git -C "$dest" remote add origin "$repo"
        for attempt in 1 2 3; do
            if git -C "$dest" fetch --depth=1 --filter=blob:none origin "$rev"; then
                ok=1
                break 2
            fi
            echo "WARN: fetch $repo ($rev) attempt $attempt failed; retrying..." >&2
            sleep 10
        done
    done
    [[ "$ok" -eq 1 ]] || { echo "ERROR: failed to fetch $primary @ $rev" >&2; exit 1; }
    git -C "$dest" checkout --quiet --detach FETCH_HEAD
    echo "fetched $(basename "$dest") @ $(git -C "$dest" rev-parse --short=12 HEAD)"
}

fetch_git "$GKI_ROOT/common"     "https://android.googlesource.com/kernel/common"     "https://mirrors.tuna.tsinghua.edu.cn/git/AOSP/kernel/common"     "$KERNEL_COMMIT"     full

fetch_git "$GKI_ROOT/clang"     "https://android.googlesource.com/platform/prebuilts/clang/host/linux-x86"     "https://mirrors.tuna.tsinghua.edu.cn/git/AOSP/platform/prebuilts/clang/host/linux-x86"     "$CLANG_COMMIT"     no-cone     "/$CLANG_VERSION/bin/clang"     "/$CLANG_VERSION/bin/clang++"     "/$CLANG_VERSION/bin/clang-22"     "/$CLANG_VERSION/bin/clang*-real"     "/$CLANG_VERSION/bin/lld"     "/$CLANG_VERSION/bin/ld.lld"     "/$CLANG_VERSION/bin/llvm-ar"     "/$CLANG_VERSION/bin/llvm-nm"     "/$CLANG_VERSION/bin/llvm-link"     "/$CLANG_VERSION/bin/llvm-dis"     "/$CLANG_VERSION/bin/llvm-cxxfilt"     "/$CLANG_VERSION/bin/llvm-obj*"     "/$CLANG_VERSION/bin/llvm-size"     "/$CLANG_VERSION/bin/llvm-strip"     "/$CLANG_VERSION/bin/llvm-read*"     "/$CLANG_VERSION/bin/llvm-ranlib"     "/$CLANG_VERSION/bin/llvm-addr2line"     "/$CLANG_VERSION/bin/llvm-symbolizer"     "/$CLANG_VERSION/lib/clang/22/include"     "/$CLANG_VERSION/lib/libLLVM*"     "/$CLANG_VERSION/lib/libclang*"     "/$CLANG_VERSION/lib/libc++*"     "/$CLANG_VERSION/lib/libxml*"     "/$CLANG_VERSION/lib/x86_64-unknown-linux-gnu/libc++*"

fetch_git "$GKI_ROOT/rust"     "https://android.googlesource.com/platform/prebuilts/rust-toolchain/linux-x86"     "https://mirrors.tuna.tsinghua.edu.cn/git/AOSP/platform/prebuilts/rust-toolchain/linux-x86"     "$RUST_COMMIT"     no-cone     "/$RUST_VERSION/bin/rustc"     "/$RUST_VERSION/bin/rustdoc"     "/$RUST_VERSION/bin/rustfmt"     "/$RUST_VERSION/lib/librustc_driver*"     "/$RUST_VERSION/lib/rustlib/src/"     "/$RUST_VERSION/lib/rustlib/x86_64-unknown-linux-gnu/lib/"     "/$RUST_VERSION/lib64"

fetch_git "$GKI_ROOT/ct"     "https://android.googlesource.com/platform/prebuilts/clang-tools"     "https://mirrors.tuna.tsinghua.edu.cn/git/AOSP/platform/prebuilts/clang-tools"     "$CLANG_TOOLS_COMMIT"     cone     "linux-x86/bin"
