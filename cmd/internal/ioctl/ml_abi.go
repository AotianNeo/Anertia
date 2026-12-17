package ioctl

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"unsafe"
)

// Control-Plane ML / Integer Data-Plane IOCTL codes and constants matching shared/anertia_ioctl.h.
var (
	IoctlSetMLModel  = ctlCode(DeviceType, 0x80B, MethodBuffered, FileWriteAccess)
	IoctlReadMLTrace = ctlCode(DeviceType, 0x80C, MethodBuffered, FileReadAccess)
	IoctlGetMLStats  = ctlCode(DeviceType, 0x80D, MethodBuffered, FileReadAccess)
)

const (
	// Volume flag indicating ML integer data-plane is active on the volume.
	VolFlagMLEnabled = uint32(1 << 17)

	MLModelMagic         = uint32(0x4C4D4E41) // 'ANML'
	MLModelABIVersion    = uint32(1)
	MLNumFeatures        = 8
	MLMaxTrees           = 16
	MLMaxTreeDepth       = 4
	MLMaxNodesPerTree    = 31 // Complete binary tree of depth <= 4: 2^(4+1)-1
	MLNodeLeaf           = uint8(0xFF)
	MLFixedScale         = int32(1024)    // Q10 fixed-point: 1024 == 1.0
	MLScoreLeafLimit     = int32(1048576) // +/- 1024.0 in Q10 matching core/ml_cache.c
	MLDefaultEvictK      = uint32(4)
	MLMaxEvictK          = uint32(8)
	MLTraceRingCapacity  = uint32(4096)
	MLModelBlobByteSize  = 4128
	MLSetModelReqMinSize = 16
	MLSetModelReqSize    = 4144
	MLTraceEventSize     = 16
	MLTraceRespHdrSize   = 40
	MLStatsSize          = 88

	// Shared 8-feature indices (must match core/ml_cache.c identically).
	MLFeatIOBlocks       = 0 // I/O size in 16 KiB blocks, clamped [1..256]
	MLFeatIsWrite        = 1 // 0 = read, 1 = write
	MLFeatLBAZonePct     = 2 // (block_idx * 100) / total_blocks, clamped [0..100]
	MLFeatLBADeltaLog2   = 3 // floor(log2(|block_idx - prev_block_idx| + 1)), [0..31]
	MLFeatGhostReuseLog2 = 4 // floor(log2(reuse_ops + 1)) if seen in ghost/L1, else 31
	MLFeatFreqSketch     = 5 // 4-bit saturating TinyLFU estimate [0..15]
	MLFeatInBootWindow   = 6 // 1 if within boot_trace_window_ms of creation, else 0
	MLFeatFillPct        = 7 // (live_blocks * 100) / target_blocks, clamped [0..100]

	// IC_ML_MODEL_BLOB.flags
	MLModelFlagNone           = uint32(0)
	MLModelFlagUseAdmission   = uint32(1 << 0)
	MLModelFlagUseEviction    = uint32(1 << 1)
	MLModelFlagCircuitBreaker = uint32(1 << 2)
	MLModelFlagAll            = MLModelFlagUseAdmission | MLModelFlagUseEviction | MLModelFlagCircuitBreaker

	// IC_ML_SET_MODEL_REQUEST.set_mask
	MLSetEnabled    = uint32(1 << 0)
	MLSetModel      = uint32(1 << 1)
	MLResetDefault  = uint32(1 << 2)

	// IC_ML_TRACE_EVENT.flags
	MLEvtRead       = uint16(1 << 0)
	MLEvtWrite      = uint16(1 << 1)
	MLEvtHit        = uint16(1 << 2)
	MLEvtMiss       = uint16(1 << 3)
	MLEvtBypass     = uint16(1 << 4)
	MLEvtEvict      = uint16(1 << 5)
	MLEvtPrefetch   = uint16(1 << 6)
	MLEvtBootWindow = uint16(1 << 7)
	MLEvtPartialHit = uint16(1 << 8)
	MLEvtShadowHit  = uint16(1 << 9)
	MLEvtGapBefore  = uint16(1 << 10) // First event after a sampling discontinuity
)

// Exact binary ABI mirrors of shared/anertia_ioctl.h (#pragma pack(push, 8))

type MLNode struct {
	ThresholdOrLeaf int32 // Internal: split threshold (<= goes left, > goes right). Leaf: Q10 signed value
	FeatureIdx      uint8 // 0..7 for internal node, MLNodeLeaf (0xFF) for leaf
	LeftChild       uint8 // Child node index [1..30] (strictly > self; 0 for leaf)
	RightChild      uint8 // Child node index [1..30] (strictly > self; 0 for leaf)
	Reserved        uint8 // Must be 0
}

type MLTree struct {
	NodeCount uint32
	Reserved  uint32
	Nodes     [MLMaxNodesPerTree]MLNode
}

type MLModelBlob struct {
	Magic          uint32
	Version        uint32
	CRC32C         uint32
	Flags          uint32
	BaseScore      int32
	AdmitThreshold int32
	EvictK         uint32
	TreeCount      uint32
	Trees          [MLMaxTrees]MLTree
}

type MLSetModelRequest struct {
	VolumeID  uint32
	SetMask   uint32
	MLEnabled uint32
	Reserved  uint32
	Model     MLModelBlob
}

type MLTraceEvent struct {
	BlockIdx       uint64
	Sectors        uint16
	Flags          uint16
	DeltaOpsBucket uint16 // Ops since prior access [0..65534], 0xFFFF = unseen/cold
	ZonePct        uint8  // Physical platter zone [0..100]
	FillPct        uint8  // C field `reserved`: cache fill_pct snapshot [0..100]
}

type MLTraceRequest struct {
	VolumeID   uint32
	MaxEntries uint32
}

type MLTraceResponseHeader struct {
	VolumeID     uint32
	Count        uint32
	DroppedTotal uint64
	TotalOps     uint64
	TimestampMs  uint64
	FillPct      uint32
	InBootWindow uint32
}

type MLStatsRequest struct {
	VolumeID uint32
	Reserved uint32
}

type MLStats struct {
	VolumeID          uint32
	MLEnabled         uint32
	ModelVersion      uint32
	ModelActive       uint32
	EffectiveAdmitThr int32
	CircuitBreakerLvl uint32
	TraceDropped      uint64
	Admitted          uint64
	Bypassed          uint64
	ShadowFalseBypass uint64
	EvictRescues      uint64
	PrefetchIssued    uint64
	PrefetchHits      uint64
	TotalInferences   uint64
}

// Compile-time ABI size and field-offset assertions matching shared/anertia_ioctl.h byte-for-byte.
var (
	_ [8 - unsafe.Sizeof(MLNode{})]byte
	_ [unsafe.Sizeof(MLNode{}) - 8]byte

	_ [256 - unsafe.Sizeof(MLTree{})]byte
	_ [unsafe.Sizeof(MLTree{}) - 256]byte

	_ [4128 - unsafe.Sizeof(MLModelBlob{})]byte
	_ [unsafe.Sizeof(MLModelBlob{}) - 4128]byte

	_ [4144 - unsafe.Sizeof(MLSetModelRequest{})]byte
	_ [unsafe.Sizeof(MLSetModelRequest{}) - 4144]byte

	_ [16 - unsafe.Sizeof(MLTraceEvent{})]byte
	_ [unsafe.Sizeof(MLTraceEvent{}) - 16]byte

	_ [8 - unsafe.Sizeof(MLTraceRequest{})]byte
	_ [unsafe.Sizeof(MLTraceRequest{}) - 8]byte

	_ [40 - unsafe.Sizeof(MLTraceResponseHeader{})]byte
	_ [unsafe.Sizeof(MLTraceResponseHeader{}) - 40]byte

	_ [8 - unsafe.Sizeof(MLStatsRequest{})]byte
	_ [unsafe.Sizeof(MLStatsRequest{}) - 8]byte

	_ [88 - unsafe.Sizeof(MLStats{})]byte
	_ [unsafe.Sizeof(MLStats{}) - 88]byte

	// Critical field offsets matching shared/anertia_ioctl.h
	_ [4 - unsafe.Offsetof(MLNode{}.FeatureIdx)]byte
	_ [unsafe.Offsetof(MLNode{}.FeatureIdx) - 4]byte
	_ [8 - unsafe.Offsetof(MLTree{}.Nodes)]byte
	_ [unsafe.Offsetof(MLTree{}.Nodes) - 8]byte
	_ [8 - unsafe.Offsetof(MLModelBlob{}.CRC32C)]byte
	_ [unsafe.Offsetof(MLModelBlob{}.CRC32C) - 8]byte
	_ [32 - unsafe.Offsetof(MLModelBlob{}.Trees)]byte
	_ [unsafe.Offsetof(MLModelBlob{}.Trees) - 32]byte
	_ [16 - unsafe.Offsetof(MLSetModelRequest{}.Model)]byte
	_ [unsafe.Offsetof(MLSetModelRequest{}.Model) - 16]byte
	_ [12 - unsafe.Offsetof(MLTraceEvent{}.DeltaOpsBucket)]byte
	_ [unsafe.Offsetof(MLTraceEvent{}.DeltaOpsBucket) - 12]byte
	_ [15 - unsafe.Offsetof(MLTraceEvent{}.FillPct)]byte
	_ [unsafe.Offsetof(MLTraceEvent{}.FillPct) - 15]byte
	_ [36 - unsafe.Offsetof(MLTraceResponseHeader{}.InBootWindow)]byte
	_ [unsafe.Offsetof(MLTraceResponseHeader{}.InBootWindow) - 36]byte
	_ [24 - unsafe.Offsetof(MLStats{}.TraceDropped)]byte
	_ [unsafe.Offsetof(MLStats{}.TraceDropped) - 24]byte
	_ [80 - unsafe.Offsetof(MLStats{}.TotalInferences)]byte
	_ [unsafe.Offsetof(MLStats{}.TotalInferences) - 80]byte
)

var crc32cTable = crc32.MakeTable(crc32.Castagnoli)

// MarshalMLModelBlob serializes MLModelBlob into exact 4128 little-endian bytes.
func MarshalMLModelBlob(blob *MLModelBlob) []byte {
	buf := make([]byte, MLModelBlobByteSize)
	binary.LittleEndian.PutUint32(buf[0:4], blob.Magic)
	binary.LittleEndian.PutUint32(buf[4:8], blob.Version)
	binary.LittleEndian.PutUint32(buf[8:12], blob.CRC32C)
	binary.LittleEndian.PutUint32(buf[12:16], blob.Flags)
	binary.LittleEndian.PutUint32(buf[16:20], uint32(blob.BaseScore))
	binary.LittleEndian.PutUint32(buf[20:24], uint32(blob.AdmitThreshold))
	binary.LittleEndian.PutUint32(buf[24:28], blob.EvictK)
	binary.LittleEndian.PutUint32(buf[28:32], blob.TreeCount)

	off := 32
	for t := 0; t < MLMaxTrees; t++ {
		tr := &blob.Trees[t]
		binary.LittleEndian.PutUint32(buf[off:off+4], tr.NodeCount)
		binary.LittleEndian.PutUint32(buf[off+4:off+8], tr.Reserved)
		off += 8
		for n := 0; n < MLMaxNodesPerTree; n++ {
			nd := &tr.Nodes[n]
			binary.LittleEndian.PutUint32(buf[off:off+4], uint32(nd.ThresholdOrLeaf))
			buf[off+4] = nd.FeatureIdx
			buf[off+5] = nd.LeftChild
			buf[off+6] = nd.RightChild
			buf[off+7] = nd.Reserved
			off += 8
		}
	}
	return buf
}

// ComputeMLModelCRC32C computes the Castagnoli CRC32C over all 4128 bytes of MLModelBlob
// with bytes [8..12) (the crc32c field itself) zeroed, matching core/ml_cache.c.
func ComputeMLModelCRC32C(blob *MLModelBlob) uint32 {
	buf := MarshalMLModelBlob(blob)
	buf[8], buf[9], buf[10], buf[11] = 0, 0, 0, 0
	return crc32.Checksum(buf, crc32cTable)
}

// SealMLModelBlob sets Magic and populates CRC32C on blob in-place.
func SealMLModelBlob(blob *MLModelBlob) {
	blob.Magic = MLModelMagic
	blob.CRC32C = 0
	blob.CRC32C = ComputeMLModelCRC32C(blob)
}

// UnmarshalMLModelBlob decodes and validates a 4128-byte MLModelBlob.
func UnmarshalMLModelBlob(data []byte) (MLModelBlob, error) {
	if len(data) != MLModelBlobByteSize {
		return MLModelBlob{}, fmt.Errorf("invalid MLModelBlob size %d (want %d)", len(data), MLModelBlobByteSize)
	}
	var blob MLModelBlob
	blob.Magic = binary.LittleEndian.Uint32(data[0:4])
	blob.Version = binary.LittleEndian.Uint32(data[4:8])
	blob.CRC32C = binary.LittleEndian.Uint32(data[8:12])
	blob.Flags = binary.LittleEndian.Uint32(data[12:16])
	blob.BaseScore = int32(binary.LittleEndian.Uint32(data[16:20]))
	blob.AdmitThreshold = int32(binary.LittleEndian.Uint32(data[20:24]))
	blob.EvictK = binary.LittleEndian.Uint32(data[24:28])
	blob.TreeCount = binary.LittleEndian.Uint32(data[28:32])

	off := 32
	for t := 0; t < MLMaxTrees; t++ {
		tr := &blob.Trees[t]
		tr.NodeCount = binary.LittleEndian.Uint32(data[off : off+4])
		tr.Reserved = binary.LittleEndian.Uint32(data[off+4 : off+8])
		off += 8
		for n := 0; n < MLMaxNodesPerTree; n++ {
			nd := &tr.Nodes[n]
			nd.ThresholdOrLeaf = int32(binary.LittleEndian.Uint32(data[off : off+4]))
			nd.FeatureIdx = data[off+4]
			nd.LeftChild = data[off+5]
			nd.RightChild = data[off+6]
			nd.Reserved = data[off+7]
			off += 8
		}
	}

	if err := ValidateMLModelBlob(&blob); err != nil {
		return MLModelBlob{}, err
	}
	return blob, nil
}

// ValidateMLModelBlob performs full structural, bounds, DAG/depth, and CRC32C validation
// mirroring kernel ic_ml_validate_model() before uploading or loading from disk.
func ValidateMLModelBlob(blob *MLModelBlob) error {
	if blob == nil {
		return errors.New("nil MLModelBlob")
	}
	if blob.Magic != MLModelMagic {
		return fmt.Errorf("bad MLModelBlob magic 0x%08x (want 0x%08x)", blob.Magic, MLModelMagic)
	}
	if want := ComputeMLModelCRC32C(blob); blob.CRC32C != want {
		return fmt.Errorf("MLModelBlob CRC32C mismatch: got 0x%08x, want 0x%08x", blob.CRC32C, want)
	}
	if blob.EvictK < 1 || blob.EvictK > MLMaxEvictK {
		return fmt.Errorf("MLModelBlob evict_k %d out of range [1..%d]", blob.EvictK, MLMaxEvictK)
	}
	if blob.TreeCount < 1 || blob.TreeCount > MLMaxTrees {
		return fmt.Errorf("MLModelBlob tree_count %d out of range [1..%d]", blob.TreeCount, MLMaxTrees)
	}
	if (blob.Flags &^ MLModelFlagAll) != 0 {
		return fmt.Errorf("MLModelBlob unknown flags 0x%x", blob.Flags)
	}
	if blob.BaseScore < -MLScoreLeafLimit || blob.BaseScore > MLScoreLeafLimit {
		return fmt.Errorf("MLModelBlob base_score %d out of range", blob.BaseScore)
	}
	for t := uint32(0); t < blob.TreeCount; t++ {
		tr := &blob.Trees[t]
		if tr.NodeCount < 1 || tr.NodeCount > MLMaxNodesPerTree {
			return fmt.Errorf("tree %d node_count %d out of range [1..%d]", t, tr.NodeCount, MLMaxNodesPerTree)
		}
		var depths [MLMaxNodesPerTree]uint8
		for n := uint32(0); n < tr.NodeCount; n++ {
			nd := &tr.Nodes[n]
			if nd.FeatureIdx == MLNodeLeaf {
				if nd.ThresholdOrLeaf < -MLScoreLeafLimit || nd.ThresholdOrLeaf > MLScoreLeafLimit {
					return fmt.Errorf("tree %d leaf %d value %d out of range", t, n, nd.ThresholdOrLeaf)
				}
				continue
			}
			if nd.FeatureIdx >= MLNumFeatures {
				return fmt.Errorf("tree %d node %d feature_idx %d out of range", t, n, nd.FeatureIdx)
			}
			if uint32(nd.LeftChild) <= n || uint32(nd.LeftChild) >= tr.NodeCount {
				return fmt.Errorf("tree %d node %d invalid left_child %d", t, n, nd.LeftChild)
			}
			if uint32(nd.RightChild) <= n || uint32(nd.RightChild) >= tr.NodeCount {
				return fmt.Errorf("tree %d node %d invalid right_child %d", t, n, nd.RightChild)
			}
			nextDepth := depths[n] + 1
			if nextDepth > MLMaxTreeDepth {
				return fmt.Errorf("tree %d exceeds max depth %d at node %d", t, MLMaxTreeDepth, n)
			}
			if nextDepth > depths[nd.LeftChild] {
				depths[nd.LeftChild] = nextDepth
			}
			if nextDepth > depths[nd.RightChild] {
				depths[nd.RightChild] = nextDepth
			}
		}
	}
	return nil
}

// ScoreMLModel evaluates an MLModelBlob on an 8-element integer feature vector using pure integer
// Q10 arithmetic identical to kernel ic_ml_score().
func ScoreMLModel(blob *MLModelBlob, feats [MLNumFeatures]int32) int32 {
	if blob == nil || blob.TreeCount == 0 {
		return 0
	}
	score := int64(blob.BaseScore)
	tc := blob.TreeCount
	if tc > MLMaxTrees {
		tc = MLMaxTrees
	}
	for t := uint32(0); t < tc; t++ {
		tr := &blob.Trees[t]
		if tr.NodeCount == 0 {
			continue
		}
		idx := uint32(0)
		for step := 0; step <= MLMaxTreeDepth; step++ {
			if idx >= tr.NodeCount || idx >= MLMaxNodesPerTree {
				break
			}
			nd := &tr.Nodes[idx]
			if nd.FeatureIdx == MLNodeLeaf {
				score += int64(nd.ThresholdOrLeaf)
				break
			}
			if nd.FeatureIdx >= MLNumFeatures {
				break
			}
			if feats[nd.FeatureIdx] <= nd.ThresholdOrLeaf {
				idx = uint32(nd.LeftChild)
			} else {
				idx = uint32(nd.RightChild)
			}
		}
	}
	if score > 0x7FFFFFFF {
		return 0x7FFFFFFF
	}
	if score < -0x80000000 {
		return -0x80000000
	}
	return int32(score)
}
