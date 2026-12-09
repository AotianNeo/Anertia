package main

import (
	"strings"
	"testing"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func TestFormatFlagsIncludesCowPinned(t *testing.T) {
	flags := ioctl.VolFlagRotational |
		ioctl.VolFlagCachingActive |
		ioctl.VolFlagDeferWrite |
		ioctl.VolFlagCowLogAttached |
		ioctl.VolFlagCowPinned

	got := formatFlags(flags)
	want := "HDD | ACTIVE | DEFER-WRITE | SEQ-COW-LOG | COW-PINNED"
	if got != want {
		t.Fatalf("formatFlags = %q, want %q", got, want)
	}

	withoutPin := formatFlags(flags &^ ioctl.VolFlagCowPinned)
	if strings.Contains(withoutPin, "COW-PINNED") {
		t.Fatalf("unexpected COW-PINNED when VolFlagCowPinned unset: %q", withoutPin)
	}
}
