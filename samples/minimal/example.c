/*
 * Minimal SDR2HDR SDK usage example.
 *
 * Generates a synthetic SDR gradient, converts it to HDR (PQ/BT.2020), and
 * prints a few output codewords. Replace the synthetic frame loop with your
 * own decoded frames to integrate the SDK into a real application.
 *
 *   ./sdr2hdr_minimal ../models/balanced.onnx
 */
#include "sdr2hdr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <model.onnx>\n", argv[0]);
        return 1;
    }

    const uint32_t W = 1920, H = 1080;

    sdr2hdr_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.struct_size = (uint32_t)sizeof(desc);
    desc.model_path  = argv[1];
    desc.width       = W;
    desc.height      = H;
    desc.device      = SDR2HDR_DEVICE_AUTO;   /* NPU > iGPU > dGPU > CPU */
    desc.in_format   = SDR2HDR_FMT_BGRA8;
    desc.out_format  = SDR2HDR_OUT_RGBA16_PQ;
    desc.cache_dir   = "./ov_cache";          /* makes repeat runs fast */

    sdr2hdr_context* ctx = NULL;
    sdr2hdr_status st = sdr2hdr_create(&desc, &ctx);
    if (st != SDR2HDR_OK) {
        fprintf(stderr, "create failed: %s\n", sdr2hdr_status_string(st));
        return 1;
    }
    printf("SDK v%u.%u.%u  running on: %s\n",
           (sdr2hdr_version() >> 16) & 0xff,
           (sdr2hdr_version() >> 8) & 0xff,
           sdr2hdr_version() & 0xff,
           sdr2hdr_device_name(ctx));

    /* Synthetic SDR frame (BGRA8 horizontal gradient). */
    uint8_t*  in_buf  = (uint8_t*)malloc((size_t)W * H * 4);
    uint16_t* out_buf = (uint16_t*)malloc((size_t)W * H * 4 * sizeof(uint16_t));
    if (!in_buf || !out_buf) {
        fprintf(stderr, "frame allocation failed\n");
        free(in_buf);
        free(out_buf);
        sdr2hdr_destroy(ctx);
        return 1;
    }
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            uint8_t v = (uint8_t)((x * 255) / W);
            uint8_t* p = in_buf + ((size_t)y * W + x) * 4;
            p[0] = v; p[1] = v; p[2] = v; p[3] = 255;
        }

    sdr2hdr_image in  = { in_buf,  0, W, H };
    sdr2hdr_image out = { out_buf, 0, W, H };

    st = sdr2hdr_process(ctx, &in, &out);
    if (st != SDR2HDR_OK) {
        fprintf(stderr, "process failed: %s\n", sdr2hdr_status_string(st));
        return 1;
    }

    size_t mid = ((size_t)(H / 2) * W + (W / 2)) * 4;
    printf("center HDR pixel (16-bit PQ RGBA): %u %u %u %u\n",
           out_buf[mid + 0], out_buf[mid + 1], out_buf[mid + 2], out_buf[mid + 3]);

    free(in_buf);
    free(out_buf);
    sdr2hdr_destroy(ctx);
    return 0;
}
