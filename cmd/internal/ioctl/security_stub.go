//go:build !windows

package ioctl

import "os"

// The portable tests create real directories, without changing native ACLs.
func EnsurePrivateStateDir(dir string) error { return os.MkdirAll(dir, 0700) }

func LockdownPathSystemAdminOnly(string) error { return nil }

func LockdownStateFile(path string) error {
	info, err := os.Lstat(path)
	if err != nil {
		return err
	}
	return checkStateObject(stateFile, info.IsDir(), info.Mode()&os.ModeSymlink != 0, 1)
}
