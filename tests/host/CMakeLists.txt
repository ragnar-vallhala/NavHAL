# Standalone host-test build — uses the system gcc (no arm-none-eabi toolchain).
#
# Run from anywhere via:
#   cmake -B build-host -S tests/host
#   cmake --build build-host
#   ./build-host/tests_host
#
# The host build deliberately does NOT include the root NavHAL CMakeLists,
# because the root sets the embedded toolchain prefix and architecture flags.
# Instead, it picks targeted source files from the tree below and compiles
# them with the host compiler. NAVTEST_HOST switches the navtest output
# backend to stdout (see tests/host/host_backend.c).

cmake_minimum_required(VERSION 3.20)
project(navhal_host_tests C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

set(NAVHAL_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)

add_compile_options(-Wall -Wextra -Wno-unused-parameter -O0 -g)
add_compile_definitions(NAVTEST_HOST)

# Force-include the host capability stub into every TU, mirroring the root
# build's force-include of the Kconfig-generated navhal_target.h. This makes
# NAVHAL_CONFIG_DRV_* (and the deprecated NAVHAL_HAS_* aliases) ambient without
# relying on any per-target include path.
add_compile_options(-include ${CMAKE_CURRENT_SOURCE_DIR}/navhal_target.h)

enable_testing()

# -------------------------------------------------------------------------
# tests_host — pure-logic SIL suite (Cortex-M4 / STM32F4 headers).
# -------------------------------------------------------------------------
add_executable(tests_host
  main.c
  host_backend.c
  test_conversion.c
  test_crc_sw.c
  test_freestanding.c
  test_gpio_encoding.c
  test_hal_status.c
  test_boot_sniffer.c
  test_boot_crypto.c
  test_boot_updater.c
  test_usb_cdc_str.c

  ${NAVHAL_ROOT}/tests/navtest_state.c

  # source under test — pure-logic only (no register access)
  ${NAVHAL_ROOT}/src/utils/conversion.c
  # CRC: shared public layer (validate + dispatch) + the STM32 software backend
  # that defines _hal_crc_ops. Both are needed now the public hal_crc_* symbols
  # live in the common layer rather than the vendor driver.
  ${NAVHAL_ROOT}/src/common/hal_crc.c
  ${NAVHAL_ROOT}/src/vendor/stm32/crc/crc.c
  # Boot watcher: portable by construction -- no register access, and the only
  # hardware it touches is the reset, which the suite stubs out.
  ${NAVHAL_ROOT}/src/common/hal_boot.c
  # The loader's frame server, with flash, verifier and reset stubbed under it.
  ${NAVHAL_ROOT}/boot/common/updater.c
  # All three Ed25519 backends at once: the corpus has to run against each, and
  # only one of them can wear the hal_boot_crypto symbols per build.
  # the image digest and its entry point, which the suite checks against FIPS
  ${NAVHAL_ROOT}/src/utils/crypto/boot_hash.c
  ${NAVHAL_ROOT}/src/utils/crypto/sha256/sha256.c
  ${NAVHAL_ROOT}/src/utils/crypto/monocypher/monocypher.c
  ${NAVHAL_ROOT}/src/utils/crypto/monocypher/monocypher-ed25519.c
  ${NAVHAL_ROOT}/src/utils/crypto/tweetnacl/tweetnacl.c
  ${NAVHAL_ROOT}/src/utils/crypto/compact25519/compact_ed25519.c
  ${NAVHAL_ROOT}/src/utils/crypto/compact25519/compact_wipe.c
  ${NAVHAL_ROOT}/src/utils/crypto/compact25519/c25519/ed25519.c
  ${NAVHAL_ROOT}/src/utils/crypto/compact25519/c25519/edsign.c
  ${NAVHAL_ROOT}/src/utils/crypto/compact25519/c25519/f25519.c
  ${NAVHAL_ROOT}/src/utils/crypto/compact25519/c25519/fprime.c
  ${NAVHAL_ROOT}/src/utils/crypto/compact25519/c25519/sha512.c
)
target_compile_definitions(tests_host PRIVATE
  BOOT_VECTORS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/vectors/ed25519_check")
# TweetNaCl's modL does `carry << 8` with a negative carry (tweetnacl.c:702), which
# is undefined behaviour in C and benign on two's-complement hardware. It is an
# upstream finding, not ours, and this tree carries the file verbatim -- the backend
# is selectable precisely so the vendored sources stay comparable with upstream. So
# the one check is switched off for the one file instead of patching the crypto or
# dropping a backend from the suite, which would cost the comparison the host test
# exists to make. shift-base only: shift-exponent still applies.
set_source_files_properties(
  ${NAVHAL_ROOT}/src/utils/crypto/tweetnacl/tweetnacl.c
  PROPERTIES COMPILE_OPTIONS "-fno-sanitize=shift-base")

# updater.h refuses to compile unless the KV store sits below the stage-2
# partition, so the two translation units that include it are told it does.
set_source_files_properties(
  ${NAVHAL_ROOT}/boot/common/updater.c test_boot_updater.c
  PROPERTIES COMPILE_DEFINITIONS
  "NAVHAL_CONFIG_FLASH_KV_PRIMARY_SECTOR=2;NAVHAL_CONFIG_FLASH_KV_SECONDARY_SECTOR=3")

target_include_directories(tests_host PRIVATE
  ${NAVHAL_ROOT}/boot/common
  ${NAVHAL_ROOT}/src/utils/crypto/sha256
  ${NAVHAL_ROOT}/src/utils/crypto/monocypher
  ${NAVHAL_ROOT}/src/utils/crypto/tweetnacl
  ${NAVHAL_ROOT}/src/utils/crypto/compact25519
  ${NAVHAL_ROOT}/include
  ${NAVHAL_ROOT}/include/port/cortex-m4
  ${NAVHAL_ROOT}/src/vendor/stm32/family/stm32f4/include
)
add_test(NAME tests_host COMMAND tests_host)

# -------------------------------------------------------------------------
# tests_host_drivers — deep SIL suite that runs the *real* STM32F7 drivers
# against a simulated MMIO backing store (host_mmio.c). Catches register/
# control-flow bugs the pure-logic suite can't. Cortex-M7 / STM32F7 headers.
# -------------------------------------------------------------------------
add_executable(tests_host_drivers
  main_drivers.c
  host_backend.c
  host_mmio.c
  host_stubs.c
  test_gpio_driver.c
  test_uart_driver.c
  test_i2c_driver.c
  test_spi_driver.c
  test_clock_driver.c
  test_flash_driver.c
  test_flash_powerfail.c
  test_mpu.c
  test_adc_driver.c

  ${NAVHAL_ROOT}/tests/navtest_state.c

  # Shared public layer. Every vendor file below now holds only static backend
  # functions plus its ops table, so all public hal_* symbols come from here.
  ${NAVHAL_ROOT}/src/common/hal_gpio.c
  ${NAVHAL_ROOT}/src/common/hal_flash.c
  ${NAVHAL_ROOT}/src/common/hal_boot_floor.c
  ${NAVHAL_ROOT}/src/common/hal_clock.c
  ${NAVHAL_ROOT}/src/common/hal_uart.c
  ${NAVHAL_ROOT}/src/common/hal_i2c.c
  ${NAVHAL_ROOT}/src/common/hal_spi.c
  ${NAVHAL_ROOT}/src/common/hal_adc.c

  # real driver sources under test
  ${NAVHAL_ROOT}/src/vendor/stm32/gpio/gpio.c
  ${NAVHAL_ROOT}/src/vendor/stm32/clock/clock_f7.c
  ${NAVHAL_ROOT}/src/vendor/stm32/uart/uart_f7.c
  ${NAVHAL_ROOT}/src/vendor/stm32/i2c/i2c_f7.c
  ${NAVHAL_ROOT}/src/vendor/stm32/spi/spi_f7.c
  ${NAVHAL_ROOT}/src/vendor/stm32/flash/flash.c
  ${NAVHAL_ROOT}/src/vendor/stm32/adc/adc.c
  ${NAVHAL_ROOT}/src/arch/armv7e-m/mpu/mpu.c
  ${NAVHAL_ROOT}/src/utils/util.c
)
# The key/value store is built with its two flash primitives routed to the
# simulator in test_flash_powerfail.c, so a power cut can be injected anywhere.
set_source_files_properties(
  ${NAVHAL_ROOT}/src/vendor/stm32/flash/flash.c
  PROPERTIES COMPILE_DEFINITIONS "NAVHAL_HOST_FLASH_SIM")

target_include_directories(tests_host_drivers PRIVATE
  ${NAVHAL_ROOT}/include
  ${NAVHAL_ROOT}/include/port/cortex-m7
  ${NAVHAL_ROOT}/src/vendor/stm32/family/stm32f7/include
  ${CMAKE_CURRENT_SOURCE_DIR}
)
# The drivers cast 32-bit peripheral addresses to pointers; on a 64-bit host
# that's an int<->pointer width mismatch (the mmap places them in low memory,
# so the values are valid). Silence the expected host-only warnings.
target_compile_options(tests_host_drivers PRIVATE
  -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast)
add_test(NAME tests_host_drivers COMMAND tests_host_drivers)
