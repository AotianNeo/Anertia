package ioctl

import (
	"fmt"
	"strings"
)

// SystemAdminOnlySDDL is the protected, inheritable DACL used for private state.
// On Windows the creator also supplies an explicit owner in the descriptor.
const SystemAdminOnlySDDL = "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"

type stateKind uint8

const (
	stateEither stateKind = iota
	stateDirectory
	stateFile
	systemSID = "S-1-5-18"
	adminsSID = "S-1-5-32-544"
)

func trustedStateOwner(owner string) bool {
	return owner == systemSID || owner == adminsSID
}

// Never adopt an object owned by another account. Changing its ACL cannot
// revoke permissions on handles that the previous owner already opened.
func mayProtectState(owner, caller string) bool {
	return trustedStateOwner(owner) || (caller != "" && caller == owner)
}

// Require the same local path spelling checked by the caller. NTFS streams,
// namespace prefixes and Win32 trailing-dot/space normalization are unwanted.
func stateComponents(path string) ([]string, error) {
	if len(path) < 4 || path[1:3] != ":\\" || !((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) {
		return nil, fmt.Errorf("expected an absolute local state path: %q", path)
	}
	parts := strings.Split(path[3:], "\\")
	for _, p := range parts {
		if p == "" || strings.ContainsAny(p, ":/\x00") || strings.TrimRight(p, " .") != p {
			return nil, fmt.Errorf("invalid state path component in %q", path)
		}
	}
	return parts, nil
}

func checkStateObject(kind stateKind, dir, reparse bool, links uint32) error {
	switch {
	case reparse:
		return fmt.Errorf("state path contains a reparse point")
	case dir && kind == stateFile:
		return fmt.Errorf("expected a regular state file")
	case !dir && kind == stateDirectory:
		return fmt.Errorf("expected a state directory")
	case !dir && links != 1:
		return fmt.Errorf("state file has %d links. Preserve the file and review its backup before continuing", links)
	}
	return nil
}
