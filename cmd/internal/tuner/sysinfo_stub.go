//go:build !windows

package tuner

import "errors"

func queryDriveFreeBytes(string) (uint64, error) {
	return 0, errors.New("Windows GetDiskFreeSpaceExW not available")
}

func queryHostPhysicalRAMBytes() uint64 {
	return 0
}
