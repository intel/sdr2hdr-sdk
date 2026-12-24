cmake_minimum_required(VERSION 3.16)
project(sdr2hdr_sdk LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(MSVC)
    add_compile_options(/W4 /GS /sdl /analyze /Gy /guard:cf
        "$<$<CONFIG:Release>:/WX>"
        "$<$<CONFIG:Release>:/GL>")
    add_link_options(/DYNAMICBASE /NXCOMPAT /guard:cf /CETCOMPAT
        "$<$<CONFIG:Release>:/LTCG>")
endif()

# OpenVINO 2024+ (C++ runtime). Install the "OpenVINO Runtime" dev package and
# either source setupvars.sh or pass -DOpenVINO_DIR=/path/to/runtime/cmake .
find_package(OpenVINO REQUIRED)

# --- SDK shared library ----------------------------------------------------
add_library(sdr2hdr SHARED src/sdr2hdr.cpp)
target_include_directories(sdr2hdr PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/inc)
target_link_libraries(sdr2hdr PRIVATE openvino::runtime)
target_compile_definitions(sdr2hdr PRIVATE SDR2HDR_BUILD_DLL)
set_target_properties(sdr2hdr PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

# --- Optional D3D11 <-> OpenVINO zero-copy texture path (Windows) -----------
# Needs Khronos OpenCL C++ headers (CL/cl2.hpp) that the pip runtime omits.
option(SDR2HDR_ENABLE_D3D11 "Enable the D3D11 zero-copy texture path (needs OpenCL C++ headers)" OFF)
set(SDR2HDR_OPENCL_INCLUDE "" CACHE STRING "Semicolon-separated include dirs providing CL/cl2.hpp + CL/cl.h")
set(SDR2HDR_OPENCL_LIB "" CACHE FILEPATH "OpenCL import library (OpenCL.lib)")
if(SDR2HDR_ENABLE_D3D11)
    target_compile_definitions(sdr2hdr PRIVATE
        SDR2HDR_ENABLE_D3D11
        CL_TARGET_OPENCL_VERSION=300
        CL_HPP_TARGET_OPENCL_VERSION=300
        CL_HPP_MINIMUM_OPENCL_VERSION=120)
    if(SDR2HDR_OPENCL_INCLUDE)
        target_include_directories(sdr2hdr PRIVATE ${SDR2HDR_OPENCL_INCLUDE})
    endif()
    if(SDR2HDR_OPENCL_LIB)
        target_link_libraries(sdr2hdr PRIVATE ${SDR2HDR_OPENCL_LIB})
    endif()
    message(STATUS "SDR2HDR: D3D11 zero-copy texture path ENABLED")
endif()

# --- Samples ---------------------------------------------------------------
option(SDR2HDR_BUILD_SAMPLES "Build the C samples (minimal + CLI converter)" ON)
if(SDR2HDR_BUILD_SAMPLES)
    add_executable(sdr2hdr_minimal samples/minimal/example.c)
    target_link_libraries(sdr2hdr_minimal PRIVATE sdr2hdr)

    # Headless SDR→HDR10 file converter (pipes frames through ffmpeg).
    add_executable(sdr2hdr_convert samples/cli/sdr2hdr_convert.c)
    target_link_libraries(sdr2hdr_convert PRIVATE sdr2hdr)
endif()

install(TARGETS sdr2hdr
        RUNTIME DESTINATION bin
        LIBRARY DESTINATION lib
        ARCHIVE DESTINATION lib)
install(FILES inc/sdr2hdr.h DESTINATION inc)

# The VLC 4.0 plugin sample (samples/vlc) builds separately against VLC's plugin
# SDK — see samples/vlc/README.md and scripts/build_vlc_plugin_msys2.sh.
