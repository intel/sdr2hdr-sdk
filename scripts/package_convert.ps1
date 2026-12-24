# package_convert.ps1 - assemble a standalone sdr2hdr_convert.exe app folder.
#
# Produces a self-contained directory the recipient can run without installing
# OpenVINO: the converter + SDK DLL + the full OpenVINO/TBB runtime + VC++
# runtime + (optionally) ffmpeg/ffprobe + a model, plus a run.bat launcher.
#
#   .\scripts\package_convert.ps1 `
#       -OutDir      "C:\sdr2hdr_convert_app" `
#       -ConvertExe  ".\build\Release\sdr2hdr_convert.exe" `
#       -SdkDll      ".\build\Release\sdr2hdr.dll" `
#       -OpenVINOBin "C:\openvino\runtime\bin\intel64\Release" `
#       -TBBBin      "C:\openvino\runtime\3rdparty\tbb\bin" `
#       -Model       ".\models\quality.onnx" `
#       -Tier        quality `
#       -FFmpegDir   "C:\ffmpeg\bin"      # optional (ffmpeg.exe + ffprobe.exe)

param(
    [Parameter(Mandatory=$true)][string]$OutDir,       # app folder to create
    [Parameter(Mandatory=$true)][string]$ConvertExe,   # built sdr2hdr_convert.exe
    [Parameter(Mandatory=$true)][string]$SdkDll,       # built sdr2hdr.dll
    [Parameter(Mandatory=$true)][string]$OpenVINOBin,  # ...\runtime\bin\intel64\Release
    [Parameter(Mandatory=$true)][string]$TBBBin,       # ...\runtime\3rdparty\tbb\bin
    [Parameter(Mandatory=$true)][string]$Model,        # .onnx model
    [ValidateSet("quality","balanced","performance")]
    [string]$Tier = "balanced",                        # tier written into run.bat
    [string]$FFmpegDir = "",                           # optional: holds ffmpeg.exe + ffprobe.exe
    [string]$VCRuntimeDir = "$env:SystemRoot\System32" # source of MSVCP140/VCRUNTIME140(_1).dll
)

$ErrorActionPreference = "Stop"

foreach ($p in @($ConvertExe,$SdkDll,$OpenVINOBin,$TBBBin,$Model)) {
    if (-not (Test-Path $p)) { throw "Path not found: $p" }
}

# 1. App folder (flat: the exe resolves every DLL from its own directory).
New-Item -ItemType Directory -Force $OutDir | Out-Null
Copy-Item $ConvertExe $OutDir -Force
Copy-Item $SdkDll     $OutDir -Force
Write-Host "==> converter + SDK -> $OutDir"

# 2. OpenVINO runtime: copy EVERY dll (core, onnx_frontend, device plugins,
#    level-zero, etc.) plus plugins.xml, so no OpenVINO install is needed.
Copy-Item (Join-Path $OpenVINOBin "*.dll") $OutDir -Force
$pluginsXml = Join-Path $OpenVINOBin "plugins.xml"
if (Test-Path $pluginsXml) { Copy-Item $pluginsXml $OutDir -Force }
else { Write-Warning "plugins.xml not found in $OpenVINOBin; device plugins may not register." }
if (-not (Test-Path (Join-Path $OutDir "openvino_onnx_frontend.dll"))) {
    Write-Warning "openvino_onnx_frontend.dll missing - the converter cannot load .onnx models without it."
}
Write-Host "==> OpenVINO runtime + plugins.xml -> $OutDir"

# 3. TBB.
Copy-Item (Join-Path $TBBBin "*.dll") $OutDir -Force
Write-Host "==> TBB -> $OutDir"

# 4. VC++ runtime (the SDK is MSVC-built).
foreach ($vc in @("MSVCP140.dll","VCRUNTIME140.dll","VCRUNTIME140_1.dll")) {
    $src = Join-Path $VCRuntimeDir $vc
    if (Test-Path $src) { Copy-Item $src $OutDir -Force }
    else { Write-Warning "VC++ runtime '$vc' not found in $VCRuntimeDir; target PC needs the VC++ 2015-2022 x64 redistributable." }
}

# 5. ffmpeg/ffprobe (the converter shells out to them; needs a libx265 build).
if ($FFmpegDir) {
    foreach ($ff in @("ffmpeg.exe","ffprobe.exe")) {
        $src = Join-Path $FFmpegDir $ff
        if (Test-Path $src) { Copy-Item $src $OutDir -Force }
        else { throw "$ff not found in $FFmpegDir" }
    }
    Write-Host "==> ffmpeg + ffprobe -> $OutDir"
} else {
    Write-Warning "No -FFmpegDir given: the app needs ffmpeg.exe + ffprobe.exe (a libx265 build) on PATH or beside the exe."
}

# 6. Model.
$modelsDst = Join-Path $OutDir "models"
New-Item -ItemType Directory -Force $modelsDst | Out-Null
Copy-Item $Model $modelsDst -Force
$modelName = Split-Path $Model -Leaf
Write-Host "==> model -> $modelsDst\$modelName"

# 7. Launcher: run.bat INPUT OUTPUT. cd into the app dir so the bundled DLLs and
#    ffmpeg/ffprobe resolve from here (no OpenVINO install / PATH setup needed).
$runBat = @"
@echo off
setlocal
cd /d "%~dp0"
set "PATH=%~dp0;%PATH%"
if "%~2"=="" (
  echo usage: run.bat ^<input.mp4^> ^<output_hdr.mp4^> [--device auto^|npu^|gpu^|cpu]
  exit /b 1
)
sdr2hdr_convert.exe --tier $Tier --model "models\$modelName" ^
  --input "%~1" --output "%~2" --device auto %3 %4 %5
"@
Set-Content -Path (Join-Path $OutDir "run.bat") -Value $runBat -Encoding ASCII
Write-Host "==> wrote run.bat  (usage: run.bat <input.mp4> <output_hdr.mp4>)"

Write-Host "`nDone. Zip '$OutDir' and share it. The recipient needs only a recent Intel GPU/NPU driver."
