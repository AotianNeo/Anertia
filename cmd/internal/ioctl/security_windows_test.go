//go:build windows

package ioctl

import (
	"os"
	"path/filepath"
	"syscall"
	"testing"
	"unsafe"
)

// Run elevated, entirely in a temporary directory. No driver is required.
func TestWindowsProtectedState(t *testing.T) {
	token, err := syscall.OpenCurrentProcessToken()
	if err != nil {
		t.Fatal(err)
	}
	defer token.Close()
	var elevated, n uint32
	if err := syscall.GetTokenInformation(token, syscall.TokenElevation, (*byte)(unsafe.Pointer(&elevated)), 4, &n); err != nil {
		t.Fatal(err)
	}
	if elevated == 0 {
		t.Skip("requires an elevated Windows token")
	}
	root := t.TempDir()
	dir := filepath.Join(root, "private")
	if err := EnsurePrivateStateDir(dir); err != nil {
		t.Fatal(err)
	}
	if err := EnsurePrivateStateDir(dir); err != nil {
		t.Fatal(err)
	}
	f, err := os.CreateTemp(dir, "state")
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	if err := LockdownStateFile(f.Name()); err != nil {
		t.Fatal(err)
	}
	owner, protected, err := readStateSecurity(syscall.Handle(f.Fd()), false)
	if err != nil || !protected || !trustedStateOwner(owner) {
		t.Fatalf("state owner %q DACL protected %t, %v", owner, protected, err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
	h, err := openPrivateBackingFile(f.Name())
	if err != nil {
		t.Fatal(err)
	}
	if err := syscall.CloseHandle(h); err != nil {
		t.Fatal(err)
	}
	if err := os.Link(f.Name(), filepath.Join(dir, "other")); err != nil {
		t.Fatal(err)
	}
	if err := LockdownStateFile(f.Name()); err == nil {
		t.Fatal("accepted multiple hard links")
	}
	alias := filepath.Join(root, "alias")
	if err := os.Symlink(dir, alias); err != nil {
		t.Skipf("no symlinks: %v", err)
	}
	if err := EnsurePrivateStateDir(alias); err == nil {
		t.Fatal("accepted directory alias")
	}
	if err := EnsurePrivateStateDir(filepath.Join(alias, "child")); err == nil {
		t.Fatal("accepted parent alias")
	}
	if _, err := os.Lstat(filepath.Join(dir, "child")); !os.IsNotExist(err) {
		t.Fatal("child created through alias")
	}
	// Tightening a pre-existing directory must apply SE_DACL_PROTECTED to the
	// directory itself without propagating OICI ACEs onto existing children.
	pre := filepath.Join(root, "preexisting")
	if err := os.Mkdir(pre, 0755); err != nil {
		t.Fatal(err)
	}
	preChild := filepath.Join(pre, "existing.txt")
	if err := os.WriteFile(preChild, []byte("ok"), 0644); err != nil {
		t.Fatal(err)
	}
	childAceCount := func() uint32 {
		t.Helper()
		p, err := syscall.UTF16PtrFromString(preChild)
		if err != nil {
			t.Fatal(err)
		}
		h, err := syscall.CreateFile(p, readControl, syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE|syscall.FILE_SHARE_DELETE, nil, syscall.OPEN_EXISTING, syscall.FILE_FLAG_OPEN_REPARSE_POINT, 0)
		if err != nil {
			t.Fatal(err)
		}
		defer syscall.CloseHandle(h)
		var sd, acl uintptr
		rc, _, _ := procGetSecurityInfo.Call(uintptr(h), seFileObject, daclInfo, 0, 0, uintptr(unsafe.Pointer(&acl)), 0, uintptr(unsafe.Pointer(&sd)))
		if rc != 0 {
			t.Fatalf("GetSecurityInfo(child): %v", syscall.Errno(rc))
		}
		defer procLocalFree.Call(sd)
		var size struct{ Count, Used, Free uint32 }
		ok, _, callErr := procGetAclInformation.Call(acl, uintptr(unsafe.Pointer(&size)), unsafe.Sizeof(size), 2)
		if ok == 0 {
			t.Fatalf("GetAclInformation(child): %v", callErr)
		}
		return size.Count
	}
	beforeCount := childAceCount()
	if err := EnsurePrivateStateDir(pre); err != nil {
		t.Fatalf("EnsurePrivateStateDir(preexisting): %v", err)
	}
	if afterCount := childAceCount(); afterCount != beforeCount {
		t.Fatalf("EnsurePrivateStateDir propagated DACL to existing child: ACE count %d -> %d", beforeCount, afterCount)
	}
}
