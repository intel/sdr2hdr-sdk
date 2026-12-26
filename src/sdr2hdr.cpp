/*
 * SDR2HDR SDK - core implementation (OpenVINO C++ runtime).
 *
 * Wraps a single-frame ONNX SDR->HDR model (the shipped quality/balanced/
 * performance tiers all take one frame) and exposes the C ABI declared in
 * sdr2hdr.h. A legacy temporal two-input model is still auto-detected and
 * supported. Device auto-selection order: NPU > iGPU > dGPU > CPU.
 */
#include "sdr2hdr.h"

#include <openvino/openvino.hpp>
#include <openvino/core/preprocess/pre_post_process.hpp>
#include <openvino/runtime/intel_gpu/properties.hpp>
// The D3D11<->OpenVINO zero-copy texture path needs Khronos OpenCL C++ headers
// (CL/cl2.hpp) that the pip runtime omits; opt in with -DSDR2HDR_ENABLE_D3D11.
#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
#  include <openvino/runtime/intel_gpu/ocl/dx.hpp>   // ID3D11Device/Texture2D interop
#endif

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Context
// ---------------------------------------------------------------------------
struct sdr2hdr_context {
    ov::Core            core;
    ov::CompiledModel   compiled;
    ov::InferRequest    req;
    std::string         device_name;

    // --- Logging (never a silent fallback) ----------------------------------
    sdr2hdr_log_fn      log_cb   = nullptr;
    void*               log_user = nullptr;

    // --- Tier / model contract ---------------------------------------------
    sdr2hdr_variant     variant  = SDR2HDR_VARIANT_BALANCED;
    int                 prefer_p010 = 0;
    bool                is_grid  = false;   // Performance tier
    bool                temporal = false;   // model has a "previous frame" input
    bool                in_u8    = false;   // model input element type is u8 (in-graph /255)
    ov::element::Type   in_elem  = ov::element::f32;

    uint32_t            width  = 0;   // logical (caller) frame size
    uint32_t            height = 0;
    uint32_t            mwidth  = 0;  // compiled model input size (padded up to 16)
    uint32_t            mheight = 0;
    sdr2hdr_in_format   in_fmt  = SDR2HDR_FMT_BGRA8;
    sdr2hdr_out_format  out_fmt = SDR2HDR_OUT_RGBA16_PQ;

    // Pixel buffers, planar RGB NCHW at model (padded) size. Element size is
    // 1 (u8 model) or 4 (f32 model) bytes; stored as raw bytes.
    std::vector<uint8_t> cur;
    std::vector<uint8_t> prev;
    bool                 have_prev = false;
    bool                 io_bound  = false;  // sync input tensors pre-bound once (NPU-friendly)

    size_t              in_cur_idx  = 0;  // model input index for the current frame
    size_t              in_prev_idx = 1;  // model input index for the previous frame

    // --- Zero-copy GPU (D3D11 shared context) path --------------------------
    bool                gpu_texture = false;      // sdr2hdr_process_texture enabled
    bool                rgb_input   = false;      // input via shared RGBA buffer (input_rgb)
    ov::RemoteContext   remote_ctx;               // VA_SHARED context (holds the ID3D11Device)
    void*               d3d_dev = nullptr;        // ID3D11Device (for output copy-back)
    size_t              nv12_y_idx  = 0;          // compiled input index of the NV12 Y plane
    size_t              nv12_uv_idx = 1;          // compiled input index of the NV12 UV plane
    void*               nv12_snap = nullptr;      // single-slice STAGING NV12 for slice readback
    bool                tex_logged = false;       // one-shot decoder-vs-model dim log
    std::vector<uint8_t> hostY;                    // contiguous Y plane for the host input tensor
    std::vector<uint8_t> hostUV;                   // contiguous interleaved UV plane

    // --- Performance (grid) tier -------------------------------------------
    uint32_t             grid_coeffs = 0, grid_luma = 0, grid_gh = 0, grid_gw = 0;
    uint32_t             grid_in = 256;        // thumbnail edge the encoder expects
    bool                 grid_rgb_input = false; // encoder compiled on D3DContext (shared thumb buffer)
    std::vector<uint8_t> grid_thumb;           // planar u8 [3*grid_in*grid_in]
    std::vector<float>   grid_out;             // packed grid returned to the caller

    // --- Async throughput pipeline (num_requests > 0) -----------------------
    uint32_t                                 num_requests = 0;   // 0 => synchronous only
    uint32_t                                 pool_size = 0;      // = num_requests + 2 spares
    std::vector<ov::InferRequest>            reqs;               // request pool
    std::vector<std::vector<uint8_t>>        ring;               // ring_size preprocessed buffers
    uint32_t                                 ring_size = 0;      // = num_requests + 2
    uint32_t                                 ring_head = 0;      // next slot to write
    bool                                     async_have_prev = false;
    uint8_t*                                 async_prev_ptr = nullptr;  // F32_PLANAR zero-copy prev
    std::mutex                               free_mtx;           // guards free_reqs (release is cross-thread)
    std::deque<uint32_t>                     free_reqs;          // available request indices
    std::deque<std::pair<uint32_t, uint32_t>> inflight;          // (req_index, cur_slot), FIFO

    // --- Async GPU texture pipeline (per-request host NV12 + bound out buffer) --
    std::vector<std::vector<uint8_t>>        texHostY;           // pool_size contiguous Y planes
    std::vector<std::vector<uint8_t>>        texHostUV;          // pool_size interleaved UV planes
    std::deque<std::pair<uint32_t, void*>>   tex_inflight;       // (req_index, out ID3D11Buffer*), FIFO
};


// ---------------------------------------------------------------------------
// Device selection: NPU > iGPU > dGPU > CPU
// ---------------------------------------------------------------------------
namespace {

// --- Logging: every consequential path decision goes here (no silent fallback).
void sdk_log(const sdr2hdr_context* ctx, sdr2hdr_log_level lvl, const char* fmt, ...) {
    if (!ctx || !ctx->log_cb) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    ctx->log_cb(ctx->log_user, lvl, buf);
}

bool is_integrated_gpu(ov::Core& core, const std::string& dev) {
    try {
        return core.get_property(dev, ov::device::type) == ov::device::Type::INTEGRATED;
    } catch (...) {
        return false;  // if we cannot tell, treat as discrete
    }
}

std::string select_auto_device(ov::Core& core) {
    std::vector<std::string> devices;
    try { devices = core.get_available_devices(); } catch (...) {}

    // 1. NPU (any NPU.* entry)
    for (const auto& d : devices)
        if (d.rfind("NPU", 0) == 0) return d;

    // 2. integrated GPU, then 3. discrete GPU
    std::string igpu, dgpu;
    for (const auto& d : devices) {
        if (d.rfind("GPU", 0) != 0) continue;
        if (is_integrated_gpu(core, d)) { if (igpu.empty()) igpu = d; }
        else                            { if (dgpu.empty()) dgpu = d; }
    }
    if (!igpu.empty()) return igpu;
    if (!dgpu.empty()) return dgpu;

    // 4. CPU
    for (const auto& d : devices)
        if (d.rfind("CPU", 0) == 0) return d;

    return devices.empty() ? std::string("CPU") : devices.front();
}

std::string resolve_device(ov::Core& core, sdr2hdr_device pref) {
    switch (pref) {
        case SDR2HDR_DEVICE_NPU: return "NPU";
        case SDR2HDR_DEVICE_CPU: return "CPU";
        case SDR2HDR_DEVICE_GPU: {
            // Prefer the integrated GPU when several are present.
            std::vector<std::string> devices;
            try { devices = core.get_available_devices(); } catch (...) {}
            std::string dgpu;
            for (const auto& d : devices) {
                if (d.rfind("GPU", 0) != 0) continue;
                if (is_integrated_gpu(core, d)) return d;
                if (dgpu.empty()) dgpu = d;
            }
            return dgpu.empty() ? std::string("GPU") : dgpu;
        }
        case SDR2HDR_DEVICE_AUTO:
        default:
            return select_auto_device(core);
    }
}

int input_bytes_per_pixel(sdr2hdr_in_format f) {
    return (f == SDR2HDR_FMT_RGB8 || f == SDR2HDR_FMT_BGR8) ? 3 : 4;
}

// Interleaved 8-bit input -> planar RGB into `dst` at model (padded) size.
// Element type follows the model: u8 (raw 0..255, the graph divides by 255) or
// f32 ([0,1]). Right/bottom padding replicates the edge pixel.
// CPU sdr2hdr_process path ONLY; the shared-D3D XPU path folds NV12/RGB->NCHW +
// scale into the OpenVINO graph (optimal device kernels), so this never runs there.
void preprocess_frame(const sdr2hdr_context* ctx, const sdr2hdr_image* in, uint8_t* dst) {
    const uint32_t W = ctx->width, H = ctx->height, MW = ctx->mwidth, MH = ctx->mheight;
    const size_t   plane = static_cast<size_t>(MW) * MH;
    const int      bpp = input_bytes_per_pixel(ctx->in_fmt);
    const size_t   in_pitch = in->row_pitch ? in->row_pitch : static_cast<size_t>(W) * bpp;
    const uint8_t* src = static_cast<const uint8_t*>(in->data);

    // Hoist the pixel-format decision OUT of the per-pixel loop.
    int ro, bo;
    switch (ctx->in_fmt) {
        case SDR2HDR_FMT_BGRA8: case SDR2HDR_FMT_BGR8: ro = 2; bo = 0; break;
        default:                                       ro = 0; bo = 2; break;  // RGBA8/RGB8
    }
    const int   go = 1;
    const float inv255 = 1.0f / 255.0f;

    if (ctx->in_u8) {
        uint8_t* rC = dst; uint8_t* gC = dst + plane; uint8_t* bC = dst + 2 * plane;
        for (uint32_t y = 0; y < MH; ++y) {
            const uint32_t sy = y < H ? y : H - 1;
            const uint8_t* row = src + static_cast<size_t>(sy) * in_pitch;
            uint8_t* rr = rC + static_cast<size_t>(y) * MW;
            uint8_t* gg = gC + static_cast<size_t>(y) * MW;
            uint8_t* bb = bC + static_cast<size_t>(y) * MW;
            for (uint32_t x = 0; x < MW; ++x) {
                const uint8_t* px = row + static_cast<size_t>(x < W ? x : W - 1) * bpp;
                rr[x] = px[ro]; gg[x] = px[go]; bb[x] = px[bo];
            }
        }
    } else {
        float* rC = reinterpret_cast<float*>(dst);
        float* gC = rC + plane; float* bC = rC + 2 * plane;
        for (uint32_t y = 0; y < MH; ++y) {
            const uint32_t sy = y < H ? y : H - 1;
            const uint8_t* row = src + static_cast<size_t>(sy) * in_pitch;
            float* rr = rC + static_cast<size_t>(y) * MW;
            float* gg = gC + static_cast<size_t>(y) * MW;
            float* bb = bC + static_cast<size_t>(y) * MW;
            for (uint32_t x = 0; x < MW; ++x) {
                const uint8_t* px = row + static_cast<size_t>(x < W ? x : W - 1) * bpp;
                rr[x] = px[ro] * inv255; gg[x] = px[go] * inv255; bb[x] = px[bo] * inv255;
            }
        }
    }
}

// F32_PLANAR caller input (planar float [0,1], logical W*H per plane) -> padded
// model planes with edge replication.
// CPU path ONLY (sync sdr2hdr_process / async ring); the XPU texture path binds
// device buffers directly, so no host repack happens there.
void load_planar_f32(const sdr2hdr_context* ctx, const float* src, uint8_t* dstb) {
    const uint32_t W = ctx->width, H = ctx->height, MW = ctx->mwidth, MH = ctx->mheight;
    const size_t   plane = static_cast<size_t>(MW) * MH;
    const size_t   splane = static_cast<size_t>(W) * H;
    float* dst = reinterpret_cast<float*>(dstb);
    for (int c = 0; c < 3; ++c) {
        const float* sp = src + c * splane;
        float* dp = dst + c * plane;
        for (uint32_t y = 0; y < MH; ++y) {
            const uint32_t sy = y < H ? y : H - 1;
            const float* srow = sp + static_cast<size_t>(sy) * W;
            float* drow = dp + static_cast<size_t>(y) * MW;
            for (uint32_t x = 0; x < MW; ++x)
                drow[x] = srow[x < W ? x : W - 1];
        }
    }
}

// Model output (planar RGB PQ [0,1], padded plane stride MW*MH) -> requested
// output layout, cropped to the logical W*H.
// CPU sdr2hdr_process/collect path ONLY; on the XPU texture path the model writes
// the planar f32 result straight into the caller's shared buffer and the caller's
// GPU pack shader does this clamp/pack (optimal device ops), so this never runs.
void postprocess_frame(const sdr2hdr_context* ctx, const float* op, sdr2hdr_image* out) {
    const uint32_t W = ctx->width, H = ctx->height, MW = ctx->mwidth, MH = ctx->mheight;
    const size_t   plane = static_cast<size_t>(MW) * MH;
    const float* oR = op;
    const float* oG = op + plane;
    const float* oB = op + 2 * plane;
    auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };
    if (ctx->out_fmt == SDR2HDR_OUT_RGBA16_PQ) {
        const size_t out_pitch = out->row_pitch ? out->row_pitch : static_cast<size_t>(W) * 8;
        uint8_t* dst = static_cast<uint8_t*>(out->data);
        for (uint32_t y = 0; y < H; ++y) {
            uint16_t* row = reinterpret_cast<uint16_t*>(dst + static_cast<size_t>(y) * out_pitch);
            const size_t r0 = static_cast<size_t>(y) * MW;
            for (uint32_t x = 0; x < W; ++x) {
                row[4 * x + 0] = static_cast<uint16_t>(clamp01(oR[r0 + x]) * 65535.0f + 0.5f);
                row[4 * x + 1] = static_cast<uint16_t>(clamp01(oG[r0 + x]) * 65535.0f + 0.5f);
                row[4 * x + 2] = static_cast<uint16_t>(clamp01(oB[r0 + x]) * 65535.0f + 0.5f);
                row[4 * x + 3] = 65535;
            }
        }
    } else {  // SDR2HDR_OUT_RGB_F32_PQ
        const size_t out_pitch = out->row_pitch ? out->row_pitch : static_cast<size_t>(W) * 12;
        uint8_t* dst = static_cast<uint8_t*>(out->data);
        for (uint32_t y = 0; y < H; ++y) {
            float* row = reinterpret_cast<float*>(dst + static_cast<size_t>(y) * out_pitch);
            const size_t r0 = static_cast<size_t>(y) * MW;
            for (uint32_t x = 0; x < W; ++x) {
                row[3 * x + 0] = clamp01(oR[r0 + x]);
                row[3 * x + 1] = clamp01(oG[r0 + x]);
                row[3 * x + 2] = clamp01(oB[r0 + x]);
            }
        }
    }
    (void)MH;
}

// Box-average downscale of an interleaved 8-bit frame to a planar u8 RGB
// thumbnail of edge `ctx->grid_in` (Performance grid encoder input).
// CPU host-thumbnail fallback ONLY (sdr2hdr_encode_grid); the XPU path has the
// caller produce the thumbnail on the GPU (hardware mips / shared buffer) and feed
// it via sdr2hdr_encode_grid_buffer, so this never runs there.
void downscale_to_thumb(const sdr2hdr_context* ctx, const sdr2hdr_image* in, uint8_t* dst) {
    const uint32_t W = in->width, H = in->height, S = ctx->grid_in;
    const int      bpp = input_bytes_per_pixel(ctx->in_fmt);
    const size_t   in_pitch = in->row_pitch ? in->row_pitch : static_cast<size_t>(W) * bpp;
    const uint8_t* src = static_cast<const uint8_t*>(in->data);
    const size_t   plane = static_cast<size_t>(S) * S;
    int ro, bo;
    switch (ctx->in_fmt) {
        case SDR2HDR_FMT_BGRA8: case SDR2HDR_FMT_BGR8: ro = 2; bo = 0; break;
        default:                                       ro = 0; bo = 2; break;
    }
    const int go = 1;
    for (uint32_t dy = 0; dy < S; ++dy) {
        const uint32_t sy0 = static_cast<uint32_t>((uint64_t)dy * H / S);
        uint32_t sy1 = static_cast<uint32_t>((uint64_t)(dy + 1) * H / S);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (uint32_t dx = 0; dx < S; ++dx) {
            const uint32_t sx0 = static_cast<uint32_t>((uint64_t)dx * W / S);
            uint32_t sx1 = static_cast<uint32_t>((uint64_t)(dx + 1) * W / S);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            uint32_t ar = 0, ag = 0, ab = 0, cnt = 0;
            for (uint32_t sy = sy0; sy < sy1 && sy < H; ++sy) {
                const uint8_t* row = src + static_cast<size_t>(sy) * in_pitch;
                for (uint32_t sx = sx0; sx < sx1 && sx < W; ++sx) {
                    const uint8_t* px = row + static_cast<size_t>(sx) * bpp;
                    ar += px[ro]; ag += px[go]; ab += px[bo]; ++cnt;
                }
            }
            if (!cnt) cnt = 1;
            const size_t i = static_cast<size_t>(dy) * S + dx;
            dst[i]             = static_cast<uint8_t>(ar / cnt);
            dst[i + plane]     = static_cast<uint8_t>(ag / cnt);
            dst[i + 2 * plane] = static_cast<uint8_t>(ab / cnt);
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------
extern "C" {

SDR2HDR_API uint32_t sdr2hdr_version(void) {
    return (SDR2HDR_VERSION_MAJOR << 16) | (SDR2HDR_VERSION_MINOR << 8) | SDR2HDR_VERSION_PATCH;
}

SDR2HDR_API const char* sdr2hdr_status_string(sdr2hdr_status s) {
    switch (s) {
        case SDR2HDR_OK:              return "ok";
        case SDR2HDR_ERR_INVALID_ARG: return "invalid argument";
        case SDR2HDR_ERR_NO_MODEL:    return "model could not be loaded";
        case SDR2HDR_ERR_DEVICE:      return "no usable device / compile failed";
        case SDR2HDR_ERR_INFER:       return "inference failed";
        case SDR2HDR_ERR_UNSUPPORTED: return "unsupported configuration";
        case SDR2HDR_ERR_OOM:         return "out of memory";
    }
    return "unknown";
}

SDR2HDR_API const char* sdr2hdr_device_name(const sdr2hdr_context* ctx) {
    return ctx ? ctx->device_name.c_str() : "";
}

SDR2HDR_API sdr2hdr_status sdr2hdr_create(const sdr2hdr_desc* desc, sdr2hdr_context** out_ctx) {
    if (!desc || !out_ctx || !desc->model_path || desc->width == 0 || desc->height == 0)
        return SDR2HDR_ERR_INVALID_ARG;
    *out_ctx = nullptr;

    sdr2hdr_context* ctx = nullptr;
    try {
        ctx = new sdr2hdr_context();
        ctx->width   = desc->width;
        ctx->height  = desc->height;
        ctx->in_fmt  = desc->in_format;
        ctx->out_fmt = desc->out_format;

        // --- Optional desc fields (read only when struct_size covers them) ---
        const bool covers_opts = desc->struct_size >=
            offsetof(sdr2hdr_desc, d3d_device) + sizeof(desc->d3d_device);
        if (covers_opts) {
            ctx->variant     = desc->variant;
            ctx->log_cb      = desc->log_cb;
            ctx->log_user    = desc->log_user;
            ctx->prefer_p010 = desc->prefer_p010;
        }

        // --- Read the model & inspect its I/O contract ----------------------
        std::shared_ptr<ov::Model> model = ctx->core.read_model(desc->model_path);
        const size_t n_inputs = model->inputs().size();

        // The MODEL decides the tier: the Performance grid encoder emits a 5-D
        // grid [1,coeffs,L,gh,gw]; pixel (Quality/Balanced) models emit 4-D. So
        // callers need only pass the model -- `variant` is an optional label.
        {
            const ov::PartialShape& ops = model->output(0).get_partial_shape();
            const bool grid_out = ops.rank().is_static() && ops.rank().get_length() == 5;
            ctx->is_grid = grid_out;
            if (grid_out)
                ctx->variant = SDR2HDR_VARIANT_PERFORMANCE;
            else if (ctx->variant == SDR2HDR_VARIANT_PERFORMANCE)
                ctx->variant = SDR2HDR_VARIANT_BALANCED;  // model isn't a grid encoder
        }

        sdk_log(ctx, SDR2HDR_LOG_INFO, "sdr2hdr_create: tier=%s model=%s %ux%u",
                ctx->is_grid ? "performance/grid" : "pixel", desc->model_path,
                desc->width, desc->height);

        ctx->in_elem  = model->input(0).get_element_type();
        ctx->in_u8    = (ctx->in_elem == ov::element::u8);
        ctx->temporal = (!ctx->is_grid && n_inputs >= 2);

        if (ctx->in_u8 && ctx->in_fmt == SDR2HDR_FMT_F32_PLANAR) {
            sdk_log(ctx, SDR2HDR_LOG_ERROR,
                    "model input is u8 but in_format is F32_PLANAR; incompatible");
            delete ctx; return SDR2HDR_ERR_UNSUPPORTED;
        }

        // --- Resolve the target device (logged) -----------------------------
        // A verbatim device string (e.g. "GPU.1") takes precedence over the
        // coarse enum so callers can pin a specific accelerator.
        const bool has_device_str = desc->struct_size >=
            offsetof(sdr2hdr_desc, device_str) + sizeof(desc->device_str);
        const char* dev_str = has_device_str ? desc->device_str : nullptr;
#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
        const bool has_input_rgb = desc->struct_size >=
            offsetof(sdr2hdr_desc, input_rgb) + sizeof(desc->input_rgb);
        const bool want_rgb_in = has_input_rgb && desc->input_rgb != 0;
#endif
        auto is_auto_str = [](const char* s) {
            return s && (s[0]=='A'||s[0]=='a') && (s[1]=='U'||s[1]=='u') &&
                        (s[2]=='T'||s[2]=='t') && (s[3]=='O'||s[3]=='o') && s[4]=='\0';
        };
        if (dev_str && dev_str[0] && !is_auto_str(dev_str)) {
            ctx->device_name = dev_str;
            sdk_log(ctx, SDR2HDR_LOG_INFO, "device string override: %s", ctx->device_name.c_str());
        } else {
            ctx->device_name = resolve_device(ctx->core, desc->device);
            sdk_log(ctx, SDR2HDR_LOG_INFO, "device requested=%d resolved=%s",
                    (int)desc->device, ctx->device_name.c_str());
        }

        // --- Compile config -------------------------------------------------
        uint32_t nreq = covers_opts ? desc->num_async_requests : 0;
        if (nreq > 8) nreq = 8;
        if (ctx->is_grid) nreq = 0;  // grid tier is stateless single-shot

        ov::AnyMap cfg;
        if (desc->cache_dir && desc->cache_dir[0]) {
            std::string devkey;
            try {
                devkey = ctx->core.get_property(ctx->device_name,
                                                ov::device::full_name.name()).as<std::string>();
            } catch (...) {}
            // KNOWN ISSUE: the GPU plugin's cached blob, when reloaded, can render a
            // corrupt region (interlaced RGB band) while a fresh compile is correct
            // (seen on Arc). OpenVINO deserialization bug we can't fix -> skip the
            // disk cache for GPU targets (recompiles each launch). NPU/CPU keep the
            // cache (NPU compiles are slow). Override with SDR2HDR_FORCE_CACHE=1.
            const bool is_gpu = ctx->device_name.rfind("GPU", 0) == 0;
#ifdef _MSC_VER
            char* force_cache = nullptr;
            size_t force_cache_size = 0;
            const bool force = _dupenv_s(&force_cache, &force_cache_size, "SDR2HDR_FORCE_CACHE") == 0 &&
                               force_cache != nullptr;
            std::free(force_cache);
#else
            const bool force  = std::getenv("SDR2HDR_FORCE_CACHE") != nullptr;
#endif
            if (is_gpu && !force) {
                sdk_log(ctx, SDR2HDR_LOG_INFO,
                        "cache: disabled for GPU '%s' (blob-reload artifact); compiling fresh",
                        devkey.c_str());
            } else {
                const std::string key = std::string(desc->model_path) + "|" +
                                        ctx->device_name + "|" + devkey;
                std::string sub = std::string(desc->cache_dir) + "/" +
                    std::to_string(std::hash<std::string>{}(key));
                cfg[ov::cache_dir.name()] = sub;
                sdk_log(ctx, SDR2HDR_LOG_INFO, "cache: enabled for '%s' (%s) key-subdir=%s",
                        ctx->device_name.c_str(), devkey.c_str(), sub.c_str());
            }
        }
        cfg[ov::hint::performance_mode.name()] = nreq > 0
            ? ov::hint::PerformanceMode::THROUGHPUT
            : ov::hint::PerformanceMode::LATENCY;
        // Grid tier runs a tiny encoder far inside the per-frame budget, so bias the
        // GPU command queue toward POWER (LOW throttle). This lets the driver avoid
        // the low-latency busy-poll on completion that otherwise pins a host core at
        // a high P-state. Pixel tiers are left at the default (they're compute-bound).
        if (ctx->is_grid && ctx->device_name.rfind("GPU", 0) == 0) {
            cfg[ov::intel_gpu::hint::queue_throttle.name()] = ov::intel_gpu::hint::ThrottleLevel::LOW;
            cfg[ov::hint::model_priority.name()] = ov::hint::Priority::LOW;
        }

        auto compile_with_fallback = [&](std::shared_ptr<ov::Model>& m) {
            try {
                ctx->compiled = ctx->core.compile_model(m, ctx->device_name, cfg);
            } catch (...) {
                const std::string fb = select_auto_device(ctx->core);
                sdk_log(ctx, SDR2HDR_LOG_WARN, "compile on %s failed; falling back to %s",
                        ctx->device_name.c_str(), fb.c_str());
                ctx->device_name = fb;
                ctx->compiled = ctx->core.compile_model(m, ctx->device_name, cfg);
            }
        };

        if (ctx->is_grid) {
            // ---- Performance (grid) tier: fixed-shape encoder, no reshape ----
            const ov::Shape ishape = model->input(0).get_shape();   // [1,3,S,S]
            ctx->grid_in = ishape.size() >= 4 ? static_cast<uint32_t>(ishape[3]) : 256;
            const ov::Shape oshape = model->output(0).get_shape();  // [1,coeffs,L,gh,gw]
            if (oshape.size() == 5) {
                ctx->grid_coeffs = static_cast<uint32_t>(oshape[1]);
                ctx->grid_luma   = static_cast<uint32_t>(oshape[2]);
                ctx->grid_gh     = static_cast<uint32_t>(oshape[3]);
                ctx->grid_gw     = static_cast<uint32_t>(oshape[4]);
            }
            ctx->mwidth = ctx->grid_in; ctx->mheight = ctx->grid_in;

            // Optional zero-copy encoder input: with a shared D3D device on a GPU
            // target, compile the encoder on a D3DContext with an interleaved u8 RGB
            // (NHWC) input so the caller hands us a shared thumbnail BUFFER -- no
            // GPU->CPU thumbnail readback. Falls back to the host-thumbnail path
            // (encode on any device incl. NPU) if unavailable or it fails to compile.
#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
            {
                void* d3d_device = covers_opts ? desc->d3d_device : nullptr;
                const bool gpu_target = ctx->device_name.rfind("GPU", 0) == 0;
                if (d3d_device && gpu_target) {
                    try {
                        // Build on a CLONE: ppp.build() rewrites the input layout to
                        // NHWC in place, so a failed D3D compile here must not mutate
                        // the shared model -- the host-thumbnail fallback below needs
                        // the original NCHW graph (encode_grid feeds NCHW), else the
                        // grid comes out zero and the frame renders black.
                        auto gmodel = model->clone();
                        ov::preprocess::PrePostProcessor ppp(gmodel);
                        ppp.input().tensor().set_element_type(ov::element::u8).set_layout("NHWC");
                        if (!ctx->in_u8)
                            ppp.input().preprocess().convert_element_type(ov::element::f32).scale(255.0f);
                        ppp.input().model().set_layout("NCHW");
                        auto gm = ppp.build();
                        auto d3dctx = ov::intel_gpu::ocl::D3DContext(
                            ctx->core, static_cast<ID3D11Device*>(d3d_device));
                        ctx->compiled   = ctx->core.compile_model(gm, d3dctx, cfg);
                        ctx->remote_ctx = d3dctx;
                        ctx->d3d_dev    = d3d_device;
                        ctx->grid_rgb_input = true;
                    } catch (const std::exception& e) {
                        sdk_log(ctx, SDR2HDR_LOG_WARN,
                                "grid zero-copy compile failed (%s); using host thumbnail", e.what());
                    }
                }
            }
#endif
            if (!ctx->grid_rgb_input)
                compile_with_fallback(model);
            ctx->req = ctx->compiled.create_infer_request();

            ctx->grid_thumb.assign(3u * static_cast<size_t>(ctx->grid_in) * ctx->grid_in, 0);
            ctx->grid_out.assign(static_cast<size_t>(ctx->grid_coeffs) * ctx->grid_luma *
                                 ctx->grid_gh * ctx->grid_gw, 0.0f);
            sdk_log(ctx, SDR2HDR_LOG_INFO,
                    "grid tier: thumb=%u coeffs=%u luma=%u %ux%u on %s (input=%s)",
                    ctx->grid_in, ctx->grid_coeffs, ctx->grid_luma, ctx->grid_gh, ctx->grid_gw,
                    ctx->device_name.c_str(), ctx->grid_rgb_input ? "shared-buffer" : "host-thumb");
            *out_ctx = ctx;
            return SDR2HDR_OK;
        }

        // ---- Pixel tiers (Quality / Balanced) ------------------------------
        // Optional zero-copy GPU path: a shared D3D11 device was supplied, so we
        // fold NV12->RGB + layout on the GPU and run on decoder-owned memory.
        void* d3d_device = covers_opts ? desc->d3d_device : nullptr;
        if (d3d_device) {
#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
            if (ctx->temporal) {
                sdk_log(ctx, SDR2HDR_LOG_ERROR,
                        "d3d_device set but model is temporal; GPU texture path needs a single-frame model");
                delete ctx; return SDR2HDR_ERR_UNSUPPORTED;
            }
            const std::string dev_lc = ctx->device_name;
            if (dev_lc.rfind("GPU", 0) != 0) {
                sdk_log(ctx, SDR2HDR_LOG_ERROR,
                        "d3d_device set but resolved device is %s (need GPU) for the texture path",
                        ctx->device_name.c_str());
                delete ctx; return SDR2HDR_ERR_UNSUPPORTED;
            }
            // GPU path: the decoder pads the NV12 surface's row pitch to a 256-byte
            // multiple. create_tensor_nv12 reads the chroma plane at the model width,
            // so a width that isn't /256 makes pitch != width and the UV plane is read
            // at the wrong stride -> green cast (720p/1280 works, 540p/960 does not).
            // Pad model WIDTH to /256 and height to /16; the caller renders the decoder
            // frame into a matching padded NV12 and we crop the border off the output.
            {
                auto up16  = [](uint32_t v) -> uint32_t { return (v + 15u)  & ~15u;  };
                // The GPU plugin builds the NV12 image straight from the snapshot
                // texture (clCreateFromMediaSurfaceINTEL uses the texture's own
                // dimensions, not the passed width). We own the snapshot, so size
                // the model to the video's real width -- no 256 pad, hence no dead
                // (zero) columns that would skew the model's global tone stats
                // (that black pad, not pitch, was the whole-frame green).
                ctx->mwidth = up16(desc->width); ctx->mheight = up16(desc->height);
                const ov::PartialShape s{1, 3,
                                         static_cast<int64_t>(ctx->mheight),
                                         static_cast<int64_t>(ctx->mwidth)};
                std::map<std::string, ov::PartialShape> shapes;
                try {
                    for (const auto& in : model->inputs()) shapes[in.get_any_name()] = s;
                    model->reshape(shapes);
                } catch (const std::exception& e) {
                    sdk_log(ctx, SDR2HDR_LOG_ERROR,
                            "GPU path reshape to %ux%u failed: %s",
                            ctx->mwidth, ctx->mheight, e.what());
                    delete ctx; return SDR2HDR_ERR_UNSUPPORTED;
                }
                if (ctx->mwidth != desc->width || ctx->mheight != desc->height)
                    sdk_log(ctx, SDR2HDR_LOG_INFO,
                            "GPU path: model %ux%u -> %ux%u (16-aligned; host NV12 input)",
                            desc->width, desc->height, ctx->mwidth, ctx->mheight);
            }

            // Fold NV12(two-plane, HOST memory) -> RGB -> NCHW into the graph.
            // For an f32 model also convert element + scale 1/255; a u8 model
            // divides by 255 in-graph so we keep u8.
            try {
                ov::preprocess::PrePostProcessor ppp(model);
                auto& ti = ppp.input().tensor();
                if (want_rgb_in) {
                    // Zero-copy RGB input: the caller packs a TIGHT SDR RGB buffer
                    // (3 bytes/pixel, NV12->RGB done in a compute shader) and we bind
                    // it as a shared input remote tensor -- no NV12 surface, no host
                    // copy, no color convert. Layout NHWC [1,H,W,3] u8 -> model NCHW.
                    ti.set_element_type(ov::element::u8).set_layout("NHWC");
                    if (!ctx->in_u8)
                        ppp.input().preprocess().convert_element_type(ov::element::f32).scale(255.0f);
                    ppp.input().model().set_layout("NCHW");
                    ctx->rgb_input = true;
                } else {
                    // HOST NV12 input (not a shared surface): the OpenCL media-surface
                    // import (clCreateFromMediaSurfaceINTEL) mis-reads the UV plane of a
                    // single-slice NV12 (whole frame goes green) while reading the
                    // decoder's array surface fine -- and there's no array-slice arg, so
                    // it always samples slice 0 (ghosting). We instead map THIS slice to
                    // system memory and feed plain Y/UV tensors; inference still runs on
                    // the GPU and the output stays a zero-copy D3D buffer.
                    ti.set_element_type(ov::element::u8)
                      .set_color_format(ov::preprocess::ColorFormat::NV12_TWO_PLANES, {"y", "uv"});
                    ppp.input().preprocess().convert_color(ov::preprocess::ColorFormat::RGB);
                    if (!ctx->in_u8)
                        ppp.input().preprocess().convert_element_type(ov::element::f32).scale(255.0f);
                    ppp.input().model().set_layout("NCHW");
                }
                model = ppp.build();
            } catch (const std::exception& e) {
                sdk_log(ctx, SDR2HDR_LOG_ERROR, "%s preprocess build failed: %s",
                        want_rgb_in ? "RGB" : "NV12", e.what());
                delete ctx; return SDR2HDR_ERR_UNSUPPORTED;
            }

            try {
                auto d3dctx = ov::intel_gpu::ocl::D3DContext(
                    ctx->core, static_cast<ID3D11Device*>(d3d_device));
                ctx->remote_ctx = d3dctx;
                ctx->d3d_dev    = d3d_device;
                ctx->compiled   = ctx->core.compile_model(model, d3dctx, cfg);
            } catch (const std::exception& e) {
                sdk_log(ctx, SDR2HDR_LOG_ERROR, "compile on shared D3D context failed: %s", e.what());
                delete ctx; return SDR2HDR_ERR_DEVICE;
            }
            ctx->req = ctx->compiled.create_infer_request();

            // Locate the Y / UV plane inputs by sub-name (fallback to order).
            // The RGB path has a single input (index 0); skip plane detection.
            if (!ctx->rgb_input)
            for (size_t i = 0; i < ctx->compiled.inputs().size(); ++i) {
                bool is_uv = false, is_y = false;
                for (const auto& nm : ctx->compiled.input(i).get_names()) {
                    if (nm.find("uv") != std::string::npos) is_uv = true;
                    else if (nm.find("/y") != std::string::npos || nm == "y") is_y = true;
                }
                if (is_uv) ctx->nv12_uv_idx = i; else if (is_y) ctx->nv12_y_idx = i;
            }
            ctx->gpu_texture = true;
            // Optional async pipeline: a pool of infer requests so several frames
            // overlap on the GPU (submit/collect). The NV12 host path also needs a
            // per-request host Y/UV staging buffer; the zero-copy RGB path binds the
            // caller's shared buffer directly, so it needs no host staging.
            if (nreq > 0) {
                ctx->num_requests = nreq;
                ctx->pool_size = nreq + 2;   // 2 spares so submit never starves
                ctx->reqs.reserve(ctx->pool_size);
                for (uint32_t i = 0; i < ctx->pool_size; ++i)
                    ctx->reqs.push_back(ctx->compiled.create_infer_request());
                if (!ctx->rgb_input) {
                    ctx->texHostY.assign(ctx->pool_size,
                        std::vector<uint8_t>(static_cast<size_t>(ctx->mwidth) * ctx->mheight, 0));
                    ctx->texHostUV.assign(ctx->pool_size,
                        std::vector<uint8_t>(static_cast<size_t>(ctx->mwidth) * (ctx->mheight / 2), 0));
                }
                for (uint32_t i = 0; i < ctx->pool_size; ++i) ctx->free_reqs.push_back(i);
            }
            sdk_log(ctx, SDR2HDR_LOG_INFO,
                    "GPU texture path enabled: %s %ux%u -> %s model (yidx=%zu uvidx=%zu, async=%u)",
                    ctx->rgb_input ? "RGB-buffer" : "NV12",
                    ctx->mwidth, ctx->mheight, ctx->in_u8 ? "u8" : "f32",
                    ctx->nv12_y_idx, ctx->nv12_uv_idx, nreq);
            // Report the actual GPU scheduling the plugin chose so we can tell
            // whether THROUGHPUT gave >1 stream (a shared context may force 1).
            try {
                const uint32_t opt = ctx->compiled.get_property(ov::optimal_number_of_infer_requests);
                int nstreams = -1;
                try { nstreams = ctx->compiled.get_property(ov::num_streams).num; } catch (...) {}
                sdk_log(ctx, SDR2HDR_LOG_INFO,
                        "GPU compile: perf_hint=%s optimal_infer_requests=%u num_streams=%d",
                        nreq > 0 ? "THROUGHPUT" : "LATENCY", opt, nstreams);
            } catch (...) {}
            *out_ctx = ctx;
            return SDR2HDR_OK;
#else
            sdk_log(ctx, SDR2HDR_LOG_WARN,
                    "d3d_device ignored: SDK built without the D3D11 texture path "
                    "(rebuild with -DSDR2HDR_ENABLE_D3D11); using CPU sdr2hdr_process");
#endif
        }

        // Reshape to [1,3,H',W'] with H',W' rounded UP to a multiple of 16 so
        // U-Net skip concats stay aligned; the pad is replicated on input and
        // cropped on output.
        auto up16 = [](uint32_t v) -> uint32_t { return (v + 15u) & ~15u; };
        ctx->mwidth  = up16(desc->width);
        ctx->mheight = up16(desc->height);
        if (ctx->mwidth != desc->width || ctx->mheight != desc->height)
            sdk_log(ctx, SDR2HDR_LOG_INFO, "padding %ux%u -> %ux%u (div16 align, cropped on output)",
                    desc->width, desc->height, ctx->mwidth, ctx->mheight);
        {
            const ov::PartialShape s{1, 3,
                                     static_cast<int64_t>(ctx->mheight),
                                     static_cast<int64_t>(ctx->mwidth)};
            std::map<std::string, ov::PartialShape> shapes;
            try {
                for (const auto& in : model->inputs())
                    shapes[in.get_any_name()] = s;
                model->reshape(shapes);
            } catch (const std::exception& e) {
                sdk_log(ctx, SDR2HDR_LOG_ERROR, "reshape to %ux%u failed: %s",
                        ctx->mwidth, ctx->mheight, e.what());
                delete ctx; return SDR2HDR_ERR_UNSUPPORTED;
            }
        }

        const size_t esz   = ctx->in_u8 ? 1u : 4u;
        const size_t bytes = 3u * static_cast<size_t>(ctx->mwidth) * ctx->mheight * esz;
        ctx->cur.assign(bytes, 0);
        if (ctx->temporal) ctx->prev.assign(bytes, 0);

        compile_with_fallback(model);
        ctx->req = ctx->compiled.create_infer_request();

        // --- Identify which input is "previous" (only if temporal) ----------
        if (ctx->temporal) {
            for (size_t i = 0; i < ctx->compiled.inputs().size(); ++i) {
                bool is_prev = false;
                for (const auto& name : ctx->compiled.input(i).get_names())
                    if (name.find("prev") != std::string::npos) { is_prev = true; break; }
                if (is_prev) ctx->in_prev_idx = i; else ctx->in_cur_idx = i;
            }
        } else {
            ctx->in_cur_idx = 0;
        }

        sdk_log(ctx, SDR2HDR_LOG_INFO,
                "pixel tier: input=%s %s on %s out_format=%d prefer_p010=%d",
                ctx->in_u8 ? "u8" : "f32", ctx->temporal ? "temporal" : "single-frame",
                ctx->device_name.c_str(), (int)ctx->out_fmt, ctx->prefer_p010);

        // --- Pre-bind sync I/O once (staged/NPU: avoid per-frame tensor setup) --
        if (nreq == 0) {
            const ov::Shape shape{1, 3, ctx->mheight, ctx->mwidth};
            ctx->req.set_input_tensor(ctx->in_cur_idx, ov::Tensor(ctx->in_elem, shape, ctx->cur.data()));
            if (ctx->temporal)
                ctx->req.set_input_tensor(ctx->in_prev_idx, ov::Tensor(ctx->in_elem, shape, ctx->prev.data()));
            ctx->io_bound = true;
        }

        // --- Async throughput pipeline --------------------------------------
        if (nreq > 0) {
            ctx->num_requests = nreq;
            // Two SPARE requests beyond the in-flight depth: with the zero-copy
            // sdr2hdr_collect_view path a collected frame stays checked-out until
            // the caller finishes packing it, so keep spares so submit never
            // starves waiting on a not-yet-released request.
            ctx->pool_size = nreq + 2;
            ctx->reqs.reserve(ctx->pool_size);
            for (uint32_t i = 0; i < ctx->pool_size; ++i)
                ctx->reqs.push_back(ctx->compiled.create_infer_request());
            // F32_PLANAR is zero-copy ONLY when no padding is needed (caller owns
            // the exact-size buffers). Otherwise fall back to a ring we pad into.
            const bool zero_copy = (ctx->in_fmt == SDR2HDR_FMT_F32_PLANAR) &&
                                   (ctx->mwidth == desc->width) && (ctx->mheight == desc->height);
            if (zero_copy) {
                ctx->ring_size = 0;
            } else {
                ctx->ring_size = ctx->pool_size + 1;         // enough to keep in-flight + prev
                ctx->ring.assign(ctx->ring_size, std::vector<uint8_t>(bytes, 0));
            }
            for (uint32_t i = 0; i < ctx->pool_size; ++i) ctx->free_reqs.push_back(i);
        }

        *out_ctx = ctx;
        return SDR2HDR_OK;
    } catch (const std::bad_alloc&) {
        delete ctx;
        return SDR2HDR_ERR_OOM;
    } catch (...) {
        delete ctx;
        return SDR2HDR_ERR_DEVICE;
    }
}

SDR2HDR_API sdr2hdr_status sdr2hdr_process(sdr2hdr_context* ctx,
                                           const sdr2hdr_image* in,
                                           sdr2hdr_image* out) {
    if (!ctx || !in || !out || !in->data || !out->data)
        return SDR2HDR_ERR_INVALID_ARG;
    if (ctx->is_grid) {
        sdk_log(ctx, SDR2HDR_LOG_ERROR,
                "sdr2hdr_process called on a Performance context; use sdr2hdr_encode_grid");
        return SDR2HDR_ERR_UNSUPPORTED;
    }
    if (ctx->gpu_texture) {
        sdk_log(ctx, SDR2HDR_LOG_ERROR,
                "sdr2hdr_process called on a GPU-texture context; use sdr2hdr_process_texture");
        return SDR2HDR_ERR_UNSUPPORTED;
    }
    if (in->width != ctx->width || in->height != ctx->height ||
        out->width != ctx->width || out->height != ctx->height)
        return SDR2HDR_ERR_INVALID_ARG;

    const uint32_t MW = ctx->mwidth, MH = ctx->mheight;

    try {
        // --- Preprocess -> planar (u8 or f32) at padded model size ----------
        if (ctx->in_fmt == SDR2HDR_FMT_F32_PLANAR)
            load_planar_f32(ctx, static_cast<const float*>(in->data), ctx->cur.data());
        else
            preprocess_frame(ctx, in, ctx->cur.data());
        if (ctx->temporal && !ctx->have_prev)
            std::copy(ctx->cur.begin(), ctx->cur.end(), ctx->prev.begin());

        // --- Inference (input tensors were pre-bound at create) -------------
        if (!ctx->io_bound) {
            const ov::Shape shape{1, 3, MH, MW};
            ctx->req.set_input_tensor(ctx->in_cur_idx, ov::Tensor(ctx->in_elem, shape, ctx->cur.data()));
            if (ctx->temporal)
                ctx->req.set_input_tensor(ctx->in_prev_idx, ov::Tensor(ctx->in_elem, shape, ctx->prev.data()));
        }
        ctx->req.infer();

        const ov::Tensor o = ctx->req.get_output_tensor(0);
        postprocess_frame(ctx, o.data<const float>(), out);

        // --- Advance temporal state -----------------------------------------
        if (ctx->temporal) {
            std::copy(ctx->cur.begin(), ctx->cur.end(), ctx->prev.begin());
            ctx->have_prev = true;
        }
        return SDR2HDR_OK;
    } catch (...) {
        return SDR2HDR_ERR_INFER;
    }
}

SDR2HDR_API sdr2hdr_status sdr2hdr_submit(sdr2hdr_context* ctx, const sdr2hdr_image* in) {
    if (!ctx || !in || !in->data)  return SDR2HDR_ERR_INVALID_ARG;
    if (ctx->num_requests == 0)    return SDR2HDR_ERR_UNSUPPORTED;
    if (in->width != ctx->width || in->height != ctx->height)
        return SDR2HDR_ERR_INVALID_ARG;

    try {
        const ov::Shape shape{1, 3, ctx->mheight, ctx->mwidth};

        uint32_t r;
        {
            std::lock_guard<std::mutex> lk(ctx->free_mtx);
            if (ctx->free_reqs.empty()) return SDR2HDR_ERR_INFER;  // pipeline full; collect first
            r = ctx->free_reqs.front();
            ctx->free_reqs.pop_front();
        }

        ov::Tensor t_cur, t_prev;
        uint32_t   slot = 0;
        if (ctx->ring_size == 0) {
            // Zero-copy F32_PLANAR (no padding): the caller owns the exact-size
            // planar float buffer and keeps it valid until this frame -- and the
            // next, which references it as "previous" -- has been collected.
            uint8_t* cur_ptr  = static_cast<uint8_t*>(in->data);
            uint8_t* prev_ptr = ctx->async_have_prev ? ctx->async_prev_ptr : cur_ptr;
            t_cur  = ov::Tensor(ctx->in_elem, shape, cur_ptr);
            if (ctx->temporal) t_prev = ov::Tensor(ctx->in_elem, shape, prev_ptr);
            ctx->async_prev_ptr = cur_ptr;
        } else {
            slot = ctx->ring_head;
            if (ctx->in_fmt == SDR2HDR_FMT_F32_PLANAR)
                load_planar_f32(ctx, static_cast<const float*>(in->data), ctx->ring[slot].data());
            else
                preprocess_frame(ctx, in, ctx->ring[slot].data());
            const uint32_t prev_slot = ctx->async_have_prev
                ? (slot + ctx->ring_size - 1) % ctx->ring_size
                : slot;
            t_cur  = ov::Tensor(ctx->in_elem, shape, ctx->ring[slot].data());
            if (ctx->temporal) t_prev = ov::Tensor(ctx->in_elem, shape, ctx->ring[prev_slot].data());
            ctx->ring_head = (slot + 1) % ctx->ring_size;
        }

        ctx->reqs[r].set_input_tensor(ctx->in_cur_idx,  t_cur);
        if (ctx->temporal) ctx->reqs[r].set_input_tensor(ctx->in_prev_idx, t_prev);
        ctx->reqs[r].start_async();

        ctx->inflight.push_back(std::make_pair(r, slot));
        ctx->async_have_prev = true;
        return SDR2HDR_OK;
    } catch (...) {
        return SDR2HDR_ERR_INFER;
    }
}

SDR2HDR_API sdr2hdr_status sdr2hdr_collect(sdr2hdr_context* ctx, sdr2hdr_image* out) {
    if (!ctx || !out || !out->data) return SDR2HDR_ERR_INVALID_ARG;
    if (ctx->num_requests == 0)     return SDR2HDR_ERR_UNSUPPORTED;
    if (out->width != ctx->width || out->height != ctx->height)
        return SDR2HDR_ERR_INVALID_ARG;
    if (ctx->inflight.empty())      return SDR2HDR_ERR_INFER;  // nothing to collect

    try {
        const std::pair<uint32_t, uint32_t> e = ctx->inflight.front();
        ctx->inflight.pop_front();
        ctx->reqs[e.first].wait();
        const ov::Tensor o = ctx->reqs[e.first].get_output_tensor(0);
        postprocess_frame(ctx, o.data<const float>(), out);
        {
            std::lock_guard<std::mutex> lk(ctx->free_mtx);
            ctx->free_reqs.push_back(e.first);
        }
        return SDR2HDR_OK;
    } catch (...) {
        return SDR2HDR_ERR_INFER;
    }
}

SDR2HDR_API sdr2hdr_status sdr2hdr_collect_view(sdr2hdr_context* ctx,
                                                const float** out_planar,
                                                void** out_token) {
    if (!ctx || !out_planar || !out_token) return SDR2HDR_ERR_INVALID_ARG;
    if (ctx->num_requests == 0)             return SDR2HDR_ERR_UNSUPPORTED;
    if (ctx->inflight.empty())              return SDR2HDR_ERR_INFER;  // nothing to collect

    try {
        const std::pair<uint32_t, uint32_t> e = ctx->inflight.front();
        ctx->inflight.pop_front();
        ctx->reqs[e.first].wait();
        const ov::Tensor o = ctx->reqs[e.first].get_output_tensor(0);
        // Hand back the raw planar output; the request stays checked out (NOT
        // returned to free_reqs) until sdr2hdr_release, so this data stays valid.
        *out_planar = o.data<const float>();
        *out_token  = reinterpret_cast<void*>(static_cast<uintptr_t>(e.first) + 1);
        return SDR2HDR_OK;
    } catch (...) {
        return SDR2HDR_ERR_INFER;
    }
}

SDR2HDR_API sdr2hdr_status sdr2hdr_release(sdr2hdr_context* ctx, void* token) {
    if (!ctx || !token)         return SDR2HDR_ERR_INVALID_ARG;
    if (ctx->num_requests == 0) return SDR2HDR_ERR_UNSUPPORTED;
    const uintptr_t v = reinterpret_cast<uintptr_t>(token);
    const uint32_t  r = static_cast<uint32_t>(v - 1);
    if (r >= ctx->pool_size)    return SDR2HDR_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(ctx->free_mtx);
    ctx->free_reqs.push_back(r);
    return SDR2HDR_OK;
}

SDR2HDR_API uint32_t sdr2hdr_pipeline_depth(const sdr2hdr_context* ctx) {
    return ctx ? ctx->num_requests : 0;
}

SDR2HDR_API sdr2hdr_status sdr2hdr_reset(sdr2hdr_context* ctx) {
    if (!ctx) return SDR2HDR_ERR_INVALID_ARG;
    ctx->have_prev = false;
    ctx->async_have_prev = false;
    ctx->async_prev_ptr = nullptr;
    return SDR2HDR_OK;
}

SDR2HDR_API sdr2hdr_status sdr2hdr_get_info(const sdr2hdr_context* ctx, sdr2hdr_info* out_info) {
    if (!ctx || !out_info) return SDR2HDR_ERR_INVALID_ARG;
    sdr2hdr_info info;
    std::memset(&info, 0, sizeof(info));
    info.struct_size     = sizeof(sdr2hdr_info);
    info.variant         = ctx->variant;
    info.is_grid         = ctx->is_grid ? 1 : 0;
    info.temporal        = ctx->temporal ? 1 : 0;
    info.input_is_u8     = ctx->in_u8 ? 1 : 0;
    info.has_texture_io  = ctx->gpu_texture ? 1 : 0;
    info.prefer_p010     = ctx->prefer_p010;
    info.proc_width      = ctx->width;
    info.proc_height     = ctx->height;
    info.model_width     = ctx->mwidth;
    info.model_height    = ctx->mheight;
    info.grid_coeffs     = ctx->grid_coeffs;
    info.grid_luma_bins  = ctx->grid_luma;
    info.grid_h          = ctx->grid_gh;
    info.grid_w          = ctx->grid_gw;
    info.grid_input_size = ctx->is_grid ? ctx->grid_in : 0;
    info.grid_zero_copy_input = ctx->grid_rgb_input ? 1 : 0;
    std::snprintf(info.device, sizeof(info.device), "%s", ctx->device_name.c_str());

    // Forward-compatible: honour the caller's declared struct size.
    size_t want = out_info->struct_size ? out_info->struct_size : sizeof(sdr2hdr_info);
    if (want > sizeof(info)) want = sizeof(info);
    std::memcpy(out_info, &info, want);
    out_info->struct_size = static_cast<uint32_t>(want);
    return SDR2HDR_OK;
}

SDR2HDR_API sdr2hdr_status sdr2hdr_encode_grid(sdr2hdr_context* ctx,
                                               const sdr2hdr_image* in,
                                               sdr2hdr_grid* out_grid) {
    if (!ctx || !in || !in->data || !out_grid || in->width == 0 || in->height == 0)
        return SDR2HDR_ERR_INVALID_ARG;
    if (!ctx->is_grid) {
        sdk_log(ctx, SDR2HDR_LOG_ERROR,
                "sdr2hdr_encode_grid called on a non-Performance context");
        return SDR2HDR_ERR_UNSUPPORTED;
    }
    try {
        // SDK-side downscale to the encoder's thumbnail (cheap; the expensive
        // per-pixel affine apply is the caller's GPU shader, not this call).
        downscale_to_thumb(ctx, in, ctx->grid_thumb.data());
        const ov::Shape shape{1, 3, ctx->grid_in, ctx->grid_in};
        ov::Tensor t(ov::element::u8, shape, ctx->grid_thumb.data());
        ctx->req.set_input_tensor(0, t);
        ctx->req.infer();

        const ov::Tensor o = ctx->req.get_output_tensor(0);
        const float* gp = o.data<const float>();
        std::copy(gp, gp + ctx->grid_out.size(), ctx->grid_out.begin());

        out_grid->coeffs    = ctx->grid_coeffs;
        out_grid->luma_bins = ctx->grid_luma;
        out_grid->grid_h    = ctx->grid_gh;
        out_grid->grid_w    = ctx->grid_gw;
        out_grid->count     = ctx->grid_out.size();
        out_grid->data      = ctx->grid_out.data();
        return SDR2HDR_OK;
    } catch (...) {
        return SDR2HDR_ERR_INFER;
    }
}

// Zero-copy variant of encode_grid: the caller hands us the thumbnail already in a
// shared ID3D11Buffer (interleaved u8 RGB, NHWC [1,S,S,3]) -- no GPU->CPU readback.
// Enabled only when the encoder was compiled on a D3DContext (GPU target).
static void flush_immediate(sdr2hdr_context* ctx);   // defined below
SDR2HDR_API sdr2hdr_status sdr2hdr_encode_grid_buffer(sdr2hdr_context* ctx,
                                                      void* thumb_buffer,
                                                      sdr2hdr_grid* out_grid) {
    if (!ctx || !thumb_buffer || !out_grid) return SDR2HDR_ERR_INVALID_ARG;
    if (!ctx->is_grid || !ctx->grid_rgb_input) return SDR2HDR_ERR_UNSUPPORTED;
#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
    try {
        auto d3dctx = ctx->remote_ctx.as<ov::intel_gpu::ocl::D3DContext>();
        const uint32_t S = ctx->grid_in;
        auto in = d3dctx.create_tensor(ov::element::u8, ov::Shape{1, S, S, 3},
                                       static_cast<ID3D11Buffer*>(thumb_buffer));
        ctx->req.set_input_tensor(in);
        // On a remote (D3D) context the DEFAULT output is device memory, so
        // get_output_tensor().data() would read garbage -> bind a HOST output.
        ov::Tensor host_out(ov::element::f32, ctx->compiled.output(0).get_shape());
        ctx->req.set_output_tensor(host_out);
        // Submit the caller's compute-shader thumbnail write to the GPU BEFORE OV
        // acquires the shared buffer; otherwise the encoder samples the PREVIOUS
        // frame's thumbnail (garbage on frame 0 -> a washed grid that persists when
        // the grid is cached, e.g. --sdr2hdr-grid-interval=0).
        flush_immediate(ctx);
        ctx->req.infer();

        const float* gp = host_out.data<const float>();
        std::copy(gp, gp + ctx->grid_out.size(), ctx->grid_out.begin());

        out_grid->coeffs    = ctx->grid_coeffs;
        out_grid->luma_bins = ctx->grid_luma;
        out_grid->grid_h    = ctx->grid_gh;
        out_grid->grid_w    = ctx->grid_gw;
        out_grid->count     = ctx->grid_out.size();
        out_grid->data      = ctx->grid_out.data();
        return SDR2HDR_OK;
    } catch (const std::exception& e) {
        sdk_log(ctx, SDR2HDR_LOG_ERROR, "encode_grid_buffer failed: %s", e.what());
        return SDR2HDR_ERR_INFER;
    }
#else
    (void)thumb_buffer; (void)out_grid;
    return SDR2HDR_ERR_UNSUPPORTED;
#endif
}

SDR2HDR_API sdr2hdr_status sdr2hdr_grid_shader(const sdr2hdr_context* ctx,
                                               sdr2hdr_shader_lang lang,
                                               const char** out_source) {
    if (!ctx || !out_source) return SDR2HDR_ERR_INVALID_ARG;
    *out_source = nullptr;
    if (!ctx->is_grid) return SDR2HDR_ERR_UNSUPPORTED;

    // Applies a sdr2hdr_grid (coeff-major [12,L,gh,gw]) to a full-res SDR frame.
    // Pack the grid into three RGBA volume textures before binding:
    //   gridR(x,y,l) = (coeff0,1,2,3)  = affine row0 (a_rr,a_rg,a_rb,t_r)
    //   gridG(x,y,l) = (coeff4,5,6,7)  = row1
    //   gridB(x,y,l) = (coeff8,9,10,11)= row2
    // texture dims = (gw, gh, L). Output is BT.2020 PQ (HDR10), ready for an
    // RGB10A2/RGBA16 render target tagged BT.2020 / SMPTE ST 2084.
    static const char* HLSL = R"HLSL(
// SDR2HDR Performance-tier grid apply (Direct3D 11 / HLSL).
Texture2D    sdrTex : register(t0);   // full-res SDR RGB, BT.709 gamma, [0,1]
Texture3D    gridR  : register(t1);
Texture3D    gridG  : register(t2);
Texture3D    gridB  : register(t3);
SamplerState samp   : register(s0);   // linear filtering, clamp-to-edge, mipmapped
cbuffer GridCB : register(b0) {
    float gridW; float gridH; float gridL; float pad0;
    // Bright-gated input-side deband (matches the Python player's grid shader):
    // in bright regions with a small local luma step (a band edge, not a real
    // edge) apply the affine to a mip-blurred input so flat plateaus become
    // ramps. Needs a mipped sdrTex (GenerateMips). debandMip<=0 disables.
    float debandMip; float debandBright; float debandStep; float debandRange;
    float maxNits; float pad1; float pad2; float pad3;  // HDR peak-luminance cap (nits); 0 = off
};

static const float3 LUMA = float3(0.2126, 0.7152, 0.0722);
// BT.2020 -> BT.709 primaries (linear light) -- matches the Python player's
// FRAGMENT_SHADER_HDR bt2020_to_bt709 so VLC reproduces its on-screen look.
static const float3x3 BT2020_TO_709 = float3x3(
    1.6605, -0.5876, -0.0728,
   -0.1246,  1.1329, -0.0083,
   -0.0182, -0.1006,  1.1187);

float3 pq_to_linear(float3 e) {
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 p = pow(max(e, 0.0), 1.0 / m2);
    return pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1);
}
float3 linear_to_pq(float3 l) {
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 lp = pow(max(l, 0.0), m1);
    return pow((c1 + c2 * lp) / (1.0 + c3 * lp), m2);
}
// Slice the affine grid (bilinear in space x luma) and apply out = A*[rgb,1].
// Half-texel remap reproduces the align_corners=True F.grid_sample at train time.
float3 apply_grid(float2 uv, float3 sdr) {
    float g = clamp(dot(sdr, LUMA), 0.0, 1.0);
    float3 uvw = float3((0.5 + uv.x * (gridW - 1.0)) / gridW,
                        (0.5 + uv.y * (gridH - 1.0)) / gridH,
                        (0.5 + g    * (gridL - 1.0)) / gridL);
    float4 s1 = float4(clamp(sdr, 0.0, 1.0), 1.0);
    return float3(dot(gridR.SampleLevel(samp, uvw, 0), s1),
                  dot(gridG.SampleLevel(samp, uvw, 0), s1),
                  dot(gridB.SampleLevel(samp, uvw, 0), s1));
}
// Bright-gated input-side deband: in bright regions (mip-5 luma > debandBright)
// with a small local luma step (a band edge, not a real edge), apply the affine
// to a mip-blurred (debandMip) input so flat plateaus become ramps. The bilateral
// clamp bounds how far the blurred base may deviate so a dark neighbour can't
// bleed into a bright pixel. debandMip<=0 disables (identity apply_grid).
float3 apply_grid_deband(float2 uv, float3 sdr) {
    if (debandMip <= 0.0) {
        if (pad0 > 0.5) return float3(0.0, 0.0, 0.5); // DEBUG: blue = debandMip<=0 reached shader
        return apply_grid(uv, sdr);
    }
    float bright = dot(sdrTex.SampleLevel(samp, uv, 5.0).rgb, LUMA);
    float L  = dot(sdr, LUMA);
    float Lb = dot(sdrTex.SampleLevel(samp, uv, 1.0).rgb, LUMA);
    float dL = abs(L - Lb);
    float wB = smoothstep(debandBright - 0.05, debandBright + 0.05, bright);
    float wS = 1.0 - smoothstep(debandStep, debandStep * 2.0, dL);  // 1=band, 0=real edge
    float w = wB * wS;
    if (pad0 > 0.5) {
        // DEBUG: overlay red = deband weight w, green = bright gate wB (so yellow
        // = bright but real-edge, red = actively debanded). Confirms the gate fires.
        float3 base = apply_grid(uv, sdr);
        return lerp(base, float3(0.7 * saturate(w), 0.7 * wB, 0.0), 0.85);
    }
    if (w <= 0.001) return apply_grid(uv, sdr);
    float3 blurred = sdrTex.SampleLevel(samp, uv, debandMip).rgb;
    blurred = clamp(blurred, sdr - debandRange, sdr + debandRange);
    return lerp(apply_grid(uv, sdr), apply_grid(uv, blurred), w);
}
// Triangular (TPDF) dither, matches the Python player's grid shader _tri3.
float _h(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453); }
float3 _tri3(float2 fc) {
    float3 a = float3(_h(fc), _h(fc + 19.1), _h(fc + 43.7));
    float3 b = float3(_h(fc.yx + 7.3), _h(fc.yx + 23.9), _h(fc.yx + 51.3));
    return a + b - 1.0;
}
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float3 sdr = sdrTex.Sample(samp, uv).rgb;
    // Dither the 8-bit SDR input (+/-1 code) before the grid apply, exactly like
    // the player's FRAGMENT_SHADER_GRID_HDR -- breaks up quantisation banding.
    sdr = saturate(sdr + _tri3(pos.xy) * (1.0 / 255.0));
    // Emit the model's PQ output directly (no gamut round-trip -> no banding).
    float3 hdr = saturate(apply_grid_deband(uv, sdr));
    if (maxNits > 0.5) {   // cap HDR peak luminance (hue-preserving); 0 = off
        float3 lin = pq_to_linear(hdr);
        float mn = maxNits / 10000.0;
        float lum = dot(lin, float3(0.2627, 0.6780, 0.0593));  // BT.2020 luma
        if (lum > mn) lin *= mn / max(lum, 1e-6);
        hdr = linear_to_pq(lin);
    }
    return float4(saturate(hdr), 1.0); // BT.2020-tagged PQ
}
)HLSL";

    static const char* GLSL = R"GLSL(
// SDR2HDR Performance-tier grid apply (OpenGL / GLSL 330).
#version 330 core
in vec2 texCoord;
out vec4 fragColor;
uniform sampler2D sdrTexture;   // full-res SDR RGB, BT.709 gamma, [0,1]
uniform sampler3D gridR;        // row0 (a_rr,a_rg,a_rb,t_r)
uniform sampler3D gridG;        // row1
uniform sampler3D gridB;        // row2
uniform float gridW;
uniform float gridH;
uniform float gridL;            // luma bins
// Bright-gated input-side deband (matches the Python player's grid shader);
// needs a mipmapped sdrTexture. debandMip<=0 disables.
uniform float debandMip;
uniform float debandBright;
uniform float debandStep;
uniform float debandRange;
uniform float debandDebug;      // >0.5 = colorful gate visualization
uniform float maxNits;          // HDR peak-luminance cap (nits); 0 = off
const vec3 LUMA = vec3(0.2126, 0.7152, 0.0722);
const mat3 bt2020_to_709 = mat3(  // column-major; matches the player's bt2020_to_bt709
    1.6605, -0.1246, -0.0182,
   -0.5876,  1.1329, -0.1006,
   -0.0728, -0.0083,  1.1187);
vec3 pq_to_linear(vec3 e) {
    float m1 = 0.1593017578125, m2 = 78.84375;
    float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    vec3 p = pow(max(e, 0.0), vec3(1.0 / m2));
    return pow(max(p - c1, 0.0) / (c2 - c3 * p), vec3(1.0 / m1));
}
vec3 linear_to_pq(vec3 l) {
    float m1 = 0.1593017578125, m2 = 78.84375;
    float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    vec3 lp = pow(max(l, 0.0), vec3(m1));
    return pow((c1 + c2 * lp) / (1.0 + c3 * lp), vec3(m2));
}
vec3 apply_grid(vec3 sdr) {
    float g = clamp(dot(sdr, LUMA), 0.0, 1.0);
    vec3 uvw = vec3((0.5 + texCoord.x * (gridW - 1.0)) / gridW,
                    (0.5 + texCoord.y * (gridH - 1.0)) / gridH,
                    (0.5 + g          * (gridL - 1.0)) / gridL);
    vec4 s1 = vec4(clamp(sdr, 0.0, 1.0), 1.0);
    return vec3(dot(texture(gridR, uvw), s1),
                dot(texture(gridG, uvw), s1),
                dot(texture(gridB, uvw), s1));
}
// Bright-gated input-side deband: in bright regions (mip-5 luma > debandBright)
// with a small local luma step (a band edge, not a real edge), apply the affine
// to a mip-blurred (debandMip) input so flat plateaus become ramps. The bilateral
// clamp bounds how far the blurred base may deviate. debandMip<=0 disables.
vec3 apply_grid_deband(vec3 sdr) {
    if (debandMip <= 0.0) {
        if (debandDebug > 0.5) return vec3(0.0, 0.0, 0.5); // DEBUG: blue = debandMip<=0 reached shader
        return apply_grid(sdr);
    }
    float bright = dot(textureLod(sdrTexture, texCoord, 5.0).rgb, LUMA);
    float L  = dot(sdr, LUMA);
    float Lb = dot(textureLod(sdrTexture, texCoord, 1.0).rgb, LUMA);
    float dL = abs(L - Lb);
    float wB = smoothstep(debandBright - 0.05, debandBright + 0.05, bright);
    float wS = 1.0 - smoothstep(debandStep, debandStep * 2.0, dL);  // 1=band, 0=real edge
    float w = wB * wS;
    if (debandDebug > 0.5) {
        vec3 base = apply_grid(sdr);
        return mix(base, vec3(0.7 * clamp(w,0.0,1.0), 0.7 * wB, 0.0), 0.85);
    }
    if (w <= 0.001) return apply_grid(sdr);
    vec3 blurred = textureLod(sdrTexture, texCoord, debandMip).rgb;
    blurred = clamp(blurred, sdr - debandRange, sdr + debandRange);
    return mix(apply_grid(sdr), apply_grid(blurred), w);
}
float _h(vec2 p) { return fract(sin(dot(p, vec2(12.9898, 78.233))) * 43758.5453); }
vec3 _tri3(vec2 fc) {
    vec3 a = vec3(_h(fc), _h(fc + 19.1), _h(fc + 43.7));
    vec3 b = vec3(_h(fc.yx + 7.3), _h(fc.yx + 23.9), _h(fc.yx + 51.3));
    return a + b - 1.0;
}
void main() {
    vec3 sdr = texture(sdrTexture, texCoord).rgb;
    sdr = clamp(sdr + _tri3(gl_FragCoord.xy) * (1.0 / 255.0), 0.0, 1.0);
    vec3 hdr = clamp(apply_grid_deband(sdr), 0.0, 1.0); // model PQ
    if (maxNits > 0.5) {   // cap HDR peak luminance (hue-preserving); 0 = off
        vec3 lin = pq_to_linear(hdr);
        float mn = maxNits / 10000.0;
        float lum = dot(lin, vec3(0.2627, 0.6780, 0.0593));  // BT.2020 luma
        if (lum > mn) lin *= mn / max(lum, 1e-6);
        hdr = linear_to_pq(lin);
    }
    fragColor = vec4(clamp(hdr, 0.0, 1.0), 1.0);
}
)GLSL";

    *out_source = (lang == SDR2HDR_SHADER_GLSL) ? GLSL : HLSL;
    return SDR2HDR_OK;
}

#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
// Copy the decoder's array slice `slice` into system memory as de-pitched Y and
// interleaved UV planes. This sidesteps the OpenCL media-surface import (which
// can't select an array slice and mis-reads a single-slice NV12's chroma), and
// the blocking Map() serialises after the decode (no read-during-write ghost).
static bool map_nv12_slice(sdr2hdr_context* ctx, ID3D11Device* dev,
                           ID3D11Texture2D* in_tex, uint32_t slice,
                           std::vector<uint8_t>& hostY, std::vector<uint8_t>& hostUV) {
    const uint32_t MW = ctx->mwidth, MH = ctx->mheight;
    ID3D11DeviceContext* imm = nullptr; dev->GetImmediateContext(&imm);
    if (!imm) return false;
    if (!ctx->nv12_snap) {
        D3D11_TEXTURE2D_DESC sd; ZeroMemory(&sd, sizeof(sd));
        sd.Width = MW; sd.Height = MH; sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_NV12; sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* st = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &st))) ctx->nv12_snap = st;
    }
    ID3D11Texture2D* st = static_cast<ID3D11Texture2D*>(ctx->nv12_snap);
    bool ok = false;
    if (st) {
        if (hostY.size()  != static_cast<size_t>(MW) * MH)       hostY.resize(static_cast<size_t>(MW) * MH);
        if (hostUV.size() != static_cast<size_t>(MW) * (MH / 2)) hostUV.resize(static_cast<size_t>(MW) * (MH / 2));
        D3D11_TEXTURE2D_DESC itd; in_tex->GetDesc(&itd);
        // Clamp the valid region to the VISIBLE video (ctx->width/height), NOT the
        // padded model size: a d3d11va NV12 surface's CODED height can exceed the
        // frame (e.g. HEVC 1080 -> 1152), so copying those extra rows would feed the
        // model decoder pad garbage at the bottom (a bright edge line). Rows/cols
        // past the visible region replicate the last real row/col below.
        const uint32_t cw  = itd.Width  < ctx->width  ? itd.Width  : ctx->width;
        const uint32_t chh = itd.Height < ctx->height ? itd.Height : ctx->height;
        if (!ctx->tex_logged) {
            ctx->tex_logged = true;
            sdk_log(ctx, SDR2HDR_LOG_INFO,
                    "NV12 slice map: decoder %ux%u -> model %ux%u (valid %ux%u, pad replicated)",
                    itd.Width, itd.Height, MW, MH, cw, chh);
        }
        D3D11_BOX box{0, 0, 0, cw, chh, 1};
        imm->CopySubresourceRegion(st, 0, 0, 0, 0, in_tex, slice, &box);
        D3D11_MAPPED_SUBRESOURCE m; ZeroMemory(&m, sizeof(m));
        if (SUCCEEDED(imm->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            const uint8_t* p = static_cast<const uint8_t*>(m.pData);
            // Clamp the source row into the valid region and replicate the last
            // valid column across any pad, so the model never sees uninitialized
            // garbage in the alignment pad (that skews global tone stats -> gray).
            for (uint32_t y = 0; y < MH; ++y) {
                const uint32_t sy = (y < chh) ? y : (chh ? chh - 1 : 0);
                const uint8_t* s = p + static_cast<size_t>(sy) * m.RowPitch;
                uint8_t* d = &hostY[static_cast<size_t>(y) * MW];
                std::memcpy(d, s, cw);
                if (cw < MW) std::memset(d + cw, s[cw - 1], MW - cw);   // replicate last Y col
            }
            const uint8_t* uv = p + static_cast<size_t>(MH) * m.RowPitch;
            const uint32_t cuvh = chh / 2;
            for (uint32_t y = 0; y < MH / 2; ++y) {
                const uint32_t sy = (y < cuvh) ? y : (cuvh ? cuvh - 1 : 0);
                const uint8_t* s = uv + static_cast<size_t>(sy) * m.RowPitch;
                uint8_t* d = &hostUV[static_cast<size_t>(y) * MW];
                std::memcpy(d, s, cw);   // cw bytes = cw/2 interleaved UV pairs
                for (uint32_t x = cw; x + 1 < MW; x += 2) { d[x] = s[cw - 2]; d[x + 1] = s[cw - 1]; }
            }
            imm->Unmap(st, 0);
            ok = true;
        }
    }
    imm->Release();
    return ok;
}

// Flush the shared immediate context so a subsequent D3D read (the caller's pack
// shader) observes the GPU write into the bound output buffer.
static void flush_immediate(sdr2hdr_context* ctx) {
    ID3D11Device* dev = static_cast<ID3D11Device*>(ctx->d3d_dev);
    if (!dev) return;
    ID3D11DeviceContext* imm = nullptr; dev->GetImmediateContext(&imm);
    if (imm) { imm->Flush(); imm->Release(); }
}
#endif

SDR2HDR_API sdr2hdr_status sdr2hdr_process_texture(sdr2hdr_context* ctx,
                                                   void* in_texture,
                                                   uint32_t slice,
                                                   void* out_texture) {
    if (!ctx || !in_texture || !out_texture) return SDR2HDR_ERR_INVALID_ARG;
    if (!ctx->gpu_texture) {
        sdk_log(ctx, SDR2HDR_LOG_ERROR,
                "sdr2hdr_process_texture called but the shared-D3D GPU path was not enabled "
                "(set sdr2hdr_desc.d3d_device on a GPU single-frame pixel context)");
        return SDR2HDR_ERR_UNSUPPORTED;
    }
#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
    try {
        auto d3dctx = ctx->remote_ctx.as<ov::intel_gpu::ocl::D3DContext>();
        ID3D11Texture2D* in_tex = static_cast<ID3D11Texture2D*>(in_texture);
        ID3D11Device* dev = static_cast<ID3D11Device*>(ctx->d3d_dev);
        // Map THIS decoder slice to host Y/UV (see map_nv12_slice) and feed plain
        // host tensors; inference stays on the GPU and the output is zero-copy.
        const uint32_t MW = ctx->mwidth, MH = ctx->mheight;
        if (dev) map_nv12_slice(ctx, dev, in_tex, slice, ctx->hostY, ctx->hostUV);
        ov::Tensor y_t(ov::element::u8, ov::Shape{1, MH, MW, 1}, ctx->hostY.data());
        ov::Tensor uv_t(ov::element::u8, ov::Shape{1, MH / 2, MW / 2, 2}, ctx->hostUV.data());
        ctx->req.set_input_tensor(ctx->nv12_y_idx,  y_t);
        ctx->req.set_input_tensor(ctx->nv12_uv_idx, uv_t);
        // Zero-copy output: bind the caller's ID3D11Buffer (created MISC_SHARED)
        // as the output tensor, so the GPU writes the planar f32 PQ result
        // [1,3,MH,MW] straight into it -- no host round-trip. The caller's pack
        // shader reads it at the MW stride and samples the valid WxH top-left.
        auto out = d3dctx.create_tensor(
            ov::element::f32, ov::Shape{1, 3, ctx->mheight, ctx->mwidth},
            static_cast<ID3D11Buffer*>(out_texture));
        ctx->req.set_output_tensor(out);
        ctx->req.infer();
        flush_immediate(ctx);  // pack shader must observe the GPU write
        return SDR2HDR_OK;
    } catch (const std::exception& e) {
        sdk_log(ctx, SDR2HDR_LOG_ERROR, "process_texture failed: %s", e.what());
        return SDR2HDR_ERR_INFER;
    }
#else
    (void)in_texture; (void)slice; (void)out_texture;
    return SDR2HDR_ERR_UNSUPPORTED;
#endif
}

SDR2HDR_API sdr2hdr_status sdr2hdr_process_texture_rgb(sdr2hdr_context* ctx,
                                                      void* rgb_buffer,
                                                      void* out_buffer) {
    if (!ctx || !rgb_buffer || !out_buffer) return SDR2HDR_ERR_INVALID_ARG;
    if (!ctx->gpu_texture || !ctx->rgb_input) {
        sdk_log(ctx, SDR2HDR_LOG_ERROR,
                "sdr2hdr_process_texture_rgb called but input_rgb was not enabled at create");
        return SDR2HDR_ERR_UNSUPPORTED;
    }
#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
    try {
        auto d3dctx = ctx->remote_ctx.as<ov::intel_gpu::ocl::D3DContext>();
        const uint32_t MW = ctx->mwidth, MH = ctx->mheight;
        // Zero-copy input: the caller's shared tight-RGB buffer IS the model input.
        auto in = d3dctx.create_tensor(
            ov::element::u8, ov::Shape{1, MH, MW, 3},
            static_cast<ID3D11Buffer*>(rgb_buffer));
        ctx->req.set_input_tensor(in);
        auto out = d3dctx.create_tensor(
            ov::element::f32, ov::Shape{1, 3, MH, MW},
            static_cast<ID3D11Buffer*>(out_buffer));
        ctx->req.set_output_tensor(out);
        ctx->req.infer();
        flush_immediate(ctx);
        return SDR2HDR_OK;
    } catch (const std::exception& e) {
        sdk_log(ctx, SDR2HDR_LOG_ERROR, "process_texture_rgb failed: %s", e.what());
        return SDR2HDR_ERR_INFER;
    }
#else
    (void)rgb_buffer; (void)out_buffer;
    return SDR2HDR_ERR_UNSUPPORTED;
#endif
}

// Async variant of process_texture_rgb: bind the caller's shared RGB buffer +
// out buffer and start inference without blocking. Collect with the shared
// sdr2hdr_process_texture_collect (it just waits the oldest req + returns its out).
SDR2HDR_API sdr2hdr_status sdr2hdr_process_texture_rgb_submit(sdr2hdr_context* ctx,
                                                              void* rgb_buffer,
                                                              void* out_buffer) {
    if (!ctx || !rgb_buffer || !out_buffer) return SDR2HDR_ERR_INVALID_ARG;
    if (!ctx->gpu_texture || !ctx->rgb_input || ctx->num_requests == 0)
        return SDR2HDR_ERR_UNSUPPORTED;
#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
    try {
        if (ctx->free_reqs.empty()) return SDR2HDR_ERR_INFER;   // pipeline full; collect first
        const uint32_t r = ctx->free_reqs.front(); ctx->free_reqs.pop_front();
        auto d3dctx = ctx->remote_ctx.as<ov::intel_gpu::ocl::D3DContext>();
        const uint32_t MW = ctx->mwidth, MH = ctx->mheight;
        auto in = d3dctx.create_tensor(
            ov::element::u8, ov::Shape{1, MH, MW, 3}, static_cast<ID3D11Buffer*>(rgb_buffer));
        ctx->reqs[r].set_input_tensor(in);
        auto out = d3dctx.create_tensor(
            ov::element::f32, ov::Shape{1, 3, MH, MW}, static_cast<ID3D11Buffer*>(out_buffer));
        ctx->reqs[r].set_output_tensor(out);
        ctx->reqs[r].start_async();
        ctx->tex_inflight.push_back(std::make_pair(r, out_buffer));
        return SDR2HDR_OK;
    } catch (const std::exception& e) {
        sdk_log(ctx, SDR2HDR_LOG_ERROR, "process_texture_rgb_submit failed: %s", e.what());
        return SDR2HDR_ERR_INFER;
    }
#else
    (void)rgb_buffer; (void)out_buffer;
    return SDR2HDR_ERR_UNSUPPORTED;
#endif
}

// --- Async GPU texture pipeline: submit / collect --------------------------
SDR2HDR_API sdr2hdr_status sdr2hdr_process_texture_submit(sdr2hdr_context* ctx,
                                                          void* in_texture,
                                                          uint32_t slice,
                                                          void* out_texture) {
    if (!ctx || !in_texture || !out_texture) return SDR2HDR_ERR_INVALID_ARG;
    if (!ctx->gpu_texture || ctx->num_requests == 0) return SDR2HDR_ERR_UNSUPPORTED;
#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
    try {
        if (ctx->free_reqs.empty()) return SDR2HDR_ERR_INFER;   // pipeline full; collect first
        const uint32_t r = ctx->free_reqs.front(); ctx->free_reqs.pop_front();
        auto d3dctx = ctx->remote_ctx.as<ov::intel_gpu::ocl::D3DContext>();
        ID3D11Texture2D* in_tex = static_cast<ID3D11Texture2D*>(in_texture);
        ID3D11Device* dev = static_cast<ID3D11Device*>(ctx->d3d_dev);
        const uint32_t MW = ctx->mwidth, MH = ctx->mheight;
        if (dev) map_nv12_slice(ctx, dev, in_tex, slice, ctx->texHostY[r], ctx->texHostUV[r]);
        ov::Tensor y_t(ov::element::u8, ov::Shape{1, MH, MW, 1}, ctx->texHostY[r].data());
        ov::Tensor uv_t(ov::element::u8, ov::Shape{1, MH / 2, MW / 2, 2}, ctx->texHostUV[r].data());
        ctx->reqs[r].set_input_tensor(ctx->nv12_y_idx,  y_t);
        ctx->reqs[r].set_input_tensor(ctx->nv12_uv_idx, uv_t);
        auto out = d3dctx.create_tensor(
            ov::element::f32, ov::Shape{1, 3, MH, MW}, static_cast<ID3D11Buffer*>(out_texture));
        ctx->reqs[r].set_output_tensor(out);
        ctx->reqs[r].start_async();
        ctx->tex_inflight.push_back(std::make_pair(r, out_texture));
        return SDR2HDR_OK;
    } catch (const std::exception& e) {
        sdk_log(ctx, SDR2HDR_LOG_ERROR, "process_texture_submit failed: %s", e.what());
        return SDR2HDR_ERR_INFER;
    }
#else
    (void)in_texture; (void)slice; (void)out_texture;
    return SDR2HDR_ERR_UNSUPPORTED;
#endif
}

SDR2HDR_API sdr2hdr_status sdr2hdr_process_texture_collect(sdr2hdr_context* ctx,
                                                           void** out_ready_texture) {
    if (!ctx) return SDR2HDR_ERR_INVALID_ARG;
    if (!ctx->gpu_texture || ctx->num_requests == 0) return SDR2HDR_ERR_UNSUPPORTED;
    if (ctx->tex_inflight.empty()) return SDR2HDR_ERR_INFER;   // nothing in flight
#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
    try {
        const std::pair<uint32_t, void*> e = ctx->tex_inflight.front();
        ctx->tex_inflight.pop_front();
        ctx->reqs[e.first].wait();
        flush_immediate(ctx);  // pack shader must observe the completed GPU write
        if (out_ready_texture) *out_ready_texture = e.second;
        ctx->free_reqs.push_back(e.first);
        return SDR2HDR_OK;
    } catch (const std::exception& ex) {
        sdk_log(ctx, SDR2HDR_LOG_ERROR, "process_texture_collect failed: %s", ex.what());
        return SDR2HDR_ERR_INFER;
    }
#else
    (void)out_ready_texture;
    return SDR2HDR_ERR_UNSUPPORTED;
#endif
}

// Number of frames the caller should keep in flight before collecting.
SDR2HDR_API uint32_t sdr2hdr_texture_pipeline_depth(const sdr2hdr_context* ctx) {
    return ctx ? ctx->num_requests : 0;
}

SDR2HDR_API void sdr2hdr_destroy(sdr2hdr_context* ctx) {
    if (ctx) {
        // Wait for any in-flight async requests before tearing down their
        // backing tensors.
        for (const auto& e : ctx->inflight) {
            try { ctx->reqs[e.first].wait(); } catch (...) {}
        }
        for (const auto& e : ctx->tex_inflight) {
            try { ctx->reqs[e.first].wait(); } catch (...) {}
        }
#if defined(_WIN32) && defined(SDR2HDR_ENABLE_D3D11)
        if (ctx->nv12_snap) {
            static_cast<ID3D11Texture2D*>(ctx->nv12_snap)->Release();
            ctx->nv12_snap = nullptr;
        }
#endif
    }
    delete ctx;
}

}  // extern "C"
