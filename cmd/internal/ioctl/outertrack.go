package ioctl

import (
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"sort"
)

const (
	DefaultMaxOuterSplits = 8
	MaxBootHotPackExtents = 4
)

// HotPackZoneEnd is an exclusive LCN limit. Volume-relative LCN is only
// a placement heuristic, not a guarantee about the disk's physical tracks.
func HotPackZoneEnd(total uint64) uint64 {
	return total/10*3 + total%10*3/10
}

// FindHotPackRuns prefers a single extent inside the first 30%, then
// 2..4 large extents wholly in that range, before a single later extent.
// A split costs a seek, so avoid tiny tail fragments (< 1/8 of the file).
func FindHotPackRuns(bitmap []byte, total, need uint64, splits int) []ClusterRun {
	return findBootRuns(bitmap, total, need, splits, 1)
}

// align is the number of whole NTFS clusters per minimum 4 KiB transfer.
// Skip LCN 0 even if the bitmap has it clear. No boot map may cover it.
func findBootRuns(bitmap []byte, total, need uint64, splits int, align uint64) []ClusterRun {
	if splits > 1 {
		runs := findFrontRuns(bitmap, 1, HotPackZoneEnd(total), need, splits, minBootPiece(need, align), align)
		if len(runs) > 0 {
			return runs
		}
	}
	return findFreeRuns(bitmap, 1, total, need, 1, 0, align)
}

func minBootPiece(need, align uint64) uint64 {
	// Round up to one eighth, then to whole transfer units.
	if need == 0 {
		return 0
	}
	return ((need-1)/(8*align) + 1) * align
}

func findFrontRuns(bitmap []byte, start, end, need uint64, splits int, minPiece, align uint64) []ClusterRun {
	if splits > MaxBootHotPackExtents {
		splits = MaxBootHotPackExtents
	}
	// findFreeRuns already prefers one run to a split layout.
	if splits == 1 {
		return findFreeRuns(bitmap, start, end, need, 1, 0, align)
	}
	for n := 2; n <= splits; n++ {
		if runs := findFreeRuns(bitmap, start, end, need, n, minPiece, align); len(runs) > 0 {
			return runs
		}
	}
	return nil
}

// A forced search can still keep an existing front-zone layout. Its own
// clusters are marked busy, so the best free run can be much farther back.
func inFrontZone(m OuterTrackMetrics, zoneEnd uint64) bool {
	if len(m.Extents) == 0 || m.BytesPerCluster == 0 {
		return false
	}
	for _, e := range m.Extents {
		if (e.StartByteOffset+e.LengthBytes)/m.BytesPerCluster > zoneEnd ||
			e.LengthBytes < m.FileBytes/8 {
			return false
		}
	}
	return true
}

// Compare only validated mappings and ascending, nonempty candidate runs.
func keepBootPlacement(m OuterTrackMetrics, best []ClusterRun, zoneEnd uint64) bool {
	if inFrontZone(m, zoneEnd) {
		last := best[len(best)-1]
		if last.StartLCN+last.ClusterCount > zoneEnd || len(best) > len(m.Extents) {
			return true
		}
		if len(best) < len(m.Extents) {
			return false
		}
		return m.StartLCN <= best[0].StartLCN
	}
	return len(m.Extents) == 1 && m.StartLCN <= best[0].StartLCN
}

// NTFS supports clusters larger than 64 KiB. Never guess the address
// multiplier for a raw-volume transfer when geometry is missing.
func validClusterBytes(b uint64) bool {
	return b >= 512 && b <= 2<<20 && b&(b-1) == 0
}

func physicalExtent(lcn, count, bytesPerCluster uint64) (CowExtent, error) {
	if !validClusterBytes(bytesPerCluster) || count == 0 ||
		lcn > ^uint64(0)/bytesPerCluster || count > ^uint64(0)/bytesPerCluster-lcn {
		return CowExtent{}, fmt.Errorf("invalid NTFS LCN, length or cluster size")
	}
	return CowExtent{StartByteOffset: lcn * bytesPerCluster, LengthBytes: count * bytesPerCluster}, nil
}

// ValidateBootExtents requires exact 4 KiB-aligned non-overlapping ranges.
// Order is file VCN order and must never be silently sorted by physical LCN.
func ValidateBootExtents(extents []CowExtent, volumeBytes uint64, limit int) error {
	if len(extents) == 0 || len(extents) > limit {
		return fmt.Errorf("got %d extents, require 1..%d", len(extents), limit)
	}
	var total uint64
	for i, e := range extents {
		if e.StartByteOffset == 0 || e.StartByteOffset%4096 != 0 || e.LengthBytes == 0 || e.LengthBytes%4096 != 0 ||
			e.StartByteOffset >= volumeBytes || e.LengthBytes > volumeBytes-e.StartByteOffset {
			return fmt.Errorf("extent %d outside volume or unaligned", i)
		}
		for _, prev := range extents[:i] {
			if e.StartByteOffset < prev.StartByteOffset+prev.LengthBytes && prev.StartByteOffset < e.StartByteOffset+e.LengthBytes {
				return fmt.Errorf("overlapping boot extents")
			}
		}
		total += e.LengthBytes
	}
	if total < 8<<20 {
		return fmt.Errorf("boot container below 8 MiB")
	}
	return nil
}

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
	Handle           uintptr
	Path             string
	Drive            string
	DiskNumber       uint32
	PartitionNumber  uint32
	NtfsSerialNumber uint64
	Metrics          OuterTrackMetrics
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
// from LCN 0 upward for the lowest-LCN single contiguous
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
	return findFreeRuns(bitmap, minLCN, totalClusters, neededClusters, maxSplits, 0, 1)
}

func findFreeRuns(bitmap []byte, minLCN, totalClusters, neededClusters uint64, maxSplits int, minPiece, align uint64) []ClusterRun {
	if neededClusters == 0 || totalClusters == 0 || len(bitmap) == 0 || neededClusters%align != 0 {
		return nil
	}
	limit := totalClusters
	maxBits := uint64(len(bitmap)) * 8
	if limit > maxBits {
		limit = maxBits
	}
	if minLCN >= limit || neededClusters > limit-minLCN {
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

	recordFallback := func(start, end uint64) {
		if end <= start {
			return
		}
		count := (end - start) &^ (align - 1)
		if count == 0 || count < minPiece || maxSplits <= 1 || topSum >= neededClusters {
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
					recordFallback(runStart, lcn)
					inRun = false
				}
				lcn += 8
				continue
			}
			if b == 0x00 {
				if !inRun {
					inRun = true
					runStart = (lcn + align - 1) &^ (align - 1)
				}
				lcn += 8
				if lcn >= runStart+neededClusters {
					return []ClusterRun{{StartLCN: runStart, ClusterCount: neededClusters}}
				}
				continue
			}
		}

		allocated := (bitmap[lcn>>3] & (byte(1) << (lcn & 7))) != 0
		if !allocated {
			if !inRun {
				inRun = true
				runStart = (lcn + align - 1) &^ (align - 1)
			}
			lcn++
			if lcn >= runStart+neededClusters {
				return []ClusterRun{{StartLCN: runStart, ClusterCount: neededClusters}}
			}
		} else {
			if inRun {
				recordFallback(runStart, lcn)
				inRun = false
			}
			lcn++
		}
	}

	if inRun {
		recordFallback(runStart, limit)
	}

	if maxSplits <= 1 || topSum < neededClusters {
		return nil
	}

	sort.Slice(top, func(i, j int) bool {
		return top[i].StartLCN < top[j].StartLCN
	})

	out := make([]ClusterRun, 0, len(top))
	rem := neededClusters
	for i, r := range top {
		if rem == 0 {
			break
		}
		take := r.ClusterCount
		reserve := uint64(len(top)-i-1) * minPiece
		if reserve >= rem || rem-reserve < minPiece {
			return nil
		}
		if take > rem-reserve {
			take = rem - reserve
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
	if bytesPerCluster != 0 {
		m.StartLCN = extents[0].StartByteOffset / bytesPerCluster
	}
	if sectorSize != 0 {
		m.StartLBA = extents[0].StartByteOffset / sectorSize
	}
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
	return executeAlignedMove(initialRuns, totalClusters, neededClusters, maxSplits, maxAttempts, 1, moveFn, refreshBitmap)
}

func executeAlignedMove(
	initialRuns []ClusterRun, totalClusters, neededClusters uint64,
	maxSplits, maxAttempts int, align uint64,
	moveFn MoveChunkFunc, refreshBitmap RefreshBitmapFunc,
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
	if len(initialRuns) == 0 || len(initialRuns) > maxSplits || neededClusters > totalClusters ||
		totalClusters > 1<<63-1 || neededClusters%align != 0 {
		return false, 0, fmt.Errorf("invalid relocation plan")
	}
	// Reject a partial plan before issuing any FSCTL_MOVE_FILE calls.
	var planned, previousEnd uint64
	for _, r := range initialRuns {
		if r.StartLCN < previousEnd || r.StartLCN >= totalClusters || r.ClusterCount == 0 ||
			r.ClusterCount > totalClusters-r.StartLCN || (r.StartLCN|r.ClusterCount)%align != 0 {
			return false, 0, fmt.Errorf("invalid relocation extent")
		}
		previousEnd = r.StartLCN + r.ClusterCount
		planned += r.ClusterCount
	}
	if planned != neededClusters {
		return false, 0, fmt.Errorf("incomplete relocation plan")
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
				if rem == run.ClusterCount {
					movedSegments++
				}
				curVcn += int64(chunk)
				lcn += int64(chunk)
				rem -= chunk
			}
			if !attemptOK {
				break
			}
		}

		if uint64(curVcn) >= neededClusters {
			return true, curVcn, nil
		}
		if attemptOK {
			return false, curVcn, fmt.Errorf("incomplete relocation plan")
		}

		// Preserve curVcn intact and only search for remaining clusters past the contested LCN range!
		remNeeded := neededClusters - uint64(curVcn)
		remSplits := maxSplits - movedSegments
		if remSplits < 1 {
			break
		}
		nextMinLCN := failedRun.StartLCN + failedRun.ClusterCount
		if refreshBitmap == nil || attempt+1 >= maxAttempts || nextMinLCN >= totalClusters {
			break
		}
		freshBM, rerr := refreshBitmap()
		if rerr != nil {
			break
		}
		if maxSplits > 1 && maxSplits <= MaxBootHotPackExtents {
			minPiece := minBootPiece(neededClusters, align)
			if remNeeded < minPiece {
				break
			}
			runs = findFrontRuns(freshBM, nextMinLCN, totalClusters, remNeeded, remSplits, minPiece, align)
		} else {
			runs = findFreeRuns(freshBM, nextMinLCN, totalClusters, remNeeded, remSplits, 0, align)
		}
	}
	return false, curVcn, lastErr
}

// EncodeBootHotPackMap mirrors ReadBootHotPackMap in driver/disk_probe.c.
// One atomic registry value, VCN order, little endian, Castagnoli checksum.
// No write to any mapped extent is permitted during early load.
func EncodeBootHotPackMap(volumeBytes, serial uint64, extents []CowExtent) ([]byte, error) {
	if serial == 0 {
		return nil, fmt.Errorf("missing NTFS serial number")
	}
	if err := ValidateBootExtents(extents, volumeBytes, MaxBootHotPackExtents); err != nil {
		return nil, err
	}
	data := make([]byte, 92)
	copy(data, "AHP2")
	binary.LittleEndian.PutUint32(data[4:], uint32(len(extents)))
	binary.LittleEndian.PutUint64(data[8:], volumeBytes)
	binary.LittleEndian.PutUint64(data[16:], serial)
	for i, e := range extents {
		binary.LittleEndian.PutUint64(data[24+i*16:], e.StartByteOffset)
		binary.LittleEndian.PutUint64(data[32+i*16:], e.LengthBytes)
	}
	binary.LittleEndian.PutUint32(data[88:], crc32.Checksum(data[:88], crc32.MakeTable(crc32.Castagnoli)))
	return data, nil
}
