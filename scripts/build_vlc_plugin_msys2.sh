#!/usr/bin/env bash
# build_vlc_plugin_msys2.sh — Stage 2a: build the CPU/sysmem VLC plugin (MinGW).
#
# This is the portable, works-everywhere plugin (quality + balanced tiers). For
# the Windows-only D3D11 zero-copy plugin (all tiers, battery-optimal) use
# scripts/build_vlc_plugin_hw_msys2.sh instead — see doc/BUILD_WINDOWS.md.
#
# Run inside the *MSYS2 MINGW64* shell. First time only, install deps:
#   pacman -S --needed mingw-w64-x86_64-toolchain mingw-w64-x86_64-cmake \
#                      mingw-w64-x86_64-pkgconf
#
# Needs VLC 4.x dev headers + vlc-plugin.pc (the MSYS2 mingw-w64-x86_64-vlc
# package is VLC 3.0.x). Use a VLC 4.0.0-dev win64 nightly and point pkg-config
# at it before running:
#   export PKG_CONFIG_PATH="/c/path/to/vlc-4.0.0-dev/sdk/lib/pkgconfig"
#
# Usage:
#   ./scripts/build_vlc_plugin_msys2.sh <sdr2hdr.dll> <inc_dir>
#
# Example (MSYS2 paths; /c/ == C:\):
#   ./scripts/build_vlc_plugin_msys2.sh \
#       /c/proj/sdr2hdr_sdk/build/Release/sdr2hdr.dll \
#       /c/proj/sdr2hdr_sdk/inc
set -euo pipefail

if [ $# -lt 2 ]; then
    echo "usage: $0 <sdr2hdr.dll> <inc_dir>" >&2
    exit 1
fi
SDK_DLL="$1"
SDK_INC="$2"

[ -f "$SDK_DLL" ] || { echo "SDK DLL not found: $SDK_DLL" >&2; exit 1; }
[ -f "$SDK_INC/sdr2hdr.h" ] || { echo "sdr2hdr.h not found under: $SDK_INC" >&2; exit 1; }

here="$(cd "$(dirname "$0")/.." && pwd)"     # sdr2hdr_sdk/
builddir="$here/samples/vlc/build"
mkdir -p "$builddir"
cd "$builddir"

# No import lib needed: the CPU filter loads sdr2hdr.dll at runtime (LoadLibrary),
# so it links libvlccore only. The DLL just has to be deployed with the plugin.
echo "==> Configuring VLC plugin (MinGW, VLC 4.x)..."
cmake .. -G "MinGW Makefiles" \
    -DCMAKE_BUILD_TYPE=Release \
    -DSDR2HDR_INC="$SDK_INC"

echo "==> Building..."
cmake --build .

echo ""
echo "==> Built: $builddir/libsdr2hdr_plugin.dll"
echo "    Deploy $(basename "$SDK_DLL") alongside it (or on PATH) so it loads at runtime."
echo "Next: assemble the portable app (scripts\\package_portable.ps1)."
