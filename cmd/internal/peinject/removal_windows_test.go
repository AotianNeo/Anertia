//go:build windows

package peinject

import (
	"crypto/rand"
	"fmt"
	"syscall"
	"testing"
)

// Exercise the native copy, readback, and durability calls on a disposable
// HKCU key only. Never touch SYSTEM, service registration or real journals.
func TestRemovalArchivesNativeParameters(t *testing.T) {
	const root = syscall.Handle(0x80000001) // HKEY_CURRENT_USER
	var id [16]byte
	if _, err := rand.Read(id[:]); err != nil {
		t.Fatal(err)
	}
	hive := fmt.Sprintf(`Software\AnertiaTest-%x`, id)
	src, err := regCreateKey(root, hive+`\Parameters`)
	if err != nil {
		t.Fatal(err)
	}
	defer func() {
		if err := regDeleteTree(root, hive); err != nil {
			t.Fatal(err)
		}
	}()
	defer regCloseKey(src)
	if err := regSetDword(src, bootCowArmed, 1); err != nil {
		t.Fatal(err)
	}
	const offset uint64 = 0x100001000
	if err := regSetQword(src, "BootCowOffset", offset); err != nil {
		t.Fatal(err)
	}
	rep := InjectReport{}
	records := []removalRecord{{"ControlSet001", true, bootKey(src)}}
	for attempt := 0; attempt < 2; attempt++ {
		if err := archiveRemovalRecords(root, hive, records, &rep); err != nil {
			t.Fatal(err)
		}
	}
	archives, err := regEnumSubkeysChecked(root, hive+`\AnertiaRecovery`)
	if err != nil || len(archives) != 2 || len(rep.Warnings) != 2 {
		t.Fatalf("expected two distinct recovery copies: %v, %v", archives, err)
	}
	for _, name := range archives {
		key, err := regOpenKeyForRead(root, hive+`\AnertiaRecovery\`+name+`\ControlSet001`)
		if err != nil {
			t.Fatal(err)
		}
		defer regCloseKey(key)
		if v, e := bootKey(key).number(bootCowArmed, 4); e != nil || v != 1 {
			t.Fatalf("armed flag %d %v", v, e)
		}
		if v, e := bootKey(key).number("BootCowOffset", 8); e != nil || v != offset {
			t.Fatalf("offset %x %v", v, e)
		}
	}
}
