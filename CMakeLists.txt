cmake_minimum_required(VERSION 3.13)
project(arqDC C)

# A Mac builds for the other kind of Mac too: the processor asked for, not this one's (one at a time)
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
	set(CMAKE_SYSTEM_PROCESSOR ${CMAKE_OSX_ARCHITECTURES})
endif()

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
add_library(arq_dc STATIC src/dc.c src/board/mie.c)
target_include_directories(arq_dc PUBLIC src arqulators/cpu/z80)
# The AICA's ARM is Arqulators' ARM core
find_package(Threads REQUIRED)
target_link_libraries(arq_dc PUBLIC m arqulators-arm Threads::Threads)
# (its own boot ROM's font is kept deflated)
target_link_libraries(arq_dc PRIVATE miniz)
target_include_directories(arq_dc PRIVATE arqulators/deps/libchdr/deps/miniz-3.1.1)
target_compile_options(arq_dc PRIVATE -O3)
# The SH-4 recompiler (src/jit), laid out as arqGBA's, with Arqulators' code generators. Hosts without a
# backend run the interpreter alone.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
	target_sources(arq_dc PRIVATE src/jit/jit.c src/jit/x64/backend.c)
	target_link_libraries(arq_dc PRIVATE arqulators-emit)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
	target_sources(arq_dc PRIVATE src/jit/jit.c src/jit/a64/backend.c)
	target_link_libraries(arq_dc PRIVATE arqulators-emit)
else()
	target_sources(arq_dc PRIVATE src/jit/nojit.c)
endif()

# Disc images: GD-ROM and CD images, with Arqulators' disc library, and the arcade's sets
add_library(arq_dc_disc STATIC arqulators/disc/gdimage.c src/board/romset.c src/board/gdrom.c)
target_include_directories(arq_dc_disc PUBLIC src)
target_link_libraries(arq_dc_disc PUBLIC arqulators-disc miniz Threads::Threads)
# (the arcade sets' zips are read with miniz)
target_include_directories(arq_dc_disc PRIVATE arqulators/deps/libchdr/deps/miniz-3.1.1 arqulators/cpu/z80)
target_compile_options(arq_dc_disc PRIVATE -O2)

# The GPU renderer (src/gpu), on Arqulators' gfx: Vulkan, or GL and GLES 3.0. Its shaders are compiled to
# SPIR-V, and to GLSL for GL, as it builds. gfx needs C++ for AMD's Vulkan Memory Allocator, so what links
# it links as C++.
option(ARQ_DC_GPU "Build the GPU renderer" ON)
set(ARQ_DC_LINKER_LANGUAGE C)
if(ARQ_DC_GPU)
	enable_language(CXX)
	arqulators_gfx()
	add_library(arq_dc_gpu STATIC src/gpu/gpu.c)
	find_package(Threads REQUIRED)
	target_link_libraries(arq_dc_gpu PUBLIC arq_dc arqulators-gfx Threads::Threads)
	target_compile_options(arq_dc_gpu PRIVATE -O2)
	target_compile_definitions(arq_dc_gpu PUBLIC ARQ_DC_GPU)
	arqulators_spirv(arq_dc_gpu src/gpu/shaders/pvr.vert src/gpu/shaders/volume.frag src/gpu/shaders/over.vert src/gpu/shaders/over.frag src/gpu/shaders/secondary.frag)
	# the same with the depth from the corners (pvr.glsl), for a GPU with 32-bit float depth and stencil
	arqulators_spirv(arq_dc_gpu src/gpu/shaders/pvr.vert src/gpu/shaders/volume.frag src/gpu/shaders/secondary.frag PREFIX linear_ DEFINES ARQ_DC_LINEAR_DEPTH)
	# pvr.frag for each kind of polygon gpu.c draws (its variantOf(): bit 0 textured, 1 bilinear, 2 fogged, 3-4
	# the texture's kind: 1 palette, 2 bump map), with both depths
	foreach(variant 0 1 3 4 5 7 9 11 13 15 17 19 21 23)
		math(EXPR textured "${variant} & 1")
		math(EXPR bilinear "(${variant} >> 1) & 1")
		math(EXPR fogged "(${variant} >> 2) & 1")
		math(EXPR kind "${variant} >> 3")
		set(defines V_TEXTURED=${textured} V_BILINEAR=${bilinear} V_FOG=${fogged} V_KIND=${kind})
		arqulators_spirv(arq_dc_gpu src/gpu/shaders/pvr.frag PREFIX v${variant}_ DEFINES ${defines})
		arqulators_spirv(arq_dc_gpu src/gpu/shaders/pvr.frag PREFIX linear_v${variant}_ DEFINES ARQ_DC_LINEAR_DEPTH ${defines})
		# and Fast shading's (gpu.c's gpuSetFastShading)
		arqulators_spirv(arq_dc_gpu src/gpu/shaders/pvr.frag PREFIX f${variant}_ DEFINES V_FAST=1 ${defines})
		arqulators_spirv(arq_dc_gpu src/gpu/shaders/pvr.frag PREFIX linear_f${variant}_ DEFINES ARQ_DC_LINEAR_DEPTH V_FAST=1 ${defines})
	endforeach()
	set(ARQ_DC_LINKER_LANGUAGE CXX)
endif()

# dcrun, the headless runner, and gdinfo, which shows what the drive reads from an image
add_executable(dcrun tools/dcrun.c)
target_link_libraries(dcrun arq_dc arq_dc_disc)
if(ARQ_DC_GPU)
	target_link_libraries(dcrun arq_dc_gpu)
endif()
set_target_properties(dcrun PROPERTIES LINKER_LANGUAGE ${ARQ_DC_LINKER_LANGUAGE})
add_executable(gdinfo tools/gdinfo.c)
target_link_libraries(gdinfo arq_dc_disc)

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
target_link_libraries(aicatest arqulators-arm m)
target_compile_options(aicatest PRIVATE -Wno-unused-function)
# flashtest: the flash's commands
add_executable(flashtest tests/flashtest.c)
target_include_directories(flashtest PRIVATE src)
target_compile_options(flashtest PRIVATE -Wno-unused-function)

# mapletest: the Maple DMA and a controller's replies
add_executable(mapletest tests/mapletest.c)
target_include_directories(mapletest PRIVATE src)
target_compile_options(mapletest PRIVATE -Wno-unused-function)
# gdromtest: the GD-ROM drive's registers and packet commands, with a made-up disc
add_executable(gdromtest tests/gdromtest.c)
target_include_directories(gdromtest PRIVATE src)
target_link_libraries(gdromtest m)
target_compile_options(gdromtest PRIVATE -Wno-unused-function)
# gdimagetest: the disc image reader, with a .gdi it writes in the build folder
add_executable(gdimagetest tests/gdimagetest.c)
target_link_libraries(gdimagetest arq_dc_disc)
# screentest: whether the frame buffer was written since a render, on the whole machine
add_executable(screentest tests/screentest.c)
target_link_libraries(screentest arq_dc)
# biostest: arqDC's own boot ROM and its font
add_executable(biostest tests/biostest.c)
target_link_libraries(biostest arq_dc arq_dc_disc)
add_executable(drawntest tests/drawntest.c)
target_link_libraries(drawntest arq_dc arq_dc_disc)
add_executable(elantest tests/elantest.c)
target_link_libraries(elantest arq_dc arq_dc_disc)
# gputest: the GPU renderer's textures (it takes src/gpu/gpu.c whole, with the shaders made for the library)
if(ARQ_DC_GPU)
	add_executable(gputest tests/gputest.c)
	add_dependencies(gputest arq_dc_gpu)
	target_include_directories(gputest PRIVATE src $<TARGET_PROPERTY:arq_dc_gpu,INCLUDE_DIRECTORIES>)
	target_link_libraries(gputest arq_dc_gpu arq_dc_disc)
	target_compile_options(gputest PRIVATE -Wno-unused-function)
	set_target_properties(gputest PROPERTIES LINKER_LANGUAGE ${ARQ_DC_LINKER_LANGUAGE})
endif()
# blockstest: the interpreter's blocks against the interpreter an instruction at a time, with random programs
# (it takes src/dc.c whole, to reach both ways of running it, so the core's other sources and not the library)
get_target_property(blockstest_sources arq_dc SOURCES)
list(REMOVE_ITEM blockstest_sources src/dc.c)
add_executable(blockstest tests/blockstest.c ${blockstest_sources})
target_include_directories(blockstest PRIVATE src arqulators/cpu/z80 arqulators/deps/libchdr/deps/miniz-3.1.1)
target_link_libraries(blockstest m arqulators-arm miniz Threads::Threads)
if(TARGET arqulators-emit)
	target_link_libraries(blockstest arqulators-emit)
endif()
target_compile_options(blockstest PRIVATE -O2 -Wno-unused-function)
# jittest: the recompilers against the interpreters, the same way
add_executable(jittest tests/jittest.c ${blockstest_sources})
target_include_directories(jittest PRIVATE src arqulators/cpu/z80 arqulators/deps/libchdr/deps/miniz-3.1.1)
target_link_libraries(jittest m arqulators-arm miniz Threads::Threads)
if(TARGET arqulators-emit)
	target_link_libraries(jittest arqulators-emit)
endif()
target_compile_definitions(jittest PRIVATE ARQ_DC_JIT_CHECK)
target_compile_options(jittest PRIVATE -O2 -Wno-unused-function)
enable_testing()
add_test(NAME blockstest COMMAND blockstest)
add_test(NAME jittest COMMAND jittest)
add_test(NAME sh4test COMMAND sh4test)
add_test(NAME hollytest COMMAND hollytest)
add_test(NAME screentest COMMAND screentest)
add_test(NAME coretest COMMAND coretest)
add_test(NAME aicatest COMMAND aicatest)
add_test(NAME mapletest COMMAND mapletest)
add_test(NAME flashtest COMMAND flashtest)
add_test(NAME gdromtest COMMAND gdromtest)
add_test(NAME biostest COMMAND biostest)
add_test(NAME drawntest COMMAND drawntest)
add_test(NAME elantest COMMAND elantest)
if(ARQ_DC_GPU)
	add_test(NAME gputest COMMAND gputest)
endif()
add_test(NAME gdimagetest COMMAND gdimagetest ${CMAKE_CURRENT_BINARY_DIR}/gdimagetest-disc)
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
add_library(arq_dc_libretro SHARED libretro/libretro.c libretro/controls.c libretro/vmu.c libretro/arcade.c)
target_link_libraries(arq_dc_libretro arq_dc arq_dc_disc arqulators-libretro)
if(ARQ_DC_GPU)
	target_link_libraries(arq_dc_libretro arq_dc_gpu)
endif()
set_target_properties(arq_dc_libretro PROPERTIES PREFIX "" C_VISIBILITY_PRESET hidden LINKER_LANGUAGE ${ARQ_DC_LINKER_LANGUAGE})
if(APPLE)
	# Apple's linker has no version script; it exports by name and refuses undefined names by itself
	target_link_options(arq_dc_libretro PRIVATE -Wl,-exported_symbol,_retro_*)
else()
	target_link_options(arq_dc_libretro PRIVATE -Wl,--version-script=${ARQULATORS_LINK_SCRIPT} -Wl,--no-undefined)
endif()

# arq_dc, the standalone app: Arqulators' (arqulators/app) with the core linked in, named by app.cmake
option(ARQ_DC_APP "Build arq_dc, the standalone SDL2 app" OFF)
if(ARQ_DC_APP)
	set(APP_LIBS arq_dc arq_dc_disc arqulators-libretro)
	if(ARQ_DC_GPU)
		list(APPEND APP_LIBS arq_dc_gpu)
	endif()
	arqulators_app(arq_dc-app DESCRIPTOR ${CMAKE_CURRENT_SOURCE_DIR}/app.cmake
		SOURCES libretro/libretro.c libretro/controls.c libretro/vmu.c libretro/arcade.c app/hooks.c arqulators/app/hooks/gdreader.c
		INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/libretro
		LIBS ${APP_LIBS} VULKAN_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/deps/vulkan/include)
	set_target_properties(arq_dc-app PROPERTIES LINKER_LANGUAGE ${ARQ_DC_LINKER_LANGUAGE})
endif()
