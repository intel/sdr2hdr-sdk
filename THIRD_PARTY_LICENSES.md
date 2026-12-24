# Third-party licenses

The Intel-authored SDK code and bundled models are distributed under the
[Apache License, Version 2.0](LICENSE). Third-party components retain their own
licenses. Their source is not vendored in this repository; they are linked,
compiled into plugins, or invoked at build/run time. The online bootstrap
downloads external runtimes except for the bundled Microsoft runtime DLLs.
GitHub release payloads include the SDK/plugin DLLs, converter executable,
models, scripts, and notices, but no standalone VLC, FFmpeg, OpenVINO, or oneTBB
binaries. The HW plugin nevertheless incorporates third-party VLC helper code.

| Component | Role | How it is used | License |
|-----------|------|----------------|---------|
| **OpenVINO Runtime** (Intel) | AI inference backend | Linked by `libsdr2hdr`; downloaded on the client from Intel, not included as runtime binaries in the release payload. | Apache-2.0 |
| **oneTBB** | Parallel runtime dependency | Downloaded with the OpenVINO archive and installed locally. | Apache-2.0 |
| **ffmpeg** | SDR decode + HDR10 encode | Invoked as an **external process** by `samples/cli` (not linked). Must be built with `libx265`. | ffmpeg: LGPL-2.1+/GPL-2.0+; **libx265: GPL-2.0+** (or a commercial x265 license) |
| **VLC / libvlccore** | Media player host | Client downloads the pinned VLC build; S2H plugins link libvlccore. | LGPL-2.1+ (core); GPL-2.0+ and other licenses across player/modules; verify pinned build |
| **VLC D3D11 helpers** | HW plugin picture handling | `d3d11_fmt.cpp` and `dxgi_fmt.c` are compiled into the released HW plugin. | LGPL-2.1+ |
| **OpenCL C++ headers** (Khronos) | Optional D3D11 zero-copy path | Headers only, when `SDR2HDR_ENABLE_D3D11=ON`. | Apache-2.0 / MIT |
| **Microsoft Visual C++ v14 runtime** | Windows runtime support | Online bootstrap bundles unmodified `MSVCP140.dll`, `VCRUNTIME140.dll`, and `VCRUNTIME140_1.dll`. | Proprietary Microsoft Software License Terms; redistribution subject to applicable Visual Studio/Build Tools terms and REDIST list |

## Microsoft Visual C++ runtime notice

Microsoft Visual C++ v14 runtime, version 14.50.35719.0:
`MSVCP140.dll`, `VCRUNTIME140.dll`, and `VCRUNTIME140_1.dll`.

Copyright (c) Microsoft Corporation. All rights reserved.

These components are licensed by Microsoft and are not covered by the SDK's
Apache-2.0 license. Preserve all Microsoft and supplier notices in the files,
and any applicable separate third-party notices supplied with the official
runtime distribution. This component summary is not a Microsoft license grant
or a substitute for the applicable agreements.

- Runtime license terms: <https://aka.ms/VCRedistLicense>.
- Official runtime license document:
  <https://visualstudio.microsoft.com/wp-content/uploads/2026/07/Visual-C-V14-License-Redistributable_and_Runtime_ENU-2-1.docx>.
- Visual Studio/Build Tools license directory:
  <https://visualstudio.microsoft.com/license-terms/>.
- REDIST list and distribution conditions:
  <https://learn.microsoft.com/en-us/visualstudio/releases/2026/redistribution#visual-c-runtime-files>.

The current runtime terms prohibit removing, minimizing, blocking, or modifying
Microsoft or supplier notices. They do not prescribe a DLL-specific attribution
block or expressly require including the complete runtime EULA with these three
DLLs. Redistribution permission must be established separately under the
applicable Visual Studio/Build Tools agreement and REDIST list; the runtime EULA
alone does not grant it. Confirm the exact official release-file provenance,
licensing entitlement, and any accompanying notices before redistribution.

## ONNX models (`models/`)

The bundled `quality.onnx`, `balanced.onnx`, and `performance.onnx` are trained
weights. They are shipped under the same [LICENSE](LICENSE) as this SDK.

## Dataset attribution: Netflix Open Content

**Netflix Open Content**, provided by **Netflix**.

- Source: <https://opencontent.netflix.com/>
- License: [Creative Commons Attribution 4.0 International (CC BY 4.0)](https://creativecommons.org/licenses/by/4.0/).
- License text and disclaimer of warranties: <https://creativecommons.org/licenses/by/4.0/legalcode>.

This attribution credits the Netflix Open Content dataset, not the SDK code.
Dataset content remains subject to its applicable license and is not relicensed
under the SDK's Apache-2.0 license. This credit does not imply Netflix endorsement.

When sharing dataset assets or modified extracts, retain any supplied
asset-specific creator credits, copyright notices, license notices, and warranty
disclaimers. Identify the titles/assets shared, link to their source where
reasonably practicable, and indicate any modifications while retaining notices
of previous modifications. Include this attribution with those distributions.

## Notes on redistribution

- **FFmpeg/x265:** setup downloads an FFmpeg build with libx265 from Gyan's
  Windows build service. That FFmpeg build has GPL obligations; invoking it as a
  separate process does not automatically relicense the SDK under GPL. Preserve
  the downloaded build's notices and verify its exact license/build flags.
- **Client-side assembly:** standalone dependency binaries are downloaded rather
  than shipped in the GitHub payload. Do not publish the assembled application
  folder as a release asset under this plan. Downloading separately does not by
  itself establish compatibility or remove applicable license obligations.
- **Incorporated VLC code:** retain LGPL notices and provide the matching helper
  source and required rebuild/relink materials for the released HW plugin.
  The bootstrap pins VLC revision `1e8e165eb6490aff047ea8fa2416bdca51d7724f`;
  a source URL alone is not a completed corresponding-source delivery plan.
- Final release approval must cover the exact binaries, Microsoft runtime
  provenance/redistribution rights, third-party notices, and source obligations.
