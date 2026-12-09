// Pure Direct2D + DirectWrite rendering bridge for Anertia GUI (compiled with CGO + Zig, zero STL, zero GDI fallback).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <stdlib.h>

#include "d2d_bridge_windows.h"

struct anertia_d2d_ctx {
    ID2D1Factory*        d2dFactory;
    IDWriteFactory*      dwriteFactory;
    ID2D1DCRenderTarget* rt;
    ID2D1SolidColorBrush* brush;
    ID2D1StrokeStyle*    roundStroke;
    IDWriteTextFormat*   fonts[D2D_FONT_COUNT];
    IDWriteInlineObject* trimSigns[D2D_FONT_COUNT];
};

static inline D2D1_COLOR_F colorref_to_d2d(uint32_t cr) {
    D2D1_COLOR_F c;
    c.r = (float)(cr & 0xFFu) / 255.0f;
    c.g = (float)((cr >> 8) & 0xFFu) / 255.0f;
    c.b = (float)((cr >> 16) & 0xFFu) / 255.0f;
    c.a = 1.0f;
    return c;
}

static void release_fonts(anertia_d2d_ctx* ctx) {
    if (!ctx) return;
    for (int i = 0; i < D2D_FONT_COUNT; ++i) {
        if (ctx->trimSigns[i]) {
            ctx->trimSigns[i]->Release();
            ctx->trimSigns[i] = NULL;
        }
        if (ctx->fonts[i]) {
            ctx->fonts[i]->Release();
            ctx->fonts[i] = NULL;
        }
    }
}

extern "C" {

anertia_d2d_ctx* d2d_create(void) {
    anertia_d2d_ctx* ctx = (anertia_d2d_ctx*)calloc(1, sizeof(anertia_d2d_ctx));
    if (!ctx) return NULL;

    D2D1_FACTORY_OPTIONS opts;
    opts.debugLevel = D2D1_DEBUG_LEVEL_NONE;
    HRESULT hr = D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED,
        __uuidof(ID2D1Factory),
        &opts,
        (void**)&ctx->d2dFactory
    );
    if (FAILED(hr) || !ctx->d2dFactory) {
        d2d_destroy(ctx);
        return NULL;
    }

    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        (IUnknown**)&ctx->dwriteFactory
    );
    if (FAILED(hr) || !ctx->dwriteFactory) {
        d2d_destroy(ctx);
        return NULL;
    }

    D2D1_RENDER_TARGET_PROPERTIES props;
    props.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
    props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    props.dpiX = 96.0f;
    props.dpiY = 96.0f;
    props.usage = D2D1_RENDER_TARGET_USAGE_NONE;
    props.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;

    hr = ctx->d2dFactory->CreateDCRenderTarget(&props, &ctx->rt);
    if (FAILED(hr) || !ctx->rt) {
        d2d_destroy(ctx);
        return NULL;
    }

    ctx->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    ctx->rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    D2D1_COLOR_F white = { 1.0f, 1.0f, 1.0f, 1.0f };
    hr = ctx->rt->CreateSolidColorBrush(white, &ctx->brush);
    if (FAILED(hr) || !ctx->brush) {
        d2d_destroy(ctx);
        return NULL;
    }

    D2D1_STROKE_STYLE_PROPERTIES sp;
    sp.startCap = D2D1_CAP_STYLE_ROUND;
    sp.endCap = D2D1_CAP_STYLE_ROUND;
    sp.dashCap = D2D1_CAP_STYLE_ROUND;
    sp.lineJoin = D2D1_LINE_JOIN_ROUND;
    sp.miterLimit = 10.0f;
    sp.dashStyle = D2D1_DASH_STYLE_SOLID;
    sp.dashOffset = 0.0f;
    (void)ctx->d2dFactory->CreateStrokeStyle(&sp, NULL, 0, &ctx->roundStroke);

    return ctx;
}

void d2d_destroy(anertia_d2d_ctx* ctx) {
    if (!ctx) return;
    release_fonts(ctx);
    if (ctx->roundStroke) { ctx->roundStroke->Release(); ctx->roundStroke = NULL; }
    if (ctx->brush)       { ctx->brush->Release();       ctx->brush = NULL; }
    if (ctx->rt)          { ctx->rt->Release();          ctx->rt = NULL; }
    if (ctx->dwriteFactory) { ctx->dwriteFactory->Release(); ctx->dwriteFactory = NULL; }
    if (ctx->d2dFactory)  { ctx->d2dFactory->Release();  ctx->d2dFactory = NULL; }
    free(ctx);
}

static int make_font(anertia_d2d_ctx* ctx, int slot, const wchar_t* face, const wchar_t* locale,
                     float pt, DWRITE_FONT_WEIGHT weight, int dpi) {
    float px = pt * (float)dpi / 72.0f;
    IDWriteTextFormat* fmt = NULL;
    HRESULT hr = ctx->dwriteFactory->CreateTextFormat(
        face,
        NULL,
        weight,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        px,
        locale ? locale : L"en-US",
        &fmt
    );
    if (FAILED(hr) || !fmt) return 0;

    IDWriteInlineObject* sign = NULL;
    (void)ctx->dwriteFactory->CreateEllipsisTrimmingSign(fmt, &sign);
    ctx->fonts[slot] = fmt;
    ctx->trimSigns[slot] = sign;
    return 1;
}

int d2d_rebuild_fonts(anertia_d2d_ctx* ctx, const uint16_t* ui_font, const uint16_t* locale_name, int dpi) {
    if (!ctx || !ctx->dwriteFactory) return 0;
    if (dpi < 96) dpi = 96;
    release_fonts(ctx);

    const wchar_t* ui  = (ui_font && ui_font[0]) ? (const wchar_t*)ui_font : L"Segoe UI";
    const wchar_t* loc = (locale_name && locale_name[0]) ? (const wchar_t*)locale_name : L"en-US";

    int ok = 1;
    ok &= make_font(ctx, D2D_FONT_HERO_TITLE, L"Segoe UI", loc, 16.5f, DWRITE_FONT_WEIGHT_BOLD,      dpi);
    ok &= make_font(ctx, D2D_FONT_HERO_SUB,   ui,          loc,  9.2f, DWRITE_FONT_WEIGHT_REGULAR,   dpi);
    ok &= make_font(ctx, D2D_FONT_SECTION,    ui,          loc, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, dpi);
    ok &= make_font(ctx, D2D_FONT_BODY,       ui,          loc,  9.2f, DWRITE_FONT_WEIGHT_REGULAR,   dpi);
    ok &= make_font(ctx, D2D_FONT_BODY_BOLD,  ui,          loc,  9.2f, DWRITE_FONT_WEIGHT_SEMI_BOLD, dpi);
    ok &= make_font(ctx, D2D_FONT_SMALL,      ui,          loc,  8.3f, DWRITE_FONT_WEIGHT_REGULAR,   dpi);
    ok &= make_font(ctx, D2D_FONT_SMALL_BOLD, ui,          loc,  8.3f, DWRITE_FONT_WEIGHT_SEMI_BOLD, dpi);
    ok &= make_font(ctx, D2D_FONT_MONO,       L"Consolas", loc,  8.8f, DWRITE_FONT_WEIGHT_REGULAR,   dpi);
    return ok;
}

int d2d_begin_dc(anertia_d2d_ctx* ctx, uintptr_t hdc, int w, int h) {
    if (!ctx || !ctx->rt || !hdc || w <= 0 || h <= 0) return 0;
    RECT rc = { 0, 0, w, h };
    HRESULT hr = ctx->rt->BindDC((HDC)hdc, &rc);
    if (FAILED(hr)) return 0;
    ctx->rt->BeginDraw();
    D2D1_MATRIX_3X2_F id = { 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f };
    ctx->rt->SetTransform(&id);
    ctx->rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    ctx->rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return 1;
}

int d2d_end_dc(anertia_d2d_ctx* ctx) {
    if (!ctx || !ctx->rt) return 0;
    HRESULT hr = ctx->rt->EndDraw();
    return SUCCEEDED(hr) ? 1 : 0;
}

void d2d_fill_rect(anertia_d2d_ctx* ctx, int x1, int y1, int x2, int y2, uint32_t colorref) {
    if (!ctx || !ctx->rt || !ctx->brush) return;
    ctx->brush->SetColor(colorref_to_d2d(colorref));
    D2D1_RECT_F r = { (float)x1, (float)y1, (float)x2, (float)y2 };
    ctx->rt->FillRectangle(&r, ctx->brush);
}

void d2d_fill_hgradient(anertia_d2d_ctx* ctx, int x1, int y1, int x2, int y2, uint32_t col_left, uint32_t col_right) {
    if (!ctx || !ctx->rt) return;
    D2D1_GRADIENT_STOP stops[2];
    stops[0].position = 0.0f;
    stops[0].color = colorref_to_d2d(col_left);
    stops[1].position = 1.0f;
    stops[1].color = colorref_to_d2d(col_right);

    ID2D1GradientStopCollection* sc = NULL;
    HRESULT hr = ctx->rt->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &sc);
    if (FAILED(hr) || !sc) {
        d2d_fill_rect(ctx, x1, y1, x2, y2, col_left);
        return;
    }

    D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES lgp;
    lgp.startPoint.x = (float)x1;
    lgp.startPoint.y = (float)y1;
    lgp.endPoint.x = (float)x2;
    lgp.endPoint.y = (float)y1;

    ID2D1LinearGradientBrush* lgb = NULL;
    hr = ctx->rt->CreateLinearGradientBrush(&lgp, NULL, sc, &lgb);
    sc->Release();
    if (FAILED(hr) || !lgb) {
        d2d_fill_rect(ctx, x1, y1, x2, y2, col_left);
        return;
    }

    D2D1_RECT_F r = { (float)x1, (float)y1, (float)x2, (float)y2 };
    ctx->rt->FillRectangle(&r, lgb);
    lgb->Release();
}

void d2d_draw_round_rect(anertia_d2d_ctx* ctx, int x1, int y1, int x2, int y2,
                         float radius, uint32_t fill_col, uint32_t border_col, float stroke_w) {
    if (!ctx || !ctx->rt || !ctx->brush) return;
    float inset = (stroke_w > 0.0f) ? (stroke_w * 0.5f) : 0.0f;
    D2D1_ROUNDED_RECT rr;
    rr.rect.left   = (float)x1 + inset;
    rr.rect.top    = (float)y1 + inset;
    rr.rect.right  = (float)x2 - inset;
    rr.rect.bottom = (float)y2 - inset;
    rr.radiusX     = radius;
    rr.radiusY     = radius;

    ctx->brush->SetColor(colorref_to_d2d(fill_col));
    ctx->rt->FillRoundedRectangle(&rr, ctx->brush);

    if (stroke_w > 0.0f && border_col != fill_col) {
        ctx->brush->SetColor(colorref_to_d2d(border_col));
        ctx->rt->DrawRoundedRectangle(&rr, ctx->brush, stroke_w, NULL);
    }
}

void d2d_fill_ellipse(anertia_d2d_ctx* ctx, float cx, float cy, float rx, float ry, uint32_t colorref) {
    if (!ctx || !ctx->rt || !ctx->brush) return;
    D2D1_ELLIPSE el;
    el.point.x = cx;
    el.point.y = cy;
    el.radiusX = rx;
    el.radiusY = ry;
    ctx->brush->SetColor(colorref_to_d2d(colorref));
    ctx->rt->FillEllipse(&el, ctx->brush);
}

void d2d_draw_line(anertia_d2d_ctx* ctx, float x1, float y1, float x2, float y2, uint32_t colorref, float stroke_w) {
    if (!ctx || !ctx->rt || !ctx->brush) return;
    D2D1_POINT_2F p1 = { x1, y1 };
    D2D1_POINT_2F p2 = { x2, y2 };
    ctx->brush->SetColor(colorref_to_d2d(colorref));
    ctx->rt->DrawLine(p1, p2, ctx->brush, stroke_w, ctx->roundStroke);
}

void d2d_draw_checkmark(anertia_d2d_ctx* ctx, float x1, float y1, float x2, float y2, float x3, float y3,
                        uint32_t colorref, float stroke_w) {
    if (!ctx || !ctx->rt || !ctx->brush) return;
    ID2D1PathGeometry* geom = NULL;
    if (FAILED(ctx->d2dFactory->CreatePathGeometry(&geom)) || !geom) return;
    ID2D1GeometrySink* sink = NULL;
    if (SUCCEEDED(geom->Open(&sink)) && sink) {
        D2D1_POINT_2F p1 = { x1, y1 };
        D2D1_POINT_2F p2 = { x2, y2 };
        D2D1_POINT_2F p3 = { x3, y3 };
        sink->BeginFigure(p1, D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(p2);
        sink->AddLine(p3);
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        sink->Release();

        ctx->brush->SetColor(colorref_to_d2d(colorref));
        ctx->rt->DrawGeometry(geom, ctx->brush, stroke_w, ctx->roundStroke);
    }
    geom->Release();
}

void d2d_draw_text(anertia_d2d_ctx* ctx, int font_id, uint32_t colorref, const uint16_t* text, int text_len,
                   int x1, int y1, int x2, int y2, int align_h, int vcenter, int ellipsis) {
    if (!ctx || !ctx->rt || !ctx->brush || !text || text_len <= 0) return;
    if (font_id < 0 || font_id >= D2D_FONT_COUNT) font_id = D2D_FONT_BODY;
    IDWriteTextFormat* fmt = ctx->fonts[font_id];
    if (!fmt) return;

    DWRITE_TEXT_ALIGNMENT ta = DWRITE_TEXT_ALIGNMENT_LEADING;
    if (align_h == D2D_ALIGN_CENTER) ta = DWRITE_TEXT_ALIGNMENT_CENTER;
    else if (align_h == D2D_ALIGN_RIGHT) ta = DWRITE_TEXT_ALIGNMENT_TRAILING;
    fmt->SetTextAlignment(ta);
    fmt->SetParagraphAlignment(vcenter ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER : DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    DWRITE_TRIMMING trim;
    trim.granularity = ellipsis ? DWRITE_TRIMMING_GRANULARITY_CHARACTER : DWRITE_TRIMMING_GRANULARITY_NONE;
    trim.delimiter = 0;
    trim.delimiterCount = 0;
    fmt->SetTrimming(&trim, ellipsis ? ctx->trimSigns[font_id] : NULL);

    D2D1_RECT_F r = { (float)x1, (float)y1, (float)x2, (float)y2 };
    ctx->brush->SetColor(colorref_to_d2d(colorref));
    ctx->rt->DrawText(
        (const WCHAR*)text,
        (UINT32)text_len,
        fmt,
        &r,
        ctx->brush,
        D2D1_DRAW_TEXT_OPTIONS_CLIP,
        DWRITE_MEASURING_MODE_NATURAL
    );
}

void d2d_draw_text_multiline(anertia_d2d_ctx* ctx, int font_id, uint32_t colorref, const uint16_t* text, int text_len,
                             int x1, int y1, int x2, int y2) {
    if (!ctx || !ctx->rt || !ctx->brush || !text || text_len <= 0) return;
    if (font_id < 0 || font_id >= D2D_FONT_COUNT) font_id = D2D_FONT_MONO;
    IDWriteTextFormat* fmt = ctx->fonts[font_id];
    if (!fmt) return;

    fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);

    DWRITE_TRIMMING trim = { DWRITE_TRIMMING_GRANULARITY_NONE, 0, 0 };
    fmt->SetTrimming(&trim, NULL);

    D2D1_RECT_F r = { (float)x1, (float)y1, (float)x2, (float)y2 };
    ctx->brush->SetColor(colorref_to_d2d(colorref));
    ctx->rt->DrawText(
        (const WCHAR*)text,
        (UINT32)text_len,
        fmt,
        &r,
        ctx->brush,
        D2D1_DRAW_TEXT_OPTIONS_CLIP,
        DWRITE_MEASURING_MODE_NATURAL
    );
}

} // extern "C"
