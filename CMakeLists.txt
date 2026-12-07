cmake_minimum_required(VERSION 3.13)
project(arqDC C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_compile_options(-Wall -Wextra -Wno-unused-parameter)
# The SH-4's FPU gives the same bits on every host by rounding each operation once and working out the
# error exactly (src/sh4/sh4fpu.h): no fused multiply-adds, and nothing like -ffast-math.
add_compile_options(-ffp-contract=off)

# Arqulators, from the arqulators submodule (git submodule update --init): libretro.h and the libretro
# core's files and options, and retrorun, which runs any libretro core headless.
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/CMakeLists.txt)
	message(FATAL_ERROR "arqDC builds with the arqulators submodule: git submodule update --init")
endif()
set(ARQULATORS_TOOLS ON)
add_subdirectory(arqulators)

# The emulator
add_library(arq_dc STATIC src/dc.c)
target_include_directories(arq_dc PUBLIC src)
# The AICA's ARM is Arqulators' ARM core
target_link_libraries(arq_dc PUBLIC m arqulators-arm)
target_compile_options(arq_dc PRIVATE -O3)

# dcrun, the headless runner
add_executable(dcrun tools/dcrun.c)
target_link_libraries(dcrun arq_dc)

# The SH-4 alone: sh4test, from the manuals, and sh4sst, against the SingleStepTests set (tests/README.md
# says where it comes from). ctest runs sh4test, and sh4sst too when ARQ_DC_SST is the set's folder.
add_executable(sh4test tests/sh4test.c)
target_include_directories(sh4test PRIVATE src)
target_link_libraries(sh4test m)
target_compile_options(sh4test PRIVATE -Wno-unused-function)
add_executable(sh4sst tests/sh4sst.c)
target_include_directories(sh4sst PRIVATE src)
target_link_libraries(sh4sst m)
target_compile_options(sh4sst PRIVATE -Wno-unused-function)
# hollytest: Holly's interrupts, the SPG's timing and its registers
add_executable(hollytest tests/hollytest.c)
target_include_directories(hollytest PRIVATE src)
target_compile_options(hollytest PRIVATE -Wno-unused-function)
# coretest: the tile accelerator and the renderer, with hand-made scenes
add_executable(coretest tests/coretest.c)
target_include_directories(coretest PRIVATE src)
target_compile_options(coretest PRIVATE -Wno-unused-function)
# aicatest: the AICA's timers, interrupts and ARM
add_executable(aicatest tests/aicatest.c)
target_include_directories(aicatest PRIVATE src)
target_link_libraries(aicatest arqulators-arm)
target_compile_options(aicatest PRIVATE -Wno-unused-function)
# mapletest: the Maple DMA and a controller's replies
add_executable(mapletest tests/mapletest.c)
target_include_directories(mapletest PRIVATE src)
target_compile_options(mapletest PRIVATE -Wno-unused-function)
enable_testing()
add_test(NAME sh4test COMMAND sh4test)
add_test(NAME hollytest COMMAND hollytest)
add_test(NAME coretest COMMAND coretest)
add_test(NAME aicatest COMMAND aicatest)
add_test(NAME mapletest COMMAND mapletest)
set(ARQ_DC_SST "" CACHE PATH "The SingleStepTests SH-4 set's folder, for ctest")
if(ARQ_DC_SST)
	add_test(NAME sh4sst COMMAND sh4sst -q ${ARQ_DC_SST})
endif()
# fscatest: FSCA against a console's table of sines, when ARQ_DC_FSCA is that file (tests/README.md).
add_executable(fscatest tests/fscatest.c)
target_include_directories(fscatest PRIVATE src)
set(ARQ_DC_FSCA "" CACHE FILEPATH "A console's FSCA table (fsca-table.bin), for ctest")
if(ARQ_DC_FSCA)
	add_test(NAME fscatest COMMAND fscatest ${ARQ_DC_FSCA})
endif()

# The libretro core, with Arqulators' libretro pieces
add_library(arq_dc_libretro SHARED libretro/libretro.c)
target_link_libraries(arq_dc_libretro arq_dc arqulators-libretro)
set_target_properties(arq_dc_libretro PROPERTIES PREFIX "" C_VISIBILITY_PRESET hidden)
target_link_options(arq_dc_libretro PRIVATE -Wl,--version-script=${ARQULATORS_LINK_SCRIPT} -Wl,--no-undefined)
