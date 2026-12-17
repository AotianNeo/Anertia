package tuner

import (
	"bytes"
	"errors"
	"os"
	"path/filepath"
	"testing"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func TestCowFreshAndResizeCannotOverwriteExistingDirtyJournal(t *testing.T) {
	path := filepath.Join(t.TempDir(), CowFileName)
	want := bytes.Repeat([]byte{0x7a}, 8<<20)
	if err := os.WriteFile(path, want, 0600); err != nil {
		t.Fatal(err)
	}
	dirty := errors.New("journal pending recovery")
	reject := func() error { return dirty }
	for _, size := range []uint32{8, 16} {
		if _, _, err := prepareCowResizeOrPreserve(path, size, true, reject); !errors.Is(err, dirty) {
			t.Fatalf("--format bypassed preflight (%d MiB): %v", size, err)
		}
		if _, err := ensurePreallocatedFile(path, size, true); !os.IsExist(err) {
			t.Fatalf("concurrent creation was not rejected: %v", err)
		}
	}
	old, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	_, err = publishCowStage(path, old, 9, cowStageOps{
		prepare:   func(string) (ioctl.OuterTrackMetrics, error) { return ioctl.OuterTrackMetrics{}, nil },
		authorize: reject,
		attach:    func() (*ioctl.LockedClusterFile, error) { t.Fatal("dirty journal replaced"); return nil, nil },
	})
	if !errors.Is(err, dirty) {
		t.Fatal(err)
	}
	got, err := os.ReadFile(path)
	if err != nil || !bytes.Equal(got, want) {
		t.Fatalf("dirty file changed: %v", err)
	}
	if err := os.WriteFile(path, []byte("short"), 0600); err != nil {
		t.Fatal(err)
	}
	if _, _, err := prepareCowResizeOrPreserve(path, 8, true, nil); err == nil {
		t.Fatal("unidentified short journal was treated as new")
	}
}

func TestHotPackRequiresCurrentProtectedMap(t *testing.T) {
	const size = uint64(256) << 20
	vol := ioctl.VolumeInfo{VolumeID: 4, VolumeBytes: size, DiskNumber: 1, PartitionNumber: 2, Flags: ioctl.VolFlagCachingActive}
	d := ioctl.VolumeDiskInfo{DriveLetter: "C:", VolumeBytes: size, NtfsSerialNumber: 45, DiskNumber: 1, PartitionNumber: 2, BytesPerCluster: 4096, MftByteOffset: 128 << 20}
	extents := []ioctl.CowExtent{{StartByteOffset: 32 << 20, LengthBytes: 4 << 20}, {StartByteOffset: 16 << 20, LengthBytes: 4 << 20}}
	locked := ioctl.LockedClusterFile{Handle: 1, Drive: d.DriveLetter, Path: filepath.Join(DataDirForDrive(d.DriveLetter), HotPackFileName),
		NtfsSerialNumber: 45, DiskNumber: 1, PartitionNumber: 2,
		Metrics: ioctl.OuterTrackMetrics{ClusterProtected: true, VolumeBytes: size, BytesPerCluster: 4096, Extents: extents, FileBytes: 8 << 20}}
	verify := func(f *ioctl.LockedClusterFile) error {
		return verifyBacking(vol, d, f, HotPackFileName, ioctl.MaxBootHotPackExtents)
	}
	if err := verify(&locked); err != nil {
		t.Fatal(err)
	}
	req := buildHotPackRequest(vol, d, extents)
	if req.ExtentCount != 2 || req.Extents[0] != extents[0] || req.Extents[1] != extents[1] || req.VolumeID != 4 {
		t.Fatal("HotPack extent order changed")
	}
	for _, mutate := range []func(*ioctl.LockedClusterFile){
		func(f *ioctl.LockedClusterFile) { f.Handle = 0 },
		func(f *ioctl.LockedClusterFile) { f.Metrics.ClusterProtected = false },
		func(f *ioctl.LockedClusterFile) { f.NtfsSerialNumber++ },
		func(f *ioctl.LockedClusterFile) { f.PartitionNumber++ },
		func(f *ioctl.LockedClusterFile) { f.Path = CowFileName },
		func(f *ioctl.LockedClusterFile) { f.Metrics.FileBytes += 4096 },
		func(f *ioctl.LockedClusterFile) { f.Metrics.Extents = nil },
	} {
		f := locked
		mutate(&f)
		if err := verify(&f); err == nil {
			t.Fatalf("invalid handle passed: %+v", f)
		}
	}
	if AutoHotPackSizeMB(nil, "C:") != 8 {
		t.Fatal("unexpected automatic index size")
	}
}

func TestHotPackUsesVerifiedPrefixOfLegacyFile(t *testing.T) {
	const mib = 1 << 20
	const size = 4096 * mib
	vol := ioctl.VolumeInfo{VolumeID: 2, VolumeBytes: size, DiskNumber: 2, PartitionNumber: 1, Flags: ioctl.VolFlagCachingActive}
	d := ioctl.VolumeDiskInfo{DriveLetter: "D:", VolumeBytes: size, NtfsSerialNumber: 27, DiskNumber: 2, PartitionNumber: 1, BytesPerCluster: 4096}
	f := ioctl.LockedClusterFile{Handle: 1, Drive: d.DriveLetter, Path: filepath.Join(DataDirForDrive(d.DriveLetter), HotPackFileName),
		NtfsSerialNumber: 27, DiskNumber: 2, PartitionNumber: 1,
		Metrics: ioctl.OuterTrackMetrics{ClusterProtected: true, VolumeBytes: size, BytesPerCluster: 4096, FileBytes: 1024 * mib}}
	for i := uint64(0); i < 64; i++ {
		// Decreasing offsets ensure trimming occurs in file order.
		f.Metrics.Extents = append(f.Metrics.Extents, ioctl.CowExtent{StartByteOffset: (64 - i) * 32 * mib, LengthBytes: 16 * mib})
	}
	got, err := HotPackIndexExtents(vol, d, &f)
	if err != nil || len(got) != 1 || got[0].LengthBytes != 8*mib || got[0].StartByteOffset != 2048*mib || f.Metrics.Extents[0].LengthBytes != 16*mib {
		t.Fatalf("1 GiB prefix: %+v, %v", got, err)
	}
	// Reject malformed tails even if the requested prefix itself is usable.
	bad := func() {
		t.Helper()
		if _, err := HotPackIndexExtents(vol, d, &f); err == nil {
			t.Fatal("accepted malformed HotPack mapping")
		}
	}
	f.Metrics.Extents[63].StartByteOffset = f.Metrics.Extents[0].StartByteOffset
	bad()
	f.Metrics.Extents[63].StartByteOffset = 32 * mib
	f.Metrics.FileBytes += 4096
	bad()
	f.Metrics.FileBytes = 0
	for i := 0; i < 5; i++ {
		f.Metrics.Extents[i].LengthBytes = 2 * mib
	}
	for _, e := range f.Metrics.Extents {
		f.Metrics.FileBytes += e.LengthBytes
	}
	got, err = HotPackIndexExtents(vol, d, &f)
	if err != nil || len(got) != 4 || got[3] != f.Metrics.Extents[3] {
		t.Fatalf("four-segment prefix: %+v, %v", got, err)
	}
	f.Metrics.Extents[0].LengthBytes -= 4096
	f.Metrics.FileBytes -= 4096
	bad() // first eight MiB now require five ranges
	f.Metrics.Extents[0].LengthBytes += 4096
	f.Metrics.FileBytes += 4096
	f.Metrics.ClusterProtected = false
	bad()
}

func TestHotPackPublishesOnlyAfterPreparation(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, HotPackFileName)
	original := []byte("old container")
	if err := os.WriteFile(path, original, 0600); err != nil {
		t.Fatal(err)
	}
	old, err := os.Stat(path)
	if err != nil || !sameRegularFile(path, old) {
		t.Fatal("cannot identify original")
	}
	prepare := func(stage string) error {
		if stage == path || filepath.Dir(stage) != dir || !sameRegularFile(path, old) {
			t.Fatal("changed old file during preparation")
		}
		b, err := os.ReadFile(stage)
		if err != nil || len(b) != 8<<20 || !bytes.Equal(b, make([]byte, len(b))) {
			t.Fatalf("incomplete zero-initialized staging file: %v", err)
		}
		return nil
	}
	fail := errors.New("cannot pin index")
	if _, err := ensurePreparedFile(path, 8, false, true, func(stage string) error {
		if err := prepare(stage); err != nil {
			t.Fatal(err)
		}
		return fail
	}); !errors.Is(err, fail) {
		t.Fatal(err)
	}
	if b, err := os.ReadFile(path); err != nil || !bytes.Equal(b, original) || !sameRegularFile(path, old) {
		t.Fatal("failed staging modified original")
	}
	if list, err := os.ReadDir(dir); err != nil || len(list) != 1 {
		t.Fatal("stage was not cleaned up")
	}
	if made, err := ensurePreparedFile(path, 8, false, true, prepare); err != nil || !made || sameRegularFile(path, old) {
		t.Fatalf("failed atomic replacement: %v", err)
	}
	if made, err := EnsurePreallocatedFileAtLeast(path, 8); err != nil || made {
		t.Fatalf("existing allocation not reused: %v", err)
	}
}

func TestHotPackRefusesRacingCreatorAndLinks(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, HotPackFileName)
	original := []byte("racing creator")
	_, err := ensurePreparedFile(path, 8, false, true, func(stage string) error {
		return os.WriteFile(path, original, 0600)
	})
	if err == nil {
		t.Fatal("overwrote concurrent creator")
	}
	if b, err := os.ReadFile(path); err != nil || !bytes.Equal(b, original) {
		t.Fatal("lost racing file")
	}
	link := filepath.Join(dir, "alias")
	if err := os.Symlink(path, link); err != nil {
		t.Skipf("symlink unavailable: %v", err)
	}
	if _, err := EnsurePreallocatedFileAtLeast(link, 8); err == nil {
		t.Fatal("accepted linked HotPack")
	}
	if b, err := os.ReadFile(path); err != nil || !bytes.Equal(b, original) {
		t.Fatal("link target changed")
	}
}
