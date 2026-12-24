# CLI converter — `sdr2hdr_convert`

Headless SDR video → HDR10 file converter. A portable reference integration of
the SDK: it pipes frames through **ffmpeg** (decode SDR → process → encode HEVC
HDR10), so it needs no platform video APIs. The sample is tested on Windows.

For the prebuilt Windows sample, extract `sdr2hdr-samples.zip` from
GitHub Releases and run `bootstrap.ps1` in the extracted package folder. Setup
downloads pinned FFmpeg and OpenVINO/oneTBB binaries and creates an
`sdr2hdr-apps` folder inside the extracted package folder. Run `sdr2hdr_convert_app\run.bat INPUT OUTPUT` inside it.
The GitHub payload does not contain those downloaded dependency binaries.
The commands below describe direct SDK sample use after local setup or building.

```bash
sdr2hdr_convert --tier quality     --model ../models/quality.onnx     --input clip.mp4 --output clip_hdr.mp4
sdr2hdr_convert --tier balanced    --model ../models/balanced.onnx    --input clip.mp4 --output clip_hdr.mp4
sdr2hdr_convert --tier performance --model ../models/performance.onnx --input clip.mp4 --output clip_hdr.mp4
# optional: --device auto|npu|gpu|cpu   (default auto: NPU > iGPU > dGPU > CPU)
```

Output is 10-bit HEVC, PQ (SMPTE ST 2084), BT.2020 (HDR10).

**Requirements:** `ffmpeg` + `ffprobe` (built with `libx265`) on `PATH`.

**How it works**
- `ffprobe` reads the input width/height/fps.
- `ffmpeg` decodes the SDR clip to raw `rgb24` on a pipe.
- Each frame goes through the SDK:
  - *quality / balanced* → `sdr2hdr_process` returns the HDR frame directly.
  - *performance* → `sdr2hdr_encode_grid` returns the affine grid; the sample
    applies it per pixel on the CPU (`apply_grid_cpu`, the reference for the
    GPU shader) — fine for offline conversion.
- The HDR frames are piped as `rgb48le` to a second `ffmpeg` that encodes HDR10.

For real-time / GPU-accelerated playback, use the VLC plugin in `samples/vlc`.
