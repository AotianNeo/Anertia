#ifndef ANERTIA_D2D_BRIDGE_WINDOWS_H
#define ANERTIA_D2D_BRIDGE_WINDOWS_H

#include <stdint.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct D2DContext D2DContext;

/* Alignment & text options */
#define D2D_HALIGN_LEFT   0
#define D2D_HALIGN_CENTER 1
#define D2D_HALIGN_RIGHT  2

#define D2D_VALIGN_TOP    0
#define D2D_VALIGN_CENTER 1
#define D2D_VALIGN_BOTTOM 2

#define D2D_TEXT_AA_DEFAULT   0
#define D2D_TEXT_AA_CLEARTYPE 1
#define D2D_TEXT_AA_GRAYSCALE 2

D2DContext *d2d_create(char *err_buf, int err_buf_len);
void        d2d_destroy(D2DContext *ctx);

int  d2d_begin_dc(D2DContext *ctx, uintptr_t target_dc, int dst_x, int dst_y, int w, int h);
int  d2d_end_dc(D2DContext *ctx);

void d2d_push_clip(D2DContext *ctx, float x1, float y1, float x2, float y2);
void d2d_pop_clip(D2DContext *ctx);

void d2d_fill_rect(D2DContext *ctx, float x1, float y1, float x2, float y2, uint32_t rgb, float alpha);
void d2d_fill_hgradient(D2DContext *ctx, float x1, float y1, float x2, float y2, uint32_t rgb_start, uint32_t rgb_end);
void d2d_fill_round_rect(D2DContext *ctx, float x1, float y1, float x2, float y2, float rx, float ry, uint32_t rgb, float alpha);
void d2d_stroke_round_rect(D2DContext *ctx, float x1, float y1, float x2, float y2, float rx, float ry, uint32_t rgb, float alpha, float stroke_w);
void d2d_fill_ellipse(D2DContext *ctx, float cx, float cy, float rx, float ry, uint32_t rgb, float alpha);
void d2d_draw_line(D2DContext *ctx, float x1, float y1, float x2, float y2, uint32_t rgb, float alpha, float stroke_w, int round_cap);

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
);

float d2d_measure_text_height(
    D2DContext     *ctx,
    const uint16_t *text,
    int             text_len,
    const uint16_t *family,
    float           size_px,
    int             weight,
    float           max_w
);

int  d2d_set_emblem_bgra(D2DContext *ctx, int w, int h, const uint8_t *bgra_premul);
void d2d_draw_emblem(D2DContext *ctx, float x, float y, float w, float h);

#ifdef __cplusplus
}
#endif

#endif /* ANERTIA_D2D_BRIDGE_WINDOWS_H */
