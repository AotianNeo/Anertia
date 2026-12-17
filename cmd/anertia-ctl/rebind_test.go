package main

import (
	"strings"
	"testing"
)

func TestLayoutChangeIsIndependentOfSerialConfirmation(t *testing.T) {
	base := "--drive C: --previous-serial 0x1234"
	for _, suffix := range []string{"", " --confirm-layout-change=false", " --confirm-layout-change"} {
		d, s, layout, err := parseRebind(strings.Fields(base + suffix))
		if err != nil || d != "C:" || s != 0x1234 || layout != (suffix == " --confirm-layout-change") {
			t.Fatalf("%q: %v %v %v %v", suffix, d, s, layout, err)
		}
	}
	if _, _, _, err := parseRebind(strings.Fields("--drive C: --confirm-layout-change")); err == nil {
		t.Fatal("a layout confirmation must not waive the serial requirement")
	}
}
