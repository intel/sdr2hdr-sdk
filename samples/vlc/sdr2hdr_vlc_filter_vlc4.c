/*
 * VLC 4.x video-filter plugin: real-time AI SDR->HDR using the SDR2HDR SDK.
 *
 * Written against the VLC 4.0 module API: callbacks live in a
 * `vlc_filter_operations` struct, Open/Close take `filter_t*`, and the
 * descriptor uses set_callback_video_filter().
 *
 * Enable at runtime with:   --video-filter=sdr2hdr
 * Options: --sdr2hdr-model=<path>  --sdr2hdr-device=<AUTO|NPU|GPU|CPU>
 *
 * Supports the 'quality' and 'balanced' (pixel) tiers only. The 'performance'
 * (grid) tier needs a GPU shader to apply the grid, so use the D3D11 filter
 * (sdr2hdr_hw) for that.
 */
#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_filter.h>
#include <vlc_picture.h>

#include "sdr2hdr.h"

/* The VLC 4.x SDK ships no vlc_fixups.h, so the i18n helper macros are not
 * defined here. Provide the standard no-op fallbacks used by VLC modules. */
#ifndef N_
# define N_(str) (str)
#endif
#ifndef _
# define _(str)  vlc_gettext(str)
#endif

/* VLC hardens its module loader: bin/winvlc.c calls
 *   SetDllDirectory("") + SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)
 * and src/win32/plugin.c loads every plugin with LOAD_LIBRARY_SEARCH_SYSTEM32,
 * so a plugin's import-table dependencies are resolved from System32 *only*.
 * To stay portable we therefore do NOT link sdr2hdr.dll at load time; instead we
 * load it (and let its OpenVINO/TBB deps resolve) from the plugin's own folder at
 * runtime via LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR, then bind the exports by name. */
#ifndef WIN32_LEAN_AND_MEAN
# define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wchar.h>
#include <stdio.h>

#ifndef LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
# define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100
#endif
#ifndef LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
# define LOAD_LIBRARY_SEARCH_DEFAULT_DIRS 0x00001000
#endif

static int  Open (filter_t*);
static void Close(filter_t*);
static picture_t* Filter(filter_t*, picture_t*);

#define MODEL_TEXT    N_("ONNX model path")
#define DEVICE_TEXT   N_("Accelerator (AUTO, NPU, GPU, CPU)")
#define VARIANT_TEXT  N_("Quality tier (quality, balanced, performance) - must match the model")
#define LOGFILE_TEXT  N_("Write device/compile-time/throughput stats to this file")
#define TITLE_TEXT    N_("Label (e.g. file name) to tag in the stats log")
#define BENCH_TEXT    N_("Headless throughput benchmark: run inference for N seconds and log the pipeline breakdown, then stop (no display)")
#define ASYNC_TEXT    N_("Async pipeline depth (0 = synchronous, 1 frame at a time; >0 overlaps that many inferences for throughput)")

vlc_module_begin()
    set_shortname("SDR2HDR")
    set_description(N_("AI SDR->HDR upconversion (OpenVINO NPU/GPU)"))
    set_subcategory(SUBCAT_VIDEO_VFILTER)
    add_string("sdr2hdr-model",    "",     MODEL_TEXT,   MODEL_TEXT)
    add_string("sdr2hdr-device",   "AUTO", DEVICE_TEXT,  DEVICE_TEXT)
    add_string("sdr2hdr-variant",  "balanced", VARIANT_TEXT, VARIANT_TEXT)
    add_string("sdr2hdr-logfile",  "",     LOGFILE_TEXT, LOGFILE_TEXT)
    add_string("sdr2hdr-title",    "",     TITLE_TEXT,   TITLE_TEXT)
    add_integer("sdr2hdr-benchmark", 0,     BENCH_TEXT,   BENCH_TEXT)
    add_integer("sdr2hdr-async",     0,     ASYNC_TEXT,   ASYNC_TEXT)
    set_callback_video_filter(Open)
vlc_module_end()

/* --- Parallel P010 packing -------------------------------------------------
 * The PQ-RGB -> P010 conversion is split into horizontal bands and run on the
 * Windows thread pool (part of KERNEL32, so no extra runtime dependency). */
#define SDR2HDR_PACK_BANDS 4

/* Async throughput pipeline: overlap this many frames' inference on the device
 * (OpenVINO THROUGHPUT). Depth = requests-1 frames stay in flight, so latency
 * is a couple of frames. SDR2HDR_PQ_CAP must exceed the peak in-flight count. */
#define SDR2HDR_ASYNC_REQUESTS 3
#define SDR2HDR_PQ_CAP         8

/* Bump when the stats/logging format changes; printed in the init line so a
 * running binary can be identified against the source. */
#define SDR2HDR_FILTER_BUILD "stats-breakdown-3"

typedef struct pack_band {
    const float* rgb;
    uint16_t*    Yplane;   int Ystride;   /* uint16 stride */
    uint16_t*    UVplane;  int UVstride;
    unsigned     W;
    unsigned     cy0, cy1; /* chroma rows [cy0,cy1); luma rows = [2*cy0,2*cy1) */
} pack_band;

typedef struct filter_sys_t
{
    sdr2hdr_context* ctx;
    float*           rgb;       /* scratch: SDK PQ-RGB output, packed into P010 */
    unsigned         w, h;
    int              dev;       /* requested device enum (context-cache key) */
    char             key_model[1024]; /* model path (context-cache key) */
    uint64_t         nframes;   /* frames since last throughput report */
    uint64_t         total_frames; /* frames output over this instance's lifetime */
    int64_t          proc_us;   /* accumulated sdr2hdr_process time (microseconds) */
    int64_t          sub_us;    /* async: accumulated submit/preprocess time (us) */
    int64_t          col_us;    /* async: accumulated collect/inference-wait time (us) */
    int64_t          pack_us;   /* accumulated P010 packing time (microseconds) */
    double           src_fps;   /* source frame rate, for the keeping-up check */
    FILE*            logf;      /* optional dedicated stats log (sdr2hdr-logfile) */
    int              parallel;  /* 1 if the thread-pool work items were created */
    pack_band        bands[SDR2HDR_PACK_BANDS];
    PTP_WORK         works[SDR2HDR_PACK_BANDS];

    /* Async throughput pipeline (async=1 when the SDK exposes submit/collect). */
    int              async;     /* 1 => use sdr2hdr_submit/collect pipeline */
    int              depth;     /* frames kept in flight before draining begins */
    picture_t*       pq[SDR2HDR_PQ_CAP]; /* output pictures awaiting collect (FIFO) */
    int              qhead, qtail;       /* ring indices into pq[] */
    int              nflight;   /* frames submitted but not yet collected */
} filter_sys_t;

static void report_stats(filter_t* filter, filter_sys_t* sys, bool force);
static void run_headless_benchmark(filter_t* filter, filter_sys_t* sys, int secs);

/* VLC 4.x: callbacks are provided through an operations table. */
static const struct vlc_filter_operations filter_ops = {
    .filter_video = Filter,
    .close        = Close,
};

/* Convert one horizontal band of PQ-RGB into P010 (BT.2020 non-constant-
 * luminance YCbCr, 10-bit limited/studio range, 4:2:0). Bands write disjoint
 * rows, so no synchronisation is needed. Coeffs Kr=0.2627, Kb=0.0593. */
static void pack_do(const pack_band* b)
{
    const float* rgb = b->rgb;
    const unsigned W = b->W;
    for (unsigned y = 2u*b->cy0; y < 2u*b->cy1; ++y) {
        const float* r  = rgb + (size_t)y * W * 3;
        uint16_t*    yr = b->Yplane + (size_t)y * b->Ystride;
        for (unsigned x = 0; x < W; ++x) {
            const float R = r[3*x+0], G = r[3*x+1], B = r[3*x+2];
            const float Y = 0.2627f*R + 0.6780f*G + 0.0593f*B;
            int c = (int)(Y * 876.0f + 64.0f + 0.5f);
            c = c < 0 ? 0 : (c > 1023 ? 1023 : c);
            yr[x] = (uint16_t)(c << 6);
        }
    }
    for (unsigned cy = b->cy0; cy < b->cy1; ++cy) {
        const float* r0 = rgb + (size_t)(2u*cy)     * W * 3;
        const float* r1 = rgb + (size_t)(2u*cy + 1) * W * 3;
        uint16_t*    cr = b->UVplane + (size_t)cy * b->UVstride;
        for (unsigned cx = 0; cx < W/2; ++cx) {
            const unsigned x0 = 2u*cx;
            const float R = 0.25f*(r0[3*x0+0]+r0[3*x0+3]+r1[3*x0+0]+r1[3*x0+3]);
            const float G = 0.25f*(r0[3*x0+1]+r0[3*x0+4]+r1[3*x0+1]+r1[3*x0+4]);
            const float B = 0.25f*(r0[3*x0+2]+r0[3*x0+5]+r1[3*x0+2]+r1[3*x0+5]);
            const float Y  = 0.2627f*R + 0.6780f*G + 0.0593f*B;
            const float Cb = (B - Y) / 1.8814f;
            const float Cr = (R - Y) / 1.4746f;
            int cbi = (int)(Cb * 896.0f + 512.0f + 0.5f);
            int cri = (int)(Cr * 896.0f + 512.0f + 0.5f);
            cbi = cbi < 0 ? 0 : (cbi > 1023 ? 1023 : cbi);
            cri = cri < 0 ? 0 : (cri > 1023 ? 1023 : cri);
            cr[2*cx+0] = (uint16_t)(cbi << 6);
            cr[2*cx+1] = (uint16_t)(cri << 6);
        }
    }
}

static void CALLBACK pack_cb(PTP_CALLBACK_INSTANCE inst, void* ctx, PTP_WORK work)
{
    (void)inst; (void)work;
    pack_do((const pack_band*)ctx);
}

/* One idle compiled context is kept here so VLC's repeated probe Opens of the
 * same resolution reuse it instead of recreating (and re-compiling) the model. */
static SRWLOCK g_ctx_lock = SRWLOCK_INIT;
static struct {
    sdr2hdr_context* ctx;
    char             model[1024];
    unsigned         w, h;
    int              dev;
    int              valid;
} g_ctx_cache;
static int g_active = 0;   /* live filter instances, for idle-context cleanup */

static sdr2hdr_device parse_device(const char* s)
{
    if (!s) return SDR2HDR_DEVICE_AUTO;
    if (!strcasecmp(s, "NPU")) return SDR2HDR_DEVICE_NPU;
    if (!strcasecmp(s, "GPU")) return SDR2HDR_DEVICE_GPU;
    if (!strcasecmp(s, "CPU")) return SDR2HDR_DEVICE_CPU;
    return SDR2HDR_DEVICE_AUTO;
}

static sdr2hdr_variant parse_variant(const char* s)
{
    if (s && !strcasecmp(s, "quality"))     return SDR2HDR_VARIANT_QUALITY;
    if (s && !strcasecmp(s, "performance")) return SDR2HDR_VARIANT_PERFORMANCE;
    return SDR2HDR_VARIANT_BALANCED;
}

/* Runtime-bound entry points from sdr2hdr.dll (see loader note above). */
typedef sdr2hdr_status (*pfn_sdr2hdr_create)(const sdr2hdr_desc*, sdr2hdr_context**);
typedef sdr2hdr_status (*pfn_sdr2hdr_process)(sdr2hdr_context*, const sdr2hdr_image*, sdr2hdr_image*);
typedef void          (*pfn_sdr2hdr_destroy)(sdr2hdr_context*);
typedef const char*   (*pfn_sdr2hdr_status_string)(sdr2hdr_status);
typedef const char*   (*pfn_sdr2hdr_device_name)(const sdr2hdr_context*);
typedef sdr2hdr_status (*pfn_sdr2hdr_reset)(sdr2hdr_context*);
typedef sdr2hdr_status (*pfn_sdr2hdr_submit)(sdr2hdr_context*, const sdr2hdr_image*);
typedef sdr2hdr_status (*pfn_sdr2hdr_collect)(sdr2hdr_context*, sdr2hdr_image*);
typedef uint32_t       (*pfn_sdr2hdr_pipeline_depth)(const sdr2hdr_context*);

static struct {
    HMODULE                   dll;
    pfn_sdr2hdr_create        create;
    pfn_sdr2hdr_process       process;
    pfn_sdr2hdr_destroy       destroy;
    pfn_sdr2hdr_status_string status_string;
    pfn_sdr2hdr_device_name   device_name;
    pfn_sdr2hdr_reset         reset;          /* optional */
    pfn_sdr2hdr_submit        submit;         /* optional (async pipeline) */
    pfn_sdr2hdr_collect       collect;        /* optional (async pipeline) */
    pfn_sdr2hdr_pipeline_depth pipeline_depth; /* optional (async pipeline) */
} sdk;

/* Load sdr2hdr.dll from this plugin's own directory and bind its exports.
 * Returns 1 on success, 0 on failure. Loads at most once for the process. */
static int sdk_load(filter_t* filter)
{
    if (sdk.dll)
        return 1;

    /* Locate this plugin's own module (by the address of this function). */
    HMODULE self = NULL;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR)(void*)&sdk_load, &self)) {
        msg_Err(filter, "sdr2hdr: cannot locate plugin module (err %lu)",
                (unsigned long)GetLastError());
        return 0;
    }

    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        msg_Err(filter, "sdr2hdr: cannot resolve plugin path");
        return 0;
    }
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) {
        msg_Err(filter, "sdr2hdr: unexpected plugin path");
        return 0;
    }
    slash[1] = L'\0';
    if (wcslen(path) + wcslen(L"sdr2hdr.dll") >= MAX_PATH) {
        msg_Err(filter, "sdr2hdr: plugin path too long");
        return 0;
    }
    wcscat(path, L"sdr2hdr.dll");

    /* DLL_LOAD_DIR makes sdr2hdr.dll's own OpenVINO/TBB dependencies resolve
     * from the plugin folder, overriding VLC's System32-only default. */
    HMODULE dll = LoadLibraryExW(path, NULL,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!dll) {
        msg_Err(filter, "sdr2hdr: failed to load sdr2hdr.dll (err %lu)",
                (unsigned long)GetLastError());
        return 0;
    }

    sdk.create        = (pfn_sdr2hdr_create)       (void*)GetProcAddress(dll, "sdr2hdr_create");
    sdk.process       = (pfn_sdr2hdr_process)      (void*)GetProcAddress(dll, "sdr2hdr_process");
    sdk.destroy       = (pfn_sdr2hdr_destroy)      (void*)GetProcAddress(dll, "sdr2hdr_destroy");
    sdk.status_string = (pfn_sdr2hdr_status_string)(void*)GetProcAddress(dll, "sdr2hdr_status_string");
    sdk.device_name   = (pfn_sdr2hdr_device_name)  (void*)GetProcAddress(dll, "sdr2hdr_device_name");
    sdk.reset         = (pfn_sdr2hdr_reset)        (void*)GetProcAddress(dll, "sdr2hdr_reset");
    sdk.submit         = (pfn_sdr2hdr_submit)        (void*)GetProcAddress(dll, "sdr2hdr_submit");
    sdk.collect        = (pfn_sdr2hdr_collect)       (void*)GetProcAddress(dll, "sdr2hdr_collect");
    sdk.pipeline_depth = (pfn_sdr2hdr_pipeline_depth)(void*)GetProcAddress(dll, "sdr2hdr_pipeline_depth");
    if (!sdk.create || !sdk.process || !sdk.destroy || !sdk.status_string || !sdk.device_name) {
        msg_Err(filter, "sdr2hdr: sdr2hdr.dll is missing expected exports");
        FreeLibrary(dll);
        return 0;
    }
    sdk.dll = dll;
    return 1;
}

static int Open(filter_t* filter)
{
    /* We operate on 8-bit RGBA. VLC inserts a chroma converter if needed. */
    if (filter->fmt_in.video.i_chroma != VLC_CODEC_RGBA)
        return VLC_EGENERIC;

    if (!sdk_load(filter))
        return VLC_EGENERIC;

    char* model = var_InheritString(filter, "sdr2hdr-model");
    const char* chosen = model;
    if (!chosen || !chosen[0]) {
        msg_Err(filter, "sdr2hdr: --sdr2hdr-model=<path.onnx> is required");
        free(model);
        return VLC_EGENERIC;
    }
    char* devstr = var_InheritString(filter, "sdr2hdr-device");
    char* varstr = var_InheritString(filter, "sdr2hdr-variant");
    const sdr2hdr_variant variant = parse_variant(varstr);
    free(varstr);

    /* The Performance (grid) tier emits a bilateral affine grid that must be
     * applied by a GPU shader; this system-memory filter cannot render it (doing
     * so leaves the frame unwritten -> green). Use the D3D11 GPU filter instead. */
    if (variant == SDR2HDR_VARIANT_PERFORMANCE) {
        msg_Err(filter, "sdr2hdr: the 'performance' (grid) tier requires HW (d3d11va) decode + the "
                        "GPU filter (sdr2hdr_hw); this software-decode path supports 'quality'/'balanced' "
                        "only -- use one of those for non-HW-decodable clips, or transcode to a HW codec");
        free(model); free(devstr);
        return VLC_EGENERIC;
    }

    filter_sys_t* sys = calloc(1, sizeof(*sys));
    if (!sys) { free(model); free(devstr); return VLC_ENOMEM; }

    sdr2hdr_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.model_path  = chosen;
    desc.width       = filter->fmt_in.video.i_visible_width;
    desc.height      = filter->fmt_in.video.i_visible_height;
    desc.device      = parse_device(devstr);
    desc.device_str  = devstr;   /* verbatim OpenVINO device, e.g. "GPU.1" (pins the dGPU) */
    desc.variant     = variant;
    desc.in_format   = SDR2HDR_FMT_RGBA8;
    desc.out_format  = SDR2HDR_OUT_RGB_F32_PQ;  /* PQ RGB, packed to P010 below */
    desc.cache_dir   = "sdr2hdr_cache";
    /* Async throughput pipeline: opt-in via --sdr2hdr-async (default 0 = the
     * proven synchronous path). Async holds `depth` frames in flight, which some
     * VLC vout paths don't tolerate during negotiation; keep it off by default. */
    const int want_async = var_InheritInteger(filter, "sdr2hdr-async");
    desc.num_async_requests =
        (want_async > 0 && sdk.submit && sdk.collect && sdk.pipeline_depth)
            ? (uint32_t)(want_async + 1) : 0;

    /* Reuse a matching idle context from a previous probe/Open when possible;
     * otherwise compile/load it. This keeps a given resolution to one compile. */
    sdr2hdr_context* ctx = NULL;
    double init_s = 0.0;
    AcquireSRWLockExclusive(&g_ctx_lock);
    if (g_ctx_cache.valid &&
        g_ctx_cache.w == desc.width && g_ctx_cache.h == desc.height &&
        g_ctx_cache.dev == (int)desc.device &&
        strncmp(g_ctx_cache.model, chosen, sizeof(g_ctx_cache.model)) == 0) {
        ctx = g_ctx_cache.ctx;
        g_ctx_cache.valid = 0;
    }
    ReleaseSRWLockExclusive(&g_ctx_lock);

    if (ctx) {
        if (sdk.reset) sdk.reset(ctx);   /* new stream: drop temporal state */
    } else {
        const vlc_tick_t _c0 = vlc_tick_now();
        sdr2hdr_status st = sdk.create(&desc, &ctx);
        init_s = (double)(vlc_tick_now() - _c0) / 1000000.0;
        if (st != SDR2HDR_OK) {
            msg_Err(filter, "sdr2hdr: create failed: %s", sdk.status_string(st));
            free(model); free(devstr);
            free(sys);
            return VLC_EGENERIC;
        }
    }
    sys->ctx = ctx;
    sys->dev = (int)desc.device;
    strncpy(sys->key_model, chosen, sizeof(sys->key_model) - 1);
    sys->key_model[sizeof(sys->key_model) - 1] = '\0';
    free(model);
    free(devstr);

    /* Detect the async throughput pipeline (context compiled with a request
     * pool). Keep depth-1 frames in flight so several inferences overlap. */
    if (sdk.pipeline_depth && sdk.submit && sdk.collect) {
        const uint32_t pd = sdk.pipeline_depth(sys->ctx);
        if (pd > 1) {
            sys->async = 1;
            sys->depth = (int)pd - 1;
            if (sys->depth > SDR2HDR_PQ_CAP - 2) sys->depth = SDR2HDR_PQ_CAP - 2;
        }
    }

    /* Scratch buffer for the SDK's interleaved PQ-RGB output (before P010 pack). */
    sys->w = desc.width;
    sys->h = desc.height;
    sys->rgb = malloc((size_t)sys->w * sys->h * 3 * sizeof(float));
    if (!sys->rgb) {
        sdk.destroy(sys->ctx);
        free(sys);
        return VLC_ENOMEM;
    }

    /* Source frame rate, to report whether the filter keeps up with playback. */
    sys->src_fps = (filter->fmt_in.video.i_frame_rate_base > 0)
        ? (double)filter->fmt_in.video.i_frame_rate / filter->fmt_in.video.i_frame_rate_base
        : 0.0;

    /* Optional dedicated stats log (clean; independent of VLC's own logging).
     * A large init time means the model was compiled for this resolution (the
     * first-run "freeze"); a small one means it was loaded from the disk cache. */
    const char* model_name = sys->key_model;   /* basename, to tag the run */
    for (const char* p = sys->key_model; *p; ++p)
        if (*p == '/' || *p == '\\') model_name = p + 1;
    const int log_depth = sys->async ? sys->depth : 0;
    char* title   = var_InheritString(filter, "sdr2hdr-title");
    char* logpath = var_InheritString(filter, "sdr2hdr-logfile");
    if (logpath && logpath[0]) {
        sys->logf = fopen(logpath, "a");
        if (sys->logf) {
            fprintf(sys->logf,
                    "== sdr2hdr: [%s] %s %ux%u on %s | init %.2fs (%s) | source %.2f fps | build %s | async=%d ==\n",
                    (title && title[0]) ? title : "unknown source", model_name,
                    desc.width, desc.height, sdk.device_name(sys->ctx),
                    init_s, init_s > 3.0 ? "compiled" : "cached", sys->src_fps,
                    SDR2HDR_FILTER_BUILD, log_depth);
            fflush(sys->logf);
        }
    }
    free(title);
    free(logpath);

    msg_Info(filter, "sdr2hdr: %s on %s (%ux%u), init %.2fs (%s), source %.2f fps, async=%d",
             model_name, sdk.device_name(sys->ctx), desc.width, desc.height,
             init_s, init_s > 3.0 ? "compiled" : "cached", sys->src_fps, log_depth);

    /* Output: 10-bit HDR10 (P010, BT.2020 primaries, PQ transfer, limited range).
     * VLC's Direct3D11 output renders P010 natively; 16-bit RGBA (RGBA64) is only
     * partially supported there and renders incorrectly / breaks fullscreen. */
    filter->fmt_out.video.i_chroma    = VLC_CODEC_P010;
    filter->fmt_out.i_codec           = VLC_CODEC_P010;
    filter->fmt_out.video.transfer    = TRANSFER_FUNC_SMPTE_ST2084;
    filter->fmt_out.video.primaries   = COLOR_PRIMARIES_BT2020;
    filter->fmt_out.video.space       = COLOR_SPACE_BT2020;
    filter->fmt_out.video.color_range = COLOR_RANGE_LIMITED;

    /* Thread-pool work items for parallel P010 packing (band 0 runs inline). */
    sys->parallel = 1;
    for (int i = 1; i < SDR2HDR_PACK_BANDS; ++i) {
        sys->works[i] = CreateThreadpoolWork(pack_cb, &sys->bands[i], NULL);
        if (!sys->works[i]) sys->parallel = 0;
    }

    /* Headless throughput benchmark: measure the pipeline without the display
     * (VLC's D3D11 software-P010 output can't be used on every GPU), then abort
     * Open so no vout is built. Runs once per process. */
    const int bench_secs = var_InheritInteger(filter, "sdr2hdr-benchmark");
    if (bench_secs > 0) {
        static LONG g_benched = 0;
        if (InterlockedCompareExchange(&g_benched, 1, 0) == 0)
            run_headless_benchmark(filter, sys, bench_secs);
        if (sys->logf) fclose(sys->logf);
        for (int i = 1; i < SDR2HDR_PACK_BANDS; ++i)
            if (sys->works[i]) CloseThreadpoolWork(sys->works[i]);
        if (sys->ctx) sdk.destroy(sys->ctx);
        free(sys->rgb);
        free(sys);
        return VLC_EGENERIC;   /* stop here: benchmark run, no playback */
    }

    AcquireSRWLockExclusive(&g_ctx_lock);
    g_active++;
    ReleaseSRWLockExclusive(&g_ctx_lock);

    filter->p_sys = sys;
    filter->ops   = &filter_ops;   /* VLC 4.x: register callbacks via ops */
    return VLC_SUCCESS;
}

static void Close(filter_t* filter)
{
    filter_sys_t* sys = filter->p_sys;
    if (!sys) return;

    /* Drain any in-flight async frames so the context carries no pending
     * requests before it is cached for reuse or destroyed. */
    if (sys->async && sys->nflight > 0) {
        sdr2hdr_image out = { sys->rgb, (size_t)sys->w * 3 * sizeof(float), sys->w, sys->h };
        while (sys->nflight > 0) {
            picture_t* p = sys->pq[sys->qhead];
            sys->qhead = (sys->qhead + 1) % SDR2HDR_PQ_CAP;
            sys->nflight--;
            if (sdk.collect) sdk.collect(sys->ctx, &out);
            if (p) picture_Release(p);
        }
    }

    for (int i = 1; i < SDR2HDR_PACK_BANDS; ++i)
        if (sys->works[i]) CloseThreadpoolWork(sys->works[i]);

    /* Emit a final summary for the frames seen since the last full window, so
     * short runs (e.g. --run-time benchmarks) always log at least one line.
     * Must run before the context is destroyed (report reads device_name). */
    report_stats(filter, sys, true);
    if (sys->logf) {
        fprintf(sys->logf, "== sdr2hdr: closed | %llu frames processed ==\n",
                (unsigned long long)sys->total_frames);
        fflush(sys->logf);
    }

    /* While at least one filter is still active we keep one idle context for
     * reuse (avoids re-creating on VLC's probe Opens). When the LAST filter
     * closes we destroy everything, so no live OpenVINO/NPU context is left
     * behind at exit (which would keep vlc.exe alive after the window closes). */
    int cached = 0;
    sdr2hdr_context* extra = NULL;
    AcquireSRWLockExclusive(&g_ctx_lock);
    if (g_active > 0) g_active--;
    const int last = (g_active == 0);
    if (sys->ctx && !last && !g_ctx_cache.valid) {
        g_ctx_cache.ctx = sys->ctx;
        g_ctx_cache.w   = sys->w;
        g_ctx_cache.h   = sys->h;
        g_ctx_cache.dev = sys->dev;
        strncpy(g_ctx_cache.model, sys->key_model, sizeof(g_ctx_cache.model) - 1);
        g_ctx_cache.model[sizeof(g_ctx_cache.model) - 1] = '\0';
        g_ctx_cache.valid = 1;
        cached = 1;
    }
    if (last && g_ctx_cache.valid) {   /* clear the pool on the final close */
        extra = g_ctx_cache.ctx;
        g_ctx_cache.valid = 0;
    }
    ReleaseSRWLockExclusive(&g_ctx_lock);

    if (sys->ctx && !cached) sdk.destroy(sys->ctx);
    if (extra)               sdk.destroy(extra);

    if (sys->logf) fclose(sys->logf);
    free(sys->rgb);
    free(sys);
}

/* Pack the SDK's interleaved PQ-RGB scratch buffer into `dst` (P010), split
 * across the Windows thread pool (band 0 runs on the calling thread). */
static void pack_frame(filter_sys_t* sys, picture_t* dst)
{
    const unsigned W = sys->w, H = sys->h;
    uint16_t* Yplane   = (uint16_t*)dst->p[0].p_pixels;
    const int Ystride  = dst->p[0].i_pitch / (int)sizeof(uint16_t);
    uint16_t* UVplane  = (uint16_t*)dst->p[1].p_pixels;
    const int UVstride = dst->p[1].i_pitch / (int)sizeof(uint16_t);
    const unsigned cH  = H / 2;   /* chroma rows */
    for (int i = 0; i < SDR2HDR_PACK_BANDS; ++i) {
        sys->bands[i].rgb      = sys->rgb;
        sys->bands[i].Yplane   = Yplane;
        sys->bands[i].Ystride  = Ystride;
        sys->bands[i].UVplane  = UVplane;
        sys->bands[i].UVstride = UVstride;
        sys->bands[i].W        = W;
        sys->bands[i].cy0      = (unsigned)((uint64_t)cH * i       / SDR2HDR_PACK_BANDS);
        sys->bands[i].cy1      = (unsigned)((uint64_t)cH * (i + 1) / SDR2HDR_PACK_BANDS);
    }
    if (sys->parallel) {
        for (int i = 1; i < SDR2HDR_PACK_BANDS; ++i) SubmitThreadpoolWork(sys->works[i]);
        pack_do(&sys->bands[0]);                    /* this thread does band 0 */
        for (int i = 1; i < SDR2HDR_PACK_BANDS; ++i)
            WaitForThreadpoolWorkCallbacks(sys->works[i], FALSE);
    } else {
        for (int i = 0; i < SDR2HDR_PACK_BANDS; ++i) pack_do(&sys->bands[i]);
    }
}

/* Headless throughput benchmark. Drives the pipeline at full speed on a dummy
 * frame for `secs` seconds (no decode, no display) and logs the per-stage
 * breakdown plus sustained fps. Used to measure a device (e.g. NPU) on machines
 * where VLC's D3D11 software-P010 output can't present. */
static void run_headless_benchmark(filter_t* filter, filter_sys_t* sys, int secs)
{
    const unsigned W = sys->w, H = sys->h;
    uint8_t*  dummy_in = malloc((size_t)W * H * 4);         /* RGBA8 source */
    uint16_t* Ybuf     = malloc((size_t)W * H * sizeof(uint16_t));
    uint16_t* UVbuf    = malloc((size_t)W * (H / 2) * sizeof(uint16_t));
    if (!dummy_in || !Ybuf || !UVbuf) { free(dummy_in); free(Ybuf); free(UVbuf); return; }
    memset(dummy_in, 128, (size_t)W * H * 4);              /* neutral gray */

    picture_t bench; memset(&bench, 0, sizeof(bench));
    bench.i_planes = 2;
    bench.p[0].p_pixels = (uint8_t*)Ybuf;  bench.p[0].i_pitch = (int)(W * sizeof(uint16_t));  bench.p[0].i_lines = (int)H;
    bench.p[1].p_pixels = (uint8_t*)UVbuf; bench.p[1].i_pitch = (int)(W * sizeof(uint16_t));  bench.p[1].i_lines = (int)(H / 2);

    sdr2hdr_image in = { dummy_in, (size_t)W * 4, W, H };
    int64_t sub_us = 0, col_us = 0, pak_us = 0;
    uint64_t frames = 0;
    const vlc_tick_t t0 = vlc_tick_now();
    const vlc_tick_t deadline = t0 + VLC_TICK_FROM_SEC(secs);

    if (sys->async) {
        for (int k = 0; k <= sys->depth; ++k) sdk.submit(sys->ctx, &in);   /* prime */
        while (vlc_tick_now() < deadline) {
            sdr2hdr_image out = { sys->rgb, (size_t)W * 3 * sizeof(float), W, H };
            vlc_tick_t a = vlc_tick_now(); sdk.submit(sys->ctx, &in);   sub_us += vlc_tick_now() - a;
            vlc_tick_t b = vlc_tick_now(); sdk.collect(sys->ctx, &out); col_us += vlc_tick_now() - b;
            vlc_tick_t c = vlc_tick_now(); pack_frame(sys, &bench);     pak_us += vlc_tick_now() - c;
            ++frames;
        }
        sdr2hdr_image out = { sys->rgb, (size_t)W * 3 * sizeof(float), W, H };
        for (int k = 0; k <= sys->depth; ++k) sdk.collect(sys->ctx, &out); /* drain */
    } else {
        while (vlc_tick_now() < deadline) {
            sdr2hdr_image out = { sys->rgb, (size_t)W * 3 * sizeof(float), W, H };
            vlc_tick_t a = vlc_tick_now(); sdk.process(sys->ctx, &in, &out); col_us += vlc_tick_now() - a;
            vlc_tick_t c = vlc_tick_now(); pack_frame(sys, &bench);         pak_us += vlc_tick_now() - c;
            ++frames;
        }
    }

    const double elapsed  = (double)(vlc_tick_now() - t0) / (double)CLOCK_FREQ;
    const double n        = frames ? (double)frames : 1.0;
    const double sub_ms   = (double)sub_us / n / 1000.0;
    const double inf_ms   = (double)col_us / n / 1000.0;
    const double pak_ms   = (double)pak_us / n / 1000.0;
    const double fps      = elapsed > 0.0 ? frames / elapsed : 0.0;

    msg_Info(filter,
             "sdr2hdr BENCHMARK: %s %ux%u | submit %.2f | infer %.2f | pack %.2f ms | %.1f fps sustained over %.1fs (%llu frames)%s",
             sdk.device_name(sys->ctx), W, H, sub_ms, inf_ms, pak_ms, fps, elapsed,
             (unsigned long long)frames, sys->async ? " [pipelined]" : "");
    if (sys->logf) {
        fprintf(sys->logf,
                "BENCHMARK: %s %ux%u | submit %.2f ms | infer %.2f ms | pack %.2f ms | %.1f fps sustained over %.1fs (%llu frames)%s\n",
                sdk.device_name(sys->ctx), W, H, sub_ms, inf_ms, pak_ms, fps, elapsed,
                (unsigned long long)frames, sys->async ? " | pipelined" : "");
        fflush(sys->logf);
    }

    free(dummy_in); free(Ybuf); free(UVbuf);
}

/* Periodic (every 120 output frames) throughput report: inference vs P010
 * packing, and whether the filter keeps up with the source frame rate. Emitted
 * to the dedicated stats log (if enabled) and to VLC's own log at info level. */
static void report_stats(filter_t* filter, filter_sys_t* sys, bool force)
{
    if (!force) ++sys->nframes;
    if (sys->nframes == 0) return;             /* nothing measured yet */
    if (!force && sys->nframes < 120) return;  /* wait for a full window */
    const double n        = (double)sys->nframes;
    const double pack_ms  = (double)sys->pack_us / n / 1000.0;
    if (sys->async) {
        /* Pipeline breakdown: preprocess/submit, inference-wait/collect, pack.
         * Submit and collect overlap across frames, so total wall time is the
         * dominant (bottleneck) stage plus pack, not their sum. */
        const double sub_ms   = (double)sys->sub_us / n / 1000.0;
        const double col_ms   = (double)sys->col_us / n / 1000.0;
        const double stage_ms = (sub_ms > col_ms ? sub_ms : col_ms);
        const double total_ms = stage_ms + pack_ms;
        const double fps      = total_ms > 0.0 ? 1000.0 / total_ms : 0.0;
        const char*  status   = (sys->src_fps <= 0.0 || fps >= sys->src_fps * 0.98)
                                ? "keeping up" : "BEHIND real-time";
        msg_Info(filter,
                 "sdr2hdr: submit %.1f | infer %.1f | pack %.1f ms => %.1f ms/frame | %.1f fps (source %.1f, %s) [%s, pipelined]",
                 sub_ms, col_ms, pack_ms, total_ms, fps, sys->src_fps, status,
                 sdk.device_name(sys->ctx));
        if (sys->logf) {
            fprintf(sys->logf,
                    "submit %.1f ms | infer %.1f ms | pack %.1f ms => %.1f ms/frame | %.1f fps (source %.1f) | %s | pipelined (%llu-frame avg)\n",
                    sub_ms, col_ms, pack_ms, total_ms, fps, sys->src_fps, status,
                    (unsigned long long)sys->nframes);
            fflush(sys->logf);
        }
        sys->nframes = 0;
        sys->sub_us  = 0;
        sys->col_us  = 0;
        sys->pack_us = 0;
        return;
    }
    const double infer_ms = (double)sys->proc_us / n / 1000.0;
    const double total_ms = infer_ms + pack_ms;
    const double fps      = total_ms > 0.0 ? 1000.0 / total_ms : 0.0;
    const char*  status   = (sys->src_fps <= 0.0 || fps >= sys->src_fps * 0.98)
                            ? "keeping up" : "BEHIND real-time";
    msg_Info(filter,
             "sdr2hdr: infer %.1f + pack %.1f = %.1f ms/frame | %.1f fps (source %.1f, %s) [%s%s]",
             infer_ms, pack_ms, total_ms, fps, sys->src_fps, status,
             sdk.device_name(sys->ctx), sys->async ? ", pipelined" : "");
    if (sys->logf) {
        fprintf(sys->logf,
                "infer %.1f ms + pack %.1f ms = %.1f ms/frame | %.1f fps (source %.1f) | %s%s\n",
                infer_ms, pack_ms, total_ms, fps, sys->src_fps, status,
                sys->async ? " | pipelined" : "");
        fflush(sys->logf);
    }
    sys->nframes = 0;
    sys->proc_us = 0;
    sys->pack_us = 0;
}

static picture_t* Filter(filter_t* filter, picture_t* src)
{
    filter_sys_t* sys = filter->p_sys;
    if (!src) return NULL;

    const unsigned W = sys->w, H = sys->h;

    /* --- Async throughput pipeline ------------------------------------------
     * Submit the incoming frame (preprocess + start async inference) and, once
     * the pipeline is primed with `depth` in-flight frames, collect + return the
     * oldest completed one. This keeps several inferences overlapped on the GPU
     * (THROUGHPUT) instead of serialising one per frame. */
    if (sys->async) {
        picture_t* dst = filter_NewPicture(filter);
        if (!dst) { picture_Release(src); return NULL; }
        picture_CopyProperties(dst, src);   /* carry this frame's timing */

        sdr2hdr_image in = { src->p[0].p_pixels, (size_t)src->p[0].i_pitch, W, H };
        const vlc_tick_t _s0 = vlc_tick_now();
        sdr2hdr_status st = sdk.submit(sys->ctx, &in);
        sys->sub_us += (int64_t)(vlc_tick_now() - _s0);
        picture_Release(src);               /* pixels already consumed by submit */
        if (st != SDR2HDR_OK) {
            msg_Warn(filter, "sdr2hdr: submit failed: %s", sdk.status_string(st));
            picture_Release(dst);
            return NULL;
        }

        sys->pq[sys->qtail] = dst;
        sys->qtail = (sys->qtail + 1) % SDR2HDR_PQ_CAP;
        sys->nflight++;

        if (sys->nflight <= sys->depth)
            return NULL;                    /* still filling the pipeline */

        picture_t* outp = sys->pq[sys->qhead];
        sys->qhead = (sys->qhead + 1) % SDR2HDR_PQ_CAP;
        sys->nflight--;

        sdr2hdr_image out = { sys->rgb, (size_t)W * 3 * sizeof(float), W, H };
        const vlc_tick_t _c0 = vlc_tick_now();
        st = sdk.collect(sys->ctx, &out);
        sys->col_us += (int64_t)(vlc_tick_now() - _c0);
        if (st != SDR2HDR_OK) {
            msg_Warn(filter, "sdr2hdr: collect failed: %s", sdk.status_string(st));
            picture_Release(outp);
            return NULL;
        }

        const vlc_tick_t _p0 = vlc_tick_now();
        pack_frame(sys, outp);
        sys->pack_us += (int64_t)(vlc_tick_now() - _p0);

        sys->total_frames++;
        report_stats(filter, sys, false);
        return outp;
    }

    /* --- Synchronous path (SDK without the async API) ----------------------- */
    picture_t* dst = filter_NewPicture(filter);
    if (!dst) { picture_Release(src); return NULL; }

    /* SDK: SDR RGBA -> interleaved PQ-RGB float (BT.2020) in our scratch buffer. */
    sdr2hdr_image in  = {
        src->p[0].p_pixels, (size_t)src->p[0].i_pitch, W, H
    };
    sdr2hdr_image out = {
        sys->rgb, (size_t)W * 3 * sizeof(float), W, H
    };

    const vlc_tick_t _t0 = vlc_tick_now();
    sdr2hdr_status st = sdk.process(sys->ctx, &in, &out);
    sys->proc_us += (int64_t)(vlc_tick_now() - _t0);
    if (st != SDR2HDR_OK) {
        msg_Warn(filter, "sdr2hdr: process failed: %s", sdk.status_string(st));
        picture_Release(dst);
        return src;  /* pass the SDR frame through on error */
    }

    /* Pack PQ-RGB (BT.2020) into P010, split across the thread pool. */
    const vlc_tick_t _p0 = vlc_tick_now();
    pack_frame(sys, dst);
    sys->pack_us += (int64_t)(vlc_tick_now() - _p0);

    sys->total_frames++;
    report_stats(filter, sys, false);

    picture_CopyProperties(dst, src);
    picture_Release(src);
    return dst;
}
