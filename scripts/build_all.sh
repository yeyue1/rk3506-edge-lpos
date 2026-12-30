#!/bin/bash
# rk3506-edge-lpos — Master Full-Stack Build & Unit Test Script (runs on rk3506-vm)
set -euo pipefail

REPO_ROOT="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}"
OUT_DIR="$REPO_ROOT/build_out"
mkdir -p "$OUT_DIR/arm"

echo "================================================================"
echo " [1/3] Building Cortex-M0 32KB On-Chip SRAM Sentinel Firmware"
echo "================================================================"
bash "$REPO_ROOT/firmware/m0_sentinel/build_m0_sentinel.sh" "$REPO_ROOT"

echo ""
echo "================================================================"
echo " [2/3] Building & Running Native x86_64 C Unit Tests (ctest)"
echo "================================================================"
NATIVE_BUILD="$OUT_DIR/build_native"
rm -rf "$NATIVE_BUILD"
cmake -S "$REPO_ROOT/linux" -B "$NATIVE_BUILD" -DCMAKE_BUILD_TYPE=Release
cmake --build "$NATIVE_BUILD" -j"$(nproc)"
ctest --test-dir "$NATIVE_BUILD" --output-on-failure --verbose

echo ""
echo "================================================================"
echo " [3/3] Cross-Compiling ARMv7-A Linux Binaries (RK3506 Buildroot)"
echo "================================================================"
ARM_BUILD="$OUT_DIR/build_arm"
rm -rf "$ARM_BUILD"
cmake -S "$REPO_ROOT/linux" -B "$ARM_BUILD" \
    -DCMAKE_TOOLCHAIN_FILE="$REPO_ROOT/linux/cmake/toolchain-rk3506.cmake" \
    -DCMAKE_BUILD_TYPE=Release
cmake --build "$ARM_BUILD" -j"$(nproc)"

cp "$ARM_BUILD/lpos_powerd"     "$OUT_DIR/arm/"
cp "$ARM_BUILD/lpos_telemetryd" "$OUT_DIR/arm/"
cp "$ARM_BUILD/lpos-ctl"        "$OUT_DIR/arm/"
cp "$ARM_BUILD/lpos_bench"      "$OUT_DIR/arm/"
cp "$ARM_BUILD/test_lpos_units" "$OUT_DIR/arm/"

echo ""
echo "=== Build Artifacts Summary ==="
file "$OUT_DIR/arm/lpos_powerd" "$OUT_DIR/arm/lpos_telemetryd" \
     "$OUT_DIR/arm/lpos-ctl" "$OUT_DIR/arm/test_lpos_units"
ls -lh "$OUT_DIR/amp_lpos_sram.img" "$OUT_DIR/arm/"
echo "=== ALL BUILDS & UNIT TESTS SUCCEEDED ==="
