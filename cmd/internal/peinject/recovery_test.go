package peinject

import (
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func sampleCow() (cleanCow, *testBootKey) {
	j := cleanCow{bytes: 32 << 30, serial: 0x1234000056780000, extent: ioctl.CowExtent{StartByteOffset: 128 << 20, LengthBytes: 8 << 20}}
	return j, &testBootKey{values: map[string]uint64{
		bootCowArmed: 1, bootHotPackArmed: 1,
		"BootNtfsSerial": j.serial, "BootVolumeBytes": j.bytes,
		"BootCowOffset": j.extent.StartByteOffset, "BootCowLength": j.extent.LengthBytes,
	}}
}

func TestRetireArmedJournalAfterCleanPreflight(t *testing.T) {
	t.Run("growing a volume invalidates old hints", func(t *testing.T) {
		j, p := sampleCow()
		j.bytes *= 2
		if err := j.retire(p, 0); err != nil {
			t.Fatal(err)
		}
		if p.values[bootCowArmed] != 0 || p.values[bootHotPackArmed] != 0 ||
			p.values["BootVolumeBytes"] == j.bytes || p.flushes != 2 {
			t.Fatalf("unexpected retirement: %+v", p)
		}
	})
	t.Run("clean unchanged journal does not drop hotpack", func(t *testing.T) {
		j, p := sampleCow()
		if err := j.retire(p, 0); err != nil || p.values[bootHotPackArmed] != 1 || p.values[bootCowArmed] != 0 {
			t.Fatalf("retire: %v %+v", err, p)
		}
	})
	t.Run("changed identity requires previous serial", func(t *testing.T) {
		j, p := sampleCow()
		prev := j.serial
		j.serial++
		if err := j.retire(p, 0); err == nil || !strings.Contains(err.Error(), "--previous-serial 0x1234000056780000") || p.writes != 0 {
			t.Fatalf("missing migration guidance or performed an implicit rebind: %v %+v", err, p)
		}
		if err := j.retire(p, prev+4); err == nil || p.writes != 0 {
			t.Fatal("wrong serial authorized replacement")
		}
		if err := j.retire(p, prev); err != nil || p.values[bootCowArmed] != 0 || p.values[bootHotPackArmed] != 0 {
			t.Fatalf("retire: %v %+v", err, p)
		}
		if err := j.retire(p, prev); err == nil {
			t.Fatal("rebind cannot succeed after the recorded map has gone")
		}
	})
	t.Run("failed hint flush leaves CoW armed", func(t *testing.T) {
		j, p := sampleCow()
		j.bytes *= 2
		p.failFlush = 1
		if err := j.retire(p, 0); err == nil || p.values[bootCowArmed] != 1 {
			t.Fatal("journal retired after failed hint invalidation")
		}
	})
	for _, field := range []string{"BootCowOffset", "BootCowLength", "BootVolumeBytes", "BootNtfsSerial", bootCowArmed} {
		j, p := sampleCow()
		p.badRead = field
		if err := j.retire(p, 0); err == nil || p.writes != 0 {
			t.Errorf("accepted invalid registry read %s", field)
		}
	}
	for _, field := range []string{"BootCowOffset", "BootCowLength", "BootVolumeBytes"} {
		j, p := sampleCow()
		p.values[field] += 4096
		if err := j.retire(p, j.serial); err == nil || p.writes != 0 {
			t.Errorf("accepted mismatched journal or shrunk volume %s", field)
		}
	}
}

func TestHotPackInvalidationIndependentOfJournal(t *testing.T) {
	j, p := sampleCow()
	hp := bootMap{armed: bootHotPackArmed, volumeBytes: 2 * j.bytes, serial: j.serial + 123}
	if err := hp.publish(p); err != nil || p.values[bootHotPackArmed] != 0 || p.values[bootCowArmed] != 1 || p.writes != 1 {
		t.Fatalf("invalidating stale HotPack changed a recovery record: %v %+v", err, p)
	}
	cow := bootMap{armed: bootCowArmed, volumeBytes: hp.volumeBytes, serial: hp.serial}
	if err := cow.publish(p); err == nil || p.writes != 1 {
		t.Fatal("unverified cross-volume disarm")
	}
	p.values[bootCowArmed], p.values[bootHotPackArmed] = 0, 1
	cow.write = func(p bootParameters) error { return p.putQword("BootCowOffset", 256<<20) }
	if err := cow.publish(p); err != nil || p.values[bootHotPackArmed] != 0 || p.values[bootCowArmed] != 1 || p.values["BootNtfsSerial"] != cow.serial {
		t.Fatalf("failed to replace obsolete hints with valid CoW mapping: %v %+v", err, p)
	}
}

func TestUninstallGuardsEveryControlSetAndLiveRecovery(t *testing.T) {
	j, p := sampleCow()
	inactive := &testBootKey{values: map[string]uint64{}}
	if err := uninstallCowCheck([]bootParameters{inactive}, nil, nil); err != nil {
		t.Fatal(err)
	}
	records := []bootParameters{inactive, p}
	if err := uninstallCowCheck(records, nil, nil); err == nil {
		t.Fatal("WinPE destructive removal authorized with recovery pending")
	}
	verify := func(fn func(cleanCow) error) error { return fn(j) }
	if err := uninstallCowCheck(records, nil, verify); err != nil {
		t.Fatal(err)
	}
	j.extent.StartByteOffset += 4096
	if err := uninstallCowCheck(records, nil, verify); err == nil || p.writes != 0 {
		t.Fatal("accepted mismatched recovery record")
	}
	for _, flag := range []uint32{ioctl.VolFlagCowPinned, ioctl.VolFlagCowLogAttached} {
		if err := uninstallCowCheck(nil, []ioctl.VolumeInfo{{Flags: flag}}, verify); err == nil {
			t.Fatal("attached log was not protected")
		}
	}
	v := []ioctl.VolumeInfo{{Flags: ioctl.VolFlagEarlyCowUnavailable | ioctl.VolFlagSystemBoot}}
	busy := errors.New("pending")
	if err := uninstallCowCheck(nil, v, func(func(cleanCow) error) error { return busy }); !errors.Is(err, busy) {
		t.Fatalf("early recovery failure not propagated %v", err)
	}
	if err := uninstallCowCheck(nil, v, verify); err != nil {
		t.Fatalf("clean preflight failed after a resolved recovery warning %v", err)
	}
	inactive.badRead = bootCowArmed
	if err := uninstallCowCheck(records, nil, verify); err == nil {
		t.Fatal("control-set read error was ignored")
	}
}

func TestRebindRequiresUniqueActiveBootVolume(t *testing.T) {
	d := ioctl.VolumeDiskInfo{DiskNumber: 2, PartitionNumber: 4, VolumeBytes: 1 << 30, NtfsSerialNumber: 12, BytesPerCluster: 4096}
	v := ioctl.VolumeInfo{DiskNumber: 2, PartitionNumber: 4, VolumeBytes: 1 << 30, VolumeID: 10, Flags: ioctl.VolFlagCachingActive | ioctl.VolFlagSystemBoot}
	if got, err := systemCowVolume(d, []ioctl.VolumeInfo{v}); err != nil || got.VolumeID != 10 {
		t.Fatalf("missing system volume: %v %+v", err, got)
	}
	if _, err := systemCowVolume(d, []ioctl.VolumeInfo{v, v}); err == nil {
		t.Fatal("ambiguous volume accepted")
	}
	for _, flags := range []uint32{0, ioctl.VolFlagCachingActive, ioctl.VolFlagSystemBoot, v.Flags | ioctl.VolFlagCowPinned, v.Flags | ioctl.VolFlagCowLogAttached} {
		v.Flags = flags
		if _, err := systemCowVolume(d, []ioctl.VolumeInfo{v}); err == nil {
			t.Fatalf("accepted incompatible flags %#x", flags)
		}
	}
}

func TestCleanupPreservesJournalWithoutRegistryMarker(t *testing.T) {
	dir := t.TempDir()
	cow := filepath.Join(dir, "anertia_cow.bin")
	hp := filepath.Join(dir, "anertia_hotpack.bin")
	for _, file := range []string{cow, hp} {
		if err := os.WriteFile(file, []byte("do not lose"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	CleanAnertiaStateDir(dir, func(path string) {
		if path == cow || path == dir {
			t.Fatal("changed protected path attributes")
		}
	})
	if b, err := os.ReadFile(cow); err != nil || string(b) != "do not lose" {
		t.Fatalf("journal changed: %q %v", b, err)
	}
	if _, err := os.Stat(hp); !os.IsNotExist(err) {
		t.Fatalf("disposable HotPack remains: %v", err)
	}
}

func TestInMemoryClearedFlagRequiresDurableDisarm(t *testing.T) {
	j, p := sampleCow()
	if err := requireUnarmedCow(p); err == nil || p.flushes != 0 {
		t.Fatal("pending journal should block replacement")
	}
	p.values[bootCowArmed] = 0
	p.failFlush = 1
	if err := requireUnarmedCow(p); err == nil || p.flushes != 1 {
		t.Fatal("failed flush was mistaken for a durable disarm")
	}
	p.failFlush = 2
	if err := j.retire(p, 0); err == nil || p.flushes != 2 {
		t.Fatal("failed map retirement was mistaken for a durable disarm")
	}
	p.failFlush = 3
	if err := (bootMap{armed: bootCowArmed, volumeBytes: j.bytes, serial: j.serial}).publish(p); err == nil || p.flushes != 3 {
		t.Fatal("repeated disarm failed to retry the flush")
	}
	if err := requireUnarmedCow(p); err != nil || p.flushes != 4 || p.writes != 0 {
		t.Fatalf("durable verification failed: %v %+v", err, p)
	}
}
