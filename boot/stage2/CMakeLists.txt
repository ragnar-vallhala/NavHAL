# Stage-2, built from the root with -DBOOT_IMAGE=stage2.
#
# The output needs signing before a board will run it:
#   arm-none-eabi-objcopy -O binary build-stage2/boot/stage2/stage2 body.bin
#   ./build-sign/navhal_sign --partition stage2 --board nucleo_f401re --key k.sec --version 1 \
#        --in body.bin --out stage2.img
#   # flash stage2.img at 0x08010000 -- the header goes first
include(${CMAKE_CURRENT_SOURCE_DIR}/../common/pubkey.cmake)

add_executable(stage2 main.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../common/updater.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../common/verify_image.c)
target_include_directories(stage2 PRIVATE
  ${CMAKE_CURRENT_BINARY_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/../common
  ${CMAKE_CURRENT_SOURCE_DIR}/../stage1
  ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(stage2 PRIVATE
  -Wl,--start-group
    -Wl,--whole-archive hal -Wl,--no-whole-archive
    -lgcc
  -Wl,--end-group
)
