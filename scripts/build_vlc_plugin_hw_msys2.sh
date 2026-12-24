#!/usr/bin/env bash
# build_vlc_plugin_hw_msys2.sh — Stage 2b: build the D3D11 zero-copy VLC plugin.
#
# Windows-only, VLC 4.x only. This is the battery-optimal path: NV12 opaque ->
# SDK GPU inference -> 10-bit RGBA BT.2020 PQ, with no GPU<->CPU round-trips.
# It supports all three tiers (quality, balanced, performance/grid). If you just
# want the portable CPU plugin, use scripts/build_vlc_plugin_msys2.sh instead.
#
# Run inside the *MSYS2 MINGW64* shell. First time only, install deps:
#   pacman -S --needed mingw-w64-x86_64-toolchain mingw-w64-x86_64-cmake \
#                      mingw-w64-x86_64-pkgconf
#
# Needs VLC 4.x dev headers + vlc-plugin.pc; point pkg-config at the nightly SDK:
#   export PKG_CONFIG_PATH="/c/path/to/vlc-4.0.0-dev/sdk/lib/pkgconfig"
#
# It also compiles VLC's in-tree D3D11 helpers (modules/video_chroma/
# d3d11_fmt.cpp + dxgi_fmt.c) straight into the plugin, so you need the VLC
# source tree AT THE SAME COMMIT as the libvlccore you link against. Otherwise
# the D3D11 picture ABI won't match.
#
# Usage:
#   ./scripts/build_vlc_plugin_hw_msys2.sh <sdr2hdr.dll> <inc_dir> <vlc_src_root>
#
# Example (MSYS2 paths; /c/ == C:\):
#   export PKG_CONFIG_PATH="/c/sdr2hdr_build/vlc4/vlc-4.0.0-dev/sdk/lib/pkgconfig"
#   ./scripts/build_vlc_plugin_hw_msys2.sh \
#       /c/proj/sdr2hdr_sdk/build/Release/sdr2hdr.dll \
#       /c/proj/sdr2hdr_sdk/inc \
#       /c/sdr2hdr_build/vlc-src
set -euo pipefail

if [ $# -lt 3 ]; then
    echo "usage: $0 <sdr2hdr.dll> <inc_dir> <vlc_src_root>" >&2
    exit 1
fi
SDK_DLL="$1"
SDK_INC="$2"
VLC_SRC="$3"

[ -f "$SDK_DLL" ] || { echo "SDK DLL not found: $SDK_DLL" >&2; exit 1; }
[ -f "$SDK_INC/sdr2hdr.h" ] || { echo "sdr2hdr.h not found under: $SDK_INC" >&2; exit 1; }
[ -f "$VLC_SRC/modules/video_chroma/d3d11_fmt.cpp" ] || {
    echo "VLC source not found (expected modules/video_chroma/d3d11_fmt.cpp under $VLC_SRC)." >&2
    echo "Pass the VLC 4.0 source tree checked out at the SAME commit as your libvlccore." >&2
    exit 1
}

here="$(cd "$(dirname "$0")/.." && pwd)"     # sdr2hdr_sdk/
builddir="$here/samples/vlc/build-hw"
mkdir -p "$builddir"
cd "$builddir"

# No import lib needed: the plugin loads sdr2hdr.dll at runtime (LoadLibrary),
# so it links libvlccore + d3d11/d3dcompiler only.
echo "==> Configuring D3D11 zero-copy VLC plugin (MinGW, VLC 4.x)..."
cmake .. -G "MinGW Makefiles" \
    -DCMAKE_BUILD_TYPE=Release \
    -DSDR2HDR_INC="$SDK_INC" \
    -DSDR2HDR_BUILD_D3D11_FILTER=ON \
    -DSDR2HDR_HW_ZEROCOPY=ON \
    -DSDR2HDR_VLC_SRC="$VLC_SRC"

echo "==> Building..."
cmake --build .

echo ""
echo "==> Built: $builddir/libsdr2hdr_hw_plugin.dll"
echo "    Deploy $(basename "$SDK_DLL") alongside it (or on PATH) so it loads at runtime."
echo "Next: assemble the portable app (scripts\\package_portable.ps1)."
