/*
 * SDR2HDR SDK - Real-time AI SDR->HDR video upconversion
 *
 * The SDK wraps an ONNX SDR->HDR model behind OpenVINO and automatically selects
 * the best available AI accelerator in the order: NPU > iGPU > dGPU > CPU.
 *
 * Integration model:
 *   1. sdr2hdr_create()  once, with resolution + model path.
 *   2. sdr2hdr_process() per frame (SDR in -> HDR PQ/BT.2020 out).
 *   3. sdr2hdr_reset()   on seek / scene cut (clears any temporal state).
 *   4. sdr2hdr_destroy() at shutdown.
 *
 * The shipped models are single-frame: callers pass only the current frame.
 */
#ifndef SDR2HDR_H
#define SDR2HDR_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(SDR2HDR_BUILD_DLL)
#    define SDR2HDR_API __declspec(dllexport)
#  else
#    define SDR2HDR_API __declspec(dllimport)
#  endif
#else
#  define SDR2HDR_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SDR2HDR_VERSION_MAJOR 1
#define SDR2HDR_VERSION_MINOR 0
#define SDR2HDR_VERSION_PATCH 0

typedef struct sdr2hdr_context sdr2hdr_context;

typedef enum sdr2hdr_status {
    SDR2HDR_OK = 0,
    SDR2HDR_ERR_INVALID_ARG = 1,
    SDR2HDR_ERR_NO_MODEL    = 2,
    SDR2HDR_ERR_DEVICE      = 3,
    SDR2HDR_ERR_INFER       = 4,
    SDR2HDR_ERR_UNSUPPORTED = 5,
    SDR2HDR_ERR_OOM         = 6
} sdr2hdr_status;

/* Preferred accelerator. AUTO applies the NPU > iGPU > dGPU > CPU order. */
typedef enum sdr2hdr_device {
    SDR2HDR_DEVICE_AUTO = 0,
    SDR2HDR_DEVICE_NPU  = 1,
    SDR2HDR_DEVICE_GPU  = 2,  /* prefers integrated GPU, then discrete */
    SDR2HDR_DEVICE_CPU  = 3
} sdr2hdr_device;

/* Input pixel layout (8-bit interleaved). Alpha, if present, is ignored. */
typedef enum sdr2hdr_in_format {
    SDR2HDR_FMT_BGRA8 = 0,
    SDR2HDR_FMT_RGBA8 = 1,
    SDR2HDR_FMT_RGB8  = 2,
    SDR2HDR_FMT_BGR8  = 3,
    /* Advanced (async only): already-preprocessed input. `data` points to
     * 3*width*height float32 in [0,1], PLANAR / channel-major (all R, then all
     * G, then all B). Lets you do the SDR->float conversion on your own thread
     * so it overlaps device inference; sdr2hdr_submit then references the buffer
     * ZERO-COPY -- you must keep it valid until the frame (and the next, which
     * uses it as the temporal "previous") has been collected. row_pitch is ignored. */
    SDR2HDR_FMT_F32_PLANAR = 4
} sdr2hdr_in_format;

/* Output pixel layout. All outputs are PQ (SMPTE ST 2084) encoded, BT.2020 primaries. */
typedef enum sdr2hdr_out_format {
    SDR2HDR_OUT_RGBA16_PQ = 0,  /* 16-bit interleaved RGBA, code = pq_value * 65535, A = 65535 */
    SDR2HDR_OUT_RGB_F32_PQ = 1  /* 32-bit float interleaved RGB, values in [0,1] PQ            */
} sdr2hdr_out_format;

/* Processing tier. The developer chooses this explicitly per XeSS-style tiering;
 * there is deliberately NO automatic tier selection. Each tier maps to a distinct
 * model contract (see sdr2hdr_get_info / sdr2hdr_encode_grid). */
typedef enum sdr2hdr_variant {
    SDR2HDR_VARIANT_QUALITY     = 0, /* deband U-Net -> SDR2HDR U-Net (best quality, most compute)   */
    SDR2HDR_VARIANT_BALANCED    = 1, /* single lightweight SDR2HDR network (default)                 */
    SDR2HDR_VARIANT_PERFORMANCE = 2  /* HDRNet-style grid encoder + GPU shader apply (least compute) */
} sdr2hdr_variant;

/* Diagnostic severity passed to the log callback. */
typedef enum sdr2hdr_log_level {
    SDR2HDR_LOG_ERROR = 0,
    SDR2HDR_LOG_WARN  = 1,
    SDR2HDR_LOG_INFO  = 2,
    SDR2HDR_LOG_DEBUG = 3
} sdr2hdr_log_level;

/* Optional log sink. The SDK calls this for EVERY consequential path decision
 * (device chosen, reshape/pad, output format actually used, any fallback) so that
 * no fallback is ever silent. `msg` is a NUL-terminated, transient string -- copy
 * it if you need to keep it. May be called from the caller's thread only. */
typedef void (*sdr2hdr_log_fn)(void* user, sdr2hdr_log_level level, const char* msg);

/* Shader language requested from sdr2hdr_grid_shader (Performance tier). */
typedef enum sdr2hdr_shader_lang {
    SDR2HDR_SHADER_HLSL = 0,  /* Direct3D 11 (VLC 4.0 D3D11 filter path) */
    SDR2HDR_SHADER_GLSL = 1   /* OpenGL / Vulkan GLSL                    */
} sdr2hdr_shader_lang;

/* Forward-compatible: set struct_size = sizeof(sdr2hdr_desc). Future SDKs may
 * append fields; the SDK reads a trailing field only when struct_size covers it,
 * so never reorder, remove, or resize existing fields -- only append. */
typedef struct sdr2hdr_desc {
    uint32_t           struct_size;   /* set to sizeof(sdr2hdr_desc) (see note above)    */
    const char*        model_path;    /* path to the ONNX model (required)              */
    uint32_t           width;         /* frame width  (model is fixed to this size)     */
    uint32_t           height;        /* frame height                                   */
    sdr2hdr_device     device;        /* preferred accelerator                          */
    sdr2hdr_in_format  in_format;     /* input pixel layout                             */
    sdr2hdr_out_format out_format;    /* output pixel layout                            */
    const char*        cache_dir;     /* optional: OpenVINO compiled-blob cache dir     */
    uint32_t           num_async_requests; /* 0 = synchronous (sdr2hdr_process). >0 enables
                                              the async throughput pipeline (sdr2hdr_submit/
                                              sdr2hdr_collect) with this many in-flight
                                              OpenVINO infer requests.                      */
    sdr2hdr_variant    variant;      /* processing tier; must match the model_path model  */
    sdr2hdr_log_fn     log_cb;       /* optional log sink; NULL disables logging          */
    void*              log_user;     /* opaque pointer handed back to log_cb              */
    int32_t            prefer_p010;  /* !=0: caller can consume 10-bit P010 opaque output
                                        on the GPU texture path (sdr2hdr_process_texture).
                                        Advisory metadata surfaced via sdr2hdr_get_info;
                                        the CPU sdr2hdr_process path always emits out_format. */
    void*              d3d_device;   /* optional (Windows/GPU): ID3D11Device* to share with the
                                        video decoder. When set on a GPU, single-frame pixel
                                        context, the SDK compiles on that shared device and
                                        enables the zero-copy sdr2hdr_process_texture path
                                        (no CPU pre/post, no host copies). Ignored elsewhere
                                        (logged). NULL keeps the CPU sdr2hdr_process path.     */
    const char*        device_str;   /* optional: exact OpenVINO device string, e.g. "GPU.1"
                                        or "NPU.0". Overrides `device` when set and not "AUTO".
                                        NULL / "" / "AUTO" falls back to the `device` enum.   */
    int32_t            input_rgb;    /* !=0 (GPU texture path only): the caller feeds a packed
                                        u8 RGBA buffer via sdr2hdr_process_texture_rgb instead of
                                        the decoder NV12 surface -- the SDK builds an RGB input
                                        ppp (no NV12 convert_color) and binds the buffer as a
                                        zero-copy input remote tensor. The caller does NV12->RGB
                                        itself (compute shader). Removes the per-frame host copy. */
} sdr2hdr_desc;

typedef struct sdr2hdr_image {
    void*    data;        /* pointer to the first pixel                         */
    size_t   row_pitch;   /* bytes per row; 0 == tightly packed (width * bpp)   */
    uint32_t width;
    uint32_t height;
} sdr2hdr_image;

/* Bilateral affine grid produced by the Performance tier (sdr2hdr_encode_grid).
 * `data` is SDK-owned and stays valid until the next sdr2hdr_encode_grid call on
 * the same context (or sdr2hdr_destroy). Layout is coeff-major:
 *   data[((c*luma_bins + l)*grid_h + y)*grid_w + x]
 * where c in [0,coeffs) indexes a row-major 3x4 affine matrix (coeffs == 12:
 * row0 = a_rr,a_rg,a_rb,t_r; row1 = a_gr..; row2 = a_br..). The GPU shader from
 * sdr2hdr_grid_shader consumes exactly this layout. */
typedef struct sdr2hdr_grid {
    uint32_t     coeffs;     /* affine coefficients per cell (12 = 3x4)          */
    uint32_t     luma_bins;  /* bilateral-grid depth (L)                         */
    uint32_t     grid_h;     /* grid rows                                        */
    uint32_t     grid_w;     /* grid cols                                        */
    size_t       count;      /* number of floats = coeffs*luma_bins*grid_h*grid_w */
    const float* data;       /* SDK-owned; valid until next encode_grid/destroy  */
} sdr2hdr_grid;

/* Static description of a live context; fill struct_size then call sdr2hdr_get_info. */
typedef struct sdr2hdr_info {
    uint32_t        struct_size;    /* set to sizeof(sdr2hdr_info) before the call  */
    sdr2hdr_variant variant;        /* tier this context runs                       */
    int32_t         is_grid;        /* 1 = Performance: use sdr2hdr_encode_grid, not sdr2hdr_process */
    int32_t         temporal;       /* 1 = model consumes the previous frame        */
    int32_t         input_is_u8;    /* 1 = model input is 8-bit (in-graph /255)     */
    int32_t         has_texture_io; /* 1 = sdr2hdr_process_texture is available      */
    int32_t         prefer_p010;    /* echoes desc.prefer_p010                       */
    uint32_t        proc_width;     /* logical frame width  (== desc.width)          */
    uint32_t        proc_height;    /* logical frame height (== desc.height)         */
    uint32_t        model_width;    /* compiled input width  (padded up to 16)       */
    uint32_t        model_height;   /* compiled input height (padded up to 16)       */
    /* Performance tier only (zero otherwise): */
    uint32_t        grid_coeffs;
    uint32_t        grid_luma_bins;
    uint32_t        grid_h;
    uint32_t        grid_w;
    uint32_t        grid_input_size; /* thumbnail edge the encoder expects (e.g. 256) */
    char            device[32];      /* NUL-terminated selected device name           */
    int32_t         grid_zero_copy_input; /* 1 = encoder takes a shared thumbnail buffer
                                             (sdr2hdr_encode_grid_buffer); GPU target only */
} sdr2hdr_info;

/* Create a processing context. Compiles the model for the chosen device (can take
 * several seconds on NPU the first time; use cache_dir to make subsequent runs fast). */
SDR2HDR_API sdr2hdr_status sdr2hdr_create(const sdr2hdr_desc* desc, sdr2hdr_context** out_ctx);

/* Convert one SDR frame to HDR. 'in' and 'out' dimensions must match the context. */
SDR2HDR_API sdr2hdr_status sdr2hdr_process(sdr2hdr_context* ctx,
                                           const sdr2hdr_image* in,
                                           sdr2hdr_image* out);

/* --- Async throughput pipeline (optional) ---------------------------------
 * Enabled when sdr2hdr_desc.num_async_requests > 0. Overlaps several frames'
 * inference on the device (OpenVINO THROUGHPUT) for higher frame rate at the
 * cost of a few frames of latency. Usage: submit a frame, and once the
 * pipeline is primed, collect the oldest completed frame (FIFO order):
 *
 *   for each frame:  sdr2hdr_submit(ctx, &in);
 *                    if (primed) sdr2hdr_collect(ctx, &out);
 *
 * The temporal "previous" frame is handled internally. Submit preprocesses and
 * starts inference (non-blocking); collect waits for completion and writes the
 * output. Not thread-safe: call both from the same thread. */
SDR2HDR_API sdr2hdr_status sdr2hdr_submit(sdr2hdr_context* ctx, const sdr2hdr_image* in);
SDR2HDR_API sdr2hdr_status sdr2hdr_collect(sdr2hdr_context* ctx, sdr2hdr_image* out);

/* --- Advanced: zero-copy collect (optional, opt-in) -----------------------
 * Like sdr2hdr_collect, but instead of packing the result into an output image
 * it hands back a pointer to the model's RAW output still owned by the SDK, so
 * you can pack it yourself on a worker thread and overlap that CPU work with the
 * device's inference (the pack is otherwise ~a third of the per-frame CPU cost).
 *
 * `*out_planar` points to 3*width*height floats in [0,1], PQ-encoded, PLANAR /
 * channel-major (all R, then all G, then all B; each plane row-major width*height).
 * The pointer stays valid until you call sdr2hdr_release(ctx, token) with the
 * token returned here -- after which the underlying infer request is recycled.
 *
 * Contract:
 *   - Call sdr2hdr_collect_view from the same thread as sdr2hdr_submit.
 *   - You MUST call sdr2hdr_release for every successful collect_view, exactly
 *     once, after you finish reading *out_planar. release() is thread-safe and
 *     may be called from a different (e.g. packing) thread.
 *   - Do not mix collect_view and collect on the same in-flight frame.
 *
 * Pack helper: code = clamp(v,0,1) * 65535 + 0.5 for RGBA16 (A = 65535). */
SDR2HDR_API sdr2hdr_status sdr2hdr_collect_view(sdr2hdr_context* ctx,
                                                const float** out_planar,
                                                void** out_token);
SDR2HDR_API sdr2hdr_status sdr2hdr_release(sdr2hdr_context* ctx, void* token);

/* Number of in-flight infer requests (0 if the context is synchronous). */
SDR2HDR_API uint32_t sdr2hdr_pipeline_depth(const sdr2hdr_context* ctx);

/* Drop the temporal (previous-frame) state. Call on seek, loop, or scene cut. */
SDR2HDR_API sdr2hdr_status sdr2hdr_reset(sdr2hdr_context* ctx);

/* Name of the device actually selected (e.g. "NPU", "GPU.0", "CPU"). Valid until destroy. */
SDR2HDR_API const char* sdr2hdr_device_name(const sdr2hdr_context* ctx);

/* Fill a static description of the context (tier, model contract, device, grid dims).
 * Set out_info->struct_size = sizeof(sdr2hdr_info) first (forward-compatible). */
SDR2HDR_API sdr2hdr_status sdr2hdr_get_info(const sdr2hdr_context* ctx, sdr2hdr_info* out_info);

/* --- Performance tier (grid) ----------------------------------------------
 * Encode one SDR frame into a small bilateral affine grid. The SDK downscales
 * `in` to the encoder's thumbnail size internally, so `in` may be any size; the
 * heavy per-pixel affine apply is done by your GPU shader (sdr2hdr_grid_shader),
 * NOT here -- that is what makes this tier cheap. `out_grid` receives pointers to
 * SDK-owned data valid until the next sdr2hdr_encode_grid call. Returns
 * SDR2HDR_ERR_UNSUPPORTED on non-Performance contexts. */
SDR2HDR_API sdr2hdr_status sdr2hdr_encode_grid(sdr2hdr_context* ctx,
                                               const sdr2hdr_image* in,
                                               sdr2hdr_grid* out_grid);

/* Zero-copy variant of sdr2hdr_encode_grid: the caller supplies the thumbnail
 * already packed into a shared ID3D11Buffer (interleaved u8 RGB, NHWC [1,S,S,3],
 * S = sdr2hdr_info.grid_input_size, MISC_SHARED). The SDK binds it directly as the
 * encoder input remote tensor -- no GPU->CPU thumbnail readback. Enabled only when
 * the encoder was compiled on a shared D3D GPU context (a d3d_device was supplied
 * and the target resolved to the GPU); returns SDR2HDR_ERR_UNSUPPORTED otherwise,
 * so callers can fall back to sdr2hdr_encode_grid. */
SDR2HDR_API sdr2hdr_status sdr2hdr_encode_grid_buffer(sdr2hdr_context* ctx,
                                                      void* thumb_buffer,
                                                      sdr2hdr_grid* out_grid);

/* Return shader source (NUL-terminated, SDK-owned static string) that applies a
 * sdr2hdr_grid to a full-resolution SDR frame and outputs PQ/BT.2020 HDR.
 * Performance tier only. */
SDR2HDR_API sdr2hdr_status sdr2hdr_grid_shader(const sdr2hdr_context* ctx,
                                               sdr2hdr_shader_lang lang,
                                               const char** out_source);

/* Zero-copy GPU path (Windows, shared D3D11 device set via sdr2hdr_desc.d3d_device).
 * Runs inference directly on decoder-owned GPU memory -- no CPU pre/post, no host
 * copies -- which is the battery-critical path for VLC-style playback.
 *   in_texture : ID3D11Texture2D* NV12 surface (the HW decoder output, 8-bit).
 *                May be a decoder texture ARRAY; pass the frame's array slice.
 *   slice      : array-slice index of this frame within in_texture (0 if the
 *                surface is not an array).
 *   out_texture: ID3D11Buffer* sized for 3*width*height float32, receiving the
 *                model result planar (NCHW) RGB, PQ-encoded [0,1]. The caller's
 *                shader packs it into P010/BT.2020 for display (that colour step
 *                is linear -> free on the GPU). Bind flags must allow the buffer
 *                as a shader resource / UAV.
 * Single-frame pixel tiers only. Returns SDR2HDR_ERR_UNSUPPORTED when the shared
 * GPU path was not enabled at create time (reason is logged). */
SDR2HDR_API sdr2hdr_status sdr2hdr_process_texture(sdr2hdr_context* ctx,
                                                   void* in_texture,
                                                   uint32_t slice,
                                                   void* out_texture);

/* Zero-copy INPUT variant (enabled when sdr2hdr_desc.input_rgb was set at create).
 * The caller supplies the SDR frame already converted to RGB and TIGHT-packed into
 * a shared ID3D11Buffer (u8, NHWC [1,H,W,3], 3 bytes/pixel, MISC_SHARED), sized
 * model_width * model_height * 3 bytes. The SDK binds it as a zero-copy input remote
 * tensor -- no NV12 surface, no host copy. out_buffer is the same f32 planar output
 * buffer as sdr2hdr_process_texture. Returns SDR2HDR_ERR_UNSUPPORTED if input_rgb
 * wasn't enabled. */
SDR2HDR_API sdr2hdr_status sdr2hdr_process_texture_rgb(sdr2hdr_context* ctx,
                                                       void* rgb_buffer,
                                                       void* out_buffer);

/* Async pipeline for the zero-copy RGB input path (created when both input_rgb and
 * num_async_requests>0). submit() binds the caller's shared RGB buffer as input and
 * out_buffer as output, starts inference, returns immediately; reuse
 * sdr2hdr_process_texture_collect() to retrieve the oldest finished out_buffer.
 * Each in-flight frame needs its OWN rgb_buffer (the CS overwrites it), so the
 * caller keeps a ring of pipeline_depth+1 buffers. */
SDR2HDR_API sdr2hdr_status sdr2hdr_process_texture_rgb_submit(sdr2hdr_context* ctx,
                                                             void* rgb_buffer,
                                                             void* out_buffer);

/* Async pipeline for the GPU texture path (created when desc.num_async_requests>0).
 * submit() starts inference for `slice` into `out_texture` and returns immediately;
 * collect() waits for the OLDEST in-flight frame and returns its out_texture via
 * out_ready_texture (the one to pack now). Keep sdr2hdr_texture_pipeline_depth()
 * frames in flight before collecting. submit() returns SDR2HDR_ERR_INFER when the
 * pool is full (collect first); collect() returns SDR2HDR_ERR_INFER when empty. */
SDR2HDR_API sdr2hdr_status sdr2hdr_process_texture_submit(sdr2hdr_context* ctx,
                                                          void* in_texture,
                                                          uint32_t slice,
                                                          void* out_texture);
SDR2HDR_API sdr2hdr_status sdr2hdr_process_texture_collect(sdr2hdr_context* ctx,
                                                           void** out_ready_texture);
SDR2HDR_API uint32_t sdr2hdr_texture_pipeline_depth(const sdr2hdr_context* ctx);

SDR2HDR_API void sdr2hdr_destroy(sdr2hdr_context* ctx);

/* Human-readable string for a status code. */
SDR2HDR_API const char* sdr2hdr_status_string(sdr2hdr_status s);

/* Packed version: (major << 16) | (minor << 8) | patch. */
SDR2HDR_API uint32_t sdr2hdr_version(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SDR2HDR_H */
