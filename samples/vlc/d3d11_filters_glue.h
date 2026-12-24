/*
 * d3d11_filters_glue.h — the small VLC-tree-specific glue the D3D11 SDR2HDR
 * filter (sdr2hdr_vlc_d3d11.c) needs. These wrap details that live in VLC's
 * private D3D11 headers and vary slightly by VLC 4.0 revision, so they are kept
 * here to make the porting surface explicit and self-documenting.
 *
 * Implement each against your VLC 4.0 build tree (modules/video_chroma/d3d11_fmt.h,
 * vlc_d3d11.h and the direct3d11 vout picture sys). Reference implementation
 * pointers are given per function.
 */
#ifndef SDR2HDR_D3D11_FILTERS_GLUE_H
#define SDR2HDR_D3D11_FILTERS_GLUE_H

#include <vlc_common.h>
#include <vlc_picture.h>
#include <vlc_codec.h>
#include <d3d11.h>

#ifdef SDR2HDR_HW_ZEROCOPY
/* In-tree build: pull VLC's real private D3D11 helpers. d3d11_fmt.cpp + dxgi_fmt.c
 * are compiled into the plugin, providing is_d3d11_opaque, GetD3D11OpaqueContext,
 * ActiveD3D11PictureSys, D3D11CreateVideoContext, D3D11_AllocPicture, etc. */
#include <d3d11_fmt.h>
#include <vlc_picture_pool.h>
#endif

/* Filter-facing glue: every function returns a plain D3D11 / VLC-opaque type, so
 * the filter never depends on VLC's private D3D11 struct layout (which differs
 * between the out-of-tree ABI mirror and the in-tree real headers). */

/* True for the D3D11 opaque chromas (NV12/P010/RGBA/BGRA). */
bool s2h_is_d3d11_opaque(vlc_fourcc_t fcc);

/* Shared ID3D11Device behind an opaque decoder video context. */
ID3D11Device* s2h_d3d11_device(vlc_video_context* vctx);

/* Texture / array-slice of a D3D11 opaque picture. */
ID3D11Texture2D* d3d11_pic_texture(picture_t* pic);
UINT d3d11_pic_slice(picture_t* pic);

/* A fresh render-target view onto an opaque picture's texture (caller releases). */
ID3D11RenderTargetView* d3d11_pic_rtv(picture_t* pic);

/* Immediate-context guard mutex (as void*), or NULL if the device is single-threaded. */
void* s2h_d3d11_context_mutex(vlc_video_context* vctx);

/* A 10-bit R10G10B10A2 D3D11 output video context for opaque RGBA output. Assign
 * to filter->vctx_out (takes the ref); release it in Close. NULL on failure. */
vlc_video_context* s2h_d3d11_make_output_vctx(vlc_video_context* vctx_in);

/* Zero-copy output picture pool of `count` opaque 10-bit RGBA D3D11 pictures the
 * filter renders into and the vout presents directly (via VLC's D3D11_AllocPicture).
 * In-tree build only; returns NULL out-of-tree (filter then uses sysmem P010). */
struct picture_pool_t* s2h_d3d11_out_pool_create(vlc_object_t* obj,
                                                 vlc_video_context* vctx_out,
                                                 const video_format_t* fmt,
                                                 unsigned count);

#endif /* SDR2HDR_D3D11_FILTERS_GLUE_H */
