#include "d3d11_filters_glue.h"

#include <vlc_codec.h>     /* vlc_decoder_device, VLC_DECODER_DEVICE_D3D11VA, *_Release */
#include <string.h>

#ifdef SDR2HDR_HW_ZEROCOPY
/* ===================== In-tree: VLC's real D3D11 helpers =====================
 * d3d11_fmt.h comes in via the glue header; d3d11_fmt.cpp + dxgi_fmt.c are
 * compiled into the plugin, so D3D11_AllocPicture et al. link directly. */

bool s2h_is_d3d11_opaque(vlc_fourcc_t fcc) { return is_d3d11_opaque(fcc); }

ID3D11Device *s2h_d3d11_device(vlc_video_context *vctx)
{
    d3d11_decoder_device_t *dev = GetD3D11OpaqueContext(vctx);
    return dev ? dev->d3d_dev.d3ddevice : NULL;
}

ID3D11Texture2D *d3d11_pic_texture(picture_t *pic)
{
    picture_sys_d3d11_t *ps = ActiveD3D11PictureSys(pic);
    return ps ? ps->texture[0] : NULL;
}

UINT d3d11_pic_slice(picture_t *pic)
{
    picture_sys_d3d11_t *ps = ActiveD3D11PictureSys(pic);
    return ps ? ps->slice_index : 0;
}

void *s2h_d3d11_context_mutex(vlc_video_context *vctx)
{
    d3d11_decoder_device_t *dev = GetD3D11OpaqueContext(vctx);
    if (dev == NULL || dev->d3d_dev.context_mutex == INVALID_HANDLE_VALUE)
        return NULL;
    return dev->d3d_dev.context_mutex;
}

vlc_video_context *s2h_d3d11_make_output_vctx(vlc_video_context *vctx_in)
{
    vlc_decoder_device *dd = vctx_in ? vlc_video_context_HoldDevice(vctx_in) : NULL;
    if (dd == NULL)
        return NULL;
    vlc_video_context *out = D3D11CreateVideoContext(dd, DXGI_FORMAT_R10G10B10A2_UNORM,
                                                     DXGI_FORMAT_UNKNOWN);
    vlc_decoder_device_Release(dd);
    return out;
}

picture_pool_t *s2h_d3d11_out_pool_create(vlc_object_t *obj, vlc_video_context *vctx,
                                          const video_format_t *fmt, unsigned count)
{
    const d3d_format_t *dfmt = D3D11_RenderFormat(DXGI_FORMAT_R10G10B10A2_UNORM,
                                                  DXGI_FORMAT_UNKNOWN, true);
    if (dfmt == NULL)
        return NULL;
    if (count > 16) count = 16;
    picture_t *pics[16];
    unsigned i = 0;
    for (; i < count; i++) {
        pics[i] = D3D11_AllocPicture(obj, fmt, vctx, false, dfmt);
        if (pics[i] == NULL) break;
    }
    if (i < count) {
        while (i > 0) picture_Release(pics[--i]);
        return NULL;
    }
    picture_pool_t *pool = picture_pool_New(count, pics);
    if (pool == NULL)
        for (i = 0; i < count; i++) picture_Release(pics[i]);
    return pool;
}

#else
/* ===================== Out-of-tree: stable D3D11 ABI mirror =====================
 * Reads only leading fields whose offsets match modules/video_chroma/d3d11_fmt.h.
 * No zero-copy output pool (the filter uses the system-memory P010 path). */
#define S2H_DXGI_MAX_SHADER_VIEW 4

typedef struct {
    union {
        ID3D11Texture2D *texture[S2H_DXGI_MAX_SHADER_VIEW];
        ID3D11Resource  *resource[S2H_DXGI_MAX_SHADER_VIEW];
    };
    unsigned slice_index;
} s2h_picsys_t;

/* An opaque picture's ->context points here; picture_context_t is first. */
typedef struct { picture_context_t s; s2h_picsys_t picsys; } s2h_pic_ctx_t;

static s2h_picsys_t *pic_sys(picture_t *pic)
{
    return (pic && pic->context) ? &((s2h_pic_ctx_t *)pic->context)->picsys : NULL;
}

/* Leading fields of VLC's d3d11_device_t up to the context mutex. */
typedef struct {
    ID3D11Device        *d3ddevice;
    ID3D11DeviceContext *d3dcontext;
    bool                 mutex_owner;
    HANDLE               context_mutex;
} s2h_dev_head_t;

bool s2h_is_d3d11_opaque(vlc_fourcc_t fcc)
{
    return fcc == VLC_CODEC_D3D11_OPAQUE
        || fcc == VLC_CODEC_D3D11_OPAQUE_10B
        || fcc == VLC_CODEC_D3D11_OPAQUE_RGBA
        || fcc == VLC_CODEC_D3D11_OPAQUE_BGRA;
}

ID3D11Device *s2h_d3d11_device(vlc_video_context *vctx)
{
    vlc_decoder_device *dev = vctx ? vlc_video_context_HoldDevice(vctx) : NULL;
    if (dev == NULL)
        return NULL;
    ID3D11Device *res = NULL;
    if (dev->type == VLC_DECODER_DEVICE_D3D11VA && dev->opaque != NULL)
        res = ((s2h_dev_head_t *)dev->opaque)->d3ddevice;   /* first field */
    vlc_decoder_device_Release(dev);
    return res;
}

ID3D11Texture2D *d3d11_pic_texture(picture_t *pic)
{
    s2h_picsys_t *ps = pic_sys(pic);
    return ps ? ps->texture[0] : NULL;
}

UINT d3d11_pic_slice(picture_t *pic)
{
    s2h_picsys_t *ps = pic_sys(pic);
    return ps ? ps->slice_index : 0;
}

void *s2h_d3d11_context_mutex(vlc_video_context *vctx)
{
    vlc_decoder_device *dev = vctx ? vlc_video_context_HoldDevice(vctx) : NULL;
    if (dev == NULL)
        return NULL;
    void *mutex = NULL;
    if (dev->type == VLC_DECODER_DEVICE_D3D11VA && dev->opaque != NULL) {
        s2h_dev_head_t *h = (s2h_dev_head_t *)dev->opaque;
        if (h->context_mutex != INVALID_HANDLE_VALUE)
            mutex = h->context_mutex;
    }
    vlc_decoder_device_Release(dev);
    return mutex;
}

/* Mirror of VLC's private d3d11_video_context_t: {format, secondary}. */
typedef struct { DXGI_FORMAT format; DXGI_FORMAT secondary; } s2h_d3d11_vctx_priv_t;
static const struct vlc_video_context_operations s2h_d3d11_vctx_ops = { NULL };

vlc_video_context *s2h_d3d11_make_output_vctx(vlc_video_context *vctx_in)
{
    vlc_decoder_device *dev = vctx_in ? vlc_video_context_HoldDevice(vctx_in) : NULL;
    if (dev == NULL)
        return NULL;
    vlc_video_context *out = vlc_video_context_Create(
        dev, VLC_VIDEO_CONTEXT_D3D11VA,
        sizeof(s2h_d3d11_vctx_priv_t), &s2h_d3d11_vctx_ops);
    vlc_decoder_device_Release(dev);
    if (out == NULL)
        return NULL;
    s2h_d3d11_vctx_priv_t *p = (s2h_d3d11_vctx_priv_t *)
        vlc_video_context_GetPrivate(out, VLC_VIDEO_CONTEXT_D3D11VA);
    if (p != NULL) {
        p->format = DXGI_FORMAT_R10G10B10A2_UNORM;
        p->secondary = DXGI_FORMAT_UNKNOWN;
    }
    return out;
}

struct picture_pool_t *s2h_d3d11_out_pool_create(vlc_object_t *obj, vlc_video_context *vctx,
                                                 const video_format_t *fmt, unsigned count)
{
    (void)obj; (void)vctx; (void)fmt; (void)count;
    return NULL;   /* zero-copy pool requires the in-tree build (SDR2HDR_HW_ZEROCOPY) */
}
#endif /* SDR2HDR_HW_ZEROCOPY */

/* Identical for both builds: create a fresh RTV from the opaque picture's
 * texture[0] (allocated with BIND_RENDER_TARGET). Caller releases it. */
ID3D11RenderTargetView *d3d11_pic_rtv(picture_t *pic)
{
    ID3D11Texture2D *tex = d3d11_pic_texture(pic);
    if (tex == NULL)
        return NULL;
    ID3D11Device *dev = NULL;
    tex->lpVtbl->GetDevice(tex, &dev);
    if (dev == NULL)
        return NULL;
    D3D11_TEXTURE2D_DESC td;
    tex->lpVtbl->GetDesc(tex, &td);
    D3D11_RENDER_TARGET_VIEW_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.Format = td.Format;
    if (td.ArraySize > 1) {
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        rd.Texture2DArray.FirstArraySlice = d3d11_pic_slice(pic);
        rd.Texture2DArray.ArraySize = 1;
    } else {
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    }
    ID3D11RenderTargetView *rtv = NULL;
    dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)tex, &rd, &rtv);
    dev->lpVtbl->Release(dev);
    return rtv;   /* caller releases */
}
