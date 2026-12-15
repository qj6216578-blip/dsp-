cmake_minimum_required(VERSION 3.22.1)
project(remotejsfx_dsp)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)
FetchContent_Declare(
    ysfx
    GIT_REPOSITORY https://github.com/jpcima/ysfx.git
    GIT_TAG master
)
set(YSFX_GFX OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(ysfx)

add_library(remotejsfx_dsp SHARED
    dsp_server.cpp
)

target_include_directories(remotejsfx_dsp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../protocol
)

target_link_libraries(remotejsfx_dsp PRIVATE
    ysfx::ysfx
    log
    android
)
