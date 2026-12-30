#!/bin/bash
# Build rk3506-edge-lpos Cortex-M0 32KB On-Chip SRAM Sentinel Firmware -> amp_lpos_sram.img
set -euo pipefail

REPO_ROOT="${1:-$HOME/rk3506-edge-lpos}"
SDK="${RK3506_SDK_DIR:-/path/to/rk3506_linux6.1_sdk}"
MCU_DIR="$SDK/build-evm-nand-amp/hal/project/rk3506-mcu"
CC="$SDK/prebuilts/gcc/linux-x86/arm/gcc-arm-none-eabi-10-2020-q4-major-x86_64-linux/bin/arm-none-eabi-"
BACKUP="$HOME/rk3506_lp_backup/m0_orig"
OUT_DIR="$REPO_ROOT/build_out"

mkdir -p "$OUT_DIR" "$BACKUP"
cp -n "$MCU_DIR/GCC/gcc_bus_m0.ld" "$BACKUP/"
cp -n "$MCU_DIR/GCC/Makefile" "$BACKUP/"
cp -n "$MCU_DIR/src/hal_conf.h" "$BACKUP/"
cp -n "$MCU_DIR/src/main.c" "$BACKUP/"
cp -n "$MCU_DIR/src/test_demo.c" "$BACKUP/"

echo "=== [LPOS-M0] Configuring 32KB SRAM linker script (0x0000..0x8000, __StackTop=0x8000) ==="
cp "$BACKUP/gcc_bus_m0.ld" "$MCU_DIR/GCC/gcc_bus_m0.ld"
sed -i 's/LENGTH = 0x100000/LENGTH = 0x8000/' "$MCU_DIR/GCC/gcc_bus_m0.ld"
sed -i 's/__STACK_SIZE = 0x1000;/__STACK_SIZE = 0x600;/' "$MCU_DIR/GCC/gcc_bus_m0.ld"
python3 - "$MCU_DIR/GCC/gcc_bus_m0.ld" <<'PY'
import sys
p = sys.argv[1]
txt = open(p).read()
old = """        __StackLimit = .;
        PROVIDE(__StackTop = .);
        . += __STACK_SIZE;
        __stack = .;"""
new = """        __StackLimit = .;
        . += __STACK_SIZE;
        PROVIDE(__StackTop = .);
        __stack = .;"""
assert old in txt, "stack block not found"
open(p, "w").write(txt.replace(old, new, 1))
PY

echo "=== [LPOS-M0] Installing modular m0_sentinel sources & shared lpos_proto.h ==="
rm -f "$MCU_DIR/src/proto_codec.c" "$MCU_DIR/src/sensor_engine.c" "$MCU_DIR/src/wake_ctrl.c" \
      "$MCU_DIR/src/tickless_rtc.c" "$MCU_DIR/src/sentinel.h" "$MCU_DIR/src/lpos_proto.h"
cp "$REPO_ROOT/common/include/lpos_proto.h" "$MCU_DIR/src/"
cp "$REPO_ROOT/firmware/m0_sentinel/include/sentinel.h" "$MCU_DIR/src/"
cp "$REPO_ROOT/firmware/m0_sentinel/src/main.c" "$MCU_DIR/src/main.c"
cp "$REPO_ROOT/firmware/m0_sentinel/src/proto_codec.c" "$MCU_DIR/src/proto_codec.c"
cp "$REPO_ROOT/firmware/m0_sentinel/src/sensor_engine.c" "$MCU_DIR/src/sensor_engine.c"
cp "$REPO_ROOT/firmware/m0_sentinel/src/wake_ctrl.c" "$MCU_DIR/src/wake_ctrl.c"
cp "$REPO_ROOT/firmware/m0_sentinel/src/tickless_rtc.c" "$MCU_DIR/src/tickless_rtc.c"
cat > "$MCU_DIR/src/test_demo.c" <<'EOF'
/* Unused in rk3506-edge-lpos M0 sentinel build */
void test_demo(void) {}
EOF

cp "$BACKUP/hal_conf.h" "$MCU_DIR/src/hal_conf.h"
sed -i 's/^#define HAL_DBG_ON/\/\/ #define HAL_DBG_ON/' "$MCU_DIR/src/hal_conf.h"

cat > "$MCU_DIR/GCC/Makefile" <<'EOF'
PROJECT := RK3506
SOC := RK3506
CPU := -mcpu=cortex-m0
CFLAGS := -Os
LDFLAGS := --specs=nano.specs --specs=nosys.specs
LINKER_SCRIPT := gcc_bus_m0.ld
-include ../../../middleware/rpmsg-lite/rpmsg-lite.mk
include ../../common/GCC/Cortex-M.mk
EOF

echo "=== [LPOS-M0] Compiling Cortex-M0 Sentinel ELF/BIN ==="
cd "$MCU_DIR/GCC"
make CROSS_COMPILE="$CC" clean >/dev/null
make CROSS_COMPILE="$CC" -j"$(nproc)"
"${CC}size" TestDemo.elf
BIN_BYTES=$(stat -c%s TestDemo.bin)
echo "M0 binary size: ${BIN_BYTES} bytes (32KB SRAM budget: 32768 bytes)"
if [ "$BIN_BYTES" -gt 24576 ]; then
  echo "ERROR: M0 firmware exceeds 24KiB safety ceiling inside 32KiB SRAM!"
  exit 1
fi

echo "=== [LPOS-M0] Packing FIT amp_lpos_sram.img (load=0xfff84000 TCM SRAM) ==="
WORK="$OUT_DIR/amp_pack"
mkdir -p "$WORK"
cp TestDemo.bin "$WORK/mcu.bin"
cp TestDemo.elf "$OUT_DIR/m0_sentinel.elf"
cat > "$WORK/amp_lpos_sram.its" <<'EOF'
/dts-v1/;
/ {
	description = "rk3506-edge-lpos M0 32KB On-Chip SRAM Sentinel";
	#address-cells = <1>;

	images {
		mcu {
			description  = "mcu";
			data         = /incbin/("./mcu.bin");
			type         = "standalone";
			compression  = "none";
			arch         = "arm";
			load         = <0xfff84000>;
			udelay       = <100000>;
			hash {
				algo = "sha256";
			};
		};
	};

	configurations {
		default = "conf";
		conf {
			description = "rk3506-edge-lpos M0 SRAM";
			rollback-index = <0x0>;
			loadables = "mcu";
		};
	};
};
EOF

cd "$WORK"
MKIMG="$SDK/build-evm-nand-amp/rtos/bsp/rockchip/tools/mkimage"
[ -x "$MKIMG" ] || MKIMG="$SDK/build-evm-nand-amp/hal/tools/mkimage"
"$MKIMG" -f amp_lpos_sram.its -E -p 0xe00 "$OUT_DIR/amp_lpos_sram.img"
md5sum "$OUT_DIR/amp_lpos_sram.img"
ls -lh "$OUT_DIR/amp_lpos_sram.img"
echo "=== [LPOS-M0] BUILD COMPLETE ==="
