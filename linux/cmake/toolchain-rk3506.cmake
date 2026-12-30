# Cross-compilation toolchain for RK3506 (Cortex-A7, ARMv7-A hard-float, Buildroot 2024.02)
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR arm)

if(DEFINED ENV{LPOS_CROSS_PREFIX})
    set(CROSS_PREFIX "$ENV{LPOS_CROSS_PREFIX}")
else()
    set(CROSS_PREFIX "arm-buildroot-linux-gnueabihf-")
endif()

set(CMAKE_C_COMPILER "${CROSS_PREFIX}gcc")
set(CMAKE_AR "${CROSS_PREFIX}ar" CACHE FILEPATH "Archiver")
set(CMAKE_RANLIB "${CROSS_PREFIX}ranlib" CACHE FILEPATH "Ranlib")
set(CMAKE_STRIP "${CROSS_PREFIX}strip" CACHE FILEPATH "Strip")

set(CMAKE_C_FLAGS_INIT "-march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
