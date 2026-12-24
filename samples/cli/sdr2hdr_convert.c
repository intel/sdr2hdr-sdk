/*
 * sdr2hdr_convert — headless SDR video → HDR10 file converter.
 *
 * Portable (Linux/Windows) reference integration of the SDK: it pipes frames
 * through ffmpeg (decode SDR → rawvideo in, rawvideo out → HEVC HDR10), so it
 * needs no platform video APIs. For the Performance tier the per-pixel affine
 * "apply" normally done by the SDK's GPU shader is done here on the CPU (fine
 * for offline conversion).
 *
 *   sdr2hdr_convert --tier quality --model models/quality.onnx \
 *       --input clip.mp4 --output clip_hdr.mp4 [--device auto|npu|gpu|cpu]
 *
 * Requires ffmpeg + ffprobe (with libx265) on PATH.
 */
#include "sdr2hdr.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  include <fcntl.h>
#  include <io.h>
#  define POPEN  _popen
#  define PCLOSE _pclose
#  define RMODE  "rb"
#  define WMODE  "wb"
#else
#  define POPEN  popen
#  define PCLOSE pclose
#  define RMODE  "r"
#  define WMODE  "w"
#endif

/* x265 HDR10 signalling (PQ / BT.2020, 1000-nit reference mastering display). */
static const char* X265_HDR =
    "hdr-opt=1:repeat-headers=1:colorprim=bt2020:transfer=smpte2084:"
    "colormatrix=bt2020nc:master-display="
    "G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,1):"
    "max-cll=1000,400";

static uint16_t to_u16(float v) {
    if (v < 0.f) v = 0.f;
    if (v > 1.f) v = 1.f;
    return (uint16_t)(v * 65535.f + 0.5f);
}

/* Probe width/height/fps via ffprobe. fps is returned as an ffmpeg-parsable
 * fraction string (e.g. "30000/1001"). Returns 0 on success. */
static int probe(const char* input, uint32_t* w, uint32_t* h, char fps[64]) {
    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
             "ffprobe -v error -select_streams v:0 "
             "-show_entries stream=width,height,r_frame_rate "
             "-of csv=p=0 \"%s\"", input);
    FILE* p = POPEN(cmd, "r");
    if (!p) return 1;
    int rc = fscanf(p, "%u,%u,%63s", w, h, fps) == 3 ? 0 : 1;
    PCLOSE(p);
    return rc;
}

/* Performance tier: apply the bilateral affine grid to a full-res SDR frame on
 * the CPU. Trilinear slice (space × luma, align_corners=True) → out = A·[rgb,1],
 * matching the SDK's GPU shader. Output is PQ/BT.709-matrix (ffmpeg re-tags 2020). */
static void apply_grid_cpu(const sdr2hdr_grid* G, const uint8_t* rgb,
                           uint32_t W, uint32_t H, uint16_t* out) {
    const float* d = G->data;
    const uint32_t L = G->luma_bins, gh = G->grid_h, gw = G->grid_w;
#define GIDX(c, l, yy, xx) ((((size_t)(c) * L + (l)) * gh + (yy)) * gw + (xx))
    for (uint32_t y = 0; y < H; ++y) {
        float fy = (H > 1 ? (float)y / (H - 1) : 0.f) * (gh - 1);
        uint32_t y0 = (uint32_t)fy, y1 = y0 + 1 < gh ? y0 + 1 : gh - 1;
        float ty = fy - y0;
        for (uint32_t x = 0; x < W; ++x) {
            size_t i = ((size_t)y * W + x) * 3;
            float r = rgb[i] / 255.f, g = rgb[i + 1] / 255.f, b = rgb[i + 2] / 255.f;
            float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            if (lum < 0.f) lum = 0.f; else if (lum > 1.f) lum = 1.f;

            float fx = (W > 1 ? (float)x / (W - 1) : 0.f) * (gw - 1);
            uint32_t x0 = (uint32_t)fx, x1 = x0 + 1 < gw ? x0 + 1 : gw - 1;
            float tx = fx - x0;
            float fl = lum * (L - 1);
            uint32_t l0 = (uint32_t)fl, l1 = l0 + 1 < L ? l0 + 1 : L - 1;
            float tl = fl - l0;

            float coef[12];
            for (uint32_t c = 0; c < 12; ++c) {
                /* trilinear over (l, y, x) */
                float c00 = d[GIDX(c, l0, y0, x0)] * (1 - tx) + d[GIDX(c, l0, y0, x1)] * tx;
                float c01 = d[GIDX(c, l0, y1, x0)] * (1 - tx) + d[GIDX(c, l0, y1, x1)] * tx;
                float c10 = d[GIDX(c, l1, y0, x0)] * (1 - tx) + d[GIDX(c, l1, y0, x1)] * tx;
                float c11 = d[GIDX(c, l1, y1, x0)] * (1 - tx) + d[GIDX(c, l1, y1, x1)] * tx;
                float c0 = c00 * (1 - ty) + c01 * ty;
                float c1 = c10 * (1 - ty) + c11 * ty;
                coef[c] = c0 * (1 - tl) + c1 * tl;
            }
            out[i + 0] = to_u16(coef[0] * r + coef[1] * g + coef[2] * b + coef[3]);
            out[i + 1] = to_u16(coef[4] * r + coef[5] * g + coef[6] * b + coef[7]);
            out[i + 2] = to_u16(coef[8] * r + coef[9] * g + coef[10] * b + coef[11]);
        }
    }
#undef GIDX
}

static sdr2hdr_variant parse_tier(const char* s) {
    if (!strcmp(s, "quality"))     return SDR2HDR_VARIANT_QUALITY;
    if (!strcmp(s, "performance")) return SDR2HDR_VARIANT_PERFORMANCE;
    return SDR2HDR_VARIANT_BALANCED;
}

static sdr2hdr_device parse_device(const char* s) {
    if (!s || !strcmp(s, "auto")) return SDR2HDR_DEVICE_AUTO;
    if (!strcmp(s, "npu")) return SDR2HDR_DEVICE_NPU;
    if (!strcmp(s, "gpu")) return SDR2HDR_DEVICE_GPU;
    if (!strcmp(s, "cpu")) return SDR2HDR_DEVICE_CPU;
    return SDR2HDR_DEVICE_AUTO;
}

/* Forward the SDK's diagnostics (device chosen, compile/fallback reasons) so a
 * create failure isn't opaque. */
static void sdk_log_cb(void* user, sdr2hdr_log_level level, const char* msg) {
    (void)user; (void)level;
    fprintf(stderr, "[sdr2hdr-sdk] %s\n", msg);
}

int main(int argc, char** argv) {
    const char *model = NULL, *input = NULL, *output = NULL, *tier = "balanced", *device = "auto";
    for (int i = 1; i < argc - 1; ++i) {
        if      (!strcmp(argv[i], "--model"))  model  = argv[++i];
        else if (!strcmp(argv[i], "--input"))  input  = argv[++i];
        else if (!strcmp(argv[i], "--output")) output = argv[++i];
        else if (!strcmp(argv[i], "--tier"))   tier   = argv[++i];
        else if (!strcmp(argv[i], "--device")) device = argv[++i];
    }
    if (!model || !input || !output) {
        fprintf(stderr, "usage: %s --tier quality|balanced|performance --model m.onnx "
                        "--input sdr.mp4 --output hdr.mp4 [--device auto|npu|gpu|cpu]\n", argv[0]);
        return 1;
    }

    uint32_t W, H;
    char fps[64];
    if (probe(input, &W, &H, fps)) {
        fprintf(stderr, "ffprobe failed on %s\n", input);
        return 1;
    }
    printf("[sdr2hdr] %s  %ux%u @ %s  tier=%s\n", input, W, H, fps, tier);

    sdr2hdr_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.model_path  = model;
    desc.width       = W;
    desc.height      = H;
    desc.device      = parse_device(device);
    desc.in_format   = SDR2HDR_FMT_RGB8;
    desc.out_format  = SDR2HDR_OUT_RGBA16_PQ;
    desc.variant     = parse_tier(tier);
    desc.cache_dir   = "./ov_cache";
    desc.log_cb      = sdk_log_cb;   /* print the SDK's device/compile diagnostics */

    sdr2hdr_context* ctx = NULL;
    sdr2hdr_status st = sdr2hdr_create(&desc, &ctx);
    if (st != SDR2HDR_OK) {
        fprintf(stderr, "sdr2hdr_create failed: %s\n", sdr2hdr_status_string(st));
        return 1;
    }
    sdr2hdr_info info;
    info.struct_size = (uint32_t)sizeof(info);
    sdr2hdr_get_info(ctx, &info);
    printf("[sdr2hdr] device=%s  %s tier\n", sdr2hdr_device_name(ctx),
           info.is_grid ? "grid (CPU apply)" : "pixel");

    /* ffmpeg decode (SDR → rgb24) and encode (rgb48le → HEVC HDR10) pipes. */
    char dcmd[2048], ecmd[4096];
    snprintf(dcmd, sizeof(dcmd),
             "ffmpeg -v error -i \"%s\" -f rawvideo -pix_fmt rgb24 pipe:1", input);
    snprintf(ecmd, sizeof(ecmd),
             "ffmpeg -y -v error -f rawvideo -pixel_format rgb48le -video_size %ux%u "
             "-framerate %s -i pipe:0 -vf scale=in_color_matrix=bt709:out_color_matrix=bt2020 "
             "-c:v libx265 -preset medium -crf 18 -pix_fmt yuv420p10le "
             "-color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc "
             "-x265-params \"%s\" \"%s\"", W, H, fps, X265_HDR, output);

    FILE* dec = POPEN(dcmd, RMODE);
    FILE* enc = POPEN(ecmd, WMODE);
    if (!dec || !enc) {
        fprintf(stderr, "failed to start ffmpeg pipes\n");
        return 1;
    }

    const size_t in_bytes  = (size_t)W * H * 3;             /* rgb24 */
    uint8_t*  in_buf  = (uint8_t*)malloc(in_bytes);
    uint16_t* rgba16  = (uint16_t*)malloc((size_t)W * H * 4 * sizeof(uint16_t));
    uint16_t* rgb48   = (uint16_t*)malloc((size_t)W * H * 3 * sizeof(uint16_t));

    sdr2hdr_image in_img  = { in_buf, 0, W, H };
    sdr2hdr_image out_img = { rgba16, 0, W, H };
    sdr2hdr_grid  grid;
    long frames = 0;

    while (fread(in_buf, 1, in_bytes, dec) == in_bytes) {
        if (info.is_grid) {
            if (sdr2hdr_encode_grid(ctx, &in_img, &grid) != SDR2HDR_OK) break;
            apply_grid_cpu(&grid, in_buf, W, H, rgb48);
        } else {
            if (sdr2hdr_process(ctx, &in_img, &out_img) != SDR2HDR_OK) break;
            for (size_t px = 0; px < (size_t)W * H; ++px) {    /* drop alpha */
                rgb48[px * 3 + 0] = rgba16[px * 4 + 0];
                rgb48[px * 3 + 1] = rgba16[px * 4 + 1];
                rgb48[px * 3 + 2] = rgba16[px * 4 + 2];
            }
        }
        fwrite(rgb48, sizeof(uint16_t), (size_t)W * H * 3, enc);
        if (++frames % 30 == 0) { printf("\r  %ld frames", frames); fflush(stdout); }
    }

    free(in_buf); free(rgba16); free(rgb48);
    PCLOSE(dec);
    PCLOSE(enc);
    sdr2hdr_destroy(ctx);
    printf("\n[sdr2hdr] done: %ld frames → %s\n", frames, output);
    return 0;
}
