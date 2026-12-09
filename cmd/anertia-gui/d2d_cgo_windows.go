//go:build windows

package main

/*
#cgo windows CXXFLAGS: -std=c++17 -O2 -fno-exceptions -fno-rtti
#cgo windows LDFLAGS: -ld2d1 -ldwrite -lole32 -luuid
#include "d2d_bridge_windows.h"
*/
import "C"
import (
	"syscall"
	"unsafe"
)

const (
	fontHeroTitle int32 = C.D2D_FONT_HERO_TITLE
	fontHeroSub   int32 = C.D2D_FONT_HERO_SUB
	fontSection   int32 = C.D2D_FONT_SECTION
	fontBody      int32 = C.D2D_FONT_BODY
	fontBodyBold  int32 = C.D2D_FONT_BODY_BOLD
	fontSmall     int32 = C.D2D_FONT_SMALL
	fontSmallBold int32 = C.D2D_FONT_SMALL_BOLD
	fontMono      int32 = C.D2D_FONT_MONO
)

type d2dRenderer struct {
	ctx *C.anertia_d2d_ctx
}

func newD2DRenderer() *d2dRenderer {
	c := C.d2d_create()
	if c == nil {
		return nil
	}
	return &d2dRenderer{ctx: c}
}

func (r *d2dRenderer) Close() {
	if r != nil && r.ctx != nil {
		C.d2d_destroy(r.ctx)
		r.ctx = nil
	}
}

func (r *d2dRenderer) RebuildFonts(uiFont, locale string, dpi int32) bool {
	if r == nil || r.ctx == nil {
		return false
	}
	uf := syscall.StringToUTF16(uiFont)
	lc := syscall.StringToUTF16(locale)
	return C.d2d_rebuild_fonts(
		r.ctx,
		(*C.uint16_t)(unsafe.Pointer(&uf[0])),
		(*C.uint16_t)(unsafe.Pointer(&lc[0])),
		C.int(dpi),
	) != 0
}

func (r *d2dRenderer) BeginDC(hdc uintptr, w, h int32) bool {
	if r == nil || r.ctx == nil {
		return false
	}
	return C.d2d_begin_dc(r.ctx, C.uintptr_t(hdc), C.int(w), C.int(h)) != 0
}

func (r *d2dRenderer) EndDC() bool {
	if r == nil || r.ctx == nil {
		return false
	}
	return C.d2d_end_dc(r.ctx) != 0
}

func (r *d2dRenderer) FillRect(rc rect, col uint32) {
	C.d2d_fill_rect(r.ctx, C.int(rc.Left), C.int(rc.Top), C.int(rc.Right), C.int(rc.Bottom), C.uint32_t(col))
}

func (r *d2dRenderer) FillHGradient(x1, y1, x2, y2 int32, colLeft, colRight uint32) {
	C.d2d_fill_hgradient(r.ctx, C.int(x1), C.int(y1), C.int(x2), C.int(y2), C.uint32_t(colLeft), C.uint32_t(colRight))
}

func (r *d2dRenderer) DrawRoundRect(x1, y1, x2, y2 int32, radius float32, fillCol, borderCol uint32, strokeW float32) {
	C.d2d_draw_round_rect(r.ctx, C.int(x1), C.int(y1), C.int(x2), C.int(y2),
		C.float(radius), C.uint32_t(fillCol), C.uint32_t(borderCol), C.float(strokeW))
}

func (r *d2dRenderer) FillEllipse(cx, cy, rx, ry float32, col uint32) {
	C.d2d_fill_ellipse(r.ctx, C.float(cx), C.float(cy), C.float(rx), C.float(ry), C.uint32_t(col))
}

func (r *d2dRenderer) DrawLine(x1, y1, x2, y2 float32, col uint32, strokeW float32) {
	C.d2d_draw_line(r.ctx, C.float(x1), C.float(y1), C.float(x2), C.float(y2), C.uint32_t(col), C.float(strokeW))
}

func (r *d2dRenderer) DrawCheckmark(x1, y1, x2, y2, x3, y3 float32, col uint32, strokeW float32) {
	C.d2d_draw_checkmark(r.ctx, C.float(x1), C.float(y1), C.float(x2), C.float(y2), C.float(x3), C.float(y3),
		C.uint32_t(col), C.float(strokeW))
}

func (r *d2dRenderer) DrawText(fontID int32, col uint32, text string, rc rect, flags uint32) {
	u := syscall.StringToUTF16(text)
	if len(u) <= 1 {
		return
	}
	alignH := C.int(C.D2D_ALIGN_LEFT)
	if (flags & dtCenter) != 0 {
		alignH = C.D2D_ALIGN_CENTER
	} else if (flags & dtRight) != 0 {
		alignH = C.D2D_ALIGN_RIGHT
	}
	vcenter := C.int(0)
	if (flags & dtVCenter) != 0 {
		vcenter = 1
	}
	ellipsis := C.int(0)
	if (flags & dtEndEllipsis) != 0 {
		ellipsis = 1
	}
	C.d2d_draw_text(
		r.ctx,
		C.int(fontID),
		C.uint32_t(col),
		(*C.uint16_t)(unsafe.Pointer(&u[0])),
		C.int(len(u)-1),
		C.int(rc.Left), C.int(rc.Top), C.int(rc.Right), C.int(rc.Bottom),
		alignH, vcenter, ellipsis,
	)
}

func (r *d2dRenderer) DrawTextMultiline(fontID int32, col uint32, text string, rc rect) {
	u := syscall.StringToUTF16(text)
	if len(u) <= 1 {
		return
	}
	C.d2d_draw_text_multiline(
		r.ctx,
		C.int(fontID),
		C.uint32_t(col),
		(*C.uint16_t)(unsafe.Pointer(&u[0])),
		C.int(len(u)-1),
		C.int(rc.Left), C.int(rc.Top), C.int(rc.Right), C.int(rc.Bottom),
	)
}
