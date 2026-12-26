# Building a portable SDR→HDR VLC app on Windows

This is the source-build and local-assembly recipe, not instructions to publish
a complete VLC bundle. GitHub Releases use the online bootstrap payload; users
download external binaries and assemble applications locally. Read
**[../REQUIRED_ARTIFACTS.md](../REQUIRED_ARTIFACTS.md)**
first and gather the model, OpenVINO, VLC portable, and the two toolchains.

The pipeline has three stages, matching the three scripts in `scripts/`:

```
  [1] SDK DLL (MSVC + OpenVINO)  ─┐
  [2] VLC plugin (MinGW/MSYS2)   ─┼─▶  [3] assemble portable VLC folder
                                  ─┘
```

> **Why two compilers?** OpenVINO's Windows libraries are MSVC, so the SDK builds
> cleanly with MSVC. VLC's official Windows build is MinGW and refuses MSVC
> plugins, so the plugin must be MinGW. The plugin calls the SDK only through its
> **C ABI**, which is stable across MSVC↔MinGW — so mixing is safe here.

---

## Stage 1 — Build the SDK DLL (MSVC)

In a normal PowerShell (with CMake + Visual Studio Build Tools on PATH):

```powershell
cd sdr2hdr_sdk
.\scripts\build_sdk_msvc.ps1 -OpenVINODir "C:\openvino\runtime\cmake"
```

Produces `build\Release\sdr2hdr.dll` and `sdr2hdr.lib` (paths printed at the end).
The two C samples also build here: `sdr2hdr_minimal.exe` and the headless
SDR→HDR10 file converter `sdr2hdr_convert.exe`.

> **Running the samples needs OpenVINO on PATH.** `sdr2hdr_minimal.exe` /
> `sdr2hdr_convert.exe` load `sdr2hdr.dll`, which needs the OpenVINO + TBB DLLs.
> Run `setupvars.bat` in the **same cmd.exe session** first. In PowerShell the
> `& ...\setupvars.bat` call runs the batch in a child process and its PATH
> changes do **not** persist — the exe then exits silently with code
> `-1073741515` (`0xC0000135`, DLL not found). Use cmd.exe, or import the env
> into PowerShell (`cmd /c "setupvars.bat & set"` piped into `Set-Item env:`).

Manual equivalent (replace `[OpenVINO_InstallDir]` with your installation directory):
```powershell
cmake -S sdr2hdr_sdk -B sdr2hdr_sdk\build -DOpenVINO_DIR="[OpenVINO_InstallDir]\runtime\cmake"
cmake --build sdr2hdr_sdk\build --config Release -j
```

Sanity check (optional) — run a sample against the model. Use **cmd.exe** so
`setupvars.bat`'s PATH sticks for the process:
```bat
"[OpenVINO_InstallDir]\setupvars.bat"
sdr2hdr_sdk\build\Release\sdr2hdr_minimal.exe sdr2hdr_sdk\models\balanced.onnx
```

---

## Stage 1b — SDK with the D3D11 zero-copy path (only for the Stage 2b plugin)

Skip this unless you're building the **D3D11 zero-copy** VLC plugin (Stage 2b).
A default SDK build has no GPU texture path, so the `sdr2hdr_hw` plugin's pixel
tiers (quality/balanced) render a **grey screen** — it needs the SDK built with
`-EnableD3D11`, which pulls in OpenVINO's GPU remote-tensor API and therefore the
Khronos **OpenCL C++ headers** + an **`OpenCL.lib`** import library.

**1. OpenCL headers** — the OpenVINO archive does *not* bundle the raw Khronos
`CL\` headers (only its own `ocl_wrapper.hpp` shims), so clone them:

```powershell
git clone https://github.com/KhronosGroup/OpenCL-Headers.git C:\src\OpenCL-Headers
git clone https://github.com/KhronosGroup/OpenCL-CLHPP.git  C:\src\OpenCL-CLHPP
# The SDK includes <CL/cl2.hpp>; some CLHPP checkouts ship only opencl.hpp, so alias it:
if (!(Test-Path C:\src\OpenCL-CLHPP\include\CL\cl2.hpp)) {
  Copy-Item C:\src\OpenCL-CLHPP\include\CL\opencl.hpp C:\src\OpenCL-CLHPP\include\CL\cl2.hpp
}
```

**2. `OpenCL.lib`** — your Intel GPU driver already ships the `OpenCL.dll`
*runtime* (`C:\Windows\System32\OpenCL.dll`); you only need an import lib. Building
the Khronos ICD loader for this is fiddly (it drags in a test build and a CMake
headers-package dependency), so just synthesize the lib from the system DLL in a
**Developer PowerShell for VS** (so `dumpbin`/`lib` are on PATH):

```powershell
dumpbin /exports C:\Windows\System32\OpenCL.dll > ocl_exports.txt
"EXPORTS" | Set-Content OpenCL.def -Encoding ascii
Select-String -Path ocl_exports.txt -Pattern '^\s+\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)$' |
  ForEach-Object { $_.Matches[0].Groups[1].Value } |
  Add-Content OpenCL.def -Encoding ascii
lib /def:OpenCL.def /machine:x64 /out:OpenCL.lib
```

**3. Build the SDK** with the D3D11 path. Pass the lib with the **named**
`-OpenCLLib` flag — if you drop the flag name it binds positionally to `-Config`
and the build fails with an `MSB4184 ... path's format is not supported` error:

```powershell
cd sdr2hdr_sdk
.\scripts\build_sdk_msvc.ps1 `
  -OpenVINODir "C:\openvino\runtime\cmake" `
  -EnableD3D11 `
  -OpenCLInclude "C:\src\OpenCL-CLHPP\include","C:\src\OpenCL-Headers" `
  -OpenCLLib     "C:\path\to\OpenCL.lib"
```

Look for `==> D3D11 zero-copy path ENABLED` and `SDR2HDR: D3D11 zero-copy texture
path ENABLED`. This `sdr2hdr.dll` is what you deploy for the Stage 2b plugin.

> On iGPUs where OpenVINO rejects the shared-D3D compile (log:
> `User specified device is not supported`), the SDK falls back to a host
> NV12/thumbnail path automatically — all three tiers still work, just without
> the full zero-copy input.

---

## Stage 2 — Build the VLC plugin (MSYS2 / MinGW)

The plugin uses the **VLC 4.x** module API, so it needs VLC 4.0 dev headers +
`vlc-plugin.pc` — **not** the MSYS2 `mingw-w64-x86_64-vlc` package, which is VLC
3.0.x. Download a VideoLAN **VLC 4.0.0-dev win64 nightly**; it ships an `sdk/`
subtree with `libvlccore`, `sdk/lib/pkgconfig/vlc-plugin.pc`, and the plugin
headers. The online bootstrap pins `4.0.0-dev` revision
`1e8e165eb6490aff047ea8fa2416bdca51d7724f` (libvlc ABI 12); build the plugins
against that exact player/SDK when preparing its payload.

Install MSYS2 (<https://www.msys2.org>), open the **MSYS2 MINGW64** shell, and once:

```bash
pacman -S --needed mingw-w64-x86_64-toolchain mingw-w64-x86_64-cmake \
                   mingw-w64-x86_64-pkgconf
```

Point `pkg-config` at the nightly's VLC 4.0 `.pc` (both sub-stages below need this):

```bash
# paths are MSYS2-style; /c/ == C:\
export PKG_CONFIG_PATH="/c/sdr2hdr_build/vlc4/vlc-4.0.0-dev/sdk/lib/pkgconfig"
```

> **ABI match.** The VLC 4.0 you link (`libvlccore`) must match the VLC player
> you run it in (libvlc ABI 12 for the pinned nightly).

### Which plugin should I build?

There are two plugins. **Build one.**

| | **Stage 2a — CPU / sysmem** | **Stage 2b — D3D11 zero-copy** |
|---|---|---|
| Module | `sdr2hdr` | `sdr2hdr_hw` |
| Tiers | quality, balanced | quality, balanced, **performance** |
| Path | model runs on GPU, frames round-trip through system memory + CPU P010 pack | NV12 opaque → GPU inference → 10-bit RGBA, **no GPU↔CPU copies** |
| Efficiency | fine for 1080p; higher CPU/bandwidth at 4K | battery-optimal; best for 4K / laptops / the performance tier |
| Extra setup | none | needs the VLC **source tree at the same commit** as `libvlccore` |
| Portability | any VLC 4.x on any GPU | Windows + D3D11 only |

**Pick 2a** if you want the simple, works-everywhere plugin — it's the default.
**Pick 2b** if you need the performance (grid) tier, are targeting 4K, or care
about battery/efficiency and can supply the matching VLC source tree.

### Stage 2a — CPU / sysmem plugin (recommended default)

Build against the MSVC-built SDK DLL + headers:

```bash
./scripts/build_vlc_plugin_msys2.sh \
    /c/path/to/sdr2hdr_sdk/build/Release/sdr2hdr.dll \
    /c/path/to/sdr2hdr_sdk/inc
```

`pkg_check_modules(vlc-plugin)` picks up the 4.0 `.pc` (which also supplies the
required `-DVLC_DYNAMIC_PLUGIN`). The script builds
`samples/vlc/build/libsdr2hdr_plugin.dll`; the plugin links **`libvlccore` only**
and loads `sdr2hdr.dll` at runtime over the C ABI (VLC's loader otherwise searches
System32 only), so just deploy the DLL beside the plugin.

### Stage 2b — D3D11 zero-copy plugin (optional, Windows-only)

> **Prerequisite:** the SDK DLL must be built with the D3D11 path — see
> **Stage 1b** (`build_sdk_msvc.ps1 -EnableD3D11 ...`, with the OpenCL headers +
> `OpenCL.lib`). A default SDK build rejects the plugin's `process_texture` calls
> and the pixel tiers render a grey screen.

This path additionally compiles VLC's in-tree `d3d11_fmt.cpp` / `dxgi_fmt.c`
straight into the plugin, so they **must** come from the *same commit* as the player
as the `libvlccore` you link. Clone/checkout the VLC 4.0 source at that commit and
pass it as the third argument:

```bash
./scripts/build_vlc_plugin_hw_msys2.sh \
    /c/path/to/sdr2hdr_sdk/build/Release/sdr2hdr.dll \
    /c/path/to/sdr2hdr_sdk/inc \
    /c/sdr2hdr_build/vlc-src        # source @ matching player revision
```

This builds `samples/vlc/build-hw/libsdr2hdr_hw_plugin.dll` (module `sdr2hdr_hw`).
Like the CPU plugin it links `libvlccore` (plus `d3d11`/`d3dcompiler`) and loads
`sdr2hdr.dll` at runtime. See `samples/vlc/README.md` for details.

---

## Stage 3 — Assemble a local test folder

Back in PowerShell:

```powershell
cd sdr2hdr_sdk
.\scripts\package_portable.ps1 `
    -VLCPortable "C:\VLC-portable" `
    -OpenVINOBin "C:\openvino\runtime\bin\intel64\Release" `
    -TBBBin      "C:\openvino\runtime\3rdparty\tbb\bin" `
    -SdkDll      ".\build\Release\sdr2hdr.dll" `
    -PluginDll   ".\samples\vlc\build\libsdr2hdr_plugin.dll" `
    -Model       ".\models\balanced.onnx"
```

This copies the plugin, SDK, OpenVINO, oneTBB, and Microsoft runtime DLLs plus
`plugins.xml` into `plugins\video_filter\`, installs the model under `models\`,
writes `run-hdr.bat` and `run-hdr-log.bat`, and regenerates the VLC plugin cache
(`vlc-cache-gen.exe`).

> If you built the Stage 2b zero-copy plugin instead, point `-PluginDll` at
> `.\samples\vlc\build-hw\libsdr2hdr_hw_plugin.dll` and add `-FilterModule sdr2hdr_hw`
> (that module name is what the generated `run-hdr.bat` passes to `--video-filter`).

Use this folder for local testing only; do not upload it as a GitHub release
asset. The release path is `scripts/package_bootstrap.ps1`, which takes the local
VLC/CLI packages, licensing files, upstream URLs and archive hashes, and produces
a payload without standalone VLC/FFmpeg/OpenVINO/oneTBB binaries. Run
`Get-Help .\scripts\package_bootstrap.ps1 -Full` for its parameters. Publish the
reviewed payload as `sdr2hdr-samples.zip`; recipients run
`bootstrap.ps1` to download dependencies and assemble a fresh `sdr2hdr-apps`
folder. Microsoft runtime DLLs and incorporated LGPL VLC helpers still need
release approval and applicable notices/source materials.

---

## Verifying it works

Launch with logging to confirm the accelerator:
```bat
run-hdr-log.bat -vv yourclip.mp4
```
Look for: `sdr2hdr: running on NPU (1920x1080)` (or GPU/CPU). If you see
`--sdr2hdr-model ... is required`, the model path in the launcher is wrong.

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Plugin not listed / not loaded | MSVC-built plugin, or VLC/MSYS2 version mismatch. Rebuild plugin with MinGW matching your VLC. Re-run `vlc-cache-gen.exe`. |
| `create failed: model could not be loaded` | Missing `openvino_onnx_frontend.dll` or wrong model path. |
| `no usable device` | Missing plugin DLLs / `plugins.xml`, or missing NPU/GPU driver. |
| Falls back to CPU unexpectedly | NPU/iGPU driver not installed, or `openvino_intel_*_plugin.dll` not bundled. |
| Sample exits silently (exit code `-1073741515` / `0xC0000135`) | OpenVINO + TBB DLLs not on PATH. Run `setupvars.bat` in the **same cmd.exe session** (PowerShell's `& ...` call doesn't persist the PATH). |
| Zero-copy (`sdr2hdr_hw`) pixel tiers show a **grey screen** (performance tier fine) | The SDK DLL was built **without** the D3D11 path. The log shows `d3d_device ignored: SDK built without the D3D11 texture path` and `process_texture called but the shared-D3D GPU path was not enabled`. Rebuild the SDK with `-EnableD3D11` (Stage 1) and redeploy `sdr2hdr.dll`. |
| Output looks dark/banded | HDR not signalled by the output path — enable VLC 4.x HDR output. The filter already emits P010 / BT.2020 PQ (see `samples/vlc/README.md`). |

