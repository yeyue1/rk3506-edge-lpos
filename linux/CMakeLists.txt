cmake_minimum_required(VERSION 3.16)
project(rk3506_edge_lpos VERSION 3.3.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

add_compile_options(-Wall -Wextra -Werror -Wshadow -Wformat=2 -O2)
add_compile_definitions(_GNU_SOURCE)

set(LPOS_COMMON_INC "${CMAKE_CURRENT_SOURCE_DIR}/../common/include")

# ---------------------------------------------------------------------------
# Static Libraries
# ---------------------------------------------------------------------------
add_library(lpos_core STATIC
    libs/liblpos_core/src/lpos_core.c
    libs/liblpos_core/src/lpos_conf.c
)
target_include_directories(lpos_core PUBLIC
    "${LPOS_COMMON_INC}"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/liblpos_core/include"
)

add_library(lpos_tsdb STATIC
    libs/liblpos_tsdb/src/lpos_tsdb.c
)
target_include_directories(lpos_tsdb PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/liblpos_tsdb/include"
)
target_link_libraries(lpos_tsdb PUBLIC lpos_core)

add_library(lpos_hal STATIC
    libs/liblpos_hal/src/hal_sys.c
    libs/liblpos_hal/src/hal_m0.c
    libs/liblpos_hal/src/hal_sched.c
)
target_include_directories(lpos_hal PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/liblpos_hal/include"
)
target_link_libraries(lpos_hal PUBLIC lpos_core)

# ---------------------------------------------------------------------------
# Daemons & CLI
# ---------------------------------------------------------------------------
add_executable(lpos_powerd
    daemons/lpos_powerd/src/main.c
    daemons/lpos_powerd/src/state_machine.c
    daemons/lpos_powerd/src/wakelock_mgr.c
    daemons/lpos_powerd/src/thermal_gov.c
    daemons/lpos_powerd/src/m0_bridge.c
    daemons/lpos_powerd/src/job_scheduler.c
    daemons/lpos_powerd/src/dev_pm.c
    daemons/lpos_powerd/src/idle_poll.c
    daemons/lpos_powerd/src/conf_local.c
    daemons/lpos_powerd/src/idle_predict.c
)
target_include_directories(lpos_powerd PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/daemons/lpos_powerd/include"
)
target_link_libraries(lpos_powerd PRIVATE lpos_hal lpos_tsdb lpos_core)

add_executable(lpos_telemetryd
    daemons/lpos_telemetryd/src/main.c
    daemons/lpos_telemetryd/src/batterystats.c
    daemons/lpos_telemetryd/src/wakeup_diag.c
    daemons/lpos_telemetryd/src/blackbox.c
    daemons/lpos_telemetryd/src/telemetry_conf.c
    daemons/lpos_telemetryd/src/kernel_evidence.c
    daemons/lpos_telemetryd/src/power_guard.c
    daemons/lpos_telemetryd/src/cadence.c
)
target_include_directories(lpos_telemetryd PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/daemons/lpos_telemetryd/include"
)
target_link_libraries(lpos_telemetryd PRIVATE lpos_hal lpos_tsdb lpos_core)

add_executable(lpos-ctl
    cli/lpos_ctl/src/main.c
)
target_link_libraries(lpos-ctl PRIVATE lpos_core)

add_executable(lpos_bench
    tools/lpos_bench/src/main.c
)
target_link_libraries(lpos_bench PRIVATE lpos_hal lpos_core pthread m)

# ---------------------------------------------------------------------------
# Unit Tests (runnable on both x86_64 host via ctest and on-board ARMv7)
# ---------------------------------------------------------------------------
enable_testing()
add_executable(test_lpos_units
    tests/test_lpos_units.c
    daemons/lpos_powerd/src/state_machine.c
    daemons/lpos_powerd/src/wakelock_mgr.c
    daemons/lpos_powerd/src/job_scheduler.c
    daemons/lpos_powerd/src/dev_pm.c
    daemons/lpos_powerd/src/m0_bridge.c
    daemons/lpos_powerd/src/thermal_gov.c
    daemons/lpos_powerd/src/idle_poll.c
    daemons/lpos_powerd/src/conf_local.c
    daemons/lpos_powerd/src/idle_predict.c
    daemons/lpos_telemetryd/src/wakeup_diag.c
    daemons/lpos_telemetryd/src/blackbox.c
    daemons/lpos_telemetryd/src/telemetry_conf.c
    daemons/lpos_telemetryd/src/kernel_evidence.c
    daemons/lpos_telemetryd/src/power_guard.c
    daemons/lpos_telemetryd/src/cadence.c
    ../firmware/m0_sentinel/src/sensor_engine.c
)
target_compile_definitions(test_lpos_units PRIVATE LPOS_HOST_UNIT_TEST=1)
target_include_directories(test_lpos_units PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/daemons/lpos_powerd/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/daemons/lpos_telemetryd/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../firmware/m0_sentinel/include"
)
target_link_libraries(test_lpos_units PRIVATE lpos_hal lpos_tsdb lpos_core)
add_test(NAME lpos_unit_tests COMMAND test_lpos_units)
