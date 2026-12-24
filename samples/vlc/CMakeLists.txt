cmake_minimum_required(VERSION 3.16)
project(sdr2hdr_vlc_plugin LANGUAGES C CXX)

# Build the VLC video-filter plugin that wires the SDR2HDR SDK into VLC.
#
#   cmake -S . -B build -DSDR2HDR_SDK_DIR=/path/to/sdr2hdr_sdk/install
#   cmake --build build
#
# Requires a VLC 4.x vlc-plugin.pc (from a VLC 4.0 SDK/nightly; set
# PKG_CONFIG_PATH to its sdk/lib/pkgconfig) and the built SDK.

find_package(PkgConfig REQUIRED)
pkg_check_modules(VLCPLUGIN REQUIRED vlc-plugin)

# Locate the SDK (headers + import lib). Point SDR2HDR_SDK_DIR at the SDK
# install prefix, or at the source tree + build dir.
set(SDR2HDR_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." CACHE PATH "SDR2HDR SDK root")
find_path(SDR2HDR_INC sdr2hdr.h
    HINTS ${SDR2HDR_SDK_DIR}/inc ${SDR2HDR_SDK_DIR}/include)

if(NOT SDR2HDR_INC)
    message(FATAL_ERROR "Could not find sdr2hdr.h. Set -DSDR2HDR_SDK_DIR=<path>.")
endif()

# The plugin targets the VLC 4.x module API (sdr2hdr.dll is loaded at runtime).
set(_vlc_src sdr2hdr_vlc_filter_vlc4.c)
message(STATUS "SDR2HDR VLC plugin: targeting VLC 4.x (${_vlc_src})")

add_library(sdr2hdr_plugin MODULE ${_vlc_src})

# VLC requires the module name to be defined at compile time.
target_compile_definitions(sdr2hdr_plugin PRIVATE
    MODULE_STRING="sdr2hdr"
    __PLUGIN__)

target_include_directories(sdr2hdr_plugin PRIVATE
    ${VLCPLUGIN_INCLUDE_DIRS}
    ${SDR2HDR_INC})
# VLC's vlc-plugin.pc carries required defines (e.g. -DVLC_DYNAMIC_PLUGIN,
# -D_FILE_OFFSET_BITS=64) in CFLAGS_OTHER. Without VLC_DYNAMIC_PLUGIN the module
# entry symbols (vlc_module_name, vlc_entry_*) are never emitted and linking fails.
target_compile_options(sdr2hdr_plugin PRIVATE ${VLCPLUGIN_CFLAGS_OTHER})
# The VLC 4.x filter loads sdr2hdr.dll at runtime (VLC's loader searches System32
# only), so it links against libvlccore alone.
target_link_libraries(sdr2hdr_plugin PRIVATE ${VLCPLUGIN_LIBRARIES})
target_link_directories(sdr2hdr_plugin PRIVATE ${VLCPLUGIN_LIBRARY_DIRS})

# VLC discovers plugins named lib<module>_plugin.<ext>.
set_target_properties(sdr2hdr_plugin PROPERTIES
    PREFIX "lib"
    OUTPUT_NAME "sdr2hdr_plugin")

# Resolve VLC's plugins dir once (used by the install rules below).
execute_process(
    COMMAND ${PKG_CONFIG_EXECUTABLE} --variable=pluginsdir vlc-plugin
    OUTPUT_VARIABLE VLC_PLUGINS_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)
if(VLC_PLUGINS_DIR)
    install(TARGETS sdr2hdr_plugin LIBRARY DESTINATION ${VLC_PLUGINS_DIR}/video_filter)
endif()

# --- Optional: D3D11 zero-copy GPU filter (Windows + VLC 4.x only) ----------
# The battery-optimised path: NV12 opaque -> SDK GPU inference -> RGBA BT.2020
# PQ, no system-memory round-trips. Requires a VLC 4.0 build tree (for the D3D11
# picture glue in d3d11_filters_glue.h) and links d3d11 + d3dcompiler.
option(SDR2HDR_BUILD_D3D11_FILTER "Build the D3D11 zero-copy GPU filter (Windows/VLC4)" OFF)
if(SDR2HDR_BUILD_D3D11_FILTER AND WIN32)
    add_library(sdr2hdr_plugin_hw MODULE sdr2hdr_vlc_d3d11.c d3d11_filters_glue.c)
    target_compile_definitions(sdr2hdr_plugin_hw PRIVATE MODULE_STRING="sdr2hdr_hw" __PLUGIN__)
    target_include_directories(sdr2hdr_plugin_hw PRIVATE ${VLCPLUGIN_INCLUDE_DIRS} ${SDR2HDR_INC})
    target_compile_options(sdr2hdr_plugin_hw PRIVATE ${VLCPLUGIN_CFLAGS_OTHER})
    target_link_libraries(sdr2hdr_plugin_hw PRIVATE ${VLCPLUGIN_LIBRARIES} d3d11 d3dcompiler)
    target_link_directories(sdr2hdr_plugin_hw PRIVATE ${VLCPLUGIN_LIBRARY_DIRS})
    set_target_properties(sdr2hdr_plugin_hw PROPERTIES PREFIX "lib" OUTPUT_NAME "sdr2hdr_hw_plugin")

    # True zero-copy opaque output (no GPU->CPU readback, no CPU P010 pack, no
    # re-upload -- the battery-optimal path). It renders straight into opaque
    # 10-bit R10G10B10A2 D3D11 pictures allocated with VLC's own D3D11_AllocPicture.
    # Rather than build all of VLC, we compile VLC's tiny D3D11 "common" helpers
    # (modules/video_chroma/d3d11_fmt.cpp + dxgi_fmt.c) straight into the plugin.
    # These MUST come from the *same commit* as the VLC you link against (public
    # headers + libvlccore), or the ABI won't match. Enable with:
    #   -DSDR2HDR_HW_ZEROCOPY=ON -DSDR2HDR_VLC_SRC=<vlc source root @ matching commit>
    option(SDR2HDR_HW_ZEROCOPY "Zero-copy opaque D3D11 output (compiles VLC d3d11 common in)" OFF)
    if(SDR2HDR_HW_ZEROCOPY)
        if(NOT SDR2HDR_VLC_SRC)
            message(FATAL_ERROR "SDR2HDR_HW_ZEROCOPY needs -DSDR2HDR_VLC_SRC=<vlc source root> (matching the linked VLC commit).")
        endif()
        set(_vc "${SDR2HDR_VLC_SRC}/modules/video_chroma")
        if(NOT EXISTS "${_vc}/d3d11_fmt.cpp")
            message(FATAL_ERROR "d3d11_fmt.cpp not found under ${_vc}; check SDR2HDR_VLC_SRC.")
        endif()
        target_sources(sdr2hdr_plugin_hw PRIVATE "${_vc}/d3d11_fmt.cpp" "${_vc}/dxgi_fmt.c")
        # VLC's sources are normally built with a generated config.h. Compiled
        # standalone we supply the couple of defines they rely on: 'restrict' is a
        # C keyword VLC uses in headers (map it for the C++ TU), and its wide-char
        # TEXT()/swscanf paths need UNICODE.
        target_compile_definitions(sdr2hdr_plugin_hw PRIVATE
            SDR2HDR_HW_ZEROCOPY restrict=__restrict UNICODE _UNICODE)
        # Private d3d11 headers from the source; public VLC headers come from the SDK.
        target_include_directories(sdr2hdr_plugin_hw PRIVATE "${_vc}")
        target_link_libraries(sdr2hdr_plugin_hw PRIVATE dxgi dxguid wbemuuid uuid ole32 oleaut32)
    endif()

    if(VLC_PLUGINS_DIR)
        install(TARGETS sdr2hdr_plugin_hw LIBRARY DESTINATION ${VLC_PLUGINS_DIR}/video_filter)
    endif()
endif()
