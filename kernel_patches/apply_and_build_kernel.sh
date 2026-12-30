#!/usr/bin/env bash
# Reproducibly apply rk3506-edge-lpos kernel config & portable DTS patches onto Rockchip RK3506 Linux 6.1 SDK
# Usage:
#   apply_and_build_kernel.sh [SDK_KERNEL_DIR] [--apply-only]
set -euo pipefail

SDK_KERNEL="${RK3506_KERNEL_DIR:-${RK3506_SDK_DIR:-/path/to/rk3506_linux6.1_sdk}/kernel}"
APPLY_ONLY=0

for arg in "$@"; do
    case "$arg" in
        --apply-only) APPLY_ONLY=1 ;;
        *)            SDK_KERNEL="$arg" ;;
    esac
done

PATCH_DIR="$(cd "$(dirname "$0")" && pwd)"
DTS_DIR="$SDK_KERNEL/arch/arm/boot/dts"
ARCH=arm
CROSS_COMPILE="${CROSS_COMPILE:-arm-none-linux-gnueabihf-}"

if [[ ! -d "$DTS_DIR" ]]; then
    echo "ERROR: Invalid SDK_KERNEL DTS directory: $DTS_DIR" >&2
    exit 1
fi

echo "=== [1/3] Applying portable DTS patches (headless low-power, Energy Model, M0 32kHz TIMER3/4, 15s PMU failsafe) ==="
for p in rk3506g-evm-nand-v10.dts.patch rk3506g-evm-nand-amp-v10.dts.patch rk3506g-evm-nand-amp.dtsi.patch; do
    pf="$PATCH_DIR/$p"
    if [[ ! -f "$pf" ]]; then
        echo "ERROR: Missing patch file: $pf" >&2
        exit 1
    fi
    if patch -d "$DTS_DIR" -p1 --dry-run --reverse --force --fuzz=0 -i "$pf" >/dev/null 2>&1; then
        echo "  [OK] already applied: $p"
    elif patch -d "$DTS_DIR" -p1 --dry-run --forward --force --fuzz=0 -i "$pf" >/dev/null 2>&1; then
        echo "  [APPLY] $p"
        patch -d "$DTS_DIR" -p1 --forward --force --fuzz=0 -i "$pf"
    else
        echo "ERROR: Patch conflict or missing target file for $p in $DTS_DIR!" >&2
        patch -d "$DTS_DIR" -p1 --dry-run --forward --force --fuzz=0 -i "$pf" || true
        exit 1
    fi
done

if [[ "$APPLY_ONLY" -eq 1 ]]; then
    echo "=== --apply-only complete (all 3 DTS patches verified/applied cleanly) ==="
    exit 0
fi

echo "=== [2/3] Merging kernel config fragment (SCHED_DEBUG/SCHEDSTATS/UCLAMP/ENERGY_MODEL/SCHEDUTIL/PM_DEBUG) ==="
"$SDK_KERNEL/scripts/kconfig/merge_config.sh" -m -O "$SDK_KERNEL" \
    "$SDK_KERNEL/.config" "$PATCH_DIR/lpos_kernel.config.fragment"
make -C "$SDK_KERNEL" ARCH="$ARCH" CROSS_COMPILE="$CROSS_COMPILE" olddefconfig < /dev/null

echo "=== [3/3] Building zImage + rk3506g-evm-nand-amp-v10.dtb ==="
make -C "$SDK_KERNEL" ARCH="$ARCH" CROSS_COMPILE="$CROSS_COMPILE" -j"$(nproc)" \
    zImage rk3506g-evm-nand-amp-v10.dtb < /dev/null

echo "Done. Pack zboot.img via SDK ./scripts/mkimg --dtb rk3506g-evm-nand-amp-v10.dtb and flash to /dev/mtd4."
