package ioctl

import (
	"errors"
	"testing"
)

func setClusterRangeAllocated(bitmap []byte, startLCN, count uint64) {
	for c := startLCN; c < startLCN+count; c++ {
		bitmap[c>>3] |= byte(1) << (c & 7)
	}
}

func setClusterRangeFree(bitmap []byte, startLCN, count uint64) {
	for c := startLCN; c < startLCN+count; c++ {
		bitmap[c>>3] &^= byte(1) << (c & 7)
	}
}

func TestFindOutermostFreeRuns_LSBOrderAndExactBitBoundaries(t *testing.T) {
	// Byte 0 = 0b0000_0001 -> LCN 0 allocated, LCN 1..7 free (7 clusters)
	// Byte 1 = 0b1000_0000 -> LCN 8..14 free (7 clusters), LCN 15 allocated
	// Combined contiguous free run = LCN 1..14 (14 clusters)
	bitmap := []byte{0x01, 0x80}

	runs := FindOutermostFreeRuns(bitmap, 16, 14, 8)
	if len(runs) != 1 || runs[0].StartLCN != 1 || runs[0].ClusterCount != 14 {
		t.Fatalf("got runs %+v, want [{StartLCN:1 ClusterCount:14}]", runs)
	}

	// Requesting 10 clusters should pick the lowest-LCN prefix starting at LCN 1
	runs = FindOutermostFreeRuns(bitmap, 16, 10, 8)
	if len(runs) != 1 || runs[0].StartLCN != 1 || runs[0].ClusterCount != 10 {
		t.Fatalf("got runs %+v, want [{StartLCN:1 ClusterCount:10}]", runs)
	}

	// Requesting 15 clusters when only 14 are free -> nil
	if got := FindOutermostFreeRuns(bitmap, 16, 15, 8); got != nil {
		t.Fatalf("got %+v, want nil when free clusters < neededClusters", got)
	}
}

func TestFindOutermostFreeRuns_UnalignedTotalClustersTailGuard(t *testing.T) {
	// 1 byte has 8 bits (0..7), but volume only has 10 clusters across 2 bytes (LCN 0..9).
	// Bits 10..15 in byte 1 are 0 in buffer, MUST NOT be counted as free clusters!
	bitmap := []byte{0xFF, 0x00} // LCN 0..7 allocated, LCN 8..9 free (only 2 valid free clusters!)
	if got := FindOutermostFreeRuns(bitmap, 10, 4, 8); got != nil {
		t.Fatalf("expected nil across tail padding bits beyond totalClusters, got %+v", got)
	}
	got := FindOutermostFreeRuns(bitmap, 10, 2, 8)
	if len(got) != 1 || got[0].StartLCN != 8 || got[0].ClusterCount != 2 {
		t.Fatalf("got %+v, want [{StartLCN:8 ClusterCount:2}]", got)
	}
}

func TestFindOutermostFreeRuns_PrefersSingleContiguousOverEarlierFragments(t *testing.T) {
	// Total 1000 clusters. Start all allocated (0xFF), carve out:
	//   - 3 small outer holes of 25 clusters each at LCN 10, 50, 90 (total 75 >= 60!)
	//   - 1 single contiguous free run of 64 clusters at LCN 200
	//   - another larger contiguous free run of 200 clusters at LCN 500
	// Must select the LOWEST-LCN single contiguous run >= 60 -> LCN 200 (count 60)!
	total := uint64(1000)
	bm := make([]byte, (total+7)/8)
	for i := range bm {
		bm[i] = 0xFF
	}
	setClusterRangeFree(bm, 10, 25)
	setClusterRangeFree(bm, 50, 25)
	setClusterRangeFree(bm, 90, 25)
	setClusterRangeFree(bm, 200, 64)
	setClusterRangeFree(bm, 500, 200)

	runs := FindOutermostFreeRuns(bm, total, 60, 8)
	if len(runs) != 1 || runs[0].StartLCN != 200 || runs[0].ClusterCount != 60 {
		t.Fatalf("got %+v, want single contiguous outer run at LCN 200 count 60", runs)
	}

	// Retry starting past LCN 264 must land on LCN 500
	retryRuns := FindOutermostFreeRunsFrom(bm, 264, total, 60, 8)
	if len(retryRuns) != 1 || retryRuns[0].StartLCN != 500 || retryRuns[0].ClusterCount != 60 {
		t.Fatalf("retry got %+v, want [{StartLCN:500 ClusterCount:60}]", retryRuns)
	}
}

func TestFindOutermostFreeRuns_FragmentedFallbackClosestToLCN0(t *testing.T) {
	// Heavily fragmented volume (2000 clusters): NO single run >= 100 exists.
	// Noise: 10 tiny 2-cluster holes near LCN 4..40 (must not waste maxSplits=4 on tiny 2-cluster holes!).
	// Medium outer runs:
	//   LCN 100: 30 clusters
	//   LCN 200: 35 clusters
	//   LCN 300: 25 clusters
	//   LCN 400: 30 clusters  (30+35+25+30 = 120 >= 100 -> freezes here in outer zone <= LCN 400!)
	// Inner-track runs that should NOT be needed because outer zone already satisfied 100 clusters:
	//   LCN 1500: 80 clusters
	//   LCN 1700: 80 clusters
	total := uint64(2000)
	bm := make([]byte, (total+7)/8)
	for i := range bm {
		bm[i] = 0xFF
	}
	for i := uint64(0); i < 10; i++ {
		setClusterRangeFree(bm, 4+i*4, 2)
	}
	setClusterRangeFree(bm, 100, 30)
	setClusterRangeFree(bm, 200, 35)
	setClusterRangeFree(bm, 300, 25)
	setClusterRangeFree(bm, 400, 30)
	setClusterRangeFree(bm, 1500, 80)
	setClusterRangeFree(bm, 1700, 80)

	runs := FindOutermostFreeRuns(bm, total, 100, 4)
	if len(runs) != 4 {
		t.Fatalf("expected 4 fallback runs, got %d: %+v", len(runs), runs)
	}
	var sum uint64
	for i, r := range runs {
		if r.StartLCN > 400 {
			t.Fatalf("run %d drifted to inner track LCN %d: %+v", i, r.StartLCN, runs)
		}
		if i > 0 && r.StartLCN <= runs[i-1].StartLCN {
			t.Fatalf("runs not sorted in ascending LCN order: %+v", runs)
		}
		sum += r.ClusterCount
	}
	if sum != 100 {
		t.Fatalf("total clusters = %d, want exact 100 (%+v)", sum, runs)
	}
	// Verify last run at LCN 400 was trimmed from 30 to 10 (30 + 35 + 25 + 10 = 100)
	if runs[0].StartLCN != 100 || runs[3].StartLCN != 400 || runs[3].ClusterCount != 10 {
		t.Fatalf("unexpected run layout: %+v", runs)
	}

	// With maxSplits=1, fragmented fallback is disabled -> returns nil
	if got := FindOutermostFreeRuns(bm, total, 100, 1); got != nil {
		t.Fatalf("expected nil with maxSplits=1 on fragmented volume, got %+v", got)
	}
}

func TestFindOutermostFreeRuns_Large64GiBVolumeSimulation(t *testing.T) {
	// Simulate 64 GiB NTFS volume (16,777,216 clusters of 4 KiB = 2 MiB bitmap)
	// First 131,072 clusters (512 MiB) allocated for $Boot/$Mft/OS metadata,
	// then free outer-platter zone starting at LCN 131,072 for a 256 MiB CoW file (65,536 clusters).
	const totalClusters = uint64(16 * 1024 * 1024)
	const neededClusters = uint64(65536) // 256 MiB
	bm := make([]byte, totalClusters/8)
	for i := 0; i < 131072/8; i++ {
		bm[i] = 0xFF
	}
	// Also dirty a small allocated island at LCN 131072+1000 so LCN 131072..132071 is too small (1000 < 65536)
	setClusterRangeAllocated(bm, 131072+1000, 16)

	runs := FindOutermostFreeRuns(bm, totalClusters, neededClusters, DefaultMaxOuterSplits)
	wantStart := uint64(131072 + 1000 + 16)
	if len(runs) != 1 || runs[0].StartLCN != wantStart || runs[0].ClusterCount != neededClusters {
		t.Fatalf("got %+v, want [{StartLCN:%d ClusterCount:%d}]", runs, wantStart, neededClusters)
	}
}

func TestComputeOuterTrackMetricsAndTrimExtents(t *testing.T) {
	volBytes := uint64(100) * 1024 * 1024 * 1024 // 100 GiB
	extents := []CowExtent{
		{StartByteOffset: 512 * 1024 * 1024, LengthBytes: 256 * 1024 * 1024}, // 0.5 GiB offset, 256 MiB contiguous
	}
	m := ComputeOuterTrackMetrics(`C:\ProgramData\Anertia\anertia_cow.bin`, extents, 4096, volBytes, 512)
	if !m.Contiguous || m.ExtentCount != 1 {
		t.Fatalf("expected contiguous 1 extent, got %+v", m)
	}
	if m.StartLCN != (512*1024*1024)/4096 {
		t.Fatalf("StartLCN = %d, want %d", m.StartLCN, (512*1024*1024)/4096)
	}
	if m.StartLBA != (512*1024*1024)/512 {
		t.Fatalf("StartLBA = %d, want %d", m.StartLBA, (512*1024*1024)/512)
	}
	if m.OuterZonePct < 0.49 || m.OuterZonePct > 0.51 {
		t.Fatalf("OuterZonePct = %.4f, want ~0.50%%", m.OuterZonePct)
	}

	trimmed := TrimExtentsToBytes([]CowExtent{
		{StartByteOffset: 40960, LengthBytes: 40 * 1024 * 1024},
		{StartByteOffset: 90 * 1024 * 1024, LengthBytes: 40 * 1024 * 1024},
	}, 64*1024*1024)
	if len(trimmed) != 2 || trimmed[0].LengthBytes != 40*1024*1024 || trimmed[1].LengthBytes != 24*1024*1024 {
		t.Fatalf("TrimExtentsToBytes got %+v", trimmed)
	}
	if SystemAdminOnlySDDL != "D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)" {
		t.Fatalf("SystemAdminOnlySDDL = %q, want protected SY+BA SDDL", SystemAdminOnlySDDL)
	}
}

func TestTG02_MultiSegmentRetryPreservesCurVcn(t *testing.T) {
	// Fragmented 256-cluster file split across 3 initial runs:
	//   Run 0: LCN 100..199 (100 clusters) -> SUCCEEDS (VCN 0..99 moved!)
	//   Run 1: LCN 300..399 (100 clusters) -> CONFLICTS mid-scan (ERROR_ACCESS_DENIED)!
	//   Run 2: LCN 450..505 (56 clusters)  -> never reached on attempt 0
	// On retry, ExecuteMoveRunsWithRetry MUST:
	//   - keep curVcn == 100 (NEVER reset to 0 or re-move VCN 0..99!),
	//   - search ONLY for remaining 256 - 100 = 156 clusters starting past LCN 400,
	//   - land VCN 100..255 onto the fresh free run at LCN 600..755!
	const totalClusters = uint64(1200)
	const neededClusters = uint64(256)

	initialRuns := []ClusterRun{
		{StartLCN: 100, ClusterCount: 100},
		{StartLCN: 300, ClusterCount: 100},
		{StartLCN: 450, ClusterCount: 56},
	}

	type moveCall struct {
		vcn   int64
		lcn   int64
		count uint32
	}
	var calls []moveCall
	errConflict := errors.New("STATUS_ALREADY_COMMITTED")

	movedOK, finalVcn, lastErr := ExecuteMoveRunsWithRetry(
		initialRuns,
		totalClusters,
		neededClusters,
		8,
		3,
		func(startingVcn int64, startingLcn int64, clusterCount uint32) error {
			calls = append(calls, moveCall{vcn: startingVcn, lcn: startingLcn, count: clusterCount})
			if startingLcn == 300 {
				return errConflict
			}
			return nil
		},
		func() ([]byte, error) {
			bm := make([]byte, (totalClusters+7)/8)
			for i := range bm {
				bm[i] = 0xFF
			}
			// Leave an outer free run at LCN 20..250 (below nextMinLCN=400 — must be skipped!)
			setClusterRangeFree(bm, 20, 230)
			// Leave the post-conflict free run at LCN 600..800 (>= 156 clusters!)
			setClusterRangeFree(bm, 600, 200)
			return bm, nil
		},
	)

	if !movedOK || finalVcn != 256 || lastErr != nil {
		t.Fatalf("got (movedOK=%v, finalVcn=%d, lastErr=%v), want (true, 256, nil)", movedOK, finalVcn, lastErr)
	}
	if len(calls) != 3 {
		t.Fatalf("expected exactly 3 move calls (seg0 ok, seg1 fail, retry rem ok), got %d: %+v", len(calls), calls)
	}
	// Verify seg0 = VCN 0..99 @ LCN 100, seg1 attempt = VCN 100 @ LCN 300, retry = VCN 100..255 @ LCN 600 (NEVER VCN 0!)
	if calls[0] != (moveCall{vcn: 0, lcn: 100, count: 100}) {
		t.Fatalf("call[0] = %+v, want {vcn:0 lcn:100 count:100}", calls[0])
	}
	if calls[1] != (moveCall{vcn: 100, lcn: 300, count: 100}) {
		t.Fatalf("call[1] = %+v, want {vcn:100 lcn:300 count:100}", calls[1])
	}
	if calls[2] != (moveCall{vcn: 100, lcn: 600, count: 156}) {
		t.Fatalf("call[2] = %+v, want {vcn:100 lcn:600 count:156} (curVcn preserved!)", calls[2])
	}

	// Exhaustion path: no free space past LCN 400 -> returns movedOK=false, finalVcn=100, lastErr=errConflict
	ok2, vcn2, err2 := ExecuteMoveRunsWithRetry(
		initialRuns,
		totalClusters,
		neededClusters,
		8,
		3,
		func(startingVcn int64, startingLcn int64, clusterCount uint32) error {
			if startingLcn == 300 {
				return errConflict
			}
			return nil
		},
		func() ([]byte, error) {
			bm := make([]byte, (totalClusters+7)/8)
			for i := range bm {
				bm[i] = 0xFF
			}
			return bm, nil
		},
	)
	if ok2 || vcn2 != 100 || err2 != errConflict {
		t.Fatalf("exhaustion got (%v, %d, %v), want (false, 100, errConflict)", ok2, vcn2, err2)
	}
}
