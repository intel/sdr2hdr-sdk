# build_sdk_msvc.ps1 — Stage 1: build the SDR2HDR SDK DLL with MSVC + OpenVINO.
#
#   .\scripts\build_sdk_msvc.ps1 -OpenVINODir "C:\openvino\runtime\cmake"
#
# Requires: Visual Studio 2019/2022 Build Tools + CMake on PATH, and an extracted
# OpenVINO Runtime archive.

param(
    [Parameter(Mandatory=$true)][string]$OpenVINODir,   # ...\runtime\cmake
    [string]$Config = "Release",
    # --- D3D11 zero-copy texture path (needed by the sdr2hdr_hw VLC plugin) -----
    # Enables SDR2HDR_ENABLE_D3D11. Needs the Khronos OpenCL C++ headers that the
    # pip OpenVINO runtime omits. On the dev box these were cloned from
    # KhronosGroup/OpenCL-CLHPP + KhronosGroup/OpenCL-Headers (see REQUIRED_ARTIFACTS.md).
    [switch]$EnableD3D11,
    [string[]]$OpenCLInclude = @(),  # e.g. "C:\src\OpenCL-CLHPP\include","C:\src\OpenCL-Headers"
    [string]$OpenCLLib = ""          # OpenCL.lib (import lib resolving clRelease* etc.)
)

$ErrorActionPreference = "Stop"
$root = (Resolve-Path "$PSScriptRoot\..").Path

if (-not (Test-Path (Join-Path $OpenVINODir "OpenVINOConfig.cmake"))) {
    throw "OpenVINOConfig.cmake not found under '$OpenVINODir'. Point -OpenVINODir at <openvino>\runtime\cmake."
}

$cmakeArgs = @("-S", $root, "-B", "$root\build", "-DOpenVINO_DIR=$OpenVINODir", "-DCMAKE_BUILD_TYPE=$Config")
if ($EnableD3D11) {
    if ($OpenCLInclude.Count -eq 0) {
        throw "-EnableD3D11 requires -OpenCLInclude <dirs holding CL\cl2.hpp and CL\cl.h>."
    }
    $cmakeArgs += "-DSDR2HDR_ENABLE_D3D11=ON"
    $cmakeArgs += "-DSDR2HDR_OPENCL_INCLUDE=$($OpenCLInclude -join ';')"
    if ($OpenCLLib) { $cmakeArgs += "-DSDR2HDR_OPENCL_LIB=$OpenCLLib" }
    Write-Host "==> D3D11 zero-copy path ENABLED (OpenCL include: $($OpenCLInclude -join '; '))"
}

Write-Host "==> Configuring SDK (MSVC, $Config)..."
cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }

Write-Host "==> Building SDK..."
cmake --build "$root\build" --config $Config
if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }

Write-Host "`n==> Built artifacts:"
Get-ChildItem -Recurse "$root\build" -Include sdr2hdr.dll, sdr2hdr.lib, sdr2hdr_minimal.exe, sdr2hdr_convert.exe -ErrorAction SilentlyContinue |
    ForEach-Object { Write-Host "   $($_.FullName)" }

Write-Host "`nNext: build the VLC plugin in MSYS2:"
Write-Host "   CPU/NPU sysmem filter : scripts\build_vlc_plugin_msys2.sh"
Write-Host "   D3D11 zero-copy filter: scripts\build_vlc_plugin_hw_msys2.sh (needs -EnableD3D11 above)"
