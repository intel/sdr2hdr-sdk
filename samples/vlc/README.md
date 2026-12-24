# VLC SDR→HDR Demo Plugin

A VLC **video-filter** module that runs the SDR2HDR SDK inside VLC, so any SDR
video plays back as AI-generated HDR. This is the flagship SDK integration
sample. GitHub Releases ship an online bootstrap payload, not a complete VLC
installation; dependencies are downloaded and assembled on the client.

Files:
- `sdr2hdr_vlc_filter_vlc4.c` — the VLC **4.x** video-filter module (wraps the SDK).
- `sdr2hdr_vlc_d3d11.c` — optional Windows D3D11 zero-copy GPU filter (VLC 4.x).
- `CMakeLists.txt` — builds `libsdr2hdr_plugin`.

## 1. Prerequisites

- The SDR2HDR SDK built and installed (see the top-level `README.md`).
- OpenVINO Runtime.
- **VLC 4.x dev headers + `vlc-plugin.pc`** — from a VLC 4.0 SDK/nightly. The
  distro `libvlccore-dev` and the MSYS2 `mingw-w64-x86_64-vlc` package are VLC
  3.0.x and lack the 4.x module API. On Windows, use a VideoLAN **VLC 4.0.0-dev
  win64 nightly** and set `PKG_CONFIG_PATH` to its `sdk/lib/pkgconfig`.
- A **VLC 4.x** install to host the plugin (4.x is required for HDR output); its
  `libvlccore` must match the one you built against (libvlc ABI 12).

## 2. Build the plugin

```bash
source /opt/intel/openvino/setupvars.sh
cmake -S sdr2hdr_sdk/samples/vlc -B sdr2hdr_sdk/samples/vlc/build \
      -DSDR2HDR_SDK_DIR=$PWD/sdr2hdr_sdk/install \
      -DCMAKE_BUILD_TYPE=Release
cmake --build sdr2hdr_sdk/samples/vlc/build -j
```

Produces `libsdr2hdr_plugin.so` (Linux) / `libsdr2hdr_plugin.dll` (Windows),
built against the VLC 4.x module API.

If `pkg_check_modules(vlc-plugin)` can't find the 4.x `.pc`, set
`PKG_CONFIG_PATH` to the VLC 4.0 SDK's `sdk/lib/pkgconfig` first. On Windows use
the MinGW recipe in `doc/BUILD_WINDOWS.md` (Stage 2).

## 3. Install & run

Copy the plugin into VLC's `plugins/video_filter/` folder, then:

```bash
vlc --video-filter=sdr2hdr \
    --sdr2hdr-model=/path/to/models/balanced.onnx \
    --sdr2hdr-device=AUTO \
    input.mp4
```

`--sdr2hdr-device` accepts `AUTO` (NPU→iGPU→dGPU→CPU), `NPU`, `GPU`, or `CPU`.
Watch the VLC log (`-vv`) for `sdr2hdr: running on NPU (1920x1080)`.

## 4. Local assembly and online release

For the prebuilt Windows sample, extract `sdr2hdr-samples.zip` from
GitHub Releases and run `bootstrap.ps1`. It downloads pinned VLC, FFmpeg, and
OpenVINO/oneTBB archives and creates a sibling `sdr2hdr-apps` folder. No compiler
is needed. Use `vlc-4.0.0-dev\run-hdr.bat MEDIA` inside that folder.

The manual steps below are for local developer testing, not release packaging.

### Windows

1. Download the official **VLC portable/7-zip** build and extract it, e.g.
   `VLC-portable\`.
2. Copy the plugin:
   `libsdr2hdr_plugin.dll → VLC-portable\plugins\video_filter\`.
3. Copy the SDK + OpenVINO runtime DLLs beside the plugin
   (`VLC-portable\plugins\video_filter\`): `sdr2hdr.dll`, `openvino.dll`,
   `openvino_intel_npu_plugin.dll`, `openvino_intel_gpu_plugin.dll`,
   `openvino_intel_cpu_plugin.dll`, `tbb12.dll`, and the NPU/GPU dependency DLLs
   from the OpenVINO `runtime\bin\intel64\Release` folder.
4. Copy the model into `VLC-portable\models\`.
5. Rebuild the plugin cache: `VLC-portable\vlc-cache-gen.exe VLC-portable\plugins`.
6. Create a local launcher `run-hdr.bat`:
   ```bat
   @echo off
   "%~dp0vlc.exe" --video-filter=sdr2hdr ^
     --sdr2hdr-model="%~dp0models\balanced.onnx" ^
     --sdr2hdr-device=AUTO %*
   ```
7. Test locally with the required GPU/NPU drivers and HDR display. Do not upload
   this assembled folder as a release asset; use `scripts/package_bootstrap.ps1`
   as described in [the Windows build guide](../../doc/BUILD_WINDOWS.md).

### Linux

For local testing, use a folder + wrapper script that sets
`VLC_PLUGIN_PATH` to the bundled `plugins/` and `LD_LIBRARY_PATH` to the bundled
OpenVINO libs, then launches `vlc --video-filter=sdr2hdr ...`. A Linux binary
bundle is not part of the current Windows online-release plan.

## 5. HDR output fidelity (important)

The VLC 4.x filter outputs **10-bit P010 (BT.2020 primaries, PQ transfer)**, which
VLC 4.x's Direct3D11 output path presents as HDR10 on an HDR display. The optional
`sdr2hdr_vlc_d3d11.c` filter renders straight into 10-bit `R10G10B10A2` opaque
pictures for the lowest-overhead GPU path.

(The core SDK API emits `RGBA64` 16-bit or f32 PQ RGB; the P010 packing is done
by the VLC filter.)

### VLC 4.x API note

This plugin uses the VLC 4.x module API (`set_callback_video_filter(Open)` and a
`filter_t` `ops` table, rather than 3.x's `set_capability`+`set_callbacks`), so it
needs a VLC 4.x build tree / nightly for its headers and `libvlccore`.

## 6. Performance

On a Core Ultra NPU expect 1080p @ 130 fps; 2K @ 28 fps for Balanced tier.
For high resolutions, iGPU offers better performance (2K @ 46fps) from reduced
memory transfers. Performance tier has a negligible overhead of <2 ms/frame for
all resolutions. Each output frame costs one model inference, so that inference
must fit your frame budget (1/fps): pick a tier and model resolution whose
sustained throughput (fps) meets or exceeds the content's frame rate. For
example, Balanced at 1080p (130 fps) sustains 60 fps playback easily, but
Balanced at 2K on the NPU (28 fps) would drop frames — use the iGPU (46 fps) or
the Performance tier instead.
