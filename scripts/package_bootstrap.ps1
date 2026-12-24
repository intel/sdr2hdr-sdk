param(
    [Parameter(Mandatory=$true)][string]$OutDir,
    [Parameter(Mandatory=$true)][string]$VLCPortable,
    [Parameter(Mandatory=$true)][string]$ConvertApp,
    [Parameter(Mandatory=$true)][string]$OpenVINOLicensing,
    [Parameter(Mandatory=$true)][string]$OpenVINOArchive,
    [Parameter(Mandatory=$true)][string]$VlcLicenseDirectory,
    [Parameter(Mandatory=$true)][ValidatePattern('^[0-9a-fA-F]{128}$')][string]$VlcArchiveSHA512,
    [Parameter(Mandatory=$true)][ValidatePattern('^[0-9a-fA-F]{64}$')][string]$FFmpegArchiveSHA256,
    [string]$VlcArchiveUrl = 'https://artifacts.videolan.org/vlc/nightly-win64/20261106-0434/vlc-4.0.0-dev-win64-1e8e165e.zip',
    [string]$FFmpegArchiveUrl = 'https://www.gyan.dev/ffmpeg/builds/packages/ffmpeg-9.1-essentials_build.zip',
    [string]$FFmpegVersion = '9.1',
    [string]$OpenVINOArchiveUrl = 'https://storage.openvinotoolkit.org/repositories/openvino/packages/2026.4.1/windows/openvino_toolkit_windows_2026.4.1.22982.07f9c262b05_x86_64.zip',
    [ValidatePattern('^[0-9a-fA-F]{64}$')][string]$OpenVINOArchiveSHA256 = '501edf3a46210ded7d78a6d7d630f5ee4def80598b8aa0ef358a6cd435264084'
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$OutDir = [IO.Path]::GetFullPath($OutDir)
if (Test-Path -LiteralPath $OutDir) { throw "Refusing to overwrite an existing output: $OutDir" }
$pluginSource = Join-Path $VLCPortable 'plugins\video_filter'
$repo = Split-Path $PSScriptRoot -Parent
$models = @('balanced.onnx', 'performance.grid.json', 'performance.onnx', 'quality.onnx')
$plugins = @('libsdr2hdr_plugin.dll', 'libsdr2hdr_hw_plugin.dll')
$required = @((Join-Path $VLCPortable 'libvlccore.dll'),
    (Join-Path $ConvertApp 'sdr2hdr_convert.exe'), (Join-Path $ConvertApp 'sdr2hdr.dll'),
    (Join-Path $pluginSource 'sdr2hdr.dll'), (Join-Path $repo 'LICENSE'))
$required += @($plugins | ForEach-Object { Join-Path $pluginSource $_ })
$required += @($models | ForEach-Object { Join-Path (Join-Path $ConvertApp 'models') $_ })
$required += @('LICENSE', 'Apache_license.txt', 'EULA.txt', 'redist.txt',
    'runtime-third-party-programs.txt', 'onednn_third-party-programs.txt',
    'onetbb_third-party-programs.txt') | ForEach-Object { Join-Path $OpenVINOLicensing $_ }
foreach ($path in $required) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "Missing packaging input: $path" }
}
$runtime = @(Get-ChildItem -LiteralPath $ConvertApp -File -Filter '*.dll' | Where-Object {
    $_.Name -match '^openvino.*\.dll$' -or
    ($_.Name -match '^tbb.*\.dll$' -and $_.Name -notmatch '_debug\.dll$') -or
    $_.Name -in @('MSVCP140.dll', 'VCRUNTIME140.dll', 'VCRUNTIME140_1.dll')
})
foreach ($name in @('openvino.dll', 'openvino_onnx_frontend.dll',
    'openvino_intel_cpu_plugin.dll', 'tbb12.dll', 'MSVCP140.dll', 'VCRUNTIME140.dll', 'VCRUNTIME140_1.dll')) {
    if ($name -notin $runtime.Name) { throw "Required runtime is missing: $name" }
}
foreach ($file in $runtime) {
    $other = Join-Path $pluginSource $file.Name
    if (-not (Test-Path -LiteralPath $other) -or
        (Get-FileHash -LiteralPath $other).Hash -ne (Get-FileHash -LiteralPath $file.FullName).Hash) {
        throw "Runtime differs between input packages: $($file.Name)"
    }
}
$downloadRuntime = @($runtime | Where-Object { $_.Name -match '^(openvino|tbb)' })
$bundledRuntime = @($runtime | Where-Object { $_.Name -notmatch '^(openvino|tbb)' })
if ((Get-FileHash -LiteralPath $OpenVINOArchive -Algorithm SHA256).Hash -ne $OpenVINOArchiveSHA256) {
    throw 'OpenVINO archive checksum mismatch.'
}
Add-Type -AssemblyName System.IO.Compression.FileSystem
$archive = [IO.Compression.ZipFile]::OpenRead($OpenVINOArchive)
try {
    $runtimeFiles = @(foreach ($file in $downloadRuntime) {
        $entries = @($archive.Entries | Where-Object {
            $_.Name -eq $file.Name -and $_.FullName -match '/runtime/(bin/intel64/Release|3rdparty/tbb/bin)/'
        })
        if ($entries.Count -ne 1) { throw "Expected one release archive entry for $($file.Name)." }
        $stream = $entries[0].Open()
        $sha = [Security.Cryptography.SHA256]::Create()
        try { $hash = ([BitConverter]::ToString($sha.ComputeHash($stream))).Replace('-', '').ToLowerInvariant() }
        finally { $stream.Dispose(); $sha.Dispose() }
        if ($hash -ne (Get-FileHash -LiteralPath $file.FullName).Hash) {
            throw "Downloaded runtime differs from original: $($file.Name)"
        }
        [ordered]@{ path = $entries[0].FullName; sha256 = $hash }
    })
    $licenseEntries = @($archive.Entries | Where-Object { $_.FullName -match '/docs/licensing/LICENSE$' })
    if ($licenseEntries.Count -ne 1) { throw 'Expected OpenVINO archive licensing directory.' }
    $licensingPath = $licenseEntries[0].FullName.Substring(0, $licenseEntries[0].FullName.LastIndexOf('/'))
} finally { $archive.Dispose() }

New-Item -ItemType Directory -Path $OutDir | Out-Null
foreach ($directory in @('payload\runtime', 'payload\cli', 'payload\vlc', 'payload\models', 'notices\openvino', 'notices\vlc')) {
    New-Item -ItemType Directory -Path (Join-Path $OutDir $directory) | Out-Null
}
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'bootstrap_apps.ps1') -Destination (Join-Path $OutDir 'bootstrap.ps1')
Copy-Item -LiteralPath (Join-Path $repo 'LICENSE') -Destination $OutDir
Copy-Item -LiteralPath (Join-Path $repo 'THIRD_PARTY_LICENSES.md') -Destination (Join-Path $OutDir 'notices')
foreach ($file in $bundledRuntime) {
    Copy-Item -LiteralPath $file.FullName -Destination (Join-Path $OutDir 'payload\runtime')
}
$pluginsXml = Join-Path $ConvertApp 'plugins.xml'
if (Test-Path -LiteralPath $pluginsXml) {
    Copy-Item -LiteralPath $pluginsXml -Destination (Join-Path $OutDir 'payload\runtime')
}
Copy-Item -LiteralPath (Join-Path $ConvertApp 'sdr2hdr_convert.exe') -Destination (Join-Path $OutDir 'payload\cli')
Copy-Item -LiteralPath (Join-Path $ConvertApp 'sdr2hdr.dll') -Destination (Join-Path $OutDir 'payload\cli')
Copy-Item -LiteralPath (Join-Path $pluginSource 'sdr2hdr.dll') -Destination (Join-Path $OutDir 'payload\vlc')
foreach ($name in $plugins) {
    Copy-Item -LiteralPath (Join-Path $pluginSource $name) -Destination (Join-Path $OutDir 'payload\vlc')
}
foreach ($name in $models) {
    Copy-Item -LiteralPath (Join-Path (Join-Path $ConvertApp 'models') $name) -Destination (Join-Path $OutDir 'payload\models')
}
Get-ChildItem -LiteralPath $OpenVINOLicensing -File | Copy-Item -Destination (Join-Path $OutDir 'notices\openvino')
$vlcLicenses = @(Get-ChildItem -LiteralPath $VlcLicenseDirectory -File | Where-Object { $_.Name -match '^COPYING' })
if ($vlcLicenses.Count -eq 0) { throw 'No VLC license texts found.' }
$vlcLicenses | Copy-Item -Destination (Join-Path $OutDir 'notices\vlc')
$readme = @'
# SDR2HDR samples and application bootstrap

<sub><strong>Pre-production research prototype - not for production use.</strong> This project is
a proof of concept. The SDR2HDR executable, SDK/plugin DLLs, and bootstrap script
are not digitally signed. Windows or organizational security policies may
prevent execution. Verify the provided SHA-256 checksum before use and follow
your organization's approved execution process. Checksums verify file
integrity, not publisher identity.</sub>

---

This folder does not bundle standalone VLC, FFmpeg, OpenVINO, or oneTBB binaries.
It contains the SDR2HDR converter, two custom SDR2HDR plugins for VLC, SDK DLLs,
model assets, and three VC++ runtime DLLs. The hardware plugin includes
VLC-derived helper code. Setup downloads the exact original OpenVINO/oneTBB
runtime binaries from Intel's official OpenVINO archive. Debug TBB DLLs are excluded.
Release OpenVINO plugins/frontends, including NPU dependencies, are retained.
Each application retains its original SDK DLL; these two builds are not assumed
to be interchangeable. Only byte-identical third-party runtimes are shared.

Run in Windows PowerShell 5.1 or later, from this folder:

```powershell
.\bootstrap.ps1 -VerifyOnly
.\bootstrap.ps1
```

If local script policy blocks execution, use your organization's approved signing
or script execution process. Do not disable application-control protections.

Setup downloads the archives pinned in package.json from VideoLAN, Gyan, and
storage.openvinotoolkit.org. The OpenVINO 2026.4.1 archive includes the matching
oneTBB 2021.13.3 binaries, so no separate oneTBB installer is needed. Setup
verifies their SHA-512/SHA-256 hashes, and installs into a new sdr2hdr-apps child
folder. It preserves downloaded license/README files and never changes the
original packages or system PATH. Cached archives are stored under
LOCALAPPDATA\SDR2HDR\bootstrap-cache, outside this distributable folder.

The VLC core must match the original libvlccore.dll SHA-256 exactly. These filters
target VLC 4.x, and the hardware filter incorporates revision-specific VLC D3D11
helpers. A newer nightly requires rebuilding and validating the filters, not
silently replacing the download URL. A missing/changed archive fails closed.

After setup:

- VLC quality: sdr2hdr-apps\vlc-4.0.0-dev\run-hdr-quality.bat MEDIA
- VLC balanced: sdr2hdr-apps\vlc-4.0.0-dev\run-hdr-balanced.bat MEDIA
- VLC performance: sdr2hdr-apps\vlc-4.0.0-dev\run-hdr-performance.bat MEDIA
- VLC logging: sdr2hdr-apps\vlc-4.0.0-dev\run-hdr-log.bat MEDIA
- Converter: sdr2hdr-apps\sdr2hdr_convert_app\run.bat INPUT OUTPUT

The VLC launcher selects the quality model and hardware filter. The logging
launcher selects balanced, as in the original package. The converter launcher
uses the quality model with the matching quality tier (correcting the original
launcher's balanced-tier/quality-model mismatch). Device overrides remain
available through run.bat INPUT OUTPUT --device cpu (or gpu/npu/auto).

Setup validates plugin discovery, FFmpeg/ffprobe startup, the libx265 encoder,
and a one-frame CPU SDR-to-HDR conversion with PQ/BT.2020 metadata, plus actual
VLC CPU-filter playback. Hardware
playback, GPU/NPU inference, performance, and HDR display output still need
testing on appropriate hardware/drivers. -SkipConversionTest omits only the
conversion/playback checks. -DownloadOnly verifies/cache-downloads without installing.
Use -OutputDirectory and -CacheDirectory for alternative paths outside this
package. Existing output folders are never overwritten.

This remains a third-party-containing software release. Downloading dependencies
separately does not remediate their CVEs or remove security/license obligations.
The pinned VLC build is selected for ABI compatibility, not because it is free
of reported vulnerabilities. FFmpeg is a newer release but is not security-cleared.
Scan and review the payload and the final assembled applications with PSE.
The OpenVINO/oneTBB DLLs are checked individually against the original packages'
SHA-256 hashes before execution. No arbitrary latest-version substitution occurs.
The initial download includes the full toolkit archive (about 219 MB); only the
required release DLLs and vendor licensing files are retained in each app.

This VLC nightly can report load failures for the upstream SRT access/output,
x265 encoder, and GME modules. These modules match the original package, and
the tested CPU conversion/playback path does not require them. Setup records
load warnings in vlc-plugin-warnings.txt in the installed output. Do not assume
these optional features work without resolving their dependencies and testing.

OpenVINO/TBB distribution terms and notices are under notices/openvino. The VLC
integration includes LGPL VLC helper code; license texts are under notices/vlc.
Matching helper source is available in the VideoLAN VLC repository at commit
1e8e165eb6490aff047ea8fa2416bdca51d7724f, modules/video_chroma/d3d11_fmt.cpp and
dxgi_fmt.c. Complete corresponding-source delivery and required attribution must
be finalized before public release; this package is not legal/security approval.
Microsoft runtime redistribution rights/provenance also require release review:
https://learn.microsoft.com/cpp/windows/redistributing-visual-cpp-files

Sign the final binaries/package through the approved process before release.
The package manifest provides integrity checks, not a publisher signature.
'@
Set-Content -LiteralPath (Join-Path $OutDir 'README.md') -Value $readme -Encoding ASCII
$files = @(Get-ChildItem -LiteralPath $OutDir -Recurse -File | Sort-Object FullName | ForEach-Object {
    [ordered]@{
        path = $_.FullName.Substring($OutDir.Length + 1).Replace('\', '/')
        sha256 = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    }
})
$manifest = [ordered]@{
    schemaVersion = 2
    vlc = [ordered]@{
        url = $VlcArchiveUrl
        hash = $VlcArchiveSHA512.ToLowerInvariant()
        revision = '1e8e165eb6490aff047ea8fa2416bdca51d7724f'
        coreSha256 = (Get-FileHash -LiteralPath (Join-Path $VLCPortable 'libvlccore.dll')).Hash.ToLowerInvariant()
    }
    ffmpeg = [ordered]@{
        url = $FFmpegArchiveUrl
        hash = $FFmpegArchiveSHA256.ToLowerInvariant()
        version = $FFmpegVersion
    }
    openvino = [ordered]@{
        url = $OpenVINOArchiveUrl
        hash = $OpenVINOArchiveSHA256.ToLowerInvariant()
        version = '2026.4.1'
        tbbVersion = '2021.13.3'
        licensingPath = $licensingPath
        files = $runtimeFiles
    }
    files = $files
}
$manifest | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $OutDir 'package.json') -Encoding ASCII
Write-Host "Created $OutDir with $($bundledRuntime.Count) bundled and $($downloadRuntime.Count) downloadable runtime DLLs."
Write-Host 'No VLC/FFmpeg/OpenVINO/oneTBB binaries or downloads are included.'