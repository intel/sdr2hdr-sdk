param(
    [string]$OutputDirectory = (Join-Path $PSScriptRoot 'sdr2hdr-apps'),
    [string]$CacheDirectory = (Join-Path $env:LOCALAPPDATA 'SDR2HDR\bootstrap-cache'),
    [switch]$VerifyOnly,
    [switch]$DownloadOnly,
    [switch]$SkipConversionTest
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Get-PackagePath([string]$RelativePath, [string]$RootDirectory = $PSScriptRoot) {
    $root = [IO.Path]::GetFullPath($RootDirectory).TrimEnd('\') + [IO.Path]::DirectorySeparatorChar
    $path = [IO.Path]::GetFullPath((Join-Path $root $RelativePath))
    if (-not $path.StartsWith($root, [StringComparison]::OrdinalIgnoreCase)) {
        throw "Package path escapes its root: $RelativePath"
    }
    return $path
}

function Assert-Hash([string]$Path, [string]$Algorithm, [string]$Expected) {
    $length = if ($Algorithm -eq 'SHA512') { 128 } else { 64 }
    if ($Expected -notmatch "\A[0-9a-fA-F]{$length}\z") {
        throw "Invalid $Algorithm pin for $Path"
    }
    if ((Get-FileHash -LiteralPath $Path -Algorithm $Algorithm).Hash -ne $Expected) {
        throw "Checksum mismatch: $Path. Do not execute this file."
    }
}

function Get-Archive($Dependency, [string]$Name, [string]$Algorithm) {
    $uri = [Uri]$Dependency.url
    $hostName = switch ($Name) {
        'vlc' { 'artifacts.videolan.org' }
        'ffmpeg' { 'www.gyan.dev' }
        'openvino' { 'storage.openvinotoolkit.org' }
        default { throw "Unknown dependency: $Name" }
    }
    if ($uri.Scheme -ne 'https' -or $uri.Host -ne $hostName -or
        -not $uri.AbsolutePath.EndsWith('.zip')) {
        throw "Unexpected $Name archive URL: $uri"
    }
    $expected = $Dependency.hash
    if ($expected -notmatch '\A[0-9a-fA-F]{64}([0-9a-fA-F]{64})?\z') {
        throw "Invalid archive hash for $Name"
    }
    $archive = Join-Path $CacheDirectory ("$Name-" + $expected.Substring(0, 16) + '.zip')
    if (-not (Test-Path -LiteralPath $archive)) {
        $partial = $archive + '.' + [Guid]::NewGuid().ToString('N') + '.partial'
        try {
            Write-Host "Downloading $uri"
            $ProgressPreference = 'SilentlyContinue'
            Invoke-WebRequest -UseBasicParsing -Uri $uri -OutFile $partial -TimeoutSec 1800
            Assert-Hash $partial $Algorithm $expected
            Move-Item -LiteralPath $partial -Destination $archive
        } finally {
            if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath $partial -Force }
        }
    }
    Assert-Hash $archive $Algorithm $expected
    return $archive
}

function Expand-CheckedZip([string]$Archive, [string]$Destination, [string[]]$IncludePaths = @()) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $root = [IO.Path]::GetFullPath($Destination) + [IO.Path]::DirectorySeparatorChar
    $zip = [IO.Compression.ZipFile]::OpenRead($Archive)
    try {
        foreach ($entry in $zip.Entries) {
            $name = $entry.FullName.Replace('/', '\')
            if ($name.Contains(':') -or [IO.Path]::IsPathRooted($name)) {
                throw "Unsafe archive entry: $name"
            }
            $entryPath = [IO.Path]::GetFullPath((Join-Path $root $name))
            if (-not $entryPath.StartsWith($root, [StringComparison]::OrdinalIgnoreCase) -or
                (($entry.ExternalAttributes -shr 16) -band 0xf000) -eq 0xa000) {
                throw "Unsafe archive entry: $name"
            }
        }
        if ($IncludePaths.Count -gt 0) {
            $include = @($IncludePaths | ForEach-Object { $_.Replace('/', '\').TrimEnd('\') })
            foreach ($entry in $zip.Entries) {
                if ($entry.Name.Length -eq 0) { continue }
                $name = $entry.FullName.Replace('/', '\')
                $selected = @($include | Where-Object {
                    $name -eq $_ -or $name.StartsWith($_ + '\', [StringComparison]::OrdinalIgnoreCase)
                })
                if ($selected.Count -eq 0) { continue }
                $entryPath = [IO.Path]::GetFullPath((Join-Path $root $name))
                [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($entryPath)) | Out-Null
                [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $entryPath)
            }
            return
        }
    } finally { $zip.Dispose() }
    [IO.Compression.ZipFile]::ExtractToDirectory($Archive, $Destination)
}

function Invoke-App([string]$Executable, [string[]]$Arguments, [string]$WorkingDirectory,
                    [int]$ExpectedExitCode = 0) {
    $quoted = foreach ($argument in $Arguments) {
        '"' + (($argument -replace '(\\*)"', '$1$1\"') -replace '(\\+)$', '$1$1') + '"'
    }
    $start = New-Object Diagnostics.ProcessStartInfo
    $start.FileName = $Executable
    $start.Arguments = $quoted -join ' '
    $start.WorkingDirectory = $WorkingDirectory
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $process = New-Object Diagnostics.Process
    $process.StartInfo = $start
    try {
        if (-not $process.Start()) { throw "Could not start $Executable" }
        $stdout = $process.StandardOutput.ReadToEndAsync()
        $stderr = $process.StandardError.ReadToEndAsync()
        if (-not $process.WaitForExit(180000)) {
            $process.Kill()
            $process.WaitForExit()
            throw "Timed out: $Executable"
        }
        $text = $stdout.Result + "`n" + $stderr.Result
        if ($process.ExitCode -ne $ExpectedExitCode) {
            throw "$Executable exited with $($process.ExitCode):`n$text"
        }
        return $text
    } finally { $process.Dispose() }
}

if ($VerifyOnly -and $DownloadOnly) { throw 'Choose VerifyOnly or DownloadOnly, not both.' }
if (-not [Environment]::Is64BitOperatingSystem) { throw 'Windows x64 is required.' }
$manifest = Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot 'package.json') | ConvertFrom-Json
if ($manifest.schemaVersion -ne 2) { throw 'Unsupported package manifest version.' }
foreach ($file in $manifest.files) {
    Assert-Hash (Get-PackagePath $file.path) 'SHA256' $file.sha256
}
Write-Host 'Package SHA-256 verification passed.'
if ($VerifyOnly) { return }

[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor
    [Net.SecurityProtocolType]::Tls12
$CacheDirectory = [IO.Path]::GetFullPath($CacheDirectory)
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
$packageRoot = [IO.Path]::GetFullPath($PSScriptRoot).TrimEnd('\')
$defaultOutput = Join-Path $packageRoot 'sdr2hdr-apps'
if ($CacheDirectory -eq $packageRoot -or $CacheDirectory.StartsWith($packageRoot + '\', [StringComparison]::OrdinalIgnoreCase)) {
    throw 'Downloads must be outside the distributable package folder.'
}
if ($OutputDirectory -eq $packageRoot -or
    ($OutputDirectory.StartsWith($packageRoot + '\', [StringComparison]::OrdinalIgnoreCase) -and
     $OutputDirectory.TrimEnd('\') -ne $defaultOutput)) {
    throw 'Installed apps inside the package must use its sdr2hdr-apps folder.'
}
if (-not $DownloadOnly -and (Test-Path -LiteralPath $OutputDirectory)) {
    throw "Output already exists; choose a fresh -OutputDirectory: $OutputDirectory"
}
New-Item -ItemType Directory -Path $CacheDirectory -Force | Out-Null
$vlcArchive = Get-Archive $manifest.vlc 'vlc' 'SHA512'
$ffmpegArchive = Get-Archive $manifest.ffmpeg 'ffmpeg' 'SHA256'
$runtimeArchive = Get-Archive $manifest.openvino 'openvino' 'SHA256'
if ($DownloadOnly) {
    Write-Host "Verified archives cached in $CacheDirectory"
    return
}

$parent = Split-Path $OutputDirectory -Parent
New-Item -ItemType Directory -Path $parent -Force | Out-Null
$scratch = Join-Path $parent ('.sdr2hdr-setup-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $scratch | Out-Null
try {
    $vlcExtract = Join-Path $scratch 'vlc-download'
    $ffmpegExtract = Join-Path $scratch 'ffmpeg-download'
    $runtimeExtract = Join-Path $scratch 'runtime-download'
    Expand-CheckedZip $vlcArchive $vlcExtract
    Expand-CheckedZip $ffmpegArchive $ffmpegExtract
    $runtimePaths = @($manifest.openvino.files | ForEach-Object { $_.path })
    $runtimePaths += $manifest.openvino.licensingPath
    Expand-CheckedZip $runtimeArchive $runtimeExtract $runtimePaths
    $runtimeFiles = @(foreach ($file in $manifest.openvino.files) {
        $source = Get-PackagePath $file.path $runtimeExtract
        Assert-Hash $source 'SHA256' $file.sha256
        $source
    })
    $runtimeLicensing = Get-PackagePath $manifest.openvino.licensingPath $runtimeExtract
    if (-not (Test-Path -LiteralPath (Join-Path $runtimeLicensing 'LICENSE') -PathType Leaf)) {
        throw 'Downloaded OpenVINO licensing files are missing.'
    }
    $players = @(Get-ChildItem -LiteralPath $vlcExtract -Recurse -File -Filter 'vlc.exe')
    $encoders = @(Get-ChildItem -LiteralPath $ffmpegExtract -Recurse -File -Filter 'ffmpeg.exe')
    if ($players.Count -ne 1 -or $encoders.Count -ne 1) { throw 'Unexpected upstream archive layout.' }
    $vlcRoot = $players[0].Directory.FullName
    $ffmpegRoot = Split-Path $encoders[0].Directory.FullName -Parent
    Assert-Hash (Join-Path $vlcRoot 'libvlccore.dll') 'SHA256' $manifest.vlc.coreSha256
    $apps = Join-Path $scratch 'apps'
    New-Item -ItemType Directory -Path $apps | Out-Null
    $vlc = Join-Path $apps 'vlc-4.0.0-dev'
    $cli = Join-Path $apps 'sdr2hdr_convert_app'
    Move-Item -LiteralPath $vlcRoot -Destination $vlc
    Move-Item -LiteralPath $ffmpegRoot -Destination $cli
    $filter = Join-Path $vlc 'plugins\video_filter'
    foreach ($directory in @($cli, $filter)) {
        Copy-Item -Path (Join-Path $PSScriptRoot 'payload\runtime\*.dll') -Destination $directory
        foreach ($source in $runtimeFiles) {
            Copy-Item -LiteralPath $source -Destination $directory
        }
    }
    Copy-Item -Path (Join-Path $PSScriptRoot 'payload\vlc\*.dll') -Destination $filter
    Copy-Item -Path (Join-Path $PSScriptRoot 'payload\cli\*') -Destination $cli
    foreach ($directory in @($vlc, $cli)) {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'payload\models') -Destination $directory -Recurse
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'notices') -Destination $directory -Recurse
        Copy-Item -Path (Join-Path $runtimeLicensing '*') -Destination (Join-Path $directory 'notices\openvino') -Recurse -Force
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'LICENSE') -Destination (Join-Path $directory 'SDR2HDR-LICENSE.txt')
    }
    $pluginsXml = Join-Path $PSScriptRoot 'payload\runtime\plugins.xml'
    if (Test-Path -LiteralPath $pluginsXml) { Copy-Item -LiteralPath $pluginsXml -Destination $filter }
    if (Test-Path -LiteralPath $pluginsXml) { Copy-Item -LiteralPath $pluginsXml -Destination $cli }
    $launcher = @'
@echo off
setlocal
cd /d "%~dp0"
set "PATH=%~dp0bin;%~dp0;%PATH%"
if "%~2"=="" (
  echo usage: run.bat INPUT OUTPUT [--device auto^|npu^|gpu^|cpu]
  exit /b 1
)
"%~dp0sdr2hdr_convert.exe" --tier quality --model "%~dp0models\quality.onnx" --input "%~1" --output "%~2" --device auto %3 %4 %5
exit /b %errorlevel%
'@
    Set-Content -LiteralPath (Join-Path $cli 'run.bat') -Value $launcher -Encoding ASCII
    $hdrLauncher = @'
@echo off
setlocal
cd /d "%~dp0"
"%~dp0vlc.exe" --video-filter=sdr2hdr_hw --sdr2hdr-model="%~dp0models\MODEL.onnx" --sdr2hdr-variant=MODEL --sdr2hdr-device=AUTO --d3d11-hdr-mode=always %*
exit /b %errorlevel%
'@
    foreach ($tier in @('quality', 'balanced', 'performance')) {
        Set-Content -LiteralPath (Join-Path $vlc "run-hdr-$tier.bat") -Value $hdrLauncher.Replace('MODEL', $tier) -Encoding ASCII
    }
    $logLauncher = $hdrLauncher.Replace('MODEL', 'balanced').Replace(
        '--d3d11-hdr-mode=always', '--d3d11-hdr-mode=always --sdr2hdr-logfile="%~dp0sdr2hdr.log" --sdr2hdr-title="%~nx1"')
    Set-Content -LiteralPath (Join-Path $vlc 'run-hdr-log.bat') -Value $logLauncher -Encoding ASCII
    $ffmpeg = Join-Path $cli 'bin\ffmpeg.exe'
    $ffprobe = Join-Path $cli 'bin\ffprobe.exe'
    $version = Invoke-App $ffmpeg @('-version') $cli
    if ($version -notmatch ('ffmpeg version ' + [regex]::Escape($manifest.ffmpeg.version) + '(?:\s|-)')) {
        throw 'Unexpected FFmpeg release version.'
    }
    $null = Invoke-App $ffprobe @('-version') $cli
    $encoders = Invoke-App $ffmpeg @('-hide_banner', '-encoders') $cli
    if ($encoders -notmatch '\blibx265\b') { throw 'FFmpeg does not include libx265.' }
    $pluginCache = Join-Path $vlc 'plugins\plugins.dat'
    if (Test-Path -LiteralPath $pluginCache) { Remove-Item -LiteralPath $pluginCache -Force }
    $cacheMessages = Invoke-App (Join-Path $vlc 'vlc-cache-gen.exe') @((Join-Path $vlc 'plugins')) $vlc
    $cacheText = [Text.Encoding]::UTF8.GetString([IO.File]::ReadAllBytes($pluginCache))
    foreach ($plugin in @('libsdr2hdr_plugin.dll', 'libsdr2hdr_hw_plugin.dll')) {
        if (-not $cacheText.Contains($plugin + [char]0)) {
            throw "VLC did not register $plugin in its newly generated cache.`n$cacheMessages"
        }
    }
    if ($cacheMessages -match 'cannot load plug-in') {
        Set-Content -LiteralPath (Join-Path $apps 'vlc-plugin-warnings.txt') -Value $cacheMessages -Encoding UTF8
        Write-Warning 'Some upstream VLC plugins did not load. See vlc-plugin-warnings.txt in the installed output.'
    }
    if (-not $SkipConversionTest) {
        $inputVideo = Join-Path $scratch 'input.mp4'
        $outputVideo = Join-Path $scratch 'output-hdr.mp4'
        $null = Invoke-App $ffmpeg @('-v', 'error', '-f', 'lavfi', '-i',
            'testsrc2=size=128x128:rate=1:duration=1', '-frames:v', '1', '-c:v', 'libx264', $inputVideo) $cli
        $oldPath = $env:PATH
        try {
            $env:PATH = (Join-Path $cli 'bin') + ';' + $cli + ';' + $env:PATH
            $null = Invoke-App (Join-Path $cli 'sdr2hdr_convert.exe') @('--tier', 'quality', '--model',
                (Join-Path $cli 'models\quality.onnx'), '--input', $inputVideo, '--output', $outputVideo,
                '--device', 'cpu') $cli
        } finally { $env:PATH = $oldPath }
        $hdr = Invoke-App $ffprobe @('-v', 'error', '-select_streams', 'v:0', '-show_entries',
            'stream=color_transfer,color_primaries', '-of', 'json', $outputVideo) $cli
        $stream = ($hdr | ConvertFrom-Json).streams[0]
        if ($stream.color_transfer -ne 'smpte2084' -or $stream.color_primaries -ne 'bt2020') {
            throw 'Conversion smoke test did not produce HDR10 transfer/primaries metadata.'
        }
        $filterLog = Join-Path $scratch 'vlc-filter.log'
        $playback = Invoke-App (Join-Path $vlc 'vlc.exe') @('--ignore-config', '--no-one-instance',
            '--intf=dummy', '--vout=dummy', '--aout=dummy', '--avcodec-hw=none', '--video-filter=sdr2hdr',
            ('--sdr2hdr-model=' + (Join-Path $vlc 'models\quality.onnx')), '--sdr2hdr-device=CPU',
            '--sdr2hdr-variant=quality', ('--sdr2hdr-logfile=' + $filterLog),
            '--play-and-exit', $inputVideo) $vlc
        if (-not (Test-Path -LiteralPath $filterLog) -or
            (Get-Content -Raw -LiteralPath $filterLog) -notmatch '\|\s+[1-9][0-9]* frames processed') {
            throw "VLC's CPU filter did not process the synthetic input.`n$playback"
        }
        $warnings = @($playback -split '\r?\n' | Where-Object { $_ -match 'cannot load plug-in' })
        if ($warnings.Count) {
            Add-Content -LiteralPath (Join-Path $apps 'vlc-plugin-warnings.txt') -Value $warnings -Encoding UTF8
            Write-Warning 'VLC playback passed, but some upstream modules did not load. See vlc-plugin-warnings.txt.'
        }
        $cache = Join-Path $cli 'ov_cache'
        if (Test-Path -LiteralPath $cache) { Remove-Item -LiteralPath $cache -Recurse -Force }
        $cache = Join-Path $vlc 'sdr2hdr_cache'
        if (Test-Path -LiteralPath $cache) { Remove-Item -LiteralPath $cache -Recurse -Force }
    }
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'package.json') -Destination (Join-Path $apps 'bootstrap-manifest.json')
    Move-Item -LiteralPath $apps -Destination $OutputDirectory
    Write-Host "Installed and checked: $OutputDirectory"
    Write-Host 'Use vlc-4.0.0-dev\run-hdr-quality.bat, run-hdr-balanced.bat, or run-hdr-performance.bat; converter: sdr2hdr_convert_app\run.bat INPUT OUTPUT.'
    Write-Host 'GPU/NPU playback still requires suitable hardware, drivers, and display testing.'
} finally {
    if (Test-Path -LiteralPath $scratch) { Remove-Item -LiteralPath $scratch -Recurse -Force }
}