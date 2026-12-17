package peinject

import (
	"errors"
	"reflect"
	"testing"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func TestRemovalControlSetSelection(t *testing.T) {
	live := []string{"CurrentControlSet", "ControlSet001", "controlset002", "ControlSet003"}
	offline := live[1:]
	for _, tc := range []struct {
		name          string
		sets          []string
		live          bool
		current, next uint32
		want          []string
	}{
		{"live stale default", live, true, 1, 2, live[:2]},
		{"live alias", live, true, 0, 0, live[:1]},
		{"live missing alias", offline, true, 1, 1, offline},
		{"offline", offline, false, 2, 1, offline[:2]},
		{"offline same", offline, false, 1, 1, offline[:1]},
		{"offline missing", offline, false, 1, 0, offline},
		{"offline missing key", offline, false, 7, 1, offline},
	} {
		t.Run(tc.name, func(t *testing.T) {
			got := protectedControlSets(tc.sets, tc.live, tc.current, tc.next)
			want := map[string]bool{}
			for _, s := range tc.want {
				want[s] = true
			}
			if !reflect.DeepEqual(want, got) {
				t.Fatalf("protected = %v, want %v", got, want)
			}
		})
	}
}

func TestRemovalOfflineEmergencyArchivesEveryMap(t *testing.T) {
	_, p := sampleCow()
	_, stale := sampleCow()
	stale.values["BootCowOffset"] += 4096
	records := []removalRecord{{"ControlSet001", true, p}, {"ControlSet002", false, stale}}
	var backup []removalRecord
	save := func(rows []removalRecord) error { backup = append(backup, rows...); return nil }
	if err := checkRemoval(records, false, nil, nil, nil, save); err == nil || len(backup) != 0 {
		t.Fatal("ordinary removal permitted pending recovery")
	}
	if err := checkRemoval(records, true, nil, nil, nil, save); err != nil || !reflect.DeepEqual(records, backup) {
		t.Fatalf("forced removal must preserve both active and stale records: %v %+v", err, backup)
	}
	if p.writes != 0 || stale.writes != 0 {
		t.Fatal("preflight modified original registry values")
	}
	ioerr := errors.New("archive flush failed")
	if err := checkRemoval(records, true, nil, nil, nil, func([]removalRecord) error { return ioerr }); !errors.Is(err, ioerr) {
		t.Fatalf("failed to protect archive: %v", err)
	}
	if err := checkRemoval(records, true, nil, nil, nil, nil); err == nil {
		t.Fatal("rescue without archive")
	}
	if err := (InjectOptions{ForceRemoval: true, DisableTestSign: true}).validateRemoval(); err == nil {
		t.Fatal("rescue must not modify BCD")
	}
}

func TestRemovalInactiveStaleMapIsPreservedButDoesNotBlock(t *testing.T) {
	_, p := sampleCow()
	p.values[bootCowArmed] = 0
	_, stale := sampleCow()
	stale.values["BootVolumeBytes"] /= 2
	records := []removalRecord{{"CurrentControlSet", true, p}, {"ControlSet002", false, stale}}
	flushed := false
	saveCount := 0
	save := func(rows []removalRecord) error {
		if !flushed || len(rows) != 1 || rows[0].set != "ControlSet002" {
			t.Fatal("expected stale-only archive after flush")
		}
		saveCount++
		return nil
	}
	verify := func(func(cleanCow) error) error { return errors.New("inactive map cannot be compared to live disk") }
	if err := checkRemoval(records, false, nil, verify, func() error { flushed = true; return nil }, save); err != nil || saveCount != 1 {
		t.Fatalf("stale map prevented uninstall: %v", err)
	}
	stale.badRead = bootCowArmed
	if err := checkRemoval(records, false, nil, nil, nil, save); err != nil || saveCount != 2 {
		t.Fatalf("unreadable inactive record must still be archived: %v", err)
	}
	p.badRead = bootCowArmed
	if err := checkRemoval(records, false, nil, nil, nil, save); err == nil || saveCount != 2 {
		t.Fatal("unreadable active record allowed ordinary removal")
	}
}

func TestRemovalForceCannotSkipOnlineProofOrFlush(t *testing.T) {
	j, p := sampleCow()
	rows := []removalRecord{{"CurrentControlSet", true, p}}
	dirty := errors.New("pending")
	diskErr := errors.New("flush failed")
	verify := func(fn func(cleanCow) error) error { return fn(j) }
	errVerify := func(func(cleanCow) error) error { return dirty }
	flush := func() error { return diskErr }
	save := func([]removalRecord) error { t.Fatal("failed guard archived data"); return nil }
	for _, force := range []bool{false, true} {
		if err := checkRemoval(rows, force, nil, verify, flush, save); !errors.Is(err, diskErr) {
			t.Fatalf("flush error lost: %v", err)
		}
		if err := checkRemoval(rows, force, nil, errVerify, flush, save); !errors.Is(err, dirty) {
			t.Fatalf("pending recovery lost: %v", err)
		}
		if err := checkRemoval(rows, force, nil, verify, nil, save); err == nil {
			t.Fatal("missing flush accepted")
		}
		if err := checkRemoval(rows, force, []ioctl.VolumeInfo{{Flags: ioctl.VolFlagCowPinned}}, verify, flush, save); err == nil || errors.Is(err, diskErr) {
			t.Fatalf("live pinned check missed: %v", err)
		}
	}
}
