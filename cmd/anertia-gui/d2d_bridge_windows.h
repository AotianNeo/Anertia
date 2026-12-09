#ifndef ANERTIA_D2D_BRIDGE_WINDOWS_H
#define ANERTIA_D2D_BRIDGE_WINDOWS_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct anertia_d2d_ctx anertia_d2d_ctx;

enum {
    D2D_FONT_HERO_TITLE = 0,
    D2D_FONT_HERO_SUB   = 1,
    D2D_FONT_SECTION    = 2,
    D2D_FONT_BODY       = 3,
    D2D_FONT_BODY_BOLD  = 4,
    D2D_FONT_SMALL      = 5,
    D2D_FONT_SMALL_BOLD = 6,
    D2D_FONT_MONO       = 7,
    D2D_FONT_COUNT      = 8
};

enum {
    D2D_ALIGN_LEFT   = 0,
    D2D_ALIGN_CENTER = 1,
    D2D_ALIGN_RIGHT  = 2
};

anertia_d2d_ctx* d2d_create(void);
void d2d_destroy(anertia_d2d_ctx* ctx);
int  d2d_rebuild_fonts(anertia_d2d_ctx* ctx, const uint16_t* ui_font, const uint16_t* locale_name, int dpi);

int  d2d_begin_dc(anertia_d2d_ctx* ctx, uintptr_t hdc, int w, int h);
int  d2d_end_dc(anertia_d2d_ctx* ctx);

void d2d_fill_rect(anertia_d2d_ctx* ctx, int x1, int y1, int x2, int y2, uint32_t colorref);
void d2d_fill_hgradient(anertia_d2d_ctx* ctx, int x1, int y1, int x2, int y2, uint32_t col_left, uint32_t col_right);
void d2d_draw_round_rect(anertia_d2d_ctx* ctx, int x1, int y1, int x2, int y2, float radius, uint32_t fill_col, uint32_t border_col, float stroke_w);
void d2d_fill_ellipse(anertia_d2d_ctx* ctx, float cx, float cy, float rx, float ry, uint32_t colorref);
void d2d_draw_line(anertia_d2d_ctx* ctx, float x1, float y1, float x2, float y2, uint32_t colorref, float stroke_w);
void d2d_draw_checkmark(anertia_d2d_ctx* ctx, float x1, float y1, float x2, float y2, float x3, float y3, uint32_t colorref, float stroke_w);
void d2d_draw_text(anertia_d2d_ctx* ctx, int font_id, uint32_t colorref, const uint16_t* text, int text_len,
                   int x1, int y1, int x2, int y2, int align_h, int vcenter, int ellipsis);
void d2d_draw_text_multiline(anertia_d2d_ctx* ctx, int font_id, uint32_t colorref, const uint16_t* text, int text_len,
                             int x1, int y1, int x2, int y2);

#ifdef __cplusplus
}
#endif

#endif
