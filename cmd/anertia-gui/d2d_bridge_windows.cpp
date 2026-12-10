#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <d2d1.h>
#include <dwrite.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "d2d_bridge_windows.h"

/* Explicit IIDs so we never rely on compiler-specific __uuidof extensions or external libuuid quirks */
static const GUID kIID_ID2D1Factory = {
    0x06152247, 0x6f50, 0x465a, {0x92, 0x45, 0x11, 0x8b, 0xfd, 0x3b, 0x60, 0x07}
};
static const GUID kIID_IDWriteFactory = {
    0xb859ee5a, 0xd838, 0x4b5b, {0xa2, 0xe8, 0x1a, 0xdc, 0x7d, 0x93, 0xdb, 0x48}
};

#define TEXT_FMT_CACHE_CAP 48

struct TextFmtEntry {
    WCHAR              family[40];
    int                size_x10;
    int                weight;
    int                halign;
    int                valign;
    int                wrap;
    int                ellipsis;
    IDWriteTextFormat *fmt;
};

struct D2DContext {
    ID2D1Factory          *factory;
    IDWriteFactory        *dwrite;
    IDWriteFontCollection *sys_fonts;
    ID2D1DCRenderTarget   *rt;
    ID2D1SolidColorBrush  *brush;
    ID2D1StrokeStyle      *round_stroke;
    ID2D1Bitmap           *emblem_bmp;

    /* Stored emblem pixel copy so device-lost recreate restores the bitmap cleanly */
    int      emblem_w;
    int      emblem_h;
    uint8_t *emblem_pixels;

    /* Cached 32-bit B8G8R8A8 top-down DIBSection for flicker-free BindDC + BitBlt */
    HDC     mem_dc;
    HBITMAP mem_bmp;
    HBITMAP old_bmp;
    int     cap_w;
    int     cap_h;

    /* Active frame state */
    HDC     target_dc;
    int     dst_x;
    int     dst_y;
    int     frame_w;
    int     frame_h;
    int     in_draw;

    /* Zero-STL fixed text-format cache */
    struct TextFmtEntry fmt_cache[TEXT_FMT_CACHE_CAP];
    int                 fmt_count;
    int                 fmt_next_evict;
    int                 com_inited;
    int                 force_software;
};

static D2D1_COLOR_F color_from_rgb(uint32_t rgb, float alpha) {
    D2D1_COLOR_F c;
    c.r = (float)(rgb & 0xFFu) / 255.0f;
    c.g = (float)((rgb >> 8) & 0xFFu) / 255.0f;
    c.b = (float)((rgb >> 16) & 0xFFu) / 255.0f;
    c.a = alpha;
    return c;
}

static void write_err(char *buf, int len, const char *msg, HRESULT hr) {
    if (!buf || len <= 0) return;
    snprintf(buf, (size_t)len, "%s (HRESULT=0x%08lX)", msg, (unsigned long)hr);
}

static void release_rt_resources(struct D2DContext *ctx) {
    if (ctx->emblem_bmp) {
        ctx->emblem_bmp->Release();
        ctx->emblem_bmp = NULL;
    }
    if (ctx->brush) {
        ctx->brush->Release();
        ctx->brush = NULL;
    }
    if (ctx->rt) {
        ctx->rt->Release();
        ctx->rt = NULL;
    }
}

static HRESULT upload_emblem_bitmap(struct D2DContext *ctx) {
    if (!ctx->rt || !ctx->emblem_pixels || ctx->emblem_w <= 0 || ctx->emblem_h <= 0) {
        return S_OK;
    }
    if (ctx->emblem_bmp) {
        ctx->emblem_bmp->Release();
        ctx->emblem_bmp = NULL;
    }
    D2D1_SIZE_U sz;
    sz.width = (UINT32)ctx->emblem_w;
    sz.height = (UINT32)ctx->emblem_h;

    D2D1_BITMAP_PROPERTIES bprops;
    bprops.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bprops.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    bprops.dpiX = 96.0f;
    bprops.dpiY = 96.0f;

    return ctx->rt->CreateBitmap(
        sz,
        ctx->emblem_pixels,
        (UINT32)(ctx->emblem_w * 4),
        &bprops,
        &ctx->emblem_bmp
    );
}

static HRESULT create_rt_resources(struct D2DContext *ctx) {
    release_rt_resources(ctx);

    D2D1_RENDER_TARGET_PROPERTIES props;
    props.type = ctx->force_software ? D2D1_RENDER_TARGET_TYPE_SOFTWARE : D2D1_RENDER_TARGET_TYPE_DEFAULT;
    props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_IGNORE;
    props.dpiX = 96.0f;
    props.dpiY = 96.0f;
    props.usage = D2D1_RENDER_TARGET_USAGE_NONE;
    props.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;

    HRESULT hr = ctx->factory->CreateDCRenderTarget(&props, &ctx->rt);
    if (FAILED(hr) && !ctx->force_software) {
        /* Win7 SP1 / WinPE / Basic VGA fallback when WDDM 1.1 HW D2D is unavailable */
        ctx->force_software = 1;
        props.type = D2D1_RENDER_TARGET_TYPE_SOFTWARE;
        hr = ctx->factory->CreateDCRenderTarget(&props, &ctx->rt);
    }
    if (FAILED(hr)) {
        return hr;
    }

    D2D1_COLOR_F white = {1.0f, 1.0f, 1.0f, 1.0f};
    hr = ctx->rt->CreateSolidColorBrush(&white, NULL, &ctx->brush);
    if (FAILED(hr)) {
        release_rt_resources(ctx);
        return hr;
    }

    (void)upload_emblem_bitmap(ctx);
    return S_OK;
}

static int ensure_dib_buffer(struct D2DContext *ctx, int w, int h) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return 0;
    if (ctx->mem_dc && ctx->mem_bmp && w <= ctx->cap_w && h <= ctx->cap_h) {
        return 1;
    }

    int new_w = w > ctx->cap_w ? w : ctx->cap_w;
    int new_h = h > ctx->cap_h ? h : ctx->cap_h;

    if (!ctx->mem_dc) {
        ctx->mem_dc = CreateCompatibleDC(NULL);
        if (!ctx->mem_dc) return 0;
    }
    if (ctx->mem_bmp) {
        SelectObject(ctx->mem_dc, ctx->old_bmp);
        DeleteObject(ctx->mem_bmp);
        ctx->mem_bmp = NULL;
        ctx->old_bmp = NULL;
        ctx->cap_w = 0;
        ctx->cap_h = 0;
    }

    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = new_w;
    bmi.bmiHeader.biHeight = -new_h; /* top-down 32-bit BGRA DIB */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(ctx->mem_dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp) return 0;

    ctx->old_bmp = (HBITMAP)SelectObject(ctx->mem_dc, bmp);
    ctx->mem_bmp = bmp;
    ctx->cap_w = new_w;
    ctx->cap_h = new_h;
    return 1;
}

static int font_family_exists(IDWriteFontCollection *coll, const WCHAR *name) {
    if (!coll || !name || !name[0]) return 0;
    UINT32 idx = 0;
    BOOL exists = FALSE;
    if (SUCCEEDED(coll->FindFamilyName(name, &idx, &exists)) && exists) {
        return 1;
    }
    return 0;
}

static const WCHAR *resolve_font_family(struct D2DContext *ctx, const WCHAR *requested) {
    if (!ctx || !ctx->sys_fonts || !requested || !requested[0]) {
        return requested;
    }
    if (font_family_exists(ctx->sys_fonts, requested)) {
        return requested;
    }

    static const WCHAR *const kZhCnFallbacks[] = {
        L"Microsoft YaHei", L"SimHei", L"Segoe UI", NULL
    };
    static const WCHAR *const kZhTwFallbacks[] = {
        L"Microsoft JhengHei", L"PMingLiU", L"Segoe UI", NULL
    };
    static const WCHAR *const kJaFallbacks[] = {
        L"Meiryo UI", L"Meiryo", L"MS UI Gothic", L"Segoe UI", NULL
    };
    static const WCHAR *const kMonoFallbacks[] = {
        L"Lucida Console", L"Courier New", L"Segoe UI", NULL
    };

    const WCHAR *const *chain = NULL;
    if (wcscmp(requested, L"Microsoft YaHei UI") == 0) {
        chain = kZhCnFallbacks;
    } else if (wcscmp(requested, L"Microsoft JhengHei UI") == 0) {
        chain = kZhTwFallbacks;
    } else if (wcscmp(requested, L"Yu Gothic UI") == 0) {
        chain = kJaFallbacks;
    } else if (wcscmp(requested, L"Consolas") == 0) {
        chain = kMonoFallbacks;
    }

    if (chain) {
        for (int i = 0; chain[i] != NULL; i++) {
            if (font_family_exists(ctx->sys_fonts, chain[i])) {
                return chain[i];
            }
        }
    }
    return requested;
}

static IDWriteTextFormat *get_or_create_text_format(
    struct D2DContext *ctx,
    const uint16_t    *family_u16,
    float              size_px,
    int                weight,
    int                halign,
    int                valign,
    int                wrap,
    int                ellipsis
) {
    if (!ctx || !ctx->dwrite || !family_u16) return NULL;
    if (!(size_px >= 4.0f)) size_px = 4.0f;
    if (size_px > 512.0f) size_px = 512.0f;

    int size_x10 = (int)(size_px * 10.0f + 0.5f);
    WCHAR fam[40];
    int flen = 0;
    while (flen < 39 && family_u16[flen] != 0) {
        fam[flen] = (WCHAR)family_u16[flen];
        flen++;
    }
    fam[flen] = 0;

    for (int i = 0; i < ctx->fmt_count; i++) {
        struct TextFmtEntry *e = &ctx->fmt_cache[i];
        if (e->size_x10 == size_x10 &&
            e->weight == weight &&
            e->halign == halign &&
            e->valign == valign &&
            e->wrap == wrap &&
            e->ellipsis == ellipsis &&
            wcscmp(e->family, fam) == 0) {
            return e->fmt;
        }
    }

    const WCHAR *resolved_fam = resolve_font_family(ctx, fam);

    IDWriteTextFormat *fmt = NULL;
    HRESULT hr = ctx->dwrite->CreateTextFormat(
        resolved_fam,
        NULL,
        (DWRITE_FONT_WEIGHT)weight,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        size_px,
        L"",
        &fmt
    );
    if (FAILED(hr) || !fmt) {
        return NULL;
    }

    DWRITE_TEXT_ALIGNMENT ta = DWRITE_TEXT_ALIGNMENT_LEADING;
    if (halign == D2D_HALIGN_CENTER) ta = DWRITE_TEXT_ALIGNMENT_CENTER;
    else if (halign == D2D_HALIGN_RIGHT) ta = DWRITE_TEXT_ALIGNMENT_TRAILING;
    fmt->SetTextAlignment(ta);

    DWRITE_PARAGRAPH_ALIGNMENT pa = DWRITE_PARAGRAPH_ALIGNMENT_NEAR;
    if (valign == D2D_VALIGN_CENTER) pa = DWRITE_PARAGRAPH_ALIGNMENT_CENTER;
    else if (valign == D2D_VALIGN_BOTTOM) pa = DWRITE_PARAGRAPH_ALIGNMENT_FAR;
    fmt->SetParagraphAlignment(pa);

    fmt->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);

    if (ellipsis && !wrap) {
        IDWriteInlineObject *sign = NULL;
        if (SUCCEEDED(ctx->dwrite->CreateEllipsisTrimmingSign(fmt, &sign)) && sign) {
            DWRITE_TRIMMING trim;
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            trim.delimiter = 0;
            trim.delimiterCount = 0;
            fmt->SetTrimming(&trim, sign);
            sign->Release();
        }
    }

    int slot;
    if (ctx->fmt_count < TEXT_FMT_CACHE_CAP) {
        slot = ctx->fmt_count++;
    } else {
        slot = ctx->fmt_next_evict;
        ctx->fmt_next_evict = (ctx->fmt_next_evict + 1) % TEXT_FMT_CACHE_CAP;
        if (ctx->fmt_cache[slot].fmt) {
            ctx->fmt_cache[slot].fmt->Release();
        }
    }

    struct TextFmtEntry *dst = &ctx->fmt_cache[slot];
    wcscpy(dst->family, fam);
    dst->size_x10 = size_x10;
    dst->weight = weight;
    dst->halign = halign;
    dst->valign = valign;
    dst->wrap = wrap;
    dst->ellipsis = ellipsis;
    dst->fmt = fmt;
    return fmt;
}

extern "C" {

D2DContext *d2d_create(char *err_buf, int err_buf_len) {
    HRESULT com_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    int com_inited = (com_hr == S_OK || com_hr == S_FALSE) ? 1 : 0;

    struct D2DContext *ctx = (struct D2DContext *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(struct D2DContext));
    if (!ctx) {
        if (com_inited) {
            CoUninitialize();
        }
        write_err(err_buf, err_buf_len, "HeapAlloc D2DContext failed", E_OUTOFMEMORY);
        return NULL;
    }
    ctx->com_inited = com_inited;

    D2D1_FACTORY_OPTIONS fopts;
    fopts.debugLevel = D2D1_DEBUG_LEVEL_NONE;
    HRESULT hr = D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED,
        kIID_ID2D1Factory,
        &fopts,
        (void **)&ctx->factory
    );
    if (FAILED(hr) || !ctx->factory) {
        write_err(err_buf, err_buf_len, "D2D1CreateFactory failed", hr);
        d2d_destroy(ctx);
        return NULL;
    }

    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        kIID_IDWriteFactory,
        (IUnknown **)&ctx->dwrite
    );
    if (FAILED(hr) || !ctx->dwrite) {
        write_err(err_buf, err_buf_len, "DWriteCreateFactory failed", hr);
        d2d_destroy(ctx);
        return NULL;
    }
    (void)ctx->dwrite->GetSystemFontCollection(&ctx->sys_fonts, FALSE);

    D2D1_STROKE_STYLE_PROPERTIES sprops;
    memset(&sprops, 0, sizeof(sprops));
    sprops.startCap = D2D1_CAP_STYLE_ROUND;
    sprops.endCap = D2D1_CAP_STYLE_ROUND;
    sprops.dashCap = D2D1_CAP_STYLE_ROUND;
    sprops.lineJoin = D2D1_LINE_JOIN_ROUND;
    sprops.miterLimit = 10.0f;
    sprops.dashStyle = D2D1_DASH_STYLE_SOLID;
    sprops.dashOffset = 0.0f;
    (void)ctx->factory->CreateStrokeStyle(&sprops, NULL, 0, &ctx->round_stroke);

    hr = create_rt_resources(ctx);
    if (FAILED(hr)) {
        write_err(err_buf, err_buf_len, "CreateDCRenderTarget failed", hr);
        d2d_destroy(ctx);
        return NULL;
    }

    return ctx;
}

void d2d_destroy(D2DContext *ctx) {
    if (!ctx) return;
    for (int i = 0; i < ctx->fmt_count; i++) {
        if (ctx->fmt_cache[i].fmt) {
            ctx->fmt_cache[i].fmt->Release();
            ctx->fmt_cache[i].fmt = NULL;
        }
    }
    release_rt_resources(ctx);
    if (ctx->round_stroke) {
        ctx->round_stroke->Release();
        ctx->round_stroke = NULL;
    }
    if (ctx->sys_fonts) {
        ctx->sys_fonts->Release();
        ctx->sys_fonts = NULL;
    }
    if (ctx->dwrite) {
        ctx->dwrite->Release();
        ctx->dwrite = NULL;
    }
    if (ctx->factory) {
        ctx->factory->Release();
        ctx->factory = NULL;
    }
    if (ctx->emblem_pixels) {
        HeapFree(GetProcessHeap(), 0, ctx->emblem_pixels);
        ctx->emblem_pixels = NULL;
    }
    ctx->emblem_w = 0;
    ctx->emblem_h = 0;
    if (ctx->mem_dc) {
        if (ctx->mem_bmp) {
            SelectObject(ctx->mem_dc, ctx->old_bmp);
            DeleteObject(ctx->mem_bmp);
            ctx->mem_bmp = NULL;
            ctx->old_bmp = NULL;
        }
        DeleteDC(ctx->mem_dc);
        ctx->mem_dc = NULL;
    }
    ctx->cap_w = 0;
    ctx->cap_h = 0;
    int should_uninit = ctx->com_inited;
    HeapFree(GetProcessHeap(), 0, ctx);
    if (should_uninit) {
        CoUninitialize();
    }
}

int d2d_begin_dc(D2DContext *ctx, uintptr_t target_dc_raw, int dst_x, int dst_y, int w, int h) {
    HDC target_dc = (HDC)target_dc_raw;
    if (!ctx || !target_dc || w <= 0 || h <= 0) return 0;
    if (!ctx->rt) {
        if (FAILED(create_rt_resources(ctx))) return 0;
    }
    if (!ensure_dib_buffer(ctx, w, h)) return 0;

    RECT sub;
    sub.left = 0;
    sub.top = 0;
    sub.right = w;
    sub.bottom = h;

    HRESULT hr = ctx->rt->BindDC(ctx->mem_dc, &sub);
    if (FAILED(hr)) {
        ctx->force_software = 1;
        if (FAILED(create_rt_resources(ctx))) return 0;
        hr = ctx->rt->BindDC(ctx->mem_dc, &sub);
        if (FAILED(hr)) return 0;
    }

    ctx->target_dc = target_dc;
    ctx->dst_x = dst_x;
    ctx->dst_y = dst_y;
    ctx->frame_w = w;
    ctx->frame_h = h;
    ctx->in_draw = 1;

    ctx->rt->BeginDraw();
    ctx->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    ctx->rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return 1;
}

int d2d_end_dc(D2DContext *ctx) {
    if (!ctx || !ctx->in_draw || !ctx->rt) return 0;
    ctx->in_draw = 0;

    HRESULT hr = ctx->rt->EndDraw(NULL, NULL);
    if (hr == (HRESULT)D2DERR_RECREATE_TARGET) {
        (void)create_rt_resources(ctx);
        return 0;
    }
    if (FAILED(hr)) {
        return 0;
    }

    BitBlt(ctx->target_dc, ctx->dst_x, ctx->dst_y, ctx->frame_w, ctx->frame_h, ctx->mem_dc, 0, 0, SRCCOPY);
    return 1;
}

void d2d_push_clip(D2DContext *ctx, float x1, float y1, float x2, float y2) {
    if (!ctx || !ctx->in_draw || !ctx->rt) return;
    D2D1_RECT_F rc = {x1, y1, x2, y2};
    ctx->rt->PushAxisAlignedClip(&rc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
}

void d2d_pop_clip(D2DContext *ctx) {
    if (!ctx || !ctx->in_draw || !ctx->rt) return;
    ctx->rt->PopAxisAlignedClip();
}

void d2d_fill_rect(D2DContext *ctx, float x1, float y1, float x2, float y2, uint32_t rgb, float alpha) {
    if (!ctx || !ctx->in_draw || !ctx->rt || !ctx->brush) return;
    D2D1_COLOR_F col = color_from_rgb(rgb, alpha);
    ctx->brush->SetColor(&col);
    D2D1_RECT_F rc = {x1, y1, x2, y2};
    ctx->rt->FillRectangle(&rc, ctx->brush);
}

void d2d_fill_hgradient(D2DContext *ctx, float x1, float y1, float x2, float y2, uint32_t rgb_start, uint32_t rgb_end) {
    if (!ctx || !ctx->in_draw || !ctx->rt) return;

    D2D1_GRADIENT_STOP stops[2];
    stops[0].position = 0.0f;
    stops[0].color = color_from_rgb(rgb_start, 1.0f);
    stops[1].position = 1.0f;
    stops[1].color = color_from_rgb(rgb_end, 1.0f);

    ID2D1GradientStopCollection *coll = NULL;
    HRESULT hr = ctx->rt->CreateGradientStopCollection(
        stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &coll
    );
    if (FAILED(hr) || !coll) {
        d2d_fill_rect(ctx, x1, y1, x2, y2, rgb_start, 1.0f);
        return;
    }

    D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES lgp;
    lgp.startPoint.x = x1;
    lgp.startPoint.y = (y1 + y2) * 0.5f;
    lgp.endPoint.x = x2;
    lgp.endPoint.y = (y1 + y2) * 0.5f;

    ID2D1LinearGradientBrush *gbrush = NULL;
    hr = ctx->rt->CreateLinearGradientBrush(&lgp, NULL, coll, &gbrush);
    coll->Release();
    if (FAILED(hr) || !gbrush) {
        d2d_fill_rect(ctx, x1, y1, x2, y2, rgb_start, 1.0f);
        return;
    }

    D2D1_RECT_F rc = {x1, y1, x2, y2};
    ctx->rt->FillRectangle(&rc, gbrush);
    gbrush->Release();
}

void d2d_fill_round_rect(D2DContext *ctx, float x1, float y1, float x2, float y2, float rx, float ry, uint32_t rgb, float alpha) {
    if (!ctx || !ctx->in_draw || !ctx->rt || !ctx->brush) return;
    D2D1_COLOR_F col = color_from_rgb(rgb, alpha);
    ctx->brush->SetColor(&col);
    D2D1_ROUNDED_RECT rr;
    rr.rect.left = x1;
    rr.rect.top = y1;
    rr.rect.right = x2;
    rr.rect.bottom = y2;
    rr.radiusX = rx;
    rr.radiusY = ry;
    ctx->rt->FillRoundedRectangle(&rr, ctx->brush);
}

void d2d_stroke_round_rect(D2DContext *ctx, float x1, float y1, float x2, float y2, float rx, float ry, uint32_t rgb, float alpha, float stroke_w) {
    if (!ctx || !ctx->in_draw || !ctx->rt || !ctx->brush || stroke_w <= 0.0f) return;
    D2D1_COLOR_F col = color_from_rgb(rgb, alpha);
    ctx->brush->SetColor(&col);
    float half = stroke_w * 0.5f;
    D2D1_ROUNDED_RECT rr;
    rr.rect.left = x1 + half;
    rr.rect.top = y1 + half;
    rr.rect.right = x2 - half;
    rr.rect.bottom = y2 - half;
    rr.radiusX = rx > half ? (rx - half) : 0.0f;
    rr.radiusY = ry > half ? (ry - half) : 0.0f;
    ctx->rt->DrawRoundedRectangle(&rr, ctx->brush, stroke_w, NULL);
}

void d2d_fill_ellipse(D2DContext *ctx, float cx, float cy, float rx, float ry, uint32_t rgb, float alpha) {
    if (!ctx || !ctx->in_draw || !ctx->rt || !ctx->brush) return;
    D2D1_COLOR_F col = color_from_rgb(rgb, alpha);
    ctx->brush->SetColor(&col);
    D2D1_ELLIPSE el;
    el.point.x = cx;
    el.point.y = cy;
    el.radiusX = rx;
    el.radiusY = ry;
    ctx->rt->FillEllipse(&el, ctx->brush);
}

void d2d_draw_line(D2DContext *ctx, float x1, float y1, float x2, float y2, uint32_t rgb, float alpha, float stroke_w, int round_cap) {
    if (!ctx || !ctx->in_draw || !ctx->rt || !ctx->brush || stroke_w <= 0.0f) return;
    D2D1_COLOR_F col = color_from_rgb(rgb, alpha);
    ctx->brush->SetColor(&col);
    D2D1_POINT_2F p0 = {x1, y1};
    D2D1_POINT_2F p1 = {x2, y2};
    ctx->rt->DrawLine(p0, p1, ctx->brush, stroke_w, round_cap ? ctx->round_stroke : NULL);
}

void d2d_draw_text(
    D2DContext     *ctx,
    const uint16_t *text,
    int             text_len,
    const uint16_t *family,
    float           size_px,
    int             weight,
    uint32_t        rgb,
    float           alpha,
    float           x1,
    float           y1,
    float           x2,
    float           y2,
    int             halign,
    int             valign,
    int             wrap,
    int             ellipsis,
    int             aa_mode
) {
    if (!ctx || !ctx->in_draw || !ctx->rt || !ctx->brush || !text || text_len <= 0) return;

    IDWriteTextFormat *fmt = get_or_create_text_format(ctx, family, size_px, weight, halign, valign, wrap, ellipsis);
    if (!fmt) return;

    D2D1_TEXT_ANTIALIAS_MODE prev = D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE;
    if (aa_mode == D2D_TEXT_AA_CLEARTYPE) {
        ctx->rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    } else if (aa_mode == D2D_TEXT_AA_DEFAULT) {
        ctx->rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_DEFAULT);
    } else {
        ctx->rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    }

    D2D1_COLOR_F col = color_from_rgb(rgb, alpha);
    ctx->brush->SetColor(&col);

    D2D1_RECT_F rc = {x1, y1, x2, y2};
    ctx->rt->DrawText(
        (const WCHAR *)text,
        (UINT32)text_len,
        fmt,
        &rc,
        ctx->brush,
        D2D1_DRAW_TEXT_OPTIONS_CLIP,
        DWRITE_MEASURING_MODE_NATURAL
    );

    if (aa_mode != D2D_TEXT_AA_GRAYSCALE) {
        ctx->rt->SetTextAntialiasMode(prev);
    }
}

float d2d_measure_text_height(
    D2DContext     *ctx,
    const uint16_t *text,
    int             text_len,
    const uint16_t *family,
    float           size_px,
    int             weight,
    float           max_w
) {
    if (!(size_px >= 4.0f)) size_px = 4.0f;
    if (size_px > 512.0f) size_px = 512.0f;
    if (!ctx || !ctx->dwrite || !text || text_len <= 0 || !(max_w > 1.0f)) return size_px * 1.35f;
    IDWriteTextFormat *fmt = get_or_create_text_format(ctx, family, size_px, weight, D2D_HALIGN_LEFT, D2D_VALIGN_TOP, 1, 0);
    if (!fmt) return size_px * 1.35f;

    IDWriteTextLayout *layout = NULL;
    HRESULT hr = ctx->dwrite->CreateTextLayout(
        (const WCHAR *)text,
        (UINT32)text_len,
        fmt,
        max_w,
        100000.0f,
        &layout
    );
    if (FAILED(hr) || !layout) return size_px * 1.35f;

    DWRITE_TEXT_METRICS metrics;
    memset(&metrics, 0, sizeof(metrics));
    hr = layout->GetMetrics(&metrics);
    layout->Release();
    if (FAILED(hr) || metrics.height <= 0.0f) return size_px * 1.35f;
    return metrics.height;
}

int d2d_set_emblem_bgra(D2DContext *ctx, int w, int h, const uint8_t *bgra_premul) {
    if (!ctx || w <= 0 || h <= 0 || w > 4096 || h > 4096 || !bgra_premul) return 0;
    size_t nbytes = (size_t)w * (size_t)h * 4;
    if (ctx->emblem_bmp) {
        ctx->emblem_bmp->Release();
        ctx->emblem_bmp = NULL;
    }
    if (ctx->emblem_pixels) {
        HeapFree(GetProcessHeap(), 0, ctx->emblem_pixels);
        ctx->emblem_pixels = NULL;
    }
    ctx->emblem_w = 0;
    ctx->emblem_h = 0;
    ctx->emblem_pixels = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, nbytes);
    if (!ctx->emblem_pixels) return 0;
    memcpy(ctx->emblem_pixels, bgra_premul, nbytes);
    ctx->emblem_w = w;
    ctx->emblem_h = h;
    return SUCCEEDED(upload_emblem_bitmap(ctx)) ? 1 : 0;
}

void d2d_draw_emblem(D2DContext *ctx, float x, float y, float w, float h) {
    if (!ctx || !ctx->in_draw || !ctx->rt || !ctx->emblem_bmp) return;
    D2D1_RECT_F dst = {x, y, x + w, y + h};
    ctx->rt->DrawBitmap(
        ctx->emblem_bmp,
        &dst,
        1.0f,
        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
        NULL
    );
}

} /* extern "C" */
