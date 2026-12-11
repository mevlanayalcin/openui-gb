cmake_minimum_required(VERSION 3.16)
project(openui_gb C)

# BURN THE CARTRIDGE -- OpenUI Lang 1.0 on a real DMG-01 cartridge.
#
# Targets:
#   openui_gb_bridge   C99 library: OpenUI Lang -> Link Cable packets
#   boot_test          peanut_gb boot / interaction test on rom/openui.gb
#   gb_e2e_test        headless end-to-end stream + PNG screenshot generator
#   rom                custom target that drives GBDK (only when present)
#
# rom/openui.gb is committed, so the host targets work without GBDK installed.

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(OPENUI_GB_STRICT "Turn compiler warnings into errors" OFF)

add_compile_options(-Wall -Wextra)
if(OPENUI_GB_STRICT AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-Werror)
endif()

set(ROM_DIR ${CMAKE_CURRENT_SOURCE_DIR}/rom)
set(ROM_IMAGE ${ROM_DIR}/openui.gb)

add_library(openui_gb_bridge STATIC
  bridge/openui_gb_compiler.c
)
target_include_directories(openui_gb_bridge PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/bridge
  ${ROM_DIR}/include
)

add_executable(boot_test tools/boot_test.c)
target_include_directories(boot_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/peanut_gb
  ${ROM_DIR}/include
  ${ROM_DIR}/src
)
target_link_libraries(boot_test PRIVATE openui_gb_bridge)

add_executable(gb_e2e_test tests/gb_e2e_test.c)
target_include_directories(gb_e2e_test PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/peanut_gb
  ${ROM_DIR}/include
  ${ROM_DIR}/src
)
target_link_libraries(gb_e2e_test PRIVATE openui_gb_bridge)

# The cartridge build itself is GBDK's; expose it as a custom target instead
# of teaching CMake a second toolchain for the SM83.
find_program(GBDK_LCC lcc
  HINTS ${CMAKE_CURRENT_SOURCE_DIR}/../tools/gbdk/bin
        $ENV{GBDK_HOME}/bin
  NO_DEFAULT_PATH
)
if(GBDK_LCC)
  add_custom_target(rom
    COMMAND ${CMAKE_MAKE_PROGRAM} -C ${ROM_DIR}
    BYPRODUCTS ${ROM_IMAGE}
    COMMENT "Building rom/openui.gb with GBDK"
    VERBATIM
  )
else()
  message(STATUS "GBDK lcc not found: 'rom' target disabled, using committed rom/openui.gb")
  add_custom_target(rom
    COMMAND ${CMAKE_COMMAND} -E echo "rom/openui.gb is committed; install GBDK to rebuild"
  )
endif()

add_custom_target(check
  COMMAND ${CMAKE_COMMAND} -E env python3
          ${CMAKE_CURRENT_SOURCE_DIR}/tools/verify_rom.py ${ROM_IMAGE}
  COMMAND $<TARGET_FILE:boot_test> ${ROM_IMAGE}
  DEPENDS boot_test
  COMMENT "Verifying cartridge header and booting the ROM"
  VERBATIM
)

add_custom_target(e2e
  COMMAND $<TARGET_FILE:gb_e2e_test> ${ROM_IMAGE}
  DEPENDS gb_e2e_test
  COMMENT "Streaming OpenUI pages into the emulated cartridge"
  VERBATIM
)

enable_testing()
add_test(NAME boot COMMAND boot_test ${ROM_IMAGE})
add_test(NAME e2e COMMAND gb_e2e_test ${ROM_IMAGE}
  ${CMAKE_CURRENT_SOURCE_DIR}/../artifacts)
