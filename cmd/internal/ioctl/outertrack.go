package ioctl

import (
	"fmt"
	"sort"
)

const DefaultMaxOuterSplits = 8

// ClusterRun represents a contiguous physical NTFS Logical Cluster Number (LCN) range.
type ClusterRun struct {
	StartLCN     uint64 `json:"start_lcn"`
	ClusterCount uint64 `json:"cluster_count"`
}

// OuterTrackMetrics summarizes the physical outer-platter placement and cluster-pinning state
// of an Anertia backing file (anertia_cow.bin or anertia_hotpack.bin).
type OuterTrackMetrics struct {
	FilePath         string      `json:"file_path"`
	FileBytes        uint64      `json:"file_bytes"`
	VolumeBytes      uint64      `json:"volume_bytes"`
	BytesPerCluster  uint64      `json:"bytes_per_cluster"`
	SectorSize       uint64      `json:"sector_size"`
	ExtentCount      int         `json:"extent_count"`
	Contiguous       bool        `json:"contiguous"`
	StartByteOffset  uint64      `json:"start_byte_offset"`
	StartLCN         uint64      `json:"start_lcn"`
	StartLBA         uint64      `json:"start_lba"`
	OuterZonePct     float64     `json:"outer_zone_pct"`
	Relocated        bool        `json:"relocated"`
	ClusterProtected bool        `json:"cluster_protected"`
	RelocateNote     string      `json:"relocate_note,omitempty"`
	Extents          []CowExtent `json:"extents,omitempty"`
}

// LockedClusterFile holds an open exclusive Win32 file handle pinned with
// FSCTL_MARK_HANDLE(MARK_HANDLE_PROTECT_CLUSTERS) for the lifetime of AnertiaSvc.
type LockedClusterFile struct {
	Handle  uintptr
	Path    string
	Drive   string
	Metrics OuterTrackMetrics
}

// VerifyLockReport captures diagnostic results from attempting external access & cluster movement
// against a file pinned by AnertiaSvc.
type VerifyLockReport struct {
	FilePath             string            `json:"file_path"`
	ExclusiveOpenBlocked bool              `json:"exclusive_open_blocked"`
	ExclusiveOpenErr     string            `json:"exclusive_open_err,omitempty"`
	WriteDeleteBlocked   bool              `json:"write_delete_blocked"`
	WriteDeleteErr       string            `json:"write_delete_err,omitempty"`
	MoveFileAttempted    bool              `json:"move_file_attempted"`
	MoveFileBlocked      bool              `json:"move_file_blocked"`
	MoveFileErr          string            `json:"move_file_err,omitempty"`
	KernelCowPinned      bool              `json:"kernel_cow_pinned"`
	Metrics              OuterTrackMetrics `json:"metrics"`
}

// Verified returns true when Windows/NTFS hard-blocked concurrent data/write/delete opens
// and blocked (or prevented) FSCTL_MOVE_FILE cluster relocation.
func (r VerifyLockReport) Verified() bool {
	if !r.ExclusiveOpenBlocked || !r.WriteDeleteBlocked {
		return false
	}
	if r.MoveFileAttempted && !r.MoveFileBlocked {
		return false
	}
	return true
}

// FindOutermostFreeRuns scans an NTFS VOLUME_BITMAP_BUFFER (LSB-first per byte: bit 0..7 = allocated(1)/free(0))
// from LCN 0 upward (physically outermost HDD platter tracks!) for the lowest-LCN single contiguous
// free run of length >= neededClusters.
//
// Fallback: if no single contiguous run >= neededClusters exists on the volume and maxSplits > 1,
// it greedily picks up to maxSplits large free runs closest to LCN 0 totaling exact neededClusters,
// returned in ascending StartLCN order for monotonic forward head sweep.
func FindOutermostFreeRuns(bitmap []byte, totalClusters uint64, neededClusters uint64, maxSplits int) []ClusterRun {
	return FindOutermostFreeRunsFrom(bitmap, 0, totalClusters, neededClusters, maxSplits)
}

// FindOutermostFreeRunsFrom is identical to FindOutermostFreeRuns but begins scanning at minLCN
// (used when retrying past a cluster range concurrently claimed mid-relocation).
func FindOutermostFreeRunsFrom(bitmap []byte, minLCN uint64, totalClusters uint64, neededClusters uint64, maxSplits int) []ClusterRun {
	if neededClusters == 0 || totalClusters == 0 || len(bitmap) == 0 {
		return nil
	}
	limit := totalClusters
	maxBits := uint64(len(bitmap)) * 8
	if limit > maxBits {
		limit = maxBits
	}
	if minLCN >= limit {
		return nil
	}
	if maxSplits <= 0 {
		maxSplits = 1
	}

	var top []ClusterRun
	if maxSplits > 1 {
		top = make([]ClusterRun, 0, maxSplits)
	}
	var topSum uint64

	recordFallback := func(start, count uint64) {
		if count == 0 || maxSplits <= 1 || topSum >= neededClusters {
			return
		}
		if len(top) < maxSplits {
			top = append(top, ClusterRun{StartLCN: start, ClusterCount: count})
			topSum += count
			return
		}
		// Find smallest run currently in top (break ties by discarding higher StartLCN)
		minIdx := 0
		for i := 1; i < len(top); i++ {
			if top[i].ClusterCount < top[minIdx].ClusterCount ||
				(top[i].ClusterCount == top[minIdx].ClusterCount && top[i].StartLCN > top[minIdx].StartLCN) {
				minIdx = i
			}
		}
		if count > top[minIdx].ClusterCount {
			topSum = topSum - top[minIdx].ClusterCount + count
			top[minIdx] = ClusterRun{StartLCN: start, ClusterCount: count}
		}
	}

	inRun := false
	var runStart uint64

	lcn := minLCN
	for lcn < limit {
		// Fast 8-cluster byte path when byte-aligned and at least 8 clusters remain
		if (lcn&7) == 0 && lcn+8 <= limit {
			b := bitmap[lcn>>3]
			if b == 0xFF {
				if inRun {
					recordFallback(runStart, lcn-runStart)
					inRun = false
				}
				lcn += 8
				continue
			}
			if b == 0x00 {
				if !inRun {
					inRun = true
					runStart = lcn
				}
				lcn += 8
				if lcn-runStart >= neededClusters {
					return []ClusterRun{{StartLCN: runStart, ClusterCount: neededClusters}}
				}
				continue
			}
		}

		allocated := (bitmap[lcn>>3] & (byte(1) << (lcn & 7))) != 0
		if !allocated {
			if !inRun {
				inRun = true
				runStart = lcn
			}
			lcn++
			if lcn-runStart >= neededClusters {
				return []ClusterRun{{StartLCN: runStart, ClusterCount: neededClusters}}
			}
		} else {
			if inRun {
				recordFallback(runStart, lcn-runStart)
				inRun = false
			}
			lcn++
		}
	}

	if inRun {
		runLen := limit - runStart
		if runLen >= neededClusters {
			return []ClusterRun{{StartLCN: runStart, ClusterCount: neededClusters}}
		}
		recordFallback(runStart, runLen)
	}

	if maxSplits <= 1 || topSum < neededClusters {
		return nil
	}

	sort.Slice(top, func(i, j int) bool {
		return top[i].StartLCN < top[j].StartLCN
	})

	out := make([]ClusterRun, 0, len(top))
	rem := neededClusters
	for _, r := range top {
		if rem == 0 {
			break
		}
		take := r.ClusterCount
		if take > rem {
			take = rem
		}
		out = append(out, ClusterRun{StartLCN: r.StartLCN, ClusterCount: take})
		rem -= take
	}
	if rem != 0 {
		return nil
	}
	return out
}

// ComputeOuterTrackMetrics derives LCN, LBA, contiguity, and OuterZonePct metrics from physical volume extents.
func ComputeOuterTrackMetrics(filePath string, extents []CowExtent, bytesPerCluster uint64, volumeBytes uint64, sectorSize uint64) OuterTrackMetrics {
	if bytesPerCluster == 0 {
		bytesPerCluster = 4096
	}
	if sectorSize == 0 {
		sectorSize = 512
	}
	m := OuterTrackMetrics{
		FilePath:        filePath,
		VolumeBytes:     volumeBytes,
		BytesPerCluster: bytesPerCluster,
		SectorSize:      sectorSize,
		ExtentCount:     len(extents),
		Contiguous:      len(extents) == 1,
	}
	if len(extents) == 0 {
		return m
	}
	m.Extents = make([]CowExtent, len(extents))
	copy(m.Extents, extents)
	for _, e := range extents {
		m.FileBytes += e.LengthBytes
	}
	m.StartByteOffset = extents[0].StartByteOffset
	m.StartLCN = extents[0].StartByteOffset / bytesPerCluster
	m.StartLBA = extents[0].StartByteOffset / sectorSize
	if volumeBytes > 0 {
		m.OuterZonePct = 100.0 * float64(extents[0].StartByteOffset) / float64(volumeBytes)
	}
	return m
}

// TrimExtentsToBytes caps a slice of 4 KiB-aligned extents to at most maxBytes.
func TrimExtentsToBytes(extents []CowExtent, maxBytes uint64) []CowExtent {
	const page = uint64(4096)
	maxBytes &= ^(page - 1)
	if maxBytes == 0 || len(extents) == 0 {
		return nil
	}
	out := make([]CowExtent, 0, len(extents))
	var acc uint64
	for _, e := range extents {
		if acc >= maxBytes {
			break
		}
		rem := maxBytes - acc
		take := e.LengthBytes
		if take > rem {
			take = rem & ^(page - 1)
		}
		if take > 0 {
			out = append(out, CowExtent{
				StartByteOffset: e.StartByteOffset,
				LengthBytes:     take,
			})
			acc += take
		}
	}
	return out
}

// FormatOuterTrackSummary formats a concise one-line human-readable placement summary.
func FormatOuterTrackSummary(m OuterTrackMetrics) string {
	if m.ExtentCount == 0 {
		return "not allocated"
	}
	extDesc := fmt.Sprintf("%d extents", m.ExtentCount)
	if m.ExtentCount == 1 {
		extDesc = "1 contiguous extent"
	}
	pinTag := ""
	if m.ClusterProtected {
		pinTag = " [PROTECT_CLUSTERS]"
	}
	return fmt.Sprintf("Outer Platter Zone: %.2f%% from LBA 0 (LBA %d, LCN %d, offset 0x%x), %s%s",
		m.OuterZonePct, m.StartLBA, m.StartLCN, m.StartByteOffset, extDesc, pinTag)
}

// MoveChunkFunc issues a single contiguous cluster move (FSCTL_MOVE_FILE on Windows).
type MoveChunkFunc func(startingVcn int64, startingLcn int64, clusterCount uint32) error

// RefreshBitmapFunc reloads a fresh NTFS volume bitmap when retrying past a cluster conflict.
type RefreshBitmapFunc func() ([]byte, error)

// ExecuteMoveRunsWithRetry moves neededClusters across initialRuns and, upon any mid-move conflict
// in segment >= 2, preserves curVcn intact and queries only the remaining (neededClusters - curVcn)
// clusters past the contested LCN chunk instead of resetting curVcn to 0.
func ExecuteMoveRunsWithRetry(
	initialRuns []ClusterRun,
	totalClusters uint64,
	neededClusters uint64,
	maxSplits int,
	maxAttempts int,
	moveFn MoveChunkFunc,
	refreshBitmap RefreshBitmapFunc,
) (movedOK bool, finalVcn int64, lastErr error) {
	if neededClusters == 0 {
		return true, 0, nil
	}
	if maxSplits <= 0 {
		maxSplits = DefaultMaxOuterSplits
	}
	if maxAttempts <= 0 {
		maxAttempts = 3
	}

	runs := initialRuns
	var curVcn int64 = 0
	movedSegments := 0

	for attempt := 0; attempt < maxAttempts; attempt++ {
		if uint64(curVcn) >= neededClusters {
			return true, curVcn, nil
		}
		if len(runs) == 0 {
			break
		}

		var failedRun ClusterRun
		attemptOK := true

		for _, run := range runs {
			rem := run.ClusterCount
			lcn := int64(run.StartLCN)
			for rem > 0 {
				if uint64(curVcn) >= neededClusters {
					break
				}
				chunk := rem
				if maxRem := neededClusters - uint64(curVcn); chunk > maxRem {
					chunk = maxRem
				}
				if chunk > 0x40000000 {
					chunk = 0x40000000
				}
				if merr := moveFn(curVcn, lcn, uint32(chunk)); merr != nil {
					lastErr = merr
					failedRun = ClusterRun{StartLCN: uint64(lcn), ClusterCount: chunk}
					attemptOK = false
					break
				}
				curVcn += int64(chunk)
				lcn += int64(chunk)
				rem -= chunk
			}
			if !attemptOK {
				break
			}
			movedSegments++
		}

		if attemptOK || uint64(curVcn) >= neededClusters {
			return true, curVcn, nil
		}

		// Preserve curVcn intact and only search for remaining clusters past the contested LCN range!
		remNeeded := neededClusters - uint64(curVcn)
		remSplits := maxSplits - movedSegments
		if remSplits < 1 {
			remSplits = 1
		}
		nextMinLCN := failedRun.StartLCN + failedRun.ClusterCount
		if refreshBitmap == nil {
			break
		}
		freshBM, rerr := refreshBitmap()
		if rerr != nil {
			break
		}
		runs = FindOutermostFreeRunsFrom(freshBM, nextMinLCN, totalClusters, remNeeded, remSplits)
	}
	return false, curVcn, lastErr
}
