package main

import (
	"fmt"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

const appVersion = "1.3.0"

// Diagnostics and the status card consume the same volume snapshot.
type liveTelemetry struct {
	driverRunning          bool
	driverRegFound         bool
	queryFailed            bool
	incompatible           bool
	verMaj, verMin, verPat uint32
	activeVols             int
	usedBytes, budgetBytes uint64
	flagsUnion             uint32
	volumes                []ioctl.VolumeInfo
}

type healthLevel uint8

const (
	idle healthLevel = iota
	healthy
	caution
	critical
)

func (s *liveTelemetry) setVolumes(vols []ioctl.VolumeInfo) {
	s.volumes = vols
	s.activeVols = 0
	s.flagsUnion = 0
	for _, v := range vols {
		if v.Flags&ioctl.VolFlagCachingActive == 0 || v.Flags&ioctl.VolFlagPaused != 0 {
			continue
		}
		s.activeVols++
		s.flagsUnion |= v.Flags
	}
}

// An unresolved recovery warning must win over a reported attach, successful
// prefetch or paused state. Never attribute a sibling's journal to the OS.
func (s liveTelemetry) bootStatus(msg uiStrings) (string, healthLevel) {
	if s.incompatible {
		return msg.stVersionMismatch, caution
	}
	if s.queryFailed {
		return msg.stUnavailable, caution
	}
	if !s.driverRunning {
		return msg.stStandby, idle
	}
	var flags uint32
	var count int
	for _, v := range s.volumes {
		if v.Flags&ioctl.VolFlagEarlyCowUnavailable != 0 {
			return msg.stBootRecovery, critical
		}
		if v.Flags&ioctl.VolFlagSystemBoot != 0 {
			flags = v.Flags
			count++
		}
	}
	switch {
	case count > 1:
		return msg.stUnavailable, caution
	case flags&ioctl.VolFlagCachingActive == 0:
		return msg.stStandby, idle
	case flags&ioctl.VolFlagPaused != 0:
		return msg.stPaused, caution
	case flags&ioctl.VolFlagEarlyHotPackLoaded != 0:
		return msg.stBootHotPack, healthy
	case flags&ioctl.VolFlagCowLogAttached != 0 && flags&ioctl.VolFlagCowPinned != 0:
		return msg.stBootJournal, healthy
	default:
		return msg.stStandby, idle
	}
}

func (s liveTelemetry) recoveryWarnings(msg uiStrings) []string {
	var lines []string
	for _, v := range s.volumes {
		if v.Flags&ioctl.VolFlagEarlyCowUnavailable != 0 {
			lines = append(lines, fmt.Sprintf(msg.logDiagRecovery, v.DiskNumber, v.PartitionNumber))
		}
	}
	return lines
}
