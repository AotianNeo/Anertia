package ioctl

import "testing"

func TestStatePathComponents(t *testing.T) {
	for _, path := range []string{`C:\ProgramData\Anertia`, `D:\.Anertia\anertia_cow.bin`, `c:\.Anertia\.cow-stage-42`} {
		if _, err := stateComponents(path); err != nil {
			t.Fatal(err)
		}
	}
	for _, path := range []string{"", ".", `C:\`, `C:.Anertia`, `C:\x\..\target`, `C:\x\.\f`,
		`C:\x\f:stream`, `C:\x\f.`, `C:\x\f `, `C:\x\\f`, `\\?\C:\x`, `\\fileserver\state`} {
		if _, err := stateComponents(path); err == nil {
			t.Fatalf("accepted ambiguous path %q", path)
		}
	}
}

func TestStateOwnerAndObjectChecks(t *testing.T) {
	for _, owner := range []string{systemSID, adminsSID} {
		if !trustedStateOwner(owner) || !mayProtectState(owner, "caller") {
			t.Fatal(owner)
		}
	}
	if mayProtectState("", "") || mayProtectState("another-user", "caller") ||
		!mayProtectState("caller", "caller") || trustedStateOwner("caller") {
		t.Fatal("untrusted owner or unfinished ownership migration")
	}
	for _, tc := range []struct {
		kind         stateKind
		dir, reparse bool
		links        uint32
		allow        bool
	}{
		{stateFile, false, false, 1, true},
		{stateFile, false, false, 0, false},
		{stateFile, false, false, 2, false},
		{stateFile, false, true, 1, false},
		{stateFile, true, false, 1, false},
		{stateDirectory, true, false, 1, true},
		{stateDirectory, true, true, 1, false},
		{stateDirectory, false, false, 1, false},
		{stateEither, true, true, 1, false},
	} {
		if (checkStateObject(tc.kind, tc.dir, tc.reparse, tc.links) == nil) != tc.allow {
			t.Errorf("unexpected state check %+v", tc)
		}
	}
}
