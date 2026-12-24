# package_portable.ps1 - Stage 3: assemble a shareable, portable VLC app.
#
# Copies the plugin, SDK + OpenVINO + TBB DLLs, and the model into a VLC portable
# folder, writes a run-hdr.bat launcher, and regenerates the VLC plugin cache.
#
#   .\scripts\package_portable.ps1 `
#       -VLCPortable "C:\VLC-portable" `
#       -OpenVINOBin "C:\openvino\runtime\bin\intel64\Release" `
#       -TBBBin      "C:\openvino\runtime\3rdparty\tbb\bin" `
#       -SdkDll      ".\build\Release\sdr2hdr.dll" `
#       -PluginDll   ".\samples\vlc\build\libsdr2hdr_plugin.dll" `
#       -Model       ".\models\balanced.onnx"
#
# For the D3D11 zero-copy plugin, pass the HW plugin and its module name:
#       -PluginDll ".\samples\vlc\build-hw\libsdr2hdr_hw_plugin.dll" -FilterModule sdr2hdr_hw

param(
    [Parameter(Mandatory=$true)][string]$VLCPortable,  # folder containing vlc.exe
    [Parameter(Mandatory=$true)][string]$OpenVINOBin,  # ...\runtime\bin\intel64\Release
    [Parameter(Mandatory=$true)][string]$TBBBin,       # ...\runtime\3rdparty\tbb\bin
    [Parameter(Mandatory=$true)][string]$SdkDll,       # built sdr2hdr.dll
    [Parameter(Mandatory=$true)][string]$PluginDll,    # built libsdr2hdr_plugin.dll
    [Parameter(Mandatory=$true)][string]$Model,        # .onnx model
    [string]$VCRuntimeDir = "$env:SystemRoot\System32", # source of MSVCP140/VCRUNTIME140(_1).dll
    [string]$FilterModule = "sdr2hdr"                  # VLC module name: sdr2hdr (CPU) or sdr2hdr_hw (D3D11 zero-copy)
)

$ErrorActionPreference = "Stop"

$required = @($VLCPortable,$OpenVINOBin,$TBBBin,$SdkDll,$PluginDll,$Model)
foreach ($p in $required) {
    if (-not (Test-Path $p)) { throw "Path not found: $p" }
}
if (-not (Test-Path (Join-Path $VLCPortable "vlc.exe"))) {
    throw "'$VLCPortable' does not contain vlc.exe - point -VLCPortable at an extracted VLC portable build."
}

# 1. Plugin -> VLC plugins\video_filter\
$pluginDst = Join-Path $VLCPortable "plugins\video_filter"
New-Item -ItemType Directory -Force $pluginDst | Out-Null
Copy-Item $PluginDll $pluginDst -Force
Write-Host "==> plugin -> $pluginDst"

# 2. SDK + OpenVINO + TBB + VC++ runtime DLLs (and plugins.xml) BESIDE the plugin.
#    VLC hardens its loader to search System32 only, so the plugin loads
#    sdr2hdr.dll from its own folder at runtime (LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
#    that lets the whole OpenVINO/TBB dependency chain resolve from here too.
Copy-Item $SdkDll $pluginDst -Force
Copy-Item (Join-Path $OpenVINOBin "*.dll") $pluginDst -Force
$pluginsXml = Join-Path $OpenVINOBin "plugins.xml"
if (Test-Path $pluginsXml) { Copy-Item $pluginsXml $pluginDst -Force }
Copy-Item (Join-Path $TBBBin "*.dll") $pluginDst -Force
foreach ($vc in @("MSVCP140.dll","VCRUNTIME140.dll","VCRUNTIME140_1.dll")) {
    $src = Join-Path $VCRuntimeDir $vc
    if (Test-Path $src) { Copy-Item $src $pluginDst -Force }
    else { Write-Warning "VC++ runtime '$vc' not found in $VCRuntimeDir; the target PC must have the VC++ 2015-2022 x64 redistributable." }
}
Write-Host "==> SDK + OpenVINO + TBB + VC++ runtime + plugins.xml -> $pluginDst"

# 3. Model(s)
$modelsDst = Join-Path $VLCPortable "models"
New-Item -ItemType Directory -Force $modelsDst | Out-Null
Copy-Item $Model $modelsDst -Force
$modelName = Split-Path $Model -Leaf
Write-Host "==> model -> $modelsDst\$modelName"

# 4. Launchers.
#    --d3d11-hdr-mode=always forces VLC's Direct3D11 output to emit real HDR10
#    (Rec.2020/PQ) to an HDR display instead of tone-mapping our HDR back to SDR.
#    run-hdr-log.bat additionally writes device/resolution, warnings, and periodic
#    "ms/frame, fps" throughput to sdr2hdr.log in the player folder.
$runBat = @"
@echo off
cd /d "%~dp0"
"%~dp0vlc.exe" --video-filter=$FilterModule ^
  --sdr2hdr-model="%~dp0models\$modelName" ^
  --sdr2hdr-device=AUTO --d3d11-hdr-mode=always %*
"@
$runLogBat = @"
@echo off
cd /d "%~dp0"
"%~dp0vlc.exe" --video-filter=$FilterModule ^
  --sdr2hdr-model="%~dp0models\$modelName" ^
  --sdr2hdr-device=AUTO --d3d11-hdr-mode=always ^
  --sdr2hdr-logfile="%~dp0sdr2hdr.log" --sdr2hdr-title="%~nx1" %*
"@
Set-Content -Path (Join-Path $VLCPortable "run-hdr.bat")     -Value $runBat    -Encoding ASCII
Set-Content -Path (Join-Path $VLCPortable "run-hdr-log.bat") -Value $runLogBat -Encoding ASCII
Write-Host "==> wrote run-hdr.bat + run-hdr-log.bat (--video-filter=$FilterModule)"

# 5. Regenerate the plugin cache so VLC discovers our filter
$cacheGen = Join-Path $VLCPortable "vlc-cache-gen.exe"
if (Test-Path $cacheGen) {
    & $cacheGen (Join-Path $VLCPortable "plugins")
    Write-Host "==> refreshed plugin cache"
} else {
    Write-Warning "vlc-cache-gen.exe not found; VLC will rebuild the cache on first launch."
}

Write-Host "`nDone. Zip '$VLCPortable' and share it. Test with:  run-hdr.bat -vv <clip.mp4>"
