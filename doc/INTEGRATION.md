# SDR2HDR SDK — Developer Integration Guide

This guide shows how to integrate the SDR2HDR SDK into a native application.
The entire public surface is the single header [`inc/sdr2hdr.h`](../inc/sdr2hdr.h).

## 1. Link the SDK

- Include `sdr2hdr.h`.
- Link against `sdr2hdr` (`libsdr2hdr.so` / `sdr2hdr.dll` / `sdr2hdr.lib`).
- Ship the OpenVINO Runtime libraries and the ONNX model with your app
  (see *Packaging* below).

## 2. Lifecycle

```
create ──▶ process ──▶ process ──▶ … ──▶ destroy
              ▲                     │
              └──── reset (seek) ◀──┘
```

| Call | When | Cost |
|---|---|---|
| `sdr2hdr_create`  | once per resolution | seconds (model compile) |
| `sdr2hdr_process` | every frame | one inference |
| `sdr2hdr_reset`   | seek / loop / scene cut | free (no-op for the single-frame models) |
| `sdr2hdr_destroy` | shutdown | — |

## 3. Choosing the accelerator

`SDR2HDR_DEVICE_AUTO` selects **NPU → iGPU → dGPU → CPU** automatically. Override
with `SDR2HDR_DEVICE_NPU/GPU/CPU`. If the requested device is unavailable the SDK
falls back to the AUTO order rather than failing. Query the actual device with
`sdr2hdr_device_name(ctx)`.

Rationale for the default order:
- **NPU** — most power-efficient, frees the GPU for compositing/display.
- **iGPU** — shares memory with the NPU/CPU; good fallback, no PCIe copies.
- **dGPU** — fastest raw compute but incurs host↔device transfers.
- **CPU** — always available; last resort.

## 4. Pixel formats

Input (8-bit interleaved, alpha ignored): `BGRA8`, `RGBA8`, `RGB8`, `BGR8`.

Output (always PQ / BT.2020):
- `SDR2HDR_OUT_RGBA16_PQ` — 16-bit RGBA, `code = pq_value * 65535`, `A = 65535`.
  Feed this to a 10-bit HDR encoder or an HDR swapchain.
- `SDR2HDR_OUT_RGB_F32_PQ` — 32-bit float RGB in `[0,1]` PQ; convenient for
  shaders / GPU upload.

`row_pitch = 0` means tightly packed. The caller allocates the output buffer:
`RGBA16` = `width*height*8` bytes; `RGB_F32` = `width*height*12` bytes.

## 5. Displaying the result as HDR

The SDK outputs PQ-encoded BT.2020 samples. To actually show HDR you must hand
those samples to an HDR-capable output and tell the OS the color space:

- **Direct3D / DXGI**: present into an `R10G10B10A2` or `R16G16B16A16_FLOAT`
  swapchain and set `DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020`.
- **OpenGL + DXGI interop**: upload as float and convert PQ→scRGB in a shader.
- **Encoding to file**: pipe `RGBA16`/`RGB48` to an encoder (e.g. `libx265`
  `yuv420p10le` with `color_trc=smpte2084 color_primaries=bt2020`).

If you present PQ samples to an SDR path they will look dark/banded — HDR
signalling is mandatory.

## 6. Threading

A context is **not** internally synchronized. Use one context per worker thread,
or serialize calls. A common pattern is a decode thread producing frames and one
inference thread owning the context.

## 7. Packaging

Ship alongside your binary:
- `sdr2hdr` shared library.
- OpenVINO Runtime libs (`openvino`, `openvino_intel_*_plugin`, TBB, and the
  NPU/GPU plugin dependencies) — copy from the OpenVINO `runtime/lib` and
  `runtime/3rdparty` folders.
- The ONNX model file.
- Optionally a pre-populated `cache_dir` per target GPU/NPU to skip first-run
  compile (note: NPU blobs are device- and driver-specific).

## 8. Error handling

Every entry point returns `sdr2hdr_status`; use `sdr2hdr_status_string()` for a
message. `create` returns `SDR2HDR_ERR_DEVICE` if no device could compile the
model, and `SDR2HDR_ERR_NO_MODEL` if the ONNX file is missing/invalid.

## 9. Adapting to your model

The SDK expects a single-input model producing one `[1,3,H,W]` PQ/BT.2020 output
— the `balanced.onnx` / `quality.onnx` exports in `models/`. A legacy two-input
temporal model (`current`, `previous`) is still auto-detected and supported (the
previous input is found by looking for `prev` in the input names); if your model
names differ, rename the ONNX inputs or adjust `in_cur_idx/in_prev_idx` in
`src/sdr2hdr.cpp`.
