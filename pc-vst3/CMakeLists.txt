cmake_minimum_required(VERSION 3.21)

if(APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS deployment version")
endif()

project(RemoteJSFX VERSION 0.6.4)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)

FetchContent_Declare(
    JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 8.0.15
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(JUCE)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
endif()

set(YSFX_PLUGIN OFF CACHE BOOL "" FORCE)
set(YSFX_GFX ON CACHE BOOL "" FORCE)
FetchContent_Declare(
    ysfx
    GIT_REPOSITORY https://github.com/jpcima/ysfx.git
    GIT_TAG master
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(ysfx)
file(COPY "${ysfx_SOURCE_DIR}/thirdparty/WDL/source/WDL/eel2/asm-nseel-x64-sse.asm"
     DESTINATION "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/WDL/source/WDL/eel2")
file(COPY "${ysfx_SOURCE_DIR}/sources/eel2-gas/sources/ref-hash-sha512.txt"
     DESTINATION "${CMAKE_CURRENT_SOURCE_DIR}/sources/eel2-gas/sources")

# WavPack pure lossless 32-bit float codec (static lib, no ASM/programs for clean cross-platform builds)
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
FetchContent_Declare(
    wavpack
    GIT_REPOSITORY https://github.com/dbry/WavPack.git
    GIT_TAG 5.7.0
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(wavpack)

# Opus ultra-low-delay codec (static lib, float API enabled)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_ENABLE_FLOAT_API ON CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
if(APPLE)
    # Safe for macOS Universal (arm64;x86_64) single-pass builds
    set(OPUS_DISABLE_INTRINSICS ON CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(
    opus
    GIT_REPOSITORY https://github.com/xiph/opus.git
    GIT_TAG v1.5.2
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(opus)

juce_add_plugin(RemoteJSFX
    COMPANY_NAME "RemoteJSFX"
    PLUGIN_MANUFACTURER_CODE Rjsf
    PLUGIN_CODE Rjs1
    FORMATS VST3
    PRODUCT_NAME "RemoteJSFX"
    IS_SYNTH FALSE
    NEEDS_MIDI_INPUT FALSE
    NEEDS_MIDI_OUTPUT FALSE
)

juce_generate_juce_header(RemoteJSFX)

target_sources(RemoteJSFX PRIVATE
    Source/PluginProcessor.cpp
    Source/PluginProcessor.h
    Source/PluginEditor.cpp
    Source/PluginEditor.h
    Source/MacUsbAoa.cpp
    Source/MacUsbAoa.h
)

target_include_directories(RemoteJSFX PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../protocol
    ${CMAKE_CURRENT_SOURCE_DIR}/../android/app/src/main/cpp
    ${wavpack_SOURCE_DIR}/include
    ${opus_SOURCE_DIR}/include
)

target_compile_definitions(RemoteJSFX PUBLIC
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0
    JUCE_MODAL_LOOPS_PER_MITTED=1
    JUCE_MODAL_LOOPS_PERMITTED=1
    RJFX_HAS_WAVPACK=1
    RJFX_HAS_OPUS=1
)

target_link_libraries(RemoteJSFX PRIVATE
    juce::juce_audio_utils
    juce::juce_dsp
    ysfx::ysfx
    wavpack
    opus
    juce::juce_recommended_config_flags
    juce::juce_recommended_lto_flags
    juce::juce_recommended_warning_flags
)

if(APPLE)
    target_link_libraries(RemoteJSFX PRIVATE
        "-framework IOKit"
        "-framework CoreFoundation"
    )
endif()
