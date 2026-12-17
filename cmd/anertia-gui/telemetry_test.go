package main

import (
	"strings"
	"testing"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func TestBootStatusAndDiagnostics(t *testing.T) {
	const active = ioctl.VolFlagCachingActive
	const boot = ioctl.VolFlagSystemBoot | active
	const journal = ioctl.VolFlagCowLogAttached | ioctl.VolFlagCowPinned
	const prefetch = ioctl.VolFlagEarlyHotPackLoaded
	const warn = ioctl.VolFlagEarlyCowUnavailable
	const paused = ioctl.VolFlagPaused
	for _, language := range SupportedLangs {
		msg := getStrings(language.Code)
		t.Run(language.Code, func(t *testing.T) {
			cases := []struct {
				name  string
				flags []uint32
				label string
				level healthLevel
			}{
				{"offline", nil, msg.stStandby, idle},
				{"sibling journal", []uint32{active | journal, boot}, msg.stStandby, idle},
				{"unconfirmed pin", []uint32{boot | ioctl.VolFlagCowLogAttached}, msg.stStandby, idle},
				{"active journal", []uint32{boot | journal}, msg.stBootJournal, healthy},
				{"prefetch", []uint32{boot | prefetch}, msg.stBootHotPack, healthy},
				{"paused", []uint32{boot | journal | prefetch | paused}, msg.stPaused, caution},
				{"ambiguous boot", []uint32{boot | journal, boot | prefetch}, msg.stUnavailable, caution},
				{"warning dominates", []uint32{boot | journal | prefetch | warn | paused, active | journal}, msg.stBootRecovery, critical},
				{"warning with inactive cache", []uint32{boot | prefetch, warn}, msg.stBootRecovery, critical},
			}
			for _, tc := range cases {
				t.Run(tc.name, func(t *testing.T) {
					var st liveTelemetry
					st.driverRunning = tc.flags != nil
					var vols []ioctl.VolumeInfo
					for _, flags := range tc.flags {
						vols = append(vols, ioctl.VolumeInfo{DiskNumber: 53, PartitionNumber: 82, Flags: flags})
					}
					st.setVolumes(vols)
					if got, level := st.bootStatus(msg); got != tc.label || level != tc.level {
						t.Fatalf("got %s (%v), want %s (%v)", got, level, tc.label, tc.level)
					}
					lines := st.recoveryWarnings(msg)
					if tc.level == critical {
						if len(lines) != 1 || !strings.Contains(lines[0], "53") || !strings.Contains(lines[0], "82") || strings.Contains(lines[0], "%!") {
							t.Fatalf("bad warning %q", lines)
						}
					} else if len(lines) != 0 {
						t.Fatalf("unexpected warning %q", lines)
					}
				})
			}
			for _, tc := range []struct {
				st    liveTelemetry
				label string
			}{
				{liveTelemetry{queryFailed: true}, msg.stUnavailable},
				{liveTelemetry{driverRunning: true, incompatible: true}, msg.stVersionMismatch},
			} {
				if got, level := tc.st.bootStatus(msg); got != tc.label || level != caution {
					t.Fatalf("wrong query failure label %s (%v)", got, level)
				}
			}
		})
	}
}

func TestTelemetryIgnoresPausedVolumes(t *testing.T) {
	var st liveTelemetry
	st.setVolumes([]ioctl.VolumeInfo{
		{Flags: ioctl.VolFlagCachingActive | ioctl.VolFlagPaused | ioctl.VolFlagPowerBatteryOK},
		{Flags: ioctl.VolFlagCachingActive | ioctl.VolFlagPowerSafeDesktop},
		{Flags: ioctl.VolFlagPowerLowBatteryWT},
	})
	if st.activeVols != 1 || st.flagsUnion != ioctl.VolFlagCachingActive|ioctl.VolFlagPowerSafeDesktop {
		t.Fatalf("wrong active volume summary %+v", st)
	}
	st.setVolumes(nil)
	if st.activeVols != 0 || st.flagsUnion != 0 {
		t.Fatal("stale summary after empty refresh")
	}
}
