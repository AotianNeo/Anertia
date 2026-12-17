package peinject

import (
	"encoding/binary"
	"errors"
	"strings"
	"testing"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

type rebindTestKey struct {
	*testBootKey
	failSave bool
}

func (p *rebindTestKey) putBinary(name string, data []byte) error {
	if p.failSave || name != "PreviousCowLayout" || len(data) != 32 ||
		p.writes != 0 || p.values[bootCowArmed] != 1 || p.values[bootHotPackArmed] != 1 {
		return errors.New("failed layout backup or wrong write order")
	}
	p.writes++
	p.blob = append([]byte(nil), data...)
	return nil
}

func TestCowLayoutChangeRequiresCleanJournalAndExplicitConsent(t *testing.T) {
	for _, scenario := range []string{"shrink", "move", "move after shrink and clone"} {
		t.Run(scenario, func(t *testing.T) {
			j, raw := sampleCow()
			p := &rebindTestKey{testBootKey: raw}
			prev := j.serial
			switch scenario {
			case "shrink":
				j.bytes /= 2
			case "move":
				j.extent.StartByteOffset += 16 << 20
			case "move after shrink and clone":
				// Old location no longer within the new volume. It must
				// only be compared with the saved pre-shrink volume size.
				j.bytes = 96 << 20
				j.extent.StartByteOffset = 16 << 20
				j.serial++
			}
			if _, err := j.matches(p, 0); err == nil {
				t.Fatal("implicit mapping change during normal uninstall")
			}
			for _, supplied := range []uint64{0, prev} {
				if err := j.retire(p, supplied); err == nil || !strings.Contains(err.Error(), "--confirm-layout-change") || p.writes != 0 {
					t.Fatalf("unexpected implicit rebind or missing recovery guidance: %v", err)
				}
			}
			for _, supplied := range []uint64{0, prev + 1} {
				if err := j.retireMap(p, supplied, true); err == nil || p.writes != 0 {
					t.Fatal("changed layout without the confirmed previous serial")
				}
			}
			if err := j.retireMap(p, prev, true); err != nil {
				t.Fatal(err)
			}
			if p.values[bootCowArmed] != 0 || p.values[bootHotPackArmed] != 0 || p.flushes != 3 || len(p.blob) != 32 {
				t.Fatalf("expected durable backup and both flags cleared: %+v", raw)
			}
			for i, key := range []string{"BootVolumeBytes", "BootNtfsSerial", "BootCowOffset", "BootCowLength"} {
				if binary.LittleEndian.Uint64(p.blob[i*8:]) != p.values[key] {
					t.Fatalf("lost original %s", key)
				}
			}
			if err := j.retireMap(p, prev, true); err == nil {
				t.Fatal("cannot rebind a disarmed journal")
			}
		})
	}
}

func TestConfirmLayoutRespectsMappingBoundsAndDurableBackup(t *testing.T) {
	for _, scenario := range []string{"short journal", "previous out of bounds", "current out of bounds", "unaligned", "invalid flag", "save failure", "backup flush", "hint flush", "final flush"} {
		t.Run(scenario, func(t *testing.T) {
			j, raw := sampleCow()
			p := &rebindTestKey{testBootKey: raw}
			j.bytes /= 2
			switch scenario {
			case "short journal":
				p.values["BootCowLength"] *= 2
			case "previous out of bounds":
				p.values["BootCowOffset"] = p.values["BootVolumeBytes"]
			case "current out of bounds":
				j.extent.StartByteOffset = j.bytes
			case "unaligned":
				j.extent.StartByteOffset++
			case "invalid flag":
				p.values[bootCowArmed] = 2
			case "save failure":
				p.failSave = true
			case "backup flush":
				p.failFlush = 1
			case "hint flush":
				p.failFlush = 2
			case "final flush":
				p.failFlush = 3
			}
			if err := j.retireMap(p, j.serial, true); err == nil {
				t.Fatal("unexpected rebind")
			}
			if p.failFlush == 0 && p.writes != 0 {
				t.Fatal("wrote to registry after failed validation")
			}
			if p.failFlush < 3 && p.values[bootCowArmed] == 0 {
				t.Fatal("lost original journal before durable backup and hint invalidation")
			}
			if p.failFlush == 3 && len(p.blob) != 32 {
				t.Fatal("lost previous mapping on uncertain disarm")
			}
		})
	}
}

func TestCowRebindNeedsLayoutAwareDriver(t *testing.T) {
	s := ioctl.GlobalStatus{ABIVersion: ioctl.ABIVersion, GlobalFlags: 1}
	if checkCowValidationDriver(s, false) != nil || checkCowValidationDriver(s, true) == nil {
		t.Fatal("old ABI 2 support must not grant layout-change permission")
	}
	s.GlobalFlags |= 1 << 4
	if err := checkCowValidationDriver(s, true); err != nil {
		t.Fatal(err)
	}
	s.ABIVersion--
	if checkCowValidationDriver(s, true) == nil {
		t.Fatal("accepted an ABI mismatch")
	}
}
