//go:build windows

package main

/*
#cgo windows CXXFLAGS: -O2 -fno-exceptions -fno-rtti
#cgo windows LDFLAGS: -ld2d1 -ldwrite -lgdi32 -lole32 -luuid
#include "d2d_bridge_windows.h"
*/
import "C"

import (
	"fmt"
	"math"
	"syscall"
	"unicode/utf16"
	"unsafe"
)

type d2dRenderer struct {
	ctx *C.D2DContext
}

func newD2DRenderer() (*d2dRenderer, error) {
	var errBuf [256]C.char
	ctx := C.d2d_create(&errBuf[0], C.int(len(errBuf)))
	if ctx == nil {
		return nil, fmt.Errorf("%s", C.GoString(&errBuf[0]))
	}
	r := &d2dRenderer{ctx: ctx}
	r.uploadAnertiaEmblem(128)
	return r, nil
}

func (r *d2dRenderer) Close() {
	if r != nil && r.ctx != nil {
		C.d2d_destroy(r.ctx)
		r.ctx = nil
	}
}

func (r *d2dRenderer) BeginDC(hdc uintptr, dstX, dstY, w, h int32) bool {
	if r == nil || r.ctx == nil {
		return false
	}
	return C.d2d_begin_dc(r.ctx, C.uintptr_t(hdc), C.int(dstX), C.int(dstY), C.int(w), C.int(h)) != 0
}

func (r *d2dRenderer) EndDC() bool {
	if r == nil || r.ctx == nil {
		return false
	}
	return C.d2d_end_dc(r.ctx) != 0
}

func (r *d2dRenderer) PushClip(x1, y1, x2, y2 float32) {
	C.d2d_push_clip(r.ctx, C.float(x1), C.float(y1), C.float(x2), C.float(y2))
}

func (r *d2dRenderer) PopClip() {
	C.d2d_pop_clip(r.ctx)
}

func (r *d2dRenderer) FillRect(x1, y1, x2, y2 float32, col uint32, alpha float32) {
	C.d2d_fill_rect(r.ctx, C.float(x1), C.float(y1), C.float(x2), C.float(y2), C.uint32_t(col), C.float(alpha))
}

func (r *d2dRenderer) FillHGradient(x1, y1, x2, y2 float32, colStart, colEnd uint32) {
	C.d2d_fill_hgradient(r.ctx, C.float(x1), C.float(y1), C.float(x2), C.float(y2), C.uint32_t(colStart), C.uint32_t(colEnd))
}

func (r *d2dRenderer) FillRoundRect(x1, y1, x2, y2, rad float32, col uint32, alpha float32) {
	C.d2d_fill_round_rect(r.ctx, C.float(x1), C.float(y1), C.float(x2), C.float(y2), C.float(rad), C.float(rad), C.uint32_t(col), C.float(alpha))
}

func (r *d2dRenderer) StrokeRoundRect(x1, y1, x2, y2, rad float32, col uint32, alpha, strokeW float32) {
	C.d2d_stroke_round_rect(r.ctx, C.float(x1), C.float(y1), C.float(x2), C.float(y2), C.float(rad), C.float(rad), C.uint32_t(col), C.float(alpha), C.float(strokeW))
}

func (r *d2dRenderer) DrawCard(x1, y1, x2, y2, rad float32, fillCol, borderCol uint32, strokeW float32) {
	r.FillRoundRect(x1, y1, x2, y2, rad, fillCol, 1.0)
	if borderCol != fillCol && strokeW > 0 {
		r.StrokeRoundRect(x1, y1, x2, y2, rad, borderCol, 1.0, strokeW)
	}
}

func (r *d2dRenderer) FillEllipse(cx, cy, rx, ry float32, col uint32, alpha float32) {
	C.d2d_fill_ellipse(r.ctx, C.float(cx), C.float(cy), C.float(rx), C.float(ry), C.uint32_t(col), C.float(alpha))
}

func (r *d2dRenderer) DrawLine(x1, y1, x2, y2 float32, col uint32, alpha, strokeW float32, roundCap bool) {
	rc := C.int(0)
	if roundCap {
		rc = 1
	}
	C.d2d_draw_line(r.ctx, C.float(x1), C.float(y1), C.float(x2), C.float(y2), C.uint32_t(col), C.float(alpha), C.float(strokeW), rc)
}

func (r *d2dRenderer) DrawText(text, family string, sizePx float32, weight int, col uint32, x1, y1, x2, y2 float32, halign, valign int, wrap, ellipsis bool) {
	if text == "" {
		return
	}
	txtU16 := utf16.Encode([]rune(text))
	if len(txtU16) == 0 {
		return
	}
	famU16, _ := syscall.UTF16FromString(family)
	if len(famU16) == 0 {
		famU16 = []uint16{'S', 'e', 'g', 'o', 'e', ' ', 'U', 'I', 0}
	}
	wFlag := C.int(0)
	if wrap {
		wFlag = 1
	}
	eFlag := C.int(0)
	if ellipsis {
		eFlag = 1
	}
	C.d2d_draw_text(
		r.ctx,
		(*C.uint16_t)(unsafe.Pointer(&txtU16[0])),
		C.int(len(txtU16)),
		(*C.uint16_t)(unsafe.Pointer(&famU16[0])),
		C.float(sizePx),
		C.int(weight),
		C.uint32_t(col),
		C.float(1.0),
		C.float(x1), C.float(y1), C.float(x2), C.float(y2),
		C.int(halign), C.int(valign),
		wFlag, eFlag,
		C.D2D_TEXT_AA_GRAYSCALE,
	)
}

func (r *d2dRenderer) MeasureTextHeight(text, family string, sizePx float32, weight int, maxW float32) float32 {
	if text == "" {
		return sizePx * 1.35
	}
	txtU16 := utf16.Encode([]rune(text))
	if len(txtU16) == 0 {
		return sizePx * 1.35
	}
	famU16, _ := syscall.UTF16FromString(family)
	if len(famU16) == 0 {
		famU16 = []uint16{'C', 'o', 'n', 's', 'o', 'l', 'a', 's', 0}
	}
	h := C.d2d_measure_text_height(
		r.ctx,
		(*C.uint16_t)(unsafe.Pointer(&txtU16[0])),
		C.int(len(txtU16)),
		(*C.uint16_t)(unsafe.Pointer(&famU16[0])),
		C.float(sizePx),
		C.int(weight),
		C.float(maxW),
	)
	return float32(h)
}

func (r *d2dRenderer) DrawEmblem(x, y, w, h float32) {
	C.d2d_draw_emblem(r.ctx, C.float(x), C.float(y), C.float(w), C.float(h))
}

// uploadAnertiaEmblem renders the bespoke 4x-supersampled Anertia SDF emblem into a
// premultiplied BGRA Direct2D bitmap so Hero rendering is 100% Direct2D native at 200%+ HiDPI.
func (r *d2dRenderer) uploadAnertiaEmblem(size int) {
	const ss = 4
	fw := float64(size * ss)
	buf := make([]byte, size*size*4)

	clamp01 := func(v float64) float64 {
		if v < 0 {
			return 0
		}
		if v > 1 {
			return 1
		}
		return v
	}
	lerp := func(a, b, t float64) float64 { return a + (b-a)*t }
	clampU8 := func(v float64) byte {
		if v < 0 {
			return 0
		}
		if v > 255 {
			return 255
		}
		return byte(math.Round(v))
	}

	sample := func(x, y float64) (cr, cg, cb, ca float64) {
		ax, ay := math.Abs(x)-0.66, math.Abs(y)-0.66
		dx, dy := math.Max(ax, 0), math.Max(ay, 0)
		sdBox := math.Hypot(dx, dy) + math.Min(math.Max(ax, ay), 0) - 0.24
		if sdBox > 0 {
			return 0, 0, 0, 0
		}
		t := clamp01((x*0.5 + y*0.45 + 1.0) * 0.5)
		rr := lerp(11, 18, t)
		gg := lerp(16, 44, t)
		bb := lerp(30, 86, t)
		if sdBox > -0.048 {
			rim := clamp01((sdBox + 0.048) / 0.048)
			rr = lerp(rr, 86, rim*0.35)
			gg = lerp(gg, 165, rim*0.35)
			bb = lerp(bb, 248, rim*0.35)
		}
		if x <= -0.03 {
			rad := math.Hypot(x+0.12, y)
			for _, ringR := range []float64{0.26, 0.44, 0.62} {
				d := math.Abs(rad - ringR)
				if d < 0.055 {
					alpha := clamp01(1.0 - d/0.055)
					rr = lerp(rr, 175, alpha*0.85)
					gg = lerp(gg, 208, alpha*0.85)
					bb = lerp(bb, 245, alpha*0.85)
				}
			}
		}
		if x >= 0.04 && x <= 0.68 {
			for idx, by := range []float64{-0.30, 0.0, 0.30} {
				thick := 0.045
				if idx == 1 {
					thick = 0.068
				}
				d := math.Abs(y - by)
				if d < thick {
					alpha := clamp01(1.0 - d/thick)
					if idx == 1 {
						rr = lerp(rr, 255, alpha)
						gg = lerp(gg, 255, alpha)
						bb = lerp(bb, 255, alpha)
					} else {
						rr = lerp(rr, 96, alpha*0.85)
						gg = lerp(gg, 192, alpha*0.85)
						bb = lerp(bb, 255, alpha*0.85)
					}
				}
			}
		}
		if math.Abs(x) <= 0.058 && math.Abs(y) <= 0.66 {
			rr, gg, bb = 255, 79, 0
		}
		coreD := math.Hypot(x, y)
		if coreD < 0.14 {
			a := clamp01(1.0 - coreD/0.14)
			rr = lerp(rr, 255, a)
			gg = lerp(gg, 236, a)
			bb = lerp(bb, 224, a)
		}
		return rr, gg, bb, 1.0
	}

	for py := 0; py < size; py++ {
		for px := 0; px < size; px++ {
			var rSum, gSum, bSum, aSum float64
			for sy := 0; sy < ss; sy++ {
				for sx := 0; sx < ss; sx++ {
					nx := ((float64(px*ss+sx)+0.5)/fw)*2.0 - 1.0
					ny := ((float64(py*ss+sy)+0.5)/fw)*2.0 - 1.0
					cr, cg, cb, ca := sample(nx, ny)
					rSum += cr * ca
					gSum += cg * ca
					bSum += cb * ca
					aSum += ca
				}
			}
			samples := float64(ss * ss)
			off := (py*size + px) * 4
			// Premultiplied BGRA for Direct2D D2D1_ALPHA_MODE_PREMULTIPLIED
			buf[off+0] = clampU8(bSum / samples)
			buf[off+1] = clampU8(gSum / samples)
			buf[off+2] = clampU8(rSum / samples)
			buf[off+3] = clampU8((aSum / samples) * 255.0)
		}
	}
	C.d2d_set_emblem_bgra(r.ctx, C.int(size), C.int(size), (*C.uint8_t)(unsafe.Pointer(&buf[0])))
}
