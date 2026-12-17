package tuner

import (
	"github.com/AotianNeo/Anertia/internal/ioctl"
	"testing"
)

func TestDriveMatchWithoutNTFS(t *testing.T) {
	d := ioctl.VolumeDiskInfo{DriveLetter: "D:", DiskNumber: 7, PartitionNumber: 3, VolumeBytes: 1 << 36}
	v := ioctl.VolumeInfo{VolumeID: 101, DiskNumber: 7, PartitionNumber: 3, VolumeBytes: 1 << 36, Flags: ioctl.VolFlagCachingActive}
	sibling := v
	sibling.PartitionNumber++
	sibling.VolumeID++
	stale := v
	stale.VolumeBytes--
	if got, err := matchListedVolume([]ioctl.VolumeInfo{sibling, v}, d); err != nil || got != v {
		t.Fatalf("non-NTFS drive mismatch %+v (%v)", got, err)
	}
	for _, bad := range [][]ioctl.VolumeInfo{{v, v}, {sibling}, {stale}, nil} {
		if _, err := matchListedVolume(bad, d); err == nil {
			t.Fatalf("matched stale, ambiguous or absent volume %+v", bad)
		}
	}
}
