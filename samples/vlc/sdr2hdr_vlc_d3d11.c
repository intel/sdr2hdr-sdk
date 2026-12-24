/*
 * VLC 4.0 D3D11 GPU video-filter: zero-copy AI SDR->HDR using the SDR2HDR SDK.
 *
 * This is the battery-optimised path. Unlike sdr2hdr_vlc_filter_vlc4.c (which
 * maps frames to system memory and does CPU pre/post + P010 packing), this
 * filter keeps everything on the GPU:
 *
 *   HW decoder -> NV12 D3D11 opaque -> [SDK inference on the SHARED device] ->
 *   f32 PQ buffer -> [pack pixel shader: BT.709->BT.2020, PQ] -> RGBA opaque
 *   tagged BT.2020 / ST 2084 -> direct3d11 vout presents HDR10.
 *
 * No system-memory round-trips, no CPU per-pixel work -> the ~23W SoC/DDR cost
 * measured for the CPU path collapses to the NPU/iGPU inference (~2W) plus a
 * trivial fullscreen pass.
 *
 * Tiers (matches the SDK):
 *   Quality / Balanced -> sdr2hdr_process_texture (NV12 tex in, f32 buffer out)
 *                         then the inline PACK pixel shader below.
 *   Performance (grid) -> sdr2hdr_encode_grid + sdr2hdr_grid_shader (grid apply
 *                         shader samples the SDR directly; no per-pixel network).
 *
 * Enable:  --video-filter=sdr2hdr_hw
 * Options: --sdr2hdr-model=<path> --sdr2hdr-variant=<quality|balanced|performance>
 *
 * BUILD/TEST NOTE: this module can only be compiled and validated on Windows
 * against a VLC 4.0 build tree and an Intel GPU (Arc/Xe). The three integration
 * points that depend on the VLC D3D11 internals are marked "VLC-INTEGRATION".
 */
#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_filter.h>
#include <vlc_picture.h>
#include <vlc_picture_pool.h>

#include <d3d11.h>
#include <d3dcompiler.h>

#include "sdr2hdr.h"

#ifndef N_
# define N_(str) (str)
#endif
#ifndef _
# define _(str)  vlc_gettext(str)
#endif

/* VLC-INTEGRATION #1: VLC's D3D11 helpers. In a real VLC 4.0 tree these come
 * from modules/video_chroma/d3d11_fmt.h / vlc_d3d11.h. They expose:
 *   d3d11_device_t*  GetD3D11OpaqueContext(vlc_video_context*);
 *   bool             is_d3d11_opaque(vlc_fourcc_t);
 * and the opaque picture sys (picture->p_sys) carrying the ID3D11Texture2D and
 * its array slice. Include the matching header from your VLC build here. */
#include "d3d11_filters_glue.h"   /* provide GetD3D11OpaqueContext / is_d3d11_opaque / d3d11_pic_texture() */

#include <wchar.h>
#include <string.h>
#include <math.h>
#ifndef LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
# define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100
#endif
#ifndef LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
# define LOAD_LIBRARY_SEARCH_DEFAULT_DIRS 0x00001000
#endif

/* sdr2hdr.dll is loaded dynamically from this plugin's own folder because VLC
 * hardens its loader to System32 only (same approach as the CPU filter). */
typedef sdr2hdr_status (*pfn_create)(const sdr2hdr_desc*, sdr2hdr_context**);
typedef void           (*pfn_destroy)(sdr2hdr_context*);
typedef const char*    (*pfn_status_string)(sdr2hdr_status);
typedef const char*    (*pfn_device_name)(const sdr2hdr_context*);
typedef sdr2hdr_status (*pfn_get_info)(const sdr2hdr_context*, sdr2hdr_info*);
typedef sdr2hdr_status (*pfn_grid_shader)(const sdr2hdr_context*, sdr2hdr_shader_lang, const char**);
typedef sdr2hdr_status (*pfn_encode_grid)(sdr2hdr_context*, const sdr2hdr_image*, sdr2hdr_grid*);
typedef sdr2hdr_status (*pfn_encode_grid_buffer)(sdr2hdr_context*, void*, sdr2hdr_grid*);
typedef sdr2hdr_status (*pfn_process_texture)(sdr2hdr_context*, void*, uint32_t, void*);
typedef sdr2hdr_status (*pfn_process_texture_rgb)(sdr2hdr_context*, void*, void*);
typedef sdr2hdr_status (*pfn_rgb_submit)(sdr2hdr_context*, void*, void*);
typedef sdr2hdr_status (*pfn_tex_submit)(sdr2hdr_context*, void*, uint32_t, void*);
typedef sdr2hdr_status (*pfn_tex_collect)(sdr2hdr_context*, void**);
typedef uint32_t       (*pfn_tex_depth)(const sdr2hdr_context*);

static struct {
    HMODULE             dll;
    pfn_create          create;
    pfn_destroy         destroy;
    pfn_status_string   status_string;
    pfn_device_name     device_name;
    pfn_get_info        get_info;
    pfn_grid_shader     grid_shader;
    pfn_encode_grid     encode_grid;
    pfn_encode_grid_buffer encode_grid_buffer;
    pfn_process_texture process_texture;
    pfn_process_texture_rgb process_texture_rgb;
    pfn_rgb_submit      rgb_submit;
    pfn_tex_submit      tex_submit;
    pfn_tex_collect     tex_collect;
    pfn_tex_depth       tex_depth;
} sdk;

static int sdk_load(filter_t* filter)
{
    if (sdk.dll) return 1;
    HMODULE self = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)(void*)&sdk_load, &self)) return 0;
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return 0;
    wchar_t* slash = wcsrchr(path, L'\\'); if (!slash) return 0;
    slash[1] = L'\0';
    if (wcslen(path) + wcslen(L"sdr2hdr.dll") >= MAX_PATH) return 0;
    wcscat(path, L"sdr2hdr.dll");
    HMODULE dll = LoadLibraryExW(path, NULL,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!dll) { msg_Err(filter, "sdr2hdr_hw: failed to load sdr2hdr.dll (err %lu)",
                        (unsigned long)GetLastError()); return 0; }
    sdk.create          = (pfn_create)         (void*)GetProcAddress(dll, "sdr2hdr_create");
    sdk.destroy         = (pfn_destroy)        (void*)GetProcAddress(dll, "sdr2hdr_destroy");
    sdk.status_string   = (pfn_status_string)  (void*)GetProcAddress(dll, "sdr2hdr_status_string");
    sdk.device_name     = (pfn_device_name)    (void*)GetProcAddress(dll, "sdr2hdr_device_name");
    sdk.get_info        = (pfn_get_info)       (void*)GetProcAddress(dll, "sdr2hdr_get_info");
    sdk.grid_shader     = (pfn_grid_shader)    (void*)GetProcAddress(dll, "sdr2hdr_grid_shader");
    sdk.encode_grid     = (pfn_encode_grid)    (void*)GetProcAddress(dll, "sdr2hdr_encode_grid");
    sdk.encode_grid_buffer = (pfn_encode_grid_buffer)(void*)GetProcAddress(dll, "sdr2hdr_encode_grid_buffer");
    sdk.process_texture = (pfn_process_texture)(void*)GetProcAddress(dll, "sdr2hdr_process_texture");
    sdk.process_texture_rgb = (pfn_process_texture_rgb)(void*)GetProcAddress(dll, "sdr2hdr_process_texture_rgb");
    sdk.rgb_submit      = (pfn_rgb_submit)     (void*)GetProcAddress(dll, "sdr2hdr_process_texture_rgb_submit");
    sdk.tex_submit      = (pfn_tex_submit)     (void*)GetProcAddress(dll, "sdr2hdr_process_texture_submit");
    sdk.tex_collect     = (pfn_tex_collect)    (void*)GetProcAddress(dll, "sdr2hdr_process_texture_collect");
    sdk.tex_depth       = (pfn_tex_depth)      (void*)GetProcAddress(dll, "sdr2hdr_texture_pipeline_depth");
    if (!sdk.create || !sdk.destroy || !sdk.status_string || !sdk.device_name ||
        !sdk.get_info || !sdk.grid_shader || !sdk.encode_grid || !sdk.process_texture) {
        msg_Err(filter, "sdr2hdr_hw: sdr2hdr.dll missing expected exports");
        FreeLibrary(dll); return 0;
    }
    sdk.dll = dll;
    return 1;
}

/* Forward SDK log lines into the VLC log (also flushes -> survives a hard crash). */
static void s2h_sdk_log_file(void* user, const char* msg);  /* defined after filter_sys_t */
static void s2h_sdk_log(void* user, sdr2hdr_log_level lvl, const char* msg)
{
    filter_t* f = (filter_t*)user;
    if (lvl == SDR2HDR_LOG_ERROR) msg_Err(f, "sdk: %s", msg);
    else                          msg_Dbg(f, "sdk: %s", msg);
    s2h_sdk_log_file(user, msg);
}

static int  Open (filter_t*);
static void Close(filter_t*);

#define MODEL_TEXT   N_("ONNX model path")
#define VARIANT_TEXT N_("Tier: quality | balanced | performance")
#define DEVICE_TEXT  N_("Grid-encoder accelerator (AUTO, NPU, GPU) -- performance tier only; "\
                        "the pixel tiers and the grid apply always run on the GPU")
#define LOGFILE_TEXT N_("Write throughput stats (fps, avg filter latency) to this file")
#define ASYNC_TEXT   N_("GPU pixel tier: number of frames to overlap in flight (0 = synchronous)")
#define BENCH_TEXT   N_("GPU pixel tier: on first frame, run the pipeline flat-out for N seconds and "\
                        "log the sustained fps ceiling (0 = off), independent of the source frame rate")
#define GDEBAND_TEXT    N_("Performance/grid tier: bright-gated deband on flat gradients, "\
                        "value = SDR blur mip level (0 = off, default; ~3.1 = Python player). "\
                        "Opt-in -- costs GPU fill on weak iGPUs")
#define GDBGDBG_TEXT    N_("Performance/grid tier: DEBUG the deband gate -- blue = deband off, "\
                        "red overlay = deband weight, green = bright gate (>0.5 enables)")
#define GINTERVAL_TEXT  N_("Performance/grid tier: re-run the grid encoder only every Nth frame "\
                        "and reuse the cached affine grid in between (1 = every frame; 0 = auto: "\
                        "re-encode only on scene changes; higher saves encoder power)")
#define GSCENE_TEXT     N_("Performance/grid tier: scene-change threshold for --sdr2hdr-grid-interval=0 "\
                        "(mean abs thumbnail diff in [0,1]; lower = more sensitive; default 0.06)")
#define RGBIN_TEXT      N_("Pixel tiers (quality/balanced): zero-copy RGB input -- a compute shader "\
                        "does NV12->RGB into a shared buffer bound straight to OpenVINO, removing "\
                        "the per-frame host copy (experimental; synchronous)")
#define MAXNITS_TEXT    N_("Cap the reconstructed HDR peak luminance (nits); 0 = off. Rolls highlights "\
                        "down to this ceiling (hue-preserving) so aggressively-graded SDR (e.g. some "\
                        "YouTube uploads) doesn't blow out. Pixel tiers only. Try 400-1000.")

vlc_module_begin()
    set_shortname("SDR2HDR-HW")
    set_description(N_("AI SDR->HDR on the GPU (D3D11 zero-copy, OpenVINO)"))
    set_subcategory(SUBCAT_VIDEO_VFILTER)
    /* Share the "sdr2hdr" name with the system-memory filter so one
     * --video-filter=sdr2hdr auto-selects by input: this HW module (higher
     * priority) takes D3D11-opaque (HW-decoded) frames and defers on software
     * frames, which then fall through to the sysmem sdr2hdr filter. */
    add_shortcut("sdr2hdr", "sdr2hdr_hw")
    add_string("sdr2hdr-model",   "",         MODEL_TEXT,   MODEL_TEXT)
    add_string("sdr2hdr-variant", "balanced", VARIANT_TEXT, VARIANT_TEXT)
    add_string("sdr2hdr-device",  "",         DEVICE_TEXT,  DEVICE_TEXT)
    add_string("sdr2hdr-logfile", "",         LOGFILE_TEXT, LOGFILE_TEXT)
    add_integer("sdr2hdr-async", 2,           ASYNC_TEXT,   ASYNC_TEXT)
    add_integer("sdr2hdr-benchmark", 0,        BENCH_TEXT,   BENCH_TEXT)
    add_float("sdr2hdr-grid-deband", 0.0,      GDEBAND_TEXT, GDEBAND_TEXT)
    add_float("sdr2hdr-grid-deband-debug", 0.0, GDBGDBG_TEXT, GDBGDBG_TEXT)
    add_integer("sdr2hdr-grid-interval", 1,     GINTERVAL_TEXT, GINTERVAL_TEXT)
    add_float("sdr2hdr-grid-scene-threshold", 0.06, GSCENE_TEXT, GSCENE_TEXT)
    add_integer("sdr2hdr-rgb-input", 0,       RGBIN_TEXT, RGBIN_TEXT)
    add_float("sdr2hdr-max-nits", 0.0,        MAXNITS_TEXT, MAXNITS_TEXT)
    set_callback_video_filter_priority(Open, 100)
vlc_module_end()

/* --- Inline PACK pixel shader (pixel tiers) --------------------------------
 * Reads the SDK's planar f32 PQ output (BT.709-internal) from a typed buffer
 * and writes RGBA BT.2020 PQ. The SDK writes the padded model output directly
 * into this buffer (zero-copy), so the plane stride is the padded MW/MH and we
 * sample only the valid top-left WxH. Buffer index = c*MW*MH + y*MW + x. */
static const char* PACK_HLSL =
"Buffer<float> src : register(t0);\n"
"cbuffer PackCB : register(b0) { uint W; uint H; uint MW; uint MH; float maxNits; float p0; float p1; float p2; };\n"
"static const float3x3 BT709_TO_2020 = float3x3(\n"
"  0.627404,0.329283,0.043313, 0.069097,0.919541,0.011362, 0.016391,0.088013,0.895595);\n"
"float3 pq_to_linear(float3 e){ float m1=0.1593017578125,m2=78.84375,c1=0.8359375,c2=18.8515625,c3=18.6875;\n"
"  float3 p=pow(max(e,0.0),1.0/m2); return pow(max(p-c1,0.0)/(c2-c3*p),1.0/m1); }\n"
"float3 linear_to_pq(float3 l){ float m1=0.1593017578125,m2=78.84375,c1=0.8359375,c2=18.8515625,c3=18.6875;\n"
"  float3 lp=pow(max(l,0.0),m1); return pow((c1+c2*lp)/(1.0+c3*lp),m2); }\n"
"float4 main(float4 pos:SV_Position, float2 uv:TEXCOORD0):SV_Target{\n"
"  uint x=min((uint)(uv.x*W),W-1), y=min((uint)(uv.y*H),H-1);\n"
"  if (MW > W && x >= W-1) return float4(0,0,0,1);\n"  /* pad-contaminated last column -> black */
"  uint plane=MW*MH, idx=y*MW+x;\n"
"  float3 pq=saturate(float3(src[idx], src[idx+plane], src[idx+2*plane]));\n"
"  if (maxNits > 0.5) {\n"                       /* cap HDR peak: roll luminance down to maxNits, keep hue */
"    float3 lin = pq_to_linear(pq);\n"
"    float mn = maxNits / 10000.0;\n"           /* PQ 1.0 = 10000 nits */
"    float lum = dot(lin, float3(0.2627,0.6780,0.0593));\n"  /* BT.2020 luma */
"    if (lum > mn) lin *= mn / max(lum, 1e-6);\n"
"    pq = linear_to_pq(lin);\n"
"  }\n"
"  return float4(saturate(pq),1.0);\n"  /* model output already BT.2020 PQ (matches player + CPU path) */
"}\n";

/* Fullscreen triangle vertex shader (no vertex buffer; uses SV_VertexID). */
static const char* FULLSCREEN_VS =
"void main(uint vid:SV_VertexID, out float4 pos:SV_Position, out float2 uv:TEXCOORD0){\n"
"  uv = float2((vid<<1)&2, vid&2);\n"
"  pos = float4(uv*float2(2,-2)+float2(-1,1), 0, 1);\n"
"}\n";

/* --- NV12 -> RGB (BT.709 limited range) — grid-tier SDR SRV pre-pass ---------
 * Samples the decoder Y (R8) and UV (R8G8) planes and reconstructs SDR RGB.
 * BT.709 = the model's training domain: the SDR clips are BT.709-tagged and the
 * training machine's OpenCV honors the tag. (Note: some OpenCV builds decode
 * BT.709-tagged HD as BT.601 via VideoCapture; that is an out-of-domain quirk,
 * so we reconstruct with BT.709 to match what the models were trained on.) */
static const char* NV12_TO_RGB_HLSL =
"Texture2D<float>  texY  : register(t0);\n"
"Texture2D<float2> texUV : register(t1);\n"
"SamplerState samp : register(s0);\n"
"cbuffer NV12CB : register(b0){ float2 vscale; float2 vpad; };\n"
"float4 main(float4 pos:SV_Position, float2 uv:TEXCOORD0):SV_Target{\n"
"  uv = saturate(uv) * vscale;\n"   /* map [0,1] to the decoder's VALID region (skip coded pad) */
"  float  Y  = texY.Sample(samp, uv);\n"
"  float2 UV = texUV.Sample(samp, uv);\n"
"  float y  = (Y  - 16.0/255.0) * (255.0/219.0);\n"
"  float cb = (UV.x - 128.0/255.0) * (255.0/224.0);\n"
"  float cr = (UV.y - 128.0/255.0) * (255.0/224.0);\n"
"  float3 rgb = float3(y + 1.5748*cr,\n"                    /* BT.709 (training domain) */
"                      y - 0.1873*cb - 0.4681*cr,\n"
"                      y + 1.8556*cb);\n"
"  return float4(saturate(rgb), 1.0);\n"   /* RGBA8 render target: .rgb = RGB */
"}\n";

/* Zero-copy input (--sdr2hdr-rgb-input): compute shader that does the SAME
 * BT.709-limited NV12->RGB as NV12_TO_RGB_HLSL but writes TIGHT-packed u8 RGB (3
 * bytes/pixel) into a raw ID3D11Buffer bound straight to OpenVINO as the input
 * tensor -- no host round-trip. To keep RWByteAddressBuffer.Store 4-byte aligned
 * and race-free, each thread packs 4 horizontally-adjacent pixels = 12 bytes =
 * 3 dwords (MW is /16 so groups of 4 tile it exactly). Pad cols/rows (model size
 * > valid video) replicate the edge so black doesn't skew the model's stats. */
static const char* NV12_TO_RGB_CS_HLSL =
"Texture2D<float>  texY  : register(t0);\n"
"Texture2D<float2> texUV : register(t1);\n"
"SamplerState samp : register(s0);\n"
"RWByteAddressBuffer outb : register(u0);\n"
"cbuffer CB : register(b0){ uint MW; uint MH; uint VW; uint VH; uint TW; uint TH; uint P0; uint P1; };\n"
"uint3 nv12rgb(uint x, uint y){\n"
"  float2 uv = (float2(min(x, VW-1u), min(y, VH-1u)) + 0.5) / float2(TW, TH);\n"   /* real tex dims -> skip coded pad */
"  float  Y  = texY.SampleLevel(samp, uv, 0);\n"
"  float2 C  = texUV.SampleLevel(samp, uv, 0);\n"
"  float yy = (Y   - 16.0/255.0)  * (255.0/219.0);\n"
"  float cb = (C.x - 128.0/255.0) * (255.0/224.0);\n"
"  float cr = (C.y - 128.0/255.0) * (255.0/224.0);\n"
"  float3 rgb = saturate(float3(yy + 1.5748*cr, yy - 0.1873*cb - 0.4681*cr, yy + 1.8556*cb));\n"
"  return (uint3)(rgb * 255.0 + 0.5);\n"
"}\n"
"[numthreads(8,8,1)]\n"
"void main(uint3 id : SV_DispatchThreadID){\n"
"  uint groups = MW >> 2;                 /* MW/4 pixel-quads */\n"
"  if (id.x >= groups || id.y >= MH) return;\n"
"  uint x0 = id.x << 2;\n"
"  uint3 c0 = nv12rgb(x0+0u, id.y);\n"
"  uint3 c1 = nv12rgb(x0+1u, id.y);\n"
"  uint3 c2 = nv12rgb(x0+2u, id.y);\n"
"  uint3 c3 = nv12rgb(x0+3u, id.y);\n"
"  uint d0 = c0.x | (c0.y<<8) | (c0.z<<16) | (c1.x<<24);\n"
"  uint d1 = c1.y | (c1.z<<8) | (c2.x<<16) | (c2.y<<24);\n"
"  uint d2 = c2.z | (c3.x<<8) | (c3.y<<16) | (c3.z<<24);\n"
"  uint base = (id.y*MW + x0) * 3u;       /* dword-aligned: MW/4, x0 both /4 */\n"
"  outb.Store3(base, uint3(d0,d1,d2));\n"
"}\n";

/* Trivial texture copy used to downscale the full-res SDR into the encoder
 * thumbnail (linear sampling at the small viewport). */
static const char* COPY_HLSL =
"Texture2D tex : register(t0);\n"
"SamplerState samp : register(s0);\n"
"float4 main(float4 pos:SV_Position, float2 uv:TEXCOORD0):SV_Target{ return tex.Sample(samp, uv); }\n";

/* Zero-copy grid input: pack the already-rendered SxS RGBA8 thumbnail into a shared
 * raw buffer as TIGHT interleaved u8 RGB (NHWC [1,S,S,3]) bound straight to the
 * encoder -- replaces the CopyResource->Map GPU->CPU thumbnail readback. Exact
 * texel Load (thumb is 1-mip); 4 pixels/thread = 12 bytes = 3 dwords via Store3
 * (S is a multiple of 4). */
static const char* RGB_THUMB_CS_HLSL =
"Texture2D<float4> src : register(t0);\n"
"RWByteAddressBuffer outb : register(u0);\n"
"cbuffer CB : register(b0){ uint S; uint p0; uint p1; uint p2; };\n"
"uint3 px(uint x, uint y){ return (uint3)(saturate(src.Load(int3(x,y,0)).rgb)*255.0+0.5); }\n"
"[numthreads(8,8,1)]\n"
"void main(uint3 id : SV_DispatchThreadID){\n"
"  uint groups = S >> 2;\n"
"  if (id.x >= groups || id.y >= S) return;\n"
"  uint x0 = id.x << 2;\n"
"  uint3 c0=px(x0+0u,id.y), c1=px(x0+1u,id.y), c2=px(x0+2u,id.y), c3=px(x0+3u,id.y);\n"
"  uint d0 = c0.x | (c0.y<<8) | (c0.z<<16) | (c1.x<<24);\n"
"  uint d1 = c1.y | (c1.z<<8) | (c2.x<<16) | (c2.y<<24);\n"
"  uint d2 = c2.z | (c3.x<<8) | (c3.y<<16) | (c3.z<<24);\n"
"  outb.Store3((id.y*S + x0) * 3u, uint3(d0,d1,d2));\n"
"}\n";

typedef struct filter_sys_t
{
    sdr2hdr_context*        ctx;
    sdr2hdr_variant         variant;
    int                     is_grid;     /* tier decided by the model (get_info) */
    void*                   ctx_mutex;   /* VLC D3D11 immediate-context guard (or NULL) */
    int                     traced;      /* first-frame stage trace emitted */
    ID3D11Texture2D*        hdr_tex;     /* float RGBA (BT.2020 PQ) render target */
    ID3D11RenderTargetView* hdr_rtv;
    ID3D11Texture2D*        hdr_stage;   /* CPU-readback staging for the P010 pack */
    /* Software-decode fallback (zero-copy build): non-HW-decodable clips arrive in
     * system memory with no shared decoder device -> run the SAME GPU pipeline on
     * our own D3D11 device and output system-memory P010 (like the out-of-tree build). */
    int                     sw_input;
    ID3D11Device*           own_dev;       /* our device when sw_input (else NULL)   */
    ID3D11Texture2D*        sw_nv12_tex;   /* DEFAULT NV12 (SRV) fed to the pipeline  */
    ID3D11Texture2D*        sw_nv12_stage; /* STAGING NV12 for the per-frame upload   */
    picture_pool_t*         out_pool;    /* zero-copy: opaque RGBA10 output pictures */
    unsigned                w, h;

    ID3D11Device*           dev;
    ID3D11DeviceContext*    dctx;

    /* pixel-tier pack pipeline */
    ID3D11Buffer*           out_buf;     /* SDK f32 PQ output (3*MW*MH floats)  */
    ID3D11ShaderResourceView* out_srv;   /* typed R32_FLOAT view of out_buf    */
    /* zero-copy RGB input (--sdr2hdr-rgb-input): a compute shader does NV12->RGBA
     * into a shared raw buffer that is bound straight to OpenVINO as the input. */
    int                     rgb_input;   /* 1 = feed the SDK a shared RGBA buffer */
    unsigned                mw, mh;      /* model dims (= info.model_width/height) */
    ID3D11ComputeShader*    cs_nv12rgb;  /* NV12 -> tight RGB packer             */
    ID3D11Buffer*           rgb_buf;     /* slot-0 alias (sync path)             */
    ID3D11UnorderedAccessView* rgb_uav;  /* slot-0 alias (sync path)             */
    ID3D11Buffer*           rgb_buf_ring[8]; /* async: one RGB buffer per in-flight frame */
    ID3D11UnorderedAccessView* rgb_uav_ring[8];
    ID3D11Buffer*           rgb_cb;      /* CS constants: MW,MH,VW,VH,TW,TH      */
    ID3D11Buffer*           nv12_cb;     /* grid ps_nv12 valid-region uv scale   */
    float                   max_nits;    /* --sdr2hdr-max-nits: HDR peak cap (0=off) */
    int                     nv12_dims_logged;
    /* async pixel pipeline: ring of output buffers + in-flight src pictures.
     * async_depth 0 => synchronous process_texture (single out_buf/out_srv). */
    unsigned                async_depth;
    unsigned                ring_size;
    unsigned                submit_i, collect_i, inflight;
    unsigned                bench_secs;   /* --sdr2hdr-benchmark (0 = off) */
    int                     bench_done;
    ID3D11Buffer*           out_buf_ring[8];
    ID3D11ShaderResourceView* out_srv_ring[8];
    picture_t*              pending[8];
    ID3D11VertexShader*     vs;
    ID3D11PixelShader*      ps_pack;
    ID3D11PixelShader*      ps_grid;
    ID3D11SamplerState*     samp;
    ID3D11Buffer*           cb;          /* PackCB / GridCB                    */

    /* pixel-tier input: the decoder NV12 surface is fed to the SDK directly
     * (zero-copy); the SDK 256-aligns the model width to the surface row pitch and
     * crops the padded border off the output. */

    /* performance-tier: NV12->RGB SDR SRV + encoder thumbnail + grid volumes  */
    ID3D11PixelShader*      ps_nv12;     /* NV12 -> RGB (BT.709)               */
    ID3D11PixelShader*      ps_copy;     /* downscale to thumbnail            */
    /* zero-copy grid encoder input: pack the thumbnail into a shared buffer via a
     * compute shader instead of the GPU->CPU CopyResource->Map readback. */
    int                     grid_zc;     /* 1 = encode_grid_buffer path active */
    ID3D11ShaderResourceView* thumb_srv; /* SRV over thumb_tex for the pack CS */
    ID3D11ComputeShader*    cs_thumb_rgb;/* SxS RGBA8 -> tight u8 RGB buffer   */
    ID3D11Buffer*           thumb_rgb_buf;/* shared raw u8 RGB [S*S*3]         */
    ID3D11UnorderedAccessView* thumb_rgb_uav;
    ID3D11Buffer*           thumb_cb;    /* CS constant: S                    */
    ID3D11Texture2D*        sdr_tex;     /* full-res SDR RGB (RGBA8)          */
    ID3D11RenderTargetView* sdr_rtv;
    ID3D11ShaderResourceView* sdr_srv;   /* -> grid apply shader t0          */
    ID3D11Texture2D*        thumb_tex;   /* encoder thumbnail (grid_in^2)    */
    ID3D11RenderTargetView* thumb_rtv;
    ID3D11Texture2D*        thumb_stage; /* CPU-readback staging of thumb    */
    unsigned                thumb_dim;   /* encoder input edge (e.g. 256)    */
    ID3D11Texture3D*        gridV[3];    /* affine rows 0,1,2 as RGBA volumes */
    ID3D11ShaderResourceView* gridV_srv[3];
    float*                  grid_scratch;/* gW*gH*gL*4 pack buffer            */
    uint32_t                gL, gH, gW;  /* grid dims                          */
    unsigned                grid_interval;/* re-encode every N frames (1=every, 0=scene-auto) */
    unsigned                grid_frame;  /* frame counter for interval gating  */
    int                     grid_ready;  /* affine grid volumes populated once  */
    float                   scene_thresh;/* auto mode: re-encode when sig diff > this */
    ID3D11Texture2D*        scene_stage; /* tiny coarse-mip readback (scene detect)   */
    UINT                    scene_lvl;   /* sdr_tex mip level used as the signature    */
    UINT                    scene_w, scene_h;/* dims of that mip (<=8x8)               */
    UINT                    scene_n;     /* scene_w*scene_h*3 scalars                  */
    float                   scene_sig[192];/* signature at last encode (<=8x8x3)       */
    int                     scene_have;  /* scene_sig valid                     */

    /* --- throughput stats (--sdr2hdr-logfile / periodic msg_Info) --------- */
    FILE*                   logf;        /* optional dedicated stats file      */
    int64_t                 t_first;     /* wall clock of first processed frame */
    int64_t                 work_us;     /* accumulated per-frame filter time  */
    int64_t                 sub_us;      /* pixel: submit (map+start_async)     */
    int64_t                 col_us;      /* pixel: collect (inference wait+flush)*/
    int64_t                 pak_us;      /* pixel: pack shader                  */
    unsigned                nframes;     /* frames processed since last report */
    unsigned                nframes_all; /* total frames processed             */
} filter_sys_t;

static void s2h_sdk_log_file(void* user, const char* msg)
{
    filter_t* f = (filter_t*)user;
    filter_sys_t* sys = f ? f->p_sys : NULL;
    if (sys && sys->logf) { fprintf(sys->logf, "sdk: %s\n", msg); fflush(sys->logf); }
}

static ID3DBlob* compile_hlsl(const char* src, const char* entry, const char* target)
{
    ID3DBlob* blob = NULL; ID3DBlob* err = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), NULL, NULL, NULL, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
    if (err) err->lpVtbl->Release(err);
    if (FAILED(hr)) { if (blob) blob->lpVtbl->Release(blob); return NULL; }
    return blob;
}

static sdr2hdr_variant parse_variant(const char* s)
{
    if (s && (s[0]=='q'||s[0]=='Q')) return SDR2HDR_VARIANT_QUALITY;
    if (s && (s[0]=='p'||s[0]=='P')) return SDR2HDR_VARIANT_PERFORMANCE;
    return SDR2HDR_VARIANT_BALANCED;
}

/* Build R8 (Y) and R8G8 (UV) shader-resource-views onto a decoder NV12 surface
 * (array slice `slice`). Caller releases both. */
static int create_nv12_srvs(filter_sys_t* sys, ID3D11Texture2D* tex, UINT slice,
                            ID3D11ShaderResourceView** ySrv, ID3D11ShaderResourceView** uvSrv)
{
    D3D11_TEXTURE2D_DESC td; tex->lpVtbl->GetDesc(tex, &td);
    D3D11_SHADER_RESOURCE_VIEW_DESC y; memset(&y,0,sizeof(y));
    D3D11_SHADER_RESOURCE_VIEW_DESC u; memset(&u,0,sizeof(u));
    y.Format = DXGI_FORMAT_R8_UNORM;    /* luma plane                */
    u.Format = DXGI_FORMAT_R8G8_UNORM;  /* chroma plane (half res)   */
    if (td.ArraySize > 1) {
        y.ViewDimension = u.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        y.Texture2DArray.MipLevels = u.Texture2DArray.MipLevels = 1;
        y.Texture2DArray.FirstArraySlice = u.Texture2DArray.FirstArraySlice = slice;
        y.Texture2DArray.ArraySize = u.Texture2DArray.ArraySize = 1;
    } else {
        y.ViewDimension = u.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        y.Texture2D.MipLevels = u.Texture2D.MipLevels = 1;
    }
    ID3D11Resource* res = (ID3D11Resource*)tex;
    if (FAILED(sys->dev->lpVtbl->CreateShaderResourceView(sys->dev, res, &y, ySrv)))  return VLC_EGENERIC;
    if (FAILED(sys->dev->lpVtbl->CreateShaderResourceView(sys->dev, res, &u, uvSrv))) { (*ySrv)->lpVtbl->Release(*ySrv); *ySrv=NULL; return VLC_EGENERIC; }
    return VLC_SUCCESS;
}

/* Zero-copy input: run the NV12->tight-RGB compute shader for one NV12 slice into
 * `uav` (a raw UAV over one shared RGB buffer). Shared by the sync and async pixel
 * paths; each async in-flight frame packs into its OWN ring buffer. */
static int dispatch_nv12_to_rgb(filter_sys_t* sys, ID3D11Texture2D* in_tex, UINT slice,
                                ID3D11UnorderedAccessView* uav)
{
    ID3D11ShaderResourceView *ySrv=NULL, *uvSrv=NULL;
    if (create_nv12_srvs(sys, in_tex, slice, &ySrv, &uvSrv) != VLC_SUCCESS) return VLC_EGENERIC;
    /* Feed the CS the decoder texture's REAL dims: its coded height can exceed the
     * visible height (esp. HEVC), and normalizing by the visible size scales the
     * bottom rows into the decoder's zero-chroma pad -> green band. */
    { D3D11_TEXTURE2D_DESC td; in_tex->lpVtbl->GetDesc(in_tex, &td);
      struct { uint32_t MW,MH,VW,VH,TW,TH,P0,P1; } rcb =
          { sys->mw, sys->mh, sys->w, sys->h, td.Width, td.Height, 0u, 0u };
      sys->dctx->lpVtbl->UpdateSubresource(sys->dctx,(ID3D11Resource*)sys->rgb_cb,0,NULL,&rcb,0,0);
      if (!sys->nv12_dims_logged && sys->logf) {
          fprintf(sys->logf, "hw: decoder NV12 tex %ux%u -> model %ux%u (visible %ux%u)\n",
                  td.Width, td.Height, sys->mw, sys->mh, sys->w, sys->h); fflush(sys->logf);
          sys->nv12_dims_logged = 1; }
    }
    ID3D11ShaderResourceView* nv[2] = { ySrv, uvSrv };
    sys->dctx->lpVtbl->CSSetShaderResources(sys->dctx,0,2,nv);
    sys->dctx->lpVtbl->CSSetSamplers(sys->dctx,0,1,&sys->samp);
    sys->dctx->lpVtbl->CSSetConstantBuffers(sys->dctx,0,1,&sys->rgb_cb);
    sys->dctx->lpVtbl->CSSetUnorderedAccessViews(sys->dctx,0,1,&uav,NULL);
    sys->dctx->lpVtbl->CSSetShader(sys->dctx,sys->cs_nv12rgb,NULL,0);
    sys->dctx->lpVtbl->Dispatch(sys->dctx,((sys->mw>>2)+7u)/8u,(sys->mh+7u)/8u,1);
    ID3D11UnorderedAccessView* nuav=NULL; sys->dctx->lpVtbl->CSSetUnorderedAccessViews(sys->dctx,0,1,&nuav,NULL);
    ID3D11ShaderResourceView* nsrv[2]={NULL,NULL}; sys->dctx->lpVtbl->CSSetShaderResources(sys->dctx,0,2,nsrv);
    sys->dctx->lpVtbl->CSSetShader(sys->dctx,NULL,NULL,0);
    ySrv->lpVtbl->Release(ySrv); uvSrv->lpVtbl->Release(uvSrv);
    return VLC_SUCCESS;
}

#ifdef SDR2HDR_HW_ZEROCOPY
/* --- Software-decode fallback: own GPU device + I420->NV12 upload -----------
 * A software decoder hands us system-memory frames with no shared D3D11 device,
 * so we make our own on the Intel adapter (= OpenVINO GPU.0) and upload each
 * frame into an NV12 texture the existing pipeline consumes unchanged. */
static ID3D11Device* s2h_create_gpu_device(void)
{
    IDXGIFactory1* fac = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void**)&fac))) return NULL;
    IDXGIAdapter1* pick = NULL; IDXGIAdapter1* a = NULL;
    for (UINT i = 0; fac->lpVtbl->EnumAdapters1(fac, i, &a) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 dd; a->lpVtbl->GetDesc1(a, &dd);
        if (dd.VendorId == 0x8086) { pick = a; break; }   /* Intel = OpenVINO GPU.0 */
        a->lpVtbl->Release(a);
    }
    ID3D11Device* dev = NULL; ID3D11DeviceContext* ic = NULL; D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(pick ? (IDXGIAdapter*)pick : NULL,
                    pick ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, NULL,
                    D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION,
                    &dev, &fl, &ic);
    if (ic) ic->lpVtbl->Release(ic);
    if (pick) pick->lpVtbl->Release(pick);
    fac->lpVtbl->Release(fac);
    return SUCCEEDED(hr) ? dev : NULL;
}

/* Upload a software-decoded I420 picture into our NV12 texture: Y straight, then
 * U/V interleaved into the NV12 chroma plane (which follows Y at Height*RowPitch). */
static int s2h_upload_i420_nv12(filter_sys_t* sys, picture_t* src)
{
    const unsigned W = sys->w, H = sys->h;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(sys->dctx->lpVtbl->Map(sys->dctx,(ID3D11Resource*)sys->sw_nv12_stage,0,D3D11_MAP_WRITE,0,&m)))
        return VLC_EGENERIC;
    uint8_t* base = (uint8_t*)m.pData;
    const uint8_t* sY = src->p[0].p_pixels; const size_t sYp = (size_t)src->p[0].i_pitch;
    for (unsigned y=0;y<H;++y) memcpy(base + (size_t)y*m.RowPitch, sY + (size_t)y*sYp, W);
    uint8_t* dUV = base + (size_t)H*m.RowPitch;
    const uint8_t* sU = src->p[1].p_pixels; const size_t sUp = (size_t)src->p[1].i_pitch;
    const uint8_t* sV = src->p[2].p_pixels; const size_t sVp = (size_t)src->p[2].i_pitch;
    for (unsigned cy=0;cy<H/2;++cy){
        uint8_t* row = dUV + (size_t)cy*m.RowPitch;
        const uint8_t* u = sU + (size_t)cy*sUp; const uint8_t* v = sV + (size_t)cy*sVp;
        for (unsigned cx=0;cx<W/2;++cx){ row[2u*cx]=u[cx]; row[2u*cx+1]=v[cx]; }
    }
    sys->dctx->lpVtbl->Unmap(sys->dctx,(ID3D11Resource*)sys->sw_nv12_stage,0);
    sys->dctx->lpVtbl->CopyResource(sys->dctx,(ID3D11Resource*)sys->sw_nv12_tex,(ID3D11Resource*)sys->sw_nv12_stage);
    return VLC_SUCCESS;
}
#endif

/* Pack the SDK grid (coeff-major [12,L,gh,gw]) into the three RGBA affine-row
 * volumes and upload them. RGBA of gridV[row] = coeffs (row*4 + 0..3). */
static void update_grid_volumes(filter_sys_t* sys, const sdr2hdr_grid* g)
{
    const uint32_t L=g->luma_bins, H=g->grid_h, W=g->grid_w;
    float* buf = sys->grid_scratch;
    for (int row = 0; row < 3; ++row) {
        for (uint32_t l=0;l<L;++l) for (uint32_t y=0;y<H;++y) for (uint32_t x=0;x<W;++x)
            for (int k=0;k<4;++k) {
                const uint32_t c = (uint32_t)(row*4 + k);
                buf[(((size_t)l*H + y)*W + x)*4 + k] =
                    g->data[(((size_t)c*L + l)*H + y)*W + x];
            }
        UINT rowPitch   = W * 4u * (UINT)sizeof(float);
        UINT depthPitch = H * rowPitch;
        sys->dctx->lpVtbl->UpdateSubresource(sys->dctx, (ID3D11Resource*)sys->gridV[row],
                                             0, NULL, buf, rowPitch, depthPitch);
    }
}

/* Scene-change signature read from a coarse mip of sdr_tex (already generated each
 * frame for the deband). The mip's box-averaged pixels ARE the spatial-color
 * fingerprint -- so on non-encode frames we copy back only a few dozen bytes instead
 * of the full thumbnail. out holds w*h*3 values normalised to [0,1]. */
static void coarse_mip_sig(const uint8_t* p, int pitch, int w, int h, float* out)
{
    int i = 0;
    for (int y=0; y<h; ++y) {
        const uint8_t* row = p + (size_t)y*pitch;
        for (int x=0; x<w; ++x) {
            out[i++] = row[x*4+0] * (1.0f/255.0f);
            out[i++] = row[x*4+1] * (1.0f/255.0f);
            out[i++] = row[x*4+2] * (1.0f/255.0f);
        }
    }
}
static float scene_sig_diff(const float* a, const float* b, unsigned n)
{
    float s = 0.0f;
    for (unsigned i=0;i<n;i++) s += fabsf(a[i] - b[i]);
    return n ? s / (float)n : 0.0f;       /* mean abs diff in [0,1] */
}

/* Build the SDK context + the pixel-tier pack (or grid) GPU pipeline. */
static int build_pipeline(filter_t* filter, filter_sys_t* sys, ID3D11Device* d3d)
{
    const unsigned W = sys->w, H = sys->h;
    sys->dev = d3d;
    d3d->lpVtbl->GetImmediateContext(d3d, &sys->dctx);

    /* SDK context on the SHARED device (enables sdr2hdr_process_texture). */
    sdr2hdr_desc d; memset(&d, 0, sizeof(d));
    d.struct_size = sizeof(d);
    char* model = var_InheritString(filter, "sdr2hdr-model");
    d.model_path = model ? model : "";
    d.width = W; d.height = H;
    d.device = SDR2HDR_DEVICE_GPU;
    d.cache_dir = "sdr2hdr_cache";     /* cache compiled blobs -> fast restarts */
    d.in_format = SDR2HDR_FMT_RGBA8;   /* grid thumbnail readback is R8G8B8A8; pixel path ignores this */
    d.out_format = SDR2HDR_OUT_RGB_F32_PQ;
    d.variant = sys->variant;
    d.d3d_device = d3d;                /* <-- enables the zero-copy GPU path   */
    d.num_async_requests = (unsigned)var_InheritInteger(filter, "sdr2hdr-async");
    sys->bench_secs = (unsigned)var_InheritInteger(filter, "sdr2hdr-benchmark");
    sys->max_nits = (float)var_InheritFloat(filter, "sdr2hdr-max-nits");   /* 0 = off */
    sys->rgb_input = var_InheritInteger(filter, "sdr2hdr-rgb-input") ? 1 : 0;
    d.input_rgb = sys->rgb_input;      /* pixel tiers: zero-copy RGBA buffer input */
    if (sys->sw_input) { sys->rgb_input = 0; d.input_rgb = 0; d.num_async_requests = 0; }  /* SW fallback: sync NV12 */
    /* RGB path CAN run async now (rgb_submit + shared out ring). Keep the caller's
     * --sdr2hdr-async value; if the SDK lacks rgb_submit we fall back to sync below. */
    long gi = (long)var_InheritInteger(filter, "sdr2hdr-grid-interval");
    sys->grid_interval = (gi < 0) ? 1u : (unsigned)gi;   /* 0 = scene-change auto */
    sys->scene_thresh = (float)var_InheritFloat(filter, "sdr2hdr-grid-scene-threshold");
    d.log_cb = s2h_sdk_log; d.log_user = filter;
    /* Performance (grid) tier only: the encoder takes a host thumbnail, so it can
     * run on the NPU (or any device) while the grid apply stays a GPU shader. The
     * pixel tiers ignore this -- they must run on the shared GPU (zero-copy). */
    char* dev = var_InheritString(filter, "sdr2hdr-device");
    if (dev && *dev && strcasecmp(dev, "AUTO") != 0) d.device_str = dev;
    sdr2hdr_status st = sdk.create(&d, &sys->ctx);
    if (model) free(model);
    if (dev) free(dev);
    if (st != SDR2HDR_OK) { msg_Err(filter, "sdr2hdr_create failed: %s", sdk.status_string(st)); return VLC_EGENERIC; }

    /* The model decides the tier (grid vs pixel); the CLI variant is just a hint. */
    sdr2hdr_info info; info.struct_size = sizeof(info); sdk.get_info(sys->ctx, &info);
    sys->is_grid = info.is_grid;
    msg_Info(filter, "SDR2HDR-HW: model tier = %s, device = %s",
             sys->is_grid ? "performance/grid" : "pixel", sdk.device_name(sys->ctx));

    /* Common: fullscreen VS + sampler. */
    ID3DBlob* vsb = compile_hlsl(FULLSCREEN_VS, "main", "vs_5_0");
    if (!vsb) return VLC_EGENERIC;
    sys->dev->lpVtbl->CreateVertexShader(sys->dev, vsb->lpVtbl->GetBufferPointer(vsb),
                                         vsb->lpVtbl->GetBufferSize(vsb), NULL, &sys->vs);
    vsb->lpVtbl->Release(vsb);
    D3D11_SAMPLER_DESC sd; memset(&sd,0,sizeof(sd));
    sd.Filter=D3D11_FILTER_MIN_MAG_MIP_LINEAR; sd.AddressU=sd.AddressV=sd.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
    /* D3D11 defaults MaxLOD to 0 (unlike GL's 1000) -> SampleLevel(mip N) would
     * clamp to mip 0 and the grid deband's blurred base == input (no effect). */
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    sys->dev->lpVtbl->CreateSamplerState(sys->dev, &sd, &sys->samp);

    /* HDR float RT + readback staging: the out-of-tree build always packs P010 in
     * system memory; the zero-copy build needs these only for the SW-decode fallback. */
#ifdef SDR2HDR_HW_ZEROCOPY
    if (sys->sw_input)
#endif
    {
        D3D11_TEXTURE2D_DESC ht; memset(&ht,0,sizeof(ht));
        ht.Width=W; ht.Height=H; ht.MipLevels=1; ht.ArraySize=1;
        ht.Format=DXGI_FORMAT_R32G32B32A32_FLOAT; ht.SampleDesc.Count=1;
        ht.Usage=D3D11_USAGE_DEFAULT; ht.BindFlags=D3D11_BIND_RENDER_TARGET;
        if (FAILED(sys->dev->lpVtbl->CreateTexture2D(sys->dev,&ht,NULL,&sys->hdr_tex))) return VLC_EGENERIC;
        sys->dev->lpVtbl->CreateRenderTargetView(sys->dev,(ID3D11Resource*)sys->hdr_tex,NULL,&sys->hdr_rtv);
        D3D11_TEXTURE2D_DESC hs = ht; hs.BindFlags=0; hs.Usage=D3D11_USAGE_STAGING; hs.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        if (FAILED(sys->dev->lpVtbl->CreateTexture2D(sys->dev,&hs,NULL,&sys->hdr_stage))) return VLC_EGENERIC;
    }
#ifdef SDR2HDR_HW_ZEROCOPY
    if (sys->sw_input) {
        /* NV12 upload target for the software frame (DEFAULT for SRV + STAGING to write). */
        D3D11_TEXTURE2D_DESC nd; memset(&nd,0,sizeof(nd));
        nd.Width=W; nd.Height=H; nd.MipLevels=1; nd.ArraySize=1;
        nd.Format=DXGI_FORMAT_NV12; nd.SampleDesc.Count=1;
        nd.Usage=D3D11_USAGE_DEFAULT; nd.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(sys->dev->lpVtbl->CreateTexture2D(sys->dev,&nd,NULL,&sys->sw_nv12_tex))) return VLC_EGENERIC;
        D3D11_TEXTURE2D_DESC ns=nd; ns.BindFlags=0; ns.Usage=D3D11_USAGE_STAGING; ns.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
        if (FAILED(sys->dev->lpVtbl->CreateTexture2D(sys->dev,&ns,NULL,&sys->sw_nv12_stage))) return VLC_EGENERIC;
    }
#endif

    if (!sys->is_grid) {
        /* Pixel tier: f32 output buffer(s) + typed SRV + pack shader + PackCB.
         * The SDK writes the padded model output [3,MH,MW] straight into this
         * buffer (zero-copy), so size + SRV cover MW*MH and it must be SHARED.
         * Async keeps `depth` frames in flight, so allocate a ring of depth+1. */
        sys->async_depth = (sdk.tex_collect && sdk.tex_depth &&
                            (sys->rgb_input ? (sdk.rgb_submit != NULL)
                                            : (sdk.tex_submit != NULL)))
                           ? sdk.tex_depth(sys->ctx) : 0;
        sys->ring_size = sys->async_depth ? (sys->async_depth + 1u) : 1u;
        if (sys->ring_size > 8u) sys->ring_size = 8u;
        msg_Info(filter, "SDR2HDR-HW: pixel pipeline async depth = %u (ring %u)",
                 sys->async_depth, sys->ring_size);
        const uint32_t MW = info.model_width, MH = info.model_height;
        for (unsigned i = 0; i < sys->ring_size; ++i) {
            D3D11_BUFFER_DESC bd; memset(&bd,0,sizeof(bd));
            bd.ByteWidth = (UINT)(3u*MW*MH*sizeof(float));
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_SHARED;
            if (FAILED(sys->dev->lpVtbl->CreateBuffer(sys->dev, &bd, NULL, &sys->out_buf_ring[i]))) return VLC_EGENERIC;
            D3D11_SHADER_RESOURCE_VIEW_DESC sv; memset(&sv,0,sizeof(sv));
            sv.Format = DXGI_FORMAT_R32_FLOAT; sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            sv.Buffer.NumElements = 3u*MW*MH;
            sys->dev->lpVtbl->CreateShaderResourceView(sys->dev,(ID3D11Resource*)sys->out_buf_ring[i],&sv,&sys->out_srv_ring[i]);
        }
        sys->out_buf = sys->out_buf_ring[0];   /* sync path uses slot 0 */
        sys->out_srv = sys->out_srv_ring[0];

        /* Zero-copy RGB input: NV12->RGBA compute shader + a shared raw buffer
         * (bound straight to OpenVINO as the input tensor) + CS constants. */
        if (sys->rgb_input) {
            sys->mw = MW; sys->mh = MH;
            ID3DBlob* csb = compile_hlsl(NV12_TO_RGB_CS_HLSL, "main", "cs_5_0");
            if (!csb) { msg_Err(filter, "hw: NV12->RGB compute shader compile failed"); return VLC_EGENERIC; }
            sys->dev->lpVtbl->CreateComputeShader(sys->dev, csb->lpVtbl->GetBufferPointer(csb),
                                                  csb->lpVtbl->GetBufferSize(csb), NULL, &sys->cs_nv12rgb);
            csb->lpVtbl->Release(csb);
            /* One shared RGB buffer per in-flight frame (the CS overwrites it, so
             * async needs its own per slot). ring_size==1 in the sync case. */
            for (unsigned i = 0; i < sys->ring_size; ++i) {
                D3D11_BUFFER_DESC rb; memset(&rb,0,sizeof(rb));
                rb.ByteWidth = (UINT)((size_t)MW*MH*3u);   /* tight RGB, 3 bytes/pixel */
                rb.Usage = D3D11_USAGE_DEFAULT;
                rb.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
                rb.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_SHARED;
                if (FAILED(sys->dev->lpVtbl->CreateBuffer(sys->dev,&rb,NULL,&sys->rgb_buf_ring[i]))) return VLC_EGENERIC;
                D3D11_UNORDERED_ACCESS_VIEW_DESC uav; memset(&uav,0,sizeof(uav));
                uav.Format = DXGI_FORMAT_R32_TYPELESS; uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
                uav.Buffer.NumElements = (MW*MH*3u)/4u; uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
                if (FAILED(sys->dev->lpVtbl->CreateUnorderedAccessView(sys->dev,(ID3D11Resource*)sys->rgb_buf_ring[i],&uav,&sys->rgb_uav_ring[i]))) return VLC_EGENERIC;
            }
            sys->rgb_buf = sys->rgb_buf_ring[0];   /* sync path uses slot 0 */
            sys->rgb_uav = sys->rgb_uav_ring[0];
            struct { uint32_t MW,MH,VW,VH,TW,TH,P0,P1; } rcb = { MW, MH, W, H, W, H, 0u, 0u };
            D3D11_BUFFER_DESC cbd; memset(&cbd,0,sizeof(cbd));
            cbd.ByteWidth=sizeof(rcb); cbd.Usage=D3D11_USAGE_DEFAULT; cbd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
            D3D11_SUBRESOURCE_DATA cbi={ &rcb,0,0 };
            sys->dev->lpVtbl->CreateBuffer(sys->dev,&cbd,&cbi,&sys->rgb_cb);
            msg_Info(filter, "SDR2HDR-HW: zero-copy RGB input enabled (NV12->tight-RGB CS, %ux%u, async=%u)", MW, MH, sys->async_depth);
        }

        ID3DBlob* pb = compile_hlsl(PACK_HLSL, "main", "ps_5_0");
        if (!pb) return VLC_EGENERIC;
        sys->dev->lpVtbl->CreatePixelShader(sys->dev, pb->lpVtbl->GetBufferPointer(pb),
                                            pb->lpVtbl->GetBufferSize(pb), NULL, &sys->ps_pack);
        pb->lpVtbl->Release(pb);

        struct { uint32_t W,H,MW,MH; float maxNits, p0,p1,p2; } cbv =
            { W, H, MW, MH, sys->max_nits, 0.f, 0.f, 0.f };
        D3D11_BUFFER_DESC cbd; memset(&cbd,0,sizeof(cbd));
        cbd.ByteWidth=sizeof(cbv); cbd.Usage=D3D11_USAGE_DEFAULT; cbd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA cbi={ &cbv,0,0 };
        sys->dev->lpVtbl->CreateBuffer(sys->dev,&cbd,&cbi,&sys->cb);
    } else {
        /* Performance tier: SDK grid apply shader + NV12->RGB SDR SRV + thumbnail. */
        sys->gL=info.grid_luma_bins; sys->gH=info.grid_h; sys->gW=info.grid_w;
        sys->thumb_dim = info.grid_input_size ? info.grid_input_size : 256;

        const char* hlsl=NULL;
        if (sdk.grid_shader(sys->ctx, SDR2HDR_SHADER_HLSL, &hlsl)!=SDR2HDR_OK || !hlsl) return VLC_EGENERIC;
        ID3DBlob* pb = compile_hlsl(hlsl, "main", "ps_5_0"); if (!pb) return VLC_EGENERIC;
        sys->dev->lpVtbl->CreatePixelShader(sys->dev, pb->lpVtbl->GetBufferPointer(pb),
                                            pb->lpVtbl->GetBufferSize(pb), NULL, &sys->ps_grid);
        pb->lpVtbl->Release(pb);
        ID3DBlob* nb = compile_hlsl(NV12_TO_RGB_HLSL, "main", "ps_5_0"); if (!nb) return VLC_EGENERIC;
        sys->dev->lpVtbl->CreatePixelShader(sys->dev, nb->lpVtbl->GetBufferPointer(nb),
                                            nb->lpVtbl->GetBufferSize(nb), NULL, &sys->ps_nv12);
        nb->lpVtbl->Release(nb);
        ID3DBlob* cpb = compile_hlsl(COPY_HLSL, "main", "ps_5_0"); if (!cpb) return VLC_EGENERIC;
        sys->dev->lpVtbl->CreatePixelShader(sys->dev, cpb->lpVtbl->GetBufferPointer(cpb),
                                            cpb->lpVtbl->GetBufferSize(cpb), NULL, &sys->ps_copy);
        cpb->lpVtbl->Release(cpb);

        /* Full-res SDR RGB (RGBA8): the "SDR SRV" the grid apply shader samples. */
        D3D11_TEXTURE2D_DESC rd; memset(&rd,0,sizeof(rd));
        rd.Width=W; rd.Height=H; rd.MipLevels=0; rd.ArraySize=1;   /* full mip chain: area-averaged thumbnail */
        rd.Format=DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count=1;
        rd.Usage=D3D11_USAGE_DEFAULT; rd.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
        rd.MiscFlags=D3D11_RESOURCE_MISC_GENERATE_MIPS;
        if (FAILED(sys->dev->lpVtbl->CreateTexture2D(sys->dev,&rd,NULL,&sys->sdr_tex))) return VLC_EGENERIC;
        sys->dev->lpVtbl->CreateRenderTargetView(sys->dev,(ID3D11Resource*)sys->sdr_tex,NULL,&sys->sdr_rtv);
        sys->dev->lpVtbl->CreateShaderResourceView(sys->dev,(ID3D11Resource*)sys->sdr_tex,NULL,&sys->sdr_srv);
        /* ps_nv12 samples the decoder texture over its VALID region only (updated
         * per frame once the real coded dims are known); avoids the green pad. */
        { struct { float sx, sy, p0, p1; } nc = { 1.f, 1.f, 0.f, 0.f };
          D3D11_BUFFER_DESC nd; memset(&nd,0,sizeof(nd));
          nd.ByteWidth=sizeof(nc); nd.Usage=D3D11_USAGE_DEFAULT; nd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
          D3D11_SUBRESOURCE_DATA ni={ &nc,0,0 };
          sys->dev->lpVtbl->CreateBuffer(sys->dev,&nd,&ni,&sys->nv12_cb); }

        /* Encoder thumbnail (grid_in^2) + CPU-readback staging. */
        D3D11_TEXTURE2D_DESC hd = rd; hd.Width=hd.Height=sys->thumb_dim; hd.MipLevels=1; hd.MiscFlags=0;
        hd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(sys->dev->lpVtbl->CreateTexture2D(sys->dev,&hd,NULL,&sys->thumb_tex))) return VLC_EGENERIC;
        sys->dev->lpVtbl->CreateRenderTargetView(sys->dev,(ID3D11Resource*)sys->thumb_tex,NULL,&sys->thumb_rtv);
        D3D11_TEXTURE2D_DESC sd2 = hd; sd2.BindFlags=0; sd2.Usage=D3D11_USAGE_STAGING;
        sd2.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        if (FAILED(sys->dev->lpVtbl->CreateTexture2D(sys->dev,&sd2,NULL,&sys->thumb_stage))) return VLC_EGENERIC;

        /* Zero-copy encoder input: pack the thumbnail into a shared raw buffer with a
         * compute shader and hand it straight to encode_grid_buffer -- no GPU->CPU
         * readback. Only when the SDK actually compiled the encoder for shared-buffer
         * input (info.grid_zero_copy_input); on NPU or an NPU->GPU host-thumbnail
         * fallback this is 0 and we keep the host readback path. */
        sys->grid_zc = 0;
        if (sdk.encode_grid_buffer && info.grid_zero_copy_input) {
            {
                const unsigned S = sys->thumb_dim;
                sys->dev->lpVtbl->CreateShaderResourceView(sys->dev,(ID3D11Resource*)sys->thumb_tex,NULL,&sys->thumb_srv);
                ID3DBlob* tb = compile_hlsl(RGB_THUMB_CS_HLSL, "main", "cs_5_0");
                if (tb) {
                    sys->dev->lpVtbl->CreateComputeShader(sys->dev, tb->lpVtbl->GetBufferPointer(tb),
                                                          tb->lpVtbl->GetBufferSize(tb), NULL, &sys->cs_thumb_rgb);
                    tb->lpVtbl->Release(tb);
                    D3D11_BUFFER_DESC rb; memset(&rb,0,sizeof(rb));
                    rb.ByteWidth=(UINT)((size_t)S*S*3u); rb.Usage=D3D11_USAGE_DEFAULT;
                    rb.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS;
                    rb.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS|D3D11_RESOURCE_MISC_SHARED;
                    D3D11_UNORDERED_ACCESS_VIEW_DESC uav; memset(&uav,0,sizeof(uav));
                    uav.Format=DXGI_FORMAT_R32_TYPELESS; uav.ViewDimension=D3D11_UAV_DIMENSION_BUFFER;
                    uav.Buffer.NumElements=(S*S*3u)/4u; uav.Buffer.Flags=D3D11_BUFFER_UAV_FLAG_RAW;
                    struct { uint32_t S,p0,p1,p2; } tcb = { S,0,0,0 };
                    D3D11_BUFFER_DESC cbd; memset(&cbd,0,sizeof(cbd));
                    cbd.ByteWidth=sizeof(tcb); cbd.Usage=D3D11_USAGE_DEFAULT; cbd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
                    D3D11_SUBRESOURCE_DATA cbi={ &tcb,0,0 };
                    if (sys->cs_thumb_rgb &&
                        SUCCEEDED(sys->dev->lpVtbl->CreateBuffer(sys->dev,&rb,NULL,&sys->thumb_rgb_buf)) &&
                        SUCCEEDED(sys->dev->lpVtbl->CreateUnorderedAccessView(sys->dev,(ID3D11Resource*)sys->thumb_rgb_buf,&uav,&sys->thumb_rgb_uav)) &&
                        SUCCEEDED(sys->dev->lpVtbl->CreateBuffer(sys->dev,&cbd,&cbi,&sys->thumb_cb))) {
                        sys->grid_zc = 1;
                        msg_Info(filter, "SDR2HDR-HW: grid encoder input = zero-copy shared buffer (%ux%u)", S, S);
                    }
                }
            }
        }
        if (!sys->grid_zc)
            msg_Info(filter, "SDR2HDR-HW: grid encoder input = host thumbnail (GPU->CPU readback)");

        /* Scene-change auto (--sdr2hdr-grid-interval=0): tiny staging sized to a
         * coarse mip of sdr_tex (<=8x8), so non-encode frames read back only a few
         * dozen bytes to detect cuts, reusing the mip chain already built for deband. */
        sys->scene_lvl = 0;
        while (((W >> sys->scene_lvl) > 8u || (H >> sys->scene_lvl) > 8u)
               && (W >> sys->scene_lvl) > 1u && (H >> sys->scene_lvl) > 1u)
            sys->scene_lvl++;
        sys->scene_w = (W >> sys->scene_lvl) ? (W >> sys->scene_lvl) : 1u;
        sys->scene_h = (H >> sys->scene_lvl) ? (H >> sys->scene_lvl) : 1u;
        sys->scene_n = sys->scene_w * sys->scene_h * 3u;
        D3D11_TEXTURE2D_DESC ssd; memset(&ssd,0,sizeof(ssd));
        ssd.Width=sys->scene_w; ssd.Height=sys->scene_h; ssd.MipLevels=1; ssd.ArraySize=1;
        ssd.Format=DXGI_FORMAT_R8G8B8A8_UNORM; ssd.SampleDesc.Count=1;
        ssd.Usage=D3D11_USAGE_STAGING; ssd.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        if (FAILED(sys->dev->lpVtbl->CreateTexture2D(sys->dev,&ssd,NULL,&sys->scene_stage))) return VLC_EGENERIC;

        /* Three RGBA float grid volumes (gW x gH x gL), updated each frame. */
        D3D11_TEXTURE3D_DESC td; memset(&td,0,sizeof(td));
        td.Width=sys->gW; td.Height=sys->gH; td.Depth=sys->gL; td.MipLevels=1;
        td.Format=DXGI_FORMAT_R32G32B32A32_FLOAT; td.Usage=D3D11_USAGE_DEFAULT;
        td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        for (int i=0;i<3;++i) {
            if (FAILED(sys->dev->lpVtbl->CreateTexture3D(sys->dev,&td,NULL,&sys->gridV[i]))) return VLC_EGENERIC;
            sys->dev->lpVtbl->CreateShaderResourceView(sys->dev,(ID3D11Resource*)sys->gridV[i],NULL,&sys->gridV_srv[i]);
        }
        sys->grid_scratch = malloc((size_t)sys->gW*sys->gH*sys->gL*4*sizeof(float));
        if (!sys->grid_scratch) return VLC_ENOMEM;

        /* GridCB: dims + bright-gated deband knobs (defaults match the Python
         * player: _BRIGHT=0.75, _STEP=0.02, _RANGE=0.005). --sdr2hdr-grid-deband
         * is the SDR blur mip level; 0 (default) takes the identity apply path,
         * ~3.1 matches the Python player's GRID_DEBAND_MIP. */
        float dmip = (float)var_InheritFloat(filter, "sdr2hdr-grid-deband");
        float ddbg = (float)var_InheritFloat(filter, "sdr2hdr-grid-deband-debug");
        struct { float gW,gH,gL,pad; float dMip,dBright,dStep,dRange; float maxNits,p1,p2,p3; } cbv = {
            (float)sys->gW,(float)sys->gH,(float)sys->gL,ddbg,
            dmip, 0.75f, 0.02f, 0.005f,
            sys->max_nits, 0.f, 0.f, 0.f };
        D3D11_BUFFER_DESC cbd; memset(&cbd,0,sizeof(cbd));
        cbd.ByteWidth=sizeof(cbv); cbd.Usage=D3D11_USAGE_DEFAULT; cbd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA cbi={ &cbv,0,0 };
        sys->dev->lpVtbl->CreateBuffer(sys->dev,&cbd,&cbi,&sys->cb);
    }
    return VLC_SUCCESS;
}

/* Draw a fullscreen pass into `rtv` at (w,h) with the currently-bound PS resources. */
static void fullscreen_pass_dim_cb(filter_sys_t* sys, ID3D11RenderTargetView* rtv,
                                   ID3D11PixelShader* ps, unsigned w, unsigned h, ID3D11Buffer* cb)
{
    ID3D11DeviceContext* c = sys->dctx;
    D3D11_VIEWPORT vp = { 0,0,(FLOAT)w,(FLOAT)h,0,1 };
    c->lpVtbl->OMSetRenderTargets(c,1,&rtv,NULL);
    c->lpVtbl->RSSetViewports(c,1,&vp);
    c->lpVtbl->IASetPrimitiveTopology(c,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->lpVtbl->IASetInputLayout(c,NULL);
    c->lpVtbl->VSSetShader(c,sys->vs,NULL,0);
    c->lpVtbl->PSSetShader(c,ps,NULL,0);
    c->lpVtbl->PSSetSamplers(c,0,1,&sys->samp);
    c->lpVtbl->PSSetConstantBuffers(c,0,1,&cb);
    c->lpVtbl->Draw(c,3,0);
}
static void fullscreen_pass_dim(filter_sys_t* sys, ID3D11RenderTargetView* rtv,
                                ID3D11PixelShader* ps, unsigned w, unsigned h)
{
    fullscreen_pass_dim_cb(sys, rtv, ps, w, h, sys->cb);
}
static void fullscreen_pass(filter_sys_t* sys, ID3D11RenderTargetView* rtv, ID3D11PixelShader* ps)
{
    fullscreen_pass_dim(sys, rtv, ps, sys->w, sys->h);
}

/* Pack a full-res float RGBA staging buffer (BT.2020 PQ [0,1]) into the P010
 * output picture: BT.2020 non-constant-luminance 10-bit limited-range 4:2:0. */
static void pack_p010(filter_sys_t* sys, const uint8_t* base, size_t pitch, picture_t* out)
{
    const unsigned W = sys->w, H = sys->h;
    uint16_t* Yp = (uint16_t*)out->p[0].p_pixels; const int Ys = out->p[0].i_pitch/(int)sizeof(uint16_t);
    uint16_t* UV = (uint16_t*)out->p[1].p_pixels; const int Us = out->p[1].i_pitch/(int)sizeof(uint16_t);
    for (unsigned y=0;y<H;++y){
        const float* r=(const float*)(base+(size_t)y*pitch);
        uint16_t* yr=Yp+(size_t)y*Ys;
        for (unsigned x=0;x<W;++x){
            const float R=r[4*x+0],G=r[4*x+1],B=r[4*x+2];
            const float Y=0.2627f*R+0.6780f*G+0.0593f*B;
            int c=(int)(Y*876.0f+64.0f+0.5f); c=c<0?0:(c>1023?1023:c); yr[x]=(uint16_t)(c<<6);
        }
    }
    for (unsigned cy=0;cy<H/2;++cy){
        const float* r0=(const float*)(base+(size_t)(2u*cy)*pitch);
        const float* r1=(const float*)(base+(size_t)(2u*cy+1)*pitch);
        uint16_t* cr=UV+(size_t)cy*Us;
        for (unsigned cx=0;cx<W/2;++cx){
            const unsigned x0=2u*cx;
            const float R=0.25f*(r0[4*x0+0]+r0[4*x0+4]+r1[4*x0+0]+r1[4*x0+4]);
            const float G=0.25f*(r0[4*x0+1]+r0[4*x0+5]+r1[4*x0+1]+r1[4*x0+5]);
            const float B=0.25f*(r0[4*x0+2]+r0[4*x0+6]+r1[4*x0+2]+r1[4*x0+6]);
            const float Y=0.2627f*R+0.6780f*G+0.0593f*B;
            const float Cb=(B-Y)/1.8814f, Cr=(R-Y)/1.4746f;
            int cbi=(int)(Cb*896.0f+512.0f+0.5f); int cri=(int)(Cr*896.0f+512.0f+0.5f);
            cbi=cbi<0?0:(cbi>1023?1023:cbi); cri=cri<0?0:(cri>1023?1023:cri);
            cr[2*cx+0]=(uint16_t)(cbi<<6); cr[2*cx+1]=(uint16_t)(cri<<6);
        }
    }
}

/* Read the HDR float RT back and pack it to the P010 output picture (SW path
 * and out-of-tree build). Returns 1 on success. */
static int s2h_readback_p010(filter_sys_t* sys, picture_t* out)
{
    sys->dctx->lpVtbl->CopyResource(sys->dctx,(ID3D11Resource*)sys->hdr_stage,(ID3D11Resource*)sys->hdr_tex);
    D3D11_MAPPED_SUBRESOURCE ms;
    if (FAILED(sys->dctx->lpVtbl->Map(sys->dctx,(ID3D11Resource*)sys->hdr_stage,0,D3D11_MAP_READ,0,&ms)))
        return 0;
    pack_p010(sys, (const uint8_t*)ms.pData, ms.RowPitch, out);
    sys->dctx->lpVtbl->Unmap(sys->dctx,(ID3D11Resource*)sys->hdr_stage,0);
    return 1;
}

static picture_t* Filter(filter_t* filter, picture_t* src)
{
    filter_sys_t* sys = filter->p_sys;
    const int T = !sys->traced;
    if (T) msg_Dbg(filter, "hw: Filter enter (frame 1)");

    ID3D11Texture2D* in_tex;
    UINT in_slice;
#ifdef SDR2HDR_HW_ZEROCOPY
    if (sys->sw_input) {
        /* Software-decoded frame: upload it into our own NV12 texture. */
        if (s2h_upload_i420_nv12(sys, src) != VLC_SUCCESS) { picture_Release(src); return NULL; }
        in_tex = sys->sw_nv12_tex; in_slice = 0;
    } else
#endif
    {
        in_tex = d3d11_pic_texture(src);
        if (!in_tex) { picture_Release(src); return NULL; }
        in_slice = d3d11_pic_slice(src);
    }
    if (T) msg_Dbg(filter, "hw: in_tex=%p slice=%u sw=%d", (void*)in_tex, in_slice, sys->sw_input);

#ifdef SDR2HDR_HW_ZEROCOPY
    /* --- Async pixel pipeline: submit this frame, output an earlier one. ----
     * Keeps `async_depth` inferences in flight so GPU work overlaps the CPU-side
     * map/pack. Output is delayed by `async_depth` frames (dropped at startup). */
    if (!sys->sw_input && !sys->is_grid && sys->async_depth > 0) {
        /* One-time saturated throughput benchmark, independent of VLC's clock:
         * feed THIS frame's slice through the pipeline as fast as the pool allows
         * for `bench_secs` and report sustained fps (the true ceiling). */
        if (sys->bench_secs && !sys->bench_done) {
            sys->bench_done = 1;
            const UINT sl = d3d11_pic_slice(src);
            const int64_t t0 = vlc_tick_now();
            const int64_t tend = t0 + (int64_t)sys->bench_secs * 1000000;
            unsigned si = 0, inflight = 0, done = 0;
            if (sys->ctx_mutex) WaitForSingleObjectEx((HANDLE)sys->ctx_mutex, INFINITE, FALSE);
            while (vlc_tick_now() < tend) {
                const unsigned slot = si % sys->ring_size;
                sdr2hdr_status s;
                if (sys->rgb_input) {
                    if (dispatch_nv12_to_rgb(sys, in_tex, sl, sys->rgb_uav_ring[slot]) != VLC_SUCCESS) s = SDR2HDR_ERR_INFER;
                    else s = sdk.rgb_submit(sys->ctx, sys->rgb_buf_ring[slot], sys->out_buf_ring[slot]);
                } else {
                    s = sdk.tex_submit(sys->ctx, in_tex, sl, sys->out_buf_ring[slot]);
                }
                if (s == SDR2HDR_OK) { si++; inflight++; }
                if ((s != SDR2HDR_OK || inflight > sys->async_depth) && inflight > 0) {
                    void* r = NULL;
                    if (sdk.tex_collect(sys->ctx, &r) == SDR2HDR_OK) { done++; inflight--; }
                    else break;
                }
            }
            while (inflight > 0) { void* r = NULL; if (sdk.tex_collect(sys->ctx, &r) == SDR2HDR_OK) done++; inflight--; }
            if (sys->ctx_mutex) ReleaseMutex((HANDLE)sys->ctx_mutex);
            const double secs = (double)(vlc_tick_now() - t0) / 1000000.0;
            const double bfps = secs > 0.0 ? (double)done / secs : 0.0;
            const char* stage = sys->rgb_input ? "CS+infer" : "map+infer";
            msg_Info(filter, "SDR2HDR-HW: BENCHMARK %ux%u async=%u -> %.1f fps sustained "
                     "(%u frames / %.2fs, %s only, %s)",
                     sys->w, sys->h, sys->async_depth, bfps, done, secs, stage, sdk.device_name(sys->ctx));
            if (sys->logf) {
                fprintf(sys->logf, "BENCHMARK %ux%u async=%u -> %.1f fps sustained "
                        "(%u frames / %.2fs, %s only, %s)\n",
                        sys->w, sys->h, sys->async_depth, bfps, done, secs, stage, sdk.device_name(sys->ctx));
                fflush(sys->logf);
            }
            picture_Release(src);
            return NULL;   /* pipeline drained; resume normal playback next frame */
        }
        const int64_t _ta = vlc_tick_now();
        const unsigned si = sys->submit_i % sys->ring_size;
        const int64_t _tsub = vlc_tick_now();
        if (sys->ctx_mutex) WaitForSingleObjectEx((HANDLE)sys->ctx_mutex, INFINITE, FALSE);
        sdr2hdr_status st;
        if (sys->rgb_input) {
            /* GPU-side NV12->RGB into this slot's shared buffer, then zero-copy submit. */
            if (dispatch_nv12_to_rgb(sys, in_tex, d3d11_pic_slice(src), sys->rgb_uav_ring[si]) != VLC_SUCCESS) st = SDR2HDR_ERR_INFER;
            else st = sdk.rgb_submit(sys->ctx, sys->rgb_buf_ring[si], sys->out_buf_ring[si]);
        } else {
            st = sdk.tex_submit(sys->ctx, in_tex, d3d11_pic_slice(src), sys->out_buf_ring[si]);
        }
        if (sys->ctx_mutex) ReleaseMutex((HANDLE)sys->ctx_mutex);
        sys->sub_us += vlc_tick_now() - _tsub;   /* map slice -> host + start_async */
        sys->traced = 1;
        if (st != SDR2HDR_OK) { picture_Release(src); return NULL; }
        sys->pending[si] = src;                 /* held for pts/props; freed on collect */
        sys->submit_i++; sys->inflight++;
        if (sys->inflight <= sys->async_depth) return NULL;   /* priming: no output yet */

        const unsigned ci = sys->collect_i % sys->ring_size;
        picture_t* dsrc = sys->pending[ci]; sys->pending[ci] = NULL;
        picture_t* out = picture_pool_Wait(sys->out_pool);
        if (sys->ctx_mutex) WaitForSingleObjectEx((HANDLE)sys->ctx_mutex, INFINITE, FALSE);
        const int64_t _tcol = vlc_tick_now();
        void* ready = NULL;
        sdr2hdr_status cst = sdk.tex_collect(sys->ctx, &ready);
        sys->col_us += vlc_tick_now() - _tcol;   /* wait(inference) + flush */
        if (out && cst == SDR2HDR_OK) {
            ID3D11RenderTargetView* dst_rtv = d3d11_pic_rtv(out);
            if (dst_rtv) {
                const int64_t _tpak = vlc_tick_now();
                sys->dctx->lpVtbl->PSSetShaderResources(sys->dctx, 0, 1, &sys->out_srv_ring[ci]);
                fullscreen_pass(sys, dst_rtv, sys->ps_pack);
                ID3D11RenderTargetView* nr = NULL;
                sys->dctx->lpVtbl->OMSetRenderTargets(sys->dctx, 1, &nr, NULL);
                dst_rtv->lpVtbl->Release(dst_rtv);
                sys->pak_us += vlc_tick_now() - _tpak;   /* PQ->RGBA pack shader */
            }
        }
        if (sys->ctx_mutex) ReleaseMutex((HANDLE)sys->ctx_mutex);
        sys->collect_i++; sys->inflight--;
        if (out && dsrc) picture_CopyProperties(out, dsrc);
        if (dsrc) picture_Release(dsrc);

        if (sys->nframes_all == 0) sys->t_first = _ta;
        sys->work_us += vlc_tick_now() - _ta;
        sys->nframes++; sys->nframes_all++;
        if (sys->nframes >= 120) {
            const double wall_s = (double)(vlc_tick_now() - sys->t_first) / 1000000.0;
            const double n      = (double)sys->nframes;   /* rolling 120-frame window */
            const double fps    = wall_s > 0.0 ? n / wall_s : 0.0;
            const double avg_ms = (double)sys->work_us / n / 1000.0;
            msg_Info(filter, "SDR2HDR-HW: %.1f fps, %.2f ms/frame (pixel async=%u, %s)",
                     fps, avg_ms, sys->async_depth, sdk.device_name(sys->ctx));
            if (sys->logf) {
                /* Optional detailed breakdown (avg ms/frame per stage over the
                 * window). submit = GPU->host slice copy + start_async; collect =
                 * inference wait + flush; pack = PQ->RGBA10 shader. Overlapped. */
                fprintf(sys->logf,
                        "%.1f fps  %.2f ms/frame  (pixel async=%u, %s)  "
                        "[submit %.2f | collect/infer %.2f | pack %.2f ms]\n",
                        fps, avg_ms, sys->async_depth, sdk.device_name(sys->ctx),
                        (double)sys->sub_us / n / 1000.0,
                        (double)sys->col_us / n / 1000.0,
                        (double)sys->pak_us / n / 1000.0);
                fflush(sys->logf);
            }
            sys->nframes = 0;
            sys->work_us = sys->sub_us = sys->col_us = sys->pak_us = 0;
            sys->t_first = vlc_tick_now();   /* start the next window */
        }
        return out;   /* may be NULL if the pool was exhausted */
    }
#endif

#ifdef SDR2HDR_HW_ZEROCOPY
    picture_t* out = sys->sw_input ? filter_NewPicture(filter)      /* SW fallback: P010 sysmem */
                                   : picture_pool_Wait(sys->out_pool); /* opaque RGBA10 D3D11 */
#else
    picture_t* out = filter_NewPicture(filter);          /* P010 system-memory picture */
#endif
    if (!out) { picture_Release(src); return NULL; }

    int ok = 1;
    const int64_t _t0 = vlc_tick_now();
    /* VLC's D3D11 device is multithreaded: hold its context mutex for all
     * immediate-context work (OpenVINO interop + our shader passes + readback). */
    if (sys->ctx_mutex) WaitForSingleObjectEx((HANDLE)sys->ctx_mutex, INFINITE, FALSE);

    /* Final render target: the opaque output picture (zero-copy) or our HDR float
     * staging texture (system-memory path). */
#ifdef SDR2HDR_HW_ZEROCOPY
    ID3D11RenderTargetView* dst_rtv;
    if (sys->sw_input) {
        dst_rtv = sys->hdr_rtv;   /* SW fallback renders into the HDR staging RT */
    } else {
        dst_rtv = d3d11_pic_rtv(out);
        if (!dst_rtv) { if (T) msg_Err(filter, "hw: output picture has no D3D11 RTV"); ok = 0; }
    }
#else
    ID3D11RenderTargetView* dst_rtv = sys->hdr_rtv;
#endif

    if (ok && !sys->is_grid) {
        /* Pixel tier (synchronous): map slice + GPU inference -> f32 PQ buffer,
         * then the pack shader. Arbitrary resolutions handled in the SDK. */
        const int64_t _tsub = vlc_tick_now();
        sdr2hdr_status st;
        if (sys->rgb_input) {
            /* Zero-copy input: NV12->RGB compute shader writes a shared raw buffer
             * that OpenVINO reads directly (no NV12 host round-trip). */
            UINT slice = in_slice;
            if (dispatch_nv12_to_rgb(sys, in_tex, slice, sys->rgb_uav) != VLC_SUCCESS) {
                st = SDR2HDR_ERR_INFER;
            } else {
                st = sdk.process_texture_rgb(sys->ctx, sys->rgb_buf, sys->out_buf);
            }
        } else {
            st = sdk.process_texture(sys->ctx, in_tex, in_slice, sys->out_buf);
        }
        sys->sub_us += vlc_tick_now() - _tsub;   /* map slice -> host + inference */
        if (T) msg_Dbg(filter, "hw: process_texture%s -> %d", sys->rgb_input?"_rgb":"", (int)st);
        if (st != SDR2HDR_OK) ok = 0;
        else {
            const int64_t _tpak = vlc_tick_now();
            sys->dctx->lpVtbl->PSSetShaderResources(sys->dctx,0,1,&sys->out_srv);
            fullscreen_pass(sys, dst_rtv, sys->ps_pack);
            sys->pak_us += vlc_tick_now() - _tpak;   /* PQ->RGBA pack shader */
        }
    } else if (ok) {
        /* Performance tier: NV12 -> SDR SRV, thumbnail -> encode_grid, grid apply
         * shader -> final render target. */
        UINT slice = in_slice;
        ID3D11ShaderResourceView *ySrv=NULL, *uvSrv=NULL;
        if (create_nv12_srvs(sys, in_tex, slice, &ySrv, &uvSrv) != VLC_SUCCESS) {
            ok = 0;
        } else {
            ID3D11ShaderResourceView* nv[2] = { ySrv, uvSrv };
            sys->dctx->lpVtbl->PSSetShaderResources(sys->dctx,0,2,nv);
            { D3D11_TEXTURE2D_DESC td; in_tex->lpVtbl->GetDesc(in_tex,&td);
              struct { float sx, sy, p0, p1; } nc =
                  { (float)sys->w/(float)td.Width, (float)sys->h/(float)td.Height, 0.f, 0.f };
              sys->dctx->lpVtbl->UpdateSubresource(sys->dctx,(ID3D11Resource*)sys->nv12_cb,0,NULL,&nc,0,0); }
            fullscreen_pass_dim_cb(sys, sys->sdr_rtv, sys->ps_nv12, sys->w, sys->h, sys->nv12_cb);

            { ID3D11RenderTargetView* nr=NULL; sys->dctx->lpVtbl->OMSetRenderTargets(sys->dctx,1,&nr,NULL); }
            sys->dctx->lpVtbl->GenerateMips(sys->dctx, sys->sdr_srv);   /* deband (every frame) + thumbnail */
            /* --sdr2hdr-grid-interval: gate the (power-heavy) encoder.
             *   N>=1 : re-encode every Nth frame.
             *   0    : auto -- re-encode only when the scene changes. Detection reads
             *          back a tiny coarse mip of sdr_tex (already generated for deband),
             *          NOT the full thumbnail, so non-encode frames move ~a few dozen
             *          bytes. The apply shader still runs every frame on the live SDR. */
            int auto_scene = (sys->grid_interval == 0);
            int do_encode;
            float sig[192];
            if (auto_scene) {
                sys->dctx->lpVtbl->CopySubresourceRegion(sys->dctx,
                    (ID3D11Resource*)sys->scene_stage, 0, 0,0,0,
                    (ID3D11Resource*)sys->sdr_tex, sys->scene_lvl, NULL);
                D3D11_MAPPED_SUBRESOURCE sm;
                do_encode = !sys->grid_ready;
                if (SUCCEEDED(sys->dctx->lpVtbl->Map(sys->dctx,(ID3D11Resource*)sys->scene_stage,0,D3D11_MAP_READ,0,&sm))) {
                    coarse_mip_sig((const uint8_t*)sm.pData,(int)sm.RowPitch,(int)sys->scene_w,(int)sys->scene_h,sig);
                    sys->dctx->lpVtbl->Unmap(sys->dctx,(ID3D11Resource*)sys->scene_stage,0);
                    if (!sys->scene_have || scene_sig_diff(sig, sys->scene_sig, sys->scene_n) > sys->scene_thresh)
                        do_encode = 1;
                }
            } else {
                do_encode = !sys->grid_ready || (sys->grid_frame % sys->grid_interval) == 0;
                sys->grid_frame++;
            }
            if (do_encode) {
                sys->dctx->lpVtbl->PSSetShaderResources(sys->dctx,0,1,&sys->sdr_srv);
                fullscreen_pass_dim(sys, sys->thumb_rtv, sys->ps_copy, sys->thumb_dim, sys->thumb_dim);
                { ID3D11RenderTargetView* nr=NULL; sys->dctx->lpVtbl->OMSetRenderTargets(sys->dctx,1,&nr,NULL); }
                sdr2hdr_grid grid;
                sdr2hdr_status gst = SDR2HDR_ERR_INFER;
                if (sys->grid_zc) {
                    /* Zero-copy: CS packs thumb_tex -> shared buffer, encoder reads it. */
                    sys->dctx->lpVtbl->CSSetShaderResources(sys->dctx,0,1,&sys->thumb_srv);
                    sys->dctx->lpVtbl->CSSetConstantBuffers(sys->dctx,0,1,&sys->thumb_cb);
                    sys->dctx->lpVtbl->CSSetUnorderedAccessViews(sys->dctx,0,1,&sys->thumb_rgb_uav,NULL);
                    sys->dctx->lpVtbl->CSSetShader(sys->dctx,sys->cs_thumb_rgb,NULL,0);
                    sys->dctx->lpVtbl->Dispatch(sys->dctx,((sys->thumb_dim>>2)+7u)/8u,(sys->thumb_dim+7u)/8u,1);
                    ID3D11UnorderedAccessView* nu=NULL; sys->dctx->lpVtbl->CSSetUnorderedAccessViews(sys->dctx,0,1,&nu,NULL);
                    ID3D11ShaderResourceView* ns=NULL; sys->dctx->lpVtbl->CSSetShaderResources(sys->dctx,0,1,&ns);
                    sys->dctx->lpVtbl->CSSetShader(sys->dctx,NULL,NULL,0);
                    gst = sdk.encode_grid_buffer(sys->ctx, sys->thumb_rgb_buf, &grid);
                    if (gst == SDR2HDR_OK) {
                        update_grid_volumes(sys, &grid); sys->grid_ready = 1;
                        if (auto_scene) { memcpy(sys->scene_sig, sig, sys->scene_n*sizeof(float)); sys->scene_have = 1; }
                    }
                } else {
                    sys->dctx->lpVtbl->CopyResource(sys->dctx,(ID3D11Resource*)sys->thumb_stage,(ID3D11Resource*)sys->thumb_tex);
                    D3D11_MAPPED_SUBRESOURCE ms;
                    if (SUCCEEDED(sys->dctx->lpVtbl->Map(sys->dctx,(ID3D11Resource*)sys->thumb_stage,0,D3D11_MAP_READ,0,&ms))) {
                        sdr2hdr_image im = { ms.pData, ms.RowPitch, sys->thumb_dim, sys->thumb_dim };
                        gst = sdk.encode_grid(sys->ctx, &im, &grid);   /* im is RGBA8 */
                        sys->dctx->lpVtbl->Unmap(sys->dctx,(ID3D11Resource*)sys->thumb_stage,0);
                        if (gst == SDR2HDR_OK) {
                            update_grid_volumes(sys, &grid); sys->grid_ready = 1;
                            if (auto_scene) { memcpy(sys->scene_sig, sig, sys->scene_n*sizeof(float)); sys->scene_have = 1; }
                        }
                    }
                }
            }
            ID3D11ShaderResourceView* srvs[4] = { sys->sdr_srv, sys->gridV_srv[0], sys->gridV_srv[1], sys->gridV_srv[2] };
            sys->dctx->lpVtbl->PSSetShaderResources(sys->dctx,0,4,srvs);
            fullscreen_pass_dim(sys, dst_rtv, sys->ps_grid, sys->w, sys->h);

            ySrv->lpVtbl->Release(ySrv); uvSrv->lpVtbl->Release(uvSrv);
        }
    }

#ifdef SDR2HDR_HW_ZEROCOPY
    if (sys->sw_input) {
        /* SW fallback: read the HDR float RT back and pack to P010 system memory. */
        if (ok && !s2h_readback_p010(sys, out)) ok = 0;
        if (T && ok) msg_Dbg(filter, "hw: packed P010 (SW fallback)");
    } else {
        /* Result already lives in the opaque output picture; just tidy state. */
        { ID3D11RenderTargetView* nr=NULL; sys->dctx->lpVtbl->OMSetRenderTargets(sys->dctx,1,&nr,NULL); }
        if (dst_rtv) dst_rtv->lpVtbl->Release(dst_rtv);
        if (T && ok) msg_Dbg(filter, "hw: rendered to opaque RGBA10");
    }
#else
    if (ok && !s2h_readback_p010(sys, out)) ok = 0;
    if (T && ok) msg_Dbg(filter, "hw: packed P010");
#endif

    if (sys->ctx_mutex) ReleaseMutex((HANDLE)sys->ctx_mutex);

    if (!ok) { picture_Release(src); picture_Release(out); return NULL; }
    picture_CopyProperties(out, src);
    picture_Release(src);
    sys->traced = 1;
    if (T) msg_Dbg(filter, "hw: Filter frame 1 OK");

    /* Throughput stats: per-frame filter latency + effective fps. */
    if (sys->nframes_all == 0) sys->t_first = _t0;
    sys->work_us += vlc_tick_now() - _t0;
    sys->nframes++; sys->nframes_all++;
    if (sys->nframes >= 120) {
        const double wall_s = (double)(vlc_tick_now() - sys->t_first) / 1000000.0;
        const double n      = (double)sys->nframes;   /* rolling 120-frame window */
        const double fps    = wall_s > 0.0 ? n / wall_s : 0.0;
        const double avg_ms = (double)sys->work_us / n / 1000.0;
        msg_Info(filter, "SDR2HDR-HW: %.1f fps, %.2f ms/frame (%s tier, %s)",
                 fps, avg_ms, sys->is_grid ? "grid" : "pixel", sdk.device_name(sys->ctx));
        if (sys->logf) {
            /* `cap` = 1000/ms_per_frame = true per-frame ceiling, independent of
             * the source/playback rate (the `fps` field is capped by VLC pacing).
             * Meaningful in sync mode; run --sdr2hdr-async=0 to benchmark. */
            const double cap = avg_ms > 0.0 ? 1000.0 / avg_ms : 0.0;
            if (!sys->is_grid)
                fprintf(sys->logf,
                        "%.1f fps (cap %.1f)  %.2f ms/frame  (pixel sync, %s)  "
                        "[map+infer %.2f | pack %.2f ms]\n",
                        fps, cap, avg_ms, sdk.device_name(sys->ctx),
                        (double)sys->sub_us / n / 1000.0, (double)sys->pak_us / n / 1000.0);
            else
                fprintf(sys->logf, "%.1f fps (cap %.1f)  %.2f ms/frame  (grid tier, %s)\n",
                        fps, cap, avg_ms, sdk.device_name(sys->ctx));
            fflush(sys->logf);
        }
        sys->nframes = 0;
        sys->work_us = sys->sub_us = sys->col_us = sys->pak_us = 0;
        sys->t_first = vlc_tick_now();   /* start the next window */
    }
    return out;
}

static const struct vlc_filter_operations ops = { .filter_video = Filter, .close = Close };

static int Open(filter_t* filter)
{
    const vlc_fourcc_t s2h_chroma = filter->fmt_in.video.i_chroma;
#ifdef SDR2HDR_HW_ZEROCOPY
    const int s2h_sw = !s2h_is_d3d11_opaque(s2h_chroma);   /* software-decoded input */
#else
    const int s2h_sw = 0;   /* out-of-tree build has no own-device SW path */
#endif
    if (!s2h_is_d3d11_opaque(s2h_chroma) && !s2h_sw) {
        msg_Info(filter, "sdr2hdr_hw: input chroma %4.4s is software-decoded (not D3D11-opaque); "
                        "deferring to the system-memory sdr2hdr filter (codec not HW-decodable)",
                        (const char*)&s2h_chroma);
        return VLC_EGENERIC;
    }
    if (s2h_sw) {
        /* Software-decode fallback: only for a GPU target + planar I420 input.
         * NPU/CPU targets or other chromas defer to the system-memory sdr2hdr filter
         * (which runs on the requested device / inserts its own converter). */
        char* dv = var_InheritString(filter, "sdr2hdr-device");
        const int gpu = !dv || !*dv || !strcasecmp(dv, "AUTO") || !strncasecmp(dv, "GPU", 3);
        if (dv) free(dv);
        if (!gpu || s2h_chroma != VLC_CODEC_I420) {
            msg_Info(filter, "sdr2hdr_hw: software-decoded %4.4s (device not GPU, or non-I420); "
                     "deferring to system-memory sdr2hdr", (const char*)&s2h_chroma);
            return VLC_EGENERIC;
        }
        msg_Info(filter, "sdr2hdr_hw: software-decoded %4.4s -> GPU sysmem fallback "
                 "(own D3D11 device, upload + P010 out)", (const char*)&s2h_chroma);
    } else {
        /* Opaque (HW-decoded) input. Refuse 10-bit / already-HDR sources instead of
         * mis-reading them (10-bit surface read as 8-bit NV12 -> gray/garbage). */
        const video_format_t* vf = &filter->fmt_in.video;
        const int is10 = (vf->i_chroma == VLC_CODEC_D3D11_OPAQUE_10B);
        const int hdr_tf = (vf->transfer == TRANSFER_FUNC_SMPTE_ST2084 ||
                            vf->transfer == TRANSFER_FUNC_HLG);
        if (is10 || hdr_tf) {
            msg_Warn(filter, "sdr2hdr_hw: input is %s (chroma %4.4s, transfer %d, primaries %d); "
                     "this filter expects 8-bit SDR -- not attaching",
                     is10 ? "10-bit" : "already-HDR",
                     (const char*)&vf->i_chroma, (int)vf->transfer, (int)vf->primaries);
            return VLC_EGENERIC;
        }
        msg_Dbg(filter, "sdr2hdr_hw: input chroma %4.4s transfer %d primaries %d space %d range %d",
                (const char*)&vf->i_chroma, (int)vf->transfer, (int)vf->primaries,
                (int)vf->space, (int)vf->color_range);
    }
    if (!sdk_load(filter)) return VLC_EGENERIC;

    filter_sys_t* sys = calloc(1, sizeof(*sys));
    if (!sys) return VLC_ENOMEM;
    filter->p_sys = sys;   /* set early so Close() can clean up on any error below */
    sys->sw_input = s2h_sw;
    sys->w = filter->fmt_in.video.i_visible_width;
    sys->h = filter->fmt_in.video.i_visible_height;
    char* v = var_InheritString(filter, "sdr2hdr-variant");
    sys->variant = parse_variant(v); if (v) free(v);

    ID3D11Device* dev;
#ifdef SDR2HDR_HW_ZEROCOPY
    if (sys->sw_input) {
        /* No shared decoder device (software decode) -> make our own on the Intel GPU. */
        dev = s2h_create_gpu_device();
        if (!dev) { msg_Err(filter, "sdr2hdr_hw: could not create a GPU D3D11 device for the SW fallback"); Close(filter); return VLC_EGENERIC; }
        sys->own_dev = dev;
        sys->ctx_mutex = NULL;   /* our device is used single-threaded here */
    } else
#endif
    {
        dev = s2h_d3d11_device(filter->vctx_in);
        if (!dev) { Close(filter); return VLC_EGENERIC; }
        sys->ctx_mutex = s2h_d3d11_context_mutex(filter->vctx_in);
    }
    /* Open the stats logfile BEFORE build_pipeline so the SDK's create-time logs
     * (device, GPU compile / num_streams) are forwarded into it. */
    { char* lp = var_InheritString(filter, "sdr2hdr-logfile");
      if (lp && *lp) sys->logf = fopen(lp, "a");
      if (lp) free(lp); }
    if (build_pipeline(filter, sys, dev) != VLC_SUCCESS) { Close(filter); return VLC_EGENERIC; }

#ifdef SDR2HDR_HW_ZEROCOPY
    if (sys->sw_input) {
        /* Software-decode fallback: system-memory P010 output (like the out-of-tree
         * build). Not zero-copy -- an input upload + output readback -- but it runs
         * the full GPU pipeline (incl. the grid tier) on non-HW-decodable clips. */
        filter->fmt_out.video.i_chroma    = filter->fmt_out.i_codec = VLC_CODEC_P010;
        filter->fmt_out.video.primaries   = COLOR_PRIMARIES_BT2020;
        filter->fmt_out.video.transfer    = TRANSFER_FUNC_SMPTE_ST2084;
        filter->fmt_out.video.space       = COLOR_SPACE_BT2020;
        filter->fmt_out.video.color_range = COLOR_RANGE_LIMITED;
        msg_Info(filter, "SDR2HDR-HW: variant=%d device=%s %ux%u (SW-decode fallback -> P010 sysmem)",
                 (int)sys->variant, sdk.device_name(sys->ctx), sys->w, sys->h);
    } else {
    /* Battery-optimal: render straight into opaque 10-bit RGBA D3D11 output
     * pictures the vout presents directly -- no readback, no CPU pack, no
     * re-upload. (BT.2020, PQ, full range.) In-tree build only. */
    filter->fmt_out.video.i_chroma        = filter->fmt_out.i_codec = VLC_CODEC_D3D11_OPAQUE_RGBA;
    filter->fmt_out.video.primaries       = COLOR_PRIMARIES_BT2020;
    filter->fmt_out.video.transfer        = TRANSFER_FUNC_SMPTE_ST2084;
    filter->fmt_out.video.space           = COLOR_SPACE_BT2020;
    filter->fmt_out.video.color_range     = COLOR_RANGE_FULL;
    filter->vctx_out = s2h_d3d11_make_output_vctx(filter->vctx_in);
    if (!filter->vctx_out) { msg_Err(filter, "sdr2hdr_hw: failed to create D3D11 output context"); Close(filter); return VLC_EGENERIC; }
    sys->out_pool = s2h_d3d11_out_pool_create(VLC_OBJECT(filter), filter->vctx_out, &filter->fmt_out.video, 6);
    if (!sys->out_pool) { msg_Err(filter, "sdr2hdr_hw: failed to allocate D3D11 output pool"); Close(filter); return VLC_EGENERIC; }
    msg_Info(filter, "SDR2HDR-HW: variant=%d device=%s %ux%u (GPU infer -> RGBA10 opaque, zero-copy)",
             (int)sys->variant, sdk.device_name(sys->ctx), sys->w, sys->h);
    }
#else
    /* Output: 10-bit P010 (BT.2020, PQ, limited range) in system memory -- the
     * same path the CPU filter uses and the direct3d11 vout renders natively.
     * The GPU inference/grid runs zero-copy on the decoder surface; only the
     * final packed frame is read back (cheap on the shared-memory iGPU). */
    filter->fmt_out.video.i_chroma        = filter->fmt_out.i_codec = VLC_CODEC_P010;
    filter->fmt_out.video.primaries       = COLOR_PRIMARIES_BT2020;
    filter->fmt_out.video.transfer        = TRANSFER_FUNC_SMPTE_ST2084;
    filter->fmt_out.video.space           = COLOR_SPACE_BT2020;
    filter->fmt_out.video.color_range     = COLOR_RANGE_LIMITED;
    msg_Info(filter, "SDR2HDR-HW: variant=%d device=%s %ux%u (GPU infer -> P010)",
             (int)sys->variant, sdk.device_name(sys->ctx), sys->w, sys->h);
#endif

    filter->ops = &ops;
    return VLC_SUCCESS;
}

static void Close(filter_t* filter)
{
    filter_sys_t* sys = filter->p_sys;
    if (!sys) return;
    /* Release any source pictures still held by the async pipeline (the SDK waits
     * on the in-flight inference requests inside sdr2hdr_destroy). */
    for (unsigned i = 0; i < 8; ++i)
        if (sys->pending[i]) { picture_Release(sys->pending[i]); sys->pending[i] = NULL; }
#define REL(p) do{ if(p){ (p)->lpVtbl->Release(p); (p)=NULL; } }while(0)
    sys->out_srv = NULL; sys->out_buf = NULL;   /* alias ring[0]; freed via the ring below */
    for (unsigned i = 0; i < 8; ++i) { REL(sys->out_srv_ring[i]); REL(sys->out_buf_ring[i]); }
    for (int i=0;i<3;++i){ REL(sys->gridV_srv[i]); REL(sys->gridV[i]); }
    REL(sys->sdr_srv); REL(sys->sdr_rtv); REL(sys->sdr_tex);
    REL(sys->thumb_rtv); REL(sys->thumb_tex); REL(sys->thumb_stage);
    REL(sys->thumb_srv); REL(sys->thumb_rgb_uav); REL(sys->thumb_rgb_buf); REL(sys->thumb_cb); REL(sys->cs_thumb_rgb);
    REL(sys->scene_stage);
    sys->rgb_uav = NULL; sys->rgb_buf = NULL;   /* alias ring[0]; freed via the ring below */
    for (unsigned i = 0; i < 8; ++i) { REL(sys->rgb_uav_ring[i]); REL(sys->rgb_buf_ring[i]); }
    REL(sys->rgb_cb); REL(sys->cs_nv12rgb);
    REL(sys->cb); REL(sys->samp); REL(sys->vs);
    REL(sys->nv12_cb);
    REL(sys->ps_pack); REL(sys->ps_grid); REL(sys->ps_nv12); REL(sys->ps_copy);
    REL(sys->hdr_rtv); REL(sys->hdr_tex); REL(sys->hdr_stage);
    REL(sys->sw_nv12_tex); REL(sys->sw_nv12_stage);
    REL(sys->dctx);
    REL(sys->own_dev);   /* SW fallback: our own device (NULL otherwise) */
#undef REL
#ifdef SDR2HDR_HW_ZEROCOPY
    if (sys->out_pool) { picture_pool_Release(sys->out_pool); sys->out_pool = NULL; }
    if (filter->vctx_out) { vlc_video_context_Release(filter->vctx_out); filter->vctx_out = NULL; }
#endif
    free(sys->grid_scratch);
    if (sys->ctx) sdk.destroy(sys->ctx);
    if (sys->logf) fclose(sys->logf);
    free(sys);
    filter->p_sys = NULL;
}
