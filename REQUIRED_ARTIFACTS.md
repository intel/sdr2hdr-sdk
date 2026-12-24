# Required artifacts

The SDK source and three ONNX models (`models/`) are included. The online release
payload contains the converter executable, SDK/plugin DLLs, models, helper
scripts, notices, and Microsoft runtime DLLs. It excludes standalone VLC,
FFmpeg, OpenVINO, and oneTBB binaries; `bootstrap.ps1` downloads pinned archives
and assembles the applications on the client. See
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

The prerequisites below are for building from source. Users of the prebuilt
online package do not need compilers or development headers.

## 1. OpenVINO Runtime (required)

Download the **OpenVINO Runtime** archive, 2024.0 or newer
(<https://storage.openvinotoolkit.org/repositories/openvino/packages/>). Extract
it (e.g. `C:\openvino`) and reference:

- `...\runtime\cmake`               → `-DOpenVINO_DIR` when building the SDK
- `...\runtime\bin\intel64\Release` → DLLs for local assembly (Windows)
- `...\runtime\3rdparty\tbb\bin`    → oneTBB DLLs for local assembly (Windows)

**Windows runtime files** (installed next to the CLI executable or in VLC's
`plugins\video_filter` directory by setup; the exact list is in `package.json`):

```
openvino.dll            openvino_c.dll
openvino_onnx_frontend.dll   <-- required to load .onnx
openvino_ir_frontend.dll
openvino_auto_plugin.dll     <-- required for AUTO device selection
openvino_auto_batch_plugin.dll   openvino_hetero_plugin.dll
openvino_intel_cpu_plugin.dll    openvino_intel_gpu_plugin.dll
openvino_intel_npu_plugin.dll
plugins.xml                  <-- must sit next to openvino.dll
tbb12.dll  tbbmalloc.dll  tbbmalloc_proxy.dll   (from 3rdparty\tbb\bin)
```

> The NPU path also needs the **Intel NPU driver** on the end-user machine (the
> NPU compiler ships with the driver). The iGPU path needs a recent Intel
> Graphics driver. CPU always works.

## 2. ffmpeg (required for the CLI converter)

`samples/cli/sdr2hdr_convert` shells out to **ffmpeg** + **ffprobe**, built with
**libx265** for HDR10 HEVC output. Put them on `PATH`. (libx265 is GPL — see
THIRD_PARTY_LICENSES.md.)

## 3. VLC + toolchains (only for the VLC sample)

- A **VLC 4.x portable** build to host the plugin (`vlc.exe`, `vlc-cache-gen.exe`).
- **MSVC** (VS 2019/2022 Build Tools) + CMake to build the SDK DLL.
- **MSYS2 / MinGW-w64** to build the VLC plugin — VLC's official Windows builds
  are MinGW, so an MSVC-built plugin will not load.

## 4. OpenCL C++ headers + import lib (only for the optional D3D11 zero-copy path)

When `-DSDR2HDR_ENABLE_D3D11=ON` the SDK uses OpenVINO's GPU remote-tensor API,
which needs the Khronos OpenCL C++ headers and an `OpenCL.lib` import library.
The OpenVINO archive does **not** bundle the raw `CL/` headers (only its own
`ocl_wrapper.hpp` shims), and your Intel GPU driver ships the `OpenCL.dll`
runtime but no import lib — so you supply both:

- **Headers:** clone `KhronosGroup/OpenCL-Headers` (`CL/cl.h`) and
  `KhronosGroup/OpenCL-CLHPP` (`CL/cl2.hpp`; alias `opencl.hpp` -> `cl2.hpp` if a
  checkout ships only the former). Pass both dirs to `-OpenCLInclude`.
- **`OpenCL.lib`:** generate an import lib from the system
  `C:\Windows\System32\OpenCL.dll` with `dumpbin`/`lib` (simpler than building the
  Khronos ICD loader). Pass it to `-OpenCLLib`.

See `doc/BUILD_WINDOWS.md` Stage 1b for the exact commands.
