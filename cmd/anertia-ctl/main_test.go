package main

import (
	"strings"
	"testing"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func TestFormatFlagsIncludesCowPinnedAndSystemScope(t *testing.T) {
	flags := ioctl.VolFlagRotational |
		ioctl.VolFlagCachingActive |
		ioctl.VolFlagDeferWrite |
		ioctl.VolFlagCowLogAttached |
		ioctl.VolFlagCowPinned |
		ioctl.VolFlagSystemBoot |
		ioctl.VolFlagSystemDisk

	got := formatFlags(flags)
	want := "HDD | ACTIVE | DEFER-WRITE | SEQ-COW-LOG | COW-PINNED | SYSTEM_BOOT | SYSTEM_DISK"
	if got != want {
		t.Fatalf("formatFlags = %q, want %q", got, want)
	}

	withoutPin := formatFlags(flags &^ (ioctl.VolFlagCowPinned | ioctl.VolFlagSystemBoot))
	if strings.Contains(withoutPin, "COW-PINNED") || strings.Contains(withoutPin, "SYSTEM_BOOT") {
		t.Fatalf("unexpected flags when unset: %q", withoutPin)
	}
	if !strings.Contains(withoutPin, "SYSTEM_DISK") {
		t.Fatalf("expected SYSTEM_DISK preserved: %q", withoutPin)
	}

	phase0AndPower := formatFlags(
		ioctl.VolFlagRotational |
			ioctl.VolFlagCachingActive |
			ioctl.VolFlagEarlyCowReplayed |
			ioctl.VolFlagEarlyHotPackLoaded |
			ioctl.VolFlagPowerLowBatteryWT,
	)
	for _, tok := range []string{"EARLY_COW_REPLAYED", "EARLY_HOTPACK_LOADED", "POWER_LOW_BATTERY_WT"} {
		if !strings.Contains(phase0AndPower, tok) {
			t.Fatalf("formatFlags missing %s in %q", tok, phase0AndPower)
		}
	}
}
