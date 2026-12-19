cmake_minimum_required(VERSION 3.22.1)
project("remotejsfx_dsp")

set(YSFX_PLUGIN OFF CACHE BOOL "" FORCE)
set(YSFX_GFX OFF CACHE BOOL "" FORCE)
add_subdirectory(thirdparty/ysfx)

# WavPack pure lossless 32-bit float codec (static lib)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(WAVPACK_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(WAVPACK_BUILD_COOLEDIT_PLUGIN OFF CACHE BOOL "" FORCE)
set(WAVPACK_BUILD_WINAMP_PLUGIN OFF CACHE BOOL "" FORCE)
set(WAVPACK_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(WAVPACK_ENABLE_ASM OFF CACHE BOOL "" FORCE)
set(WAVPACK_ENABLE_DSD OFF CACHE BOOL "" FORCE)
set(WAVPACK_ENABLE_LEGACY OFF CACHE BOOL "" FORCE)
set(WAVPACK_ENABLE_LIBCRYPTO OFF CACHE BOOL "" FORCE)
set(WAVPACK_INSTALL_PKGCONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(WAVPACK_INSTALL_CMAKE_MODULE OFF CACHE BOOL "" FORCE)
add_subdirectory(thirdparty/wavpack)

# Opus ultra-low-delay codec (static lib)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_ENABLE_FLOAT_API ON CACHE BOOL "" FORCE)
set(OPUS_DISABLE_INTRINSICS ON CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
add_subdirectory(thirdparty/opus)

add_library(remotejsfx_dsp SHARED
    dsp_server.cpp
)

target_compile_definitions(remotejsfx_dsp PRIVATE
    RJFX_HAS_WAVPACK=1
    RJFX_HAS_OPUS=1
)

target_include_directories(remotejsfx_dsp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../protocol
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/ysfx/include
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/wavpack/include
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/opus/include
)

find_library(log-lib log)

target_link_libraries(remotejsfx_dsp
    ysfx::ysfx
    wavpack
    opus
    ${log-lib}
)
