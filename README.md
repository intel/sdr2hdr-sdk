# SDR2HDR SDK

<sub><strong>Pre-production research prototype - not for production use.</strong> This project is
a proof of concept. The SDR2HDR executable, SDK/plugin DLLs, and bootstrap script
are not digitally signed. Windows or organizational security policies may
prevent execution. Verify the provided SHA-256 checksum before use and follow
your organization's approved execution process. Checksums verify file
integrity, not publisher identity.</sub>

---

An SDK that wraps ONNX **SDR → HDR** video models behind
[OpenVINO](https://docs.openvino.ai) and exposes a stable **C ABI** so any
application can add real-time AI HDR upconversion.

The SDK automatically picks the first available AI accelerator in this order:

> **NPU → integrated GPU → discrete GPU → CPU**

Output is **HDR10** signalling: PQ (SMPTE ST 2084) transfer, BT.2020 primaries.

## Preview

![SDR, SDR2HDR output, and ground-truth HDR comparison](doc/preview.jpg)
<sub><em>Note: This tonemapped SDR preview cannot reproduce HDR brightness or the full BT.2020
color gamut.</em></sub>

## Three tiers

The developer chooses a tier explicitly (`sdr2hdr_desc.variant`) and loads the
matching model from `models/`:

| Tier | Model | What it is |
|------|-------|------------|
| `SDR2HDR_VARIANT_QUALITY` | `models/quality.onnx` | Deband U-Net → SDR→HDR U-Net. Best quality. Default |
| `SDR2HDR_VARIANT_BALANCED` | `models/balanced.onnx` | Single lightweight SDR→HDR network. |
| `SDR2HDR_VARIANT_PERFORMANCE` | `models/performance.onnx` | HDRNet-style grid encoder + a GPU-shader (or CPU) apply. Least compute. |

The three ONNX models are bundled in `models/`.

```
sdr2hdr-sdk/
├── inc/sdr2hdr.h            # public C ABI (the only header you include)
├── src/sdr2hdr.cpp          # OpenVINO C++ implementation of the ABI
├── CMakeLists.txt           # builds libsdr2hdr + the C samples
├── models/                  # quality.onnx, balanced.onnx, performance.onnx (+ grid.json)
├── samples/
│   ├── minimal/             # smallest possible SDK usage (synthetic frame)
│   ├── cli/                 # headless SDR→HDR10 file converter (ffmpeg pipe)
│   └── vlc/                 # VLC 4.0 video-filter plugin (real-time GPU demo)
├── scripts/                 # Windows SDK + VLC plugin build / packaging helpers
├── doc/                     # INTEGRATION.md, BUILD_WINDOWS.md
├── LICENSE
└── THIRD_PARTY_LICENSES.md
```

## Build

Prerequisites: a C++17 compiler, CMake ≥ 3.16, and the [**OpenVINO Runtime**](https://www.intel.com/content/www/us/en/developer/articles/release-notes/openvino/2024-0.html) dev
package (2024.0 or newer). The CLI sample also needs `ffmpeg`/`ffprobe` on `PATH`.

Run in a Visual Studio Developer Command Prompt (`cmd.exe`). Replace
`[OpenVINO_InstallDir]` with your OpenVINO installation directory.

```bat
"[OpenVINO_InstallDir]\setupvars.bat"
cmake -S . -B build
cmake --build build --config Release -j
```

## Samples

For the Windows [CLI converter](samples/cli/README.md) and
[VLC playback demo](samples/vlc/README.md), download and extract the
`sdr2hdr-samples.zip` package from the latest release and run this single
command in PowerShell from the extracted package folder:

```powershell
.\bootstrap.ps1
```

Setup downloads hash-pinned VLC from VideoLAN, FFmpeg from Gyan's Windows build
service, and OpenVINO (including oneTBB) from Intel, assembles the bundled SDK/plugins/models, and runs CPU smoke
tests. It creates a new `sdr2hdr-apps` folder inside the extracted package folder without system installation
or compiling source. Microsoft runtime DLLs are already included in the package.
For VLC, run `run-hdr-quality.bat MEDIA`, `run-hdr-balanced.bat MEDIA`, or
`run-hdr-performance.bat MEDIA` from `sdr2hdr-apps\vlc-4.0.0-dev`. For conversion, run
`sdr2hdr-apps\sdr2hdr_convert_app\run.bat INPUT OUTPUT`. GPU/NPU playback requires
suitable drivers and hardware. Source-build instructions are in the sample
directories and [Windows build guide](doc/BUILD_WINDOWS.md).

## Use it in 4 calls

```c
#include "sdr2hdr.h"

sdr2hdr_desc d = {0};
d.struct_size = sizeof(d);
d.model_path  = "models/balanced.onnx";
d.width = 1920; d.height = 1080;
d.device = SDR2HDR_DEVICE_AUTO;
d.in_format = SDR2HDR_FMT_RGB8;
d.out_format = SDR2HDR_OUT_RGBA16_PQ;
d.variant = SDR2HDR_VARIANT_BALANCED;

sdr2hdr_context* ctx;
sdr2hdr_create(&d, &ctx);              // 1. once
sdr2hdr_process(ctx, &in, &out);        // 2. per frame (SDR in → HDR PQ out)
sdr2hdr_reset(ctx);                     // 3. on seek / scene cut
sdr2hdr_destroy(ctx);                   // 4. at shutdown
```

The Performance tier instead calls `sdr2hdr_encode_grid` + applies the grid via
`sdr2hdr_grid_shader` (GPU) or the CPU reference in `samples/cli`. See
[doc/INTEGRATION.md](doc/INTEGRATION.md).

## Supported Hardware

Windows x64 with OpenVINO-compatible Intel CPU/GPU/NPU; non-Intel devices are unvalidated.
VLC hardware playback requires Intel graphics; viewing HDR needs an HDR10 display with Windows HDR enabled. 
Choose **quality** for visual quality, **balanced** as a playback starting point, or **performance** for lower compute/power cost.

## Licensing

Copyright (c) 2026 Intel Corporation.

The Intel-authored SDK code and bundled models are licensed under the
[Apache License, Version 2.0](LICENSE). Third-party components retain their own
licenses. The SDK links OpenVINO; the separate VLC plugins link libvlccore and
load the SDK at runtime. The HW plugin also incorporates LGPL VLC helpers.
The CLI sample invokes ffmpeg as an external process. GitHub release payloads
exclude standalone VLC, FFmpeg, OpenVINO, and oneTBB binaries; setup downloads
them on the client. This does not by itself resolve license compatibility or
the incorporated helpers' source/relinking obligations. See
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) for the full inventory.

For security reports, follow [SECURITY.md](SECURITY.md).