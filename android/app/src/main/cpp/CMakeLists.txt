cmake_minimum_required(VERSION 3.22.1)
project("remotejsfx_dsp")

set(YSFX_PLUGIN OFF CACHE BOOL "" FORCE)
set(YSFX_GFX OFF CACHE BOOL "" FORCE)
add_subdirectory(thirdparty/ysfx)

add_library(remotejsfx_dsp SHARED
    dsp_server.cpp
)

target_include_directories(remotejsfx_dsp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../protocol
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/ysfx/include
)

find_library(log-lib log)

target_link_libraries(remotejsfx_dsp
    ysfx::ysfx
    ${log-lib}
)
