//go:build !windows

package ioctl

func EnableManageVolumePrivilege() {}

func PreallocateFileAllocationSize(uintptr, int64) error { return nil }

func FastPreallocateFileValidData(uintptr, int64) error { return errNotWindows }

func ClearSystemHiddenAttrs(string) {}

func EnsureContiguousOuterTrack(string, string, int, bool) (OuterTrackMetrics, error) {
	return OuterTrackMetrics{}, errNotWindows
}

func RelocateFileToOuterTrack(string, string, int) (OuterTrackMetrics, error) {
	return OuterTrackMetrics{}, errNotWindows
}

func OpenAndLockFileClusters(string, string) (*LockedClusterFile, error) {
	return nil, errNotWindows
}

func (l *LockedClusterFile) Close() error {
	if l != nil {
		l.Handle = 0
	}
	return nil
}

func InspectFileOuterTrack(string, string) (OuterTrackMetrics, error) {
	return OuterTrackMetrics{}, errNotWindows
}

func VerifyFileClusterLock(string, string) (VerifyLockReport, error) {
	return VerifyLockReport{}, errNotWindows
}
