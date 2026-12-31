# Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
# SPDX-License-Identifier: GPL-2.0-or-later

cmake_minimum_required(VERSION 3.13)

project(ristretto VERSION 0.1.0 LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "CafeOS")
    message(FATAL_ERROR
        "Please configure with the devkitPro Wii U wrapper:\n"
        "  /opt/devkitpro/portlibs/wiiu/bin/powerpc-eabi-cmake -S . -B build")
endif()

add_executable(ristretto
    src/main.c
    src/host_log.c
    src/audio/audio_out.c
    src/audio/ax_mixer.c
    src/audio/dsp_hle.c
    src/audio/dsp_worker.c
    src/audio/zelda_mixer.c
    src/audio/wii_audio.c
    src/boot/boot.c
    src/boot/dol.c
    src/cpu/cpu_exec.c
    src/cpu/guest_clock.c
    src/cpu/ppc_decode.c
    src/cpu/ppc_interp.c
    src/cpu/ppc_xlate.c
    src/disc/aes.c
    src/disc/disc.c
    src/disc/disc_async.c
    src/gpu/gx2_bind.c
    src/gpu/gx2_shader.c
    src/gpu/gx_draw.c
    src/gpu/gx_efb.c
    src/gpu/gx_mem1.c
    src/gpu/gx_fifo.c
    src/gpu/gx_state.c
    src/gpu/gx_stream.c
    src/gpu/gx_submit.c
    src/gpu/gx_tev.c
    src/gpu/gpu_load.c
    src/gpu/gx_texture.c
    src/gpu/gx_peek.c
    src/gpu/gx_thread.c
    src/gpu/gx_vertex.c
    src/gpu/gx_xf.c
    src/gpu/gx_guest_sum.c
    src/gpu/gx_mesh.c
    src/gpu/gx_prim.c
    src/gpu/gx_transform.c
    src/gpu/gx_vs_bind.c
    src/gpu/gx_vs_gen.c
    src/gpu/presenter.c
    src/gpu/r700_emit.c
    src/gpu/shader_gen.c
    src/gpu/tev_shader_gen.c
    src/gpu/xfb_present.c
    src/input/controller.c
    src/input/ext_crypto.c
    src/input/gamepad.c
    src/input/motion_plus.c
    src/input/wii_remote.c
    src/input/wiimote.c
    src/ios/bluetooth.c
    src/ios/netkd.c
    src/ios/bt_link.c
    src/ios/es_formats.c
    src/ios/ios_ipc.c
    src/ios/region.c
    src/ios/mocha.c
    src/ios/stm.c
    src/mem/wii_dirty.c
    src/mem/wii_memory.c
    src/mem/wii_mmio.c
    src/mem/wii_cp.c
    src/mem/wii_pe.c
    src/mem/wii_exi.c
    src/mem/wii_si.c
    src/mem/wii_vi.c
    src/net/http_get.c
    src/ui/banner_archive.c
    src/ui/banner_layout.c
    src/ui/banner_sound.c
    src/ui/font.c
    src/ui/game_art.c
    src/ui/gx_writer.c
    src/ui/launcher.c
    src/ui/menu.c
    src/ui/menu_draw.c
    src/ui/picture.c
    src/ui/settings.c
    src/ui/sound_archive.c
    src/ui/wii_font.c
    src/ui/wii_look.c
)

option(RISTRETTO_DEBUG "Provide additional debug information and network logging" OFF)
if(RISTRETTO_DEBUG)
    target_sources(ristretto PRIVATE src/selftest.c)
    target_compile_definitions(ristretto PRIVATE RISTRETTO_DEBUG)
endif()

set(GENERATED_DIR ${CMAKE_BINARY_DIR}/generated)
add_custom_target(version
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_SOURCE_DIR} -DVERSION=${PROJECT_VERSION}
            -DOUTPUT=${GENERATED_DIR}/version.h -P ${CMAKE_SOURCE_DIR}/cmake/version.cmake
    BYPRODUCTS ${GENERATED_DIR}/version.h
    VERBATIM)
add_dependencies(ristretto version)

target_include_directories(ristretto PRIVATE src ${GENERATED_DIR})

set(RISTRETTO_EFB_SCALE 1 CACHE STRING "Internal render resolution (must be a multiple of 640x528)")
target_compile_definitions(ristretto PRIVATE GX_EFB_SCALE=${RISTRETTO_EFB_SCALE})

find_package(PkgConfig REQUIRED)
pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
pkg_check_modules(PNG REQUIRED IMPORTED_TARGET libpng)
target_link_libraries(ristretto PRIVATE PkgConfig::FREETYPE ${FREETYPE_STATIC_LIBRARIES} PkgConfig::PNG ${PNG_STATIC_LIBRARIES} wut)
# WHBGfx always asks for two scan buffers but I want three so our presentation can do that
foreach(call GX2CalcTVSize GX2SetTVBuffer GX2CalcDRCSize GX2SetDRCBuffer)
    target_link_options(ristretto PRIVATE -Wl,--wrap=${call})
endforeach()

wut_create_rpx(ristretto)

wut_create_wuhb(ristretto
    NAME      "Ristretto"
    SHORTNAME "Ristretto"
    AUTHOR    "PalindromicBreadLoaf"
    ICON      assets/icon.png
)
