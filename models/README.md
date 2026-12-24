# Models

Three ONNX models, one per tier. All take **u8 RGB** input (the `/255` is baked
in) and output **PQ / BT.2020** HDR.

| File | Tier (`sdr2hdr_variant`) | Input | Output |
|------|--------------------------|-------|--------|
| `quality.onnx` | `SDR2HDR_VARIANT_QUALITY` | `sdr_current` u8 `[1,3,H,W]` | `hdr_output` f32 `[1,3,H,W]` |
| `balanced.onnx` | `SDR2HDR_VARIANT_BALANCED` | `sdr_current` u8 `[1,3,H,W]` | `hdr_output` f32 `[1,3,H,W]` |
| `performance.onnx` | `SDR2HDR_VARIANT_PERFORMANCE` | `sdr_thumb` u8 `[1,3,S,S]` | `grid` f32 `[1,12,L,gh,gw]` |

`quality`/`balanced` are full pixel-domain models — the SDK runs them per frame.
`performance` is the **encoder only**: it outputs a small bilateral affine grid;
the per-pixel apply is a GPU shader (`sdr2hdr_grid_shader`) or the CPU reference
in `samples/cli`. Its layout is described in `performance.grid.json`.

The pixel models are exported at 1080p but OpenVINO reshapes them to the
`sdr2hdr_desc.width`/`height` you request at `sdr2hdr_create`.
