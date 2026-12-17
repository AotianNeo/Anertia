package bench

import (
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"sort"
	"strings"
	"time"
	"unsafe"
)

const (
	PageAlignBytes       = 4096
	Block16KBytes        = 16384
	Chunk64KBytes        = 65536
	Chunk128KBytes       = 128 * 1024  // 128 KiB cold sequential & L1 warm-up chunk (<= async CacheAfterRead cap)
	WriteAroundChunkSize = 1536 * 1024 // 1.5 MiB (> 1 MiB IC_WRITE_AROUND_THRESHOLD, 4 KiB aligned)
	SeqSweepChunkSize    = 1024 * 1024 // 1.0 MiB sequential read/verify buffer (>= 256 KiB IC_READ_AROUND_THRESHOLD)

	DefaultThreads = 16
	DefaultSizeMB  = 256
	DefaultOps     = 16000
	DefaultSyncOps = 500
)

type Config struct {
	Drive    string
	Threads  int
	SizeMB   int
	Ops      int
	SyncOps  int
	KeepFile bool
}

func (c Config) Normalized() Config {
	out := c
	dl := strings.TrimRight(strings.TrimSpace(out.Drive), `\/`)
	if dl == "" {
		dl = "C:"
	} else if len(dl) == 1 {
		dl += ":"
	}
	out.Drive = strings.ToUpper(dl)
	if out.Threads <= 0 {
		out.Threads = DefaultThreads
	}
	if out.Threads > 64 {
		out.Threads = 64
	}
	if out.SizeMB < 16 {
		out.SizeMB = 16
	}
	if out.Ops <= 0 {
		out.Ops = DefaultOps
	}
	if out.SyncOps <= 0 {
		out.SyncOps = DefaultSyncOps
	}
	return out
}

type WorkloadMetrics struct {
	Name          string  `json:"name"`
	Ops           int     `json:"ops"`
	Bytes         uint64  `json:"bytes"`
	ElapsedMs     float64 `json:"elapsed_ms"`
	IOPS          float64 `json:"iops"`
	ThroughputMBs float64 `json:"throughput_mbs"`
	AvgLatUs      float64 `json:"avg_lat_us"`
	P50LatUs      float64 `json:"p50_lat_us"`
	P99LatUs      float64 `json:"p99_lat_us"`
}

type TortureResult struct {
	ChaosThreads         int     `json:"chaos_threads"`
	ChaosMixedWrites     int     `json:"chaos_mixed_writes"`
	WriteAroundOps       int     `json:"write_around_ops"`
	StampedSlots4K       int     `json:"stamped_slots_4k"`
	VerifiedBytes        uint64  `json:"verified_bytes"`
	ExpectedSHA256       string  `json:"expected_sha256"`
	OnPlatterSHA256      string  `json:"on_platter_sha256"`
	SlotMismatches       int     `json:"slot_mismatches"`
	Passed               bool    `json:"passed"`
	ElapsedMs            float64 `json:"elapsed_ms"`
	WriteAroundDelta     uint64  `json:"write_around_delta"`
	WriteAbsorbedDelta   uint64  `json:"write_absorbed_delta"`
	WriteCoalescedDelta  uint64  `json:"write_coalesced_delta"`
	CowBlocksLoggedDelta uint64  `json:"cow_blocks_logged_delta"`
}

type Report struct {
	Drive               string          `json:"drive"`
	VolumeID            uint32          `json:"volume_id"`
	BenchFilePath       string          `json:"bench_file_path"`
	FileSizeMB          int             `json:"file_size_mb"`
	Threads             int             `json:"threads"`
	BaselineColdSeq1M   WorkloadMetrics `json:"baseline_cold_seq_1m_read"`
	BaselineColdSeq128K WorkloadMetrics `json:"baseline_cold_seq_128k_read"`
	BaselineColdRand4K  WorkloadMetrics `json:"baseline_cold_rand_4k_q16"`
	AccelColdSeq1M      WorkloadMetrics `json:"accel_cold_seq_1m_read"`
	AccelColdSeq128K    WorkloadMetrics `json:"accel_cold_seq_128k_read"`
	AccelColdRand4K     WorkloadMetrics `json:"accel_cold_rand_4k_q16"`
	ColdSeq1MRatioX     float64         `json:"cold_seq_1m_ratio_x"`
	ColdSeq128KRatioX   float64         `json:"cold_seq_128k_ratio_x"`
	ColdRand4KRatioX    float64         `json:"cold_rand_4k_ratio_x"`
	BaselineRandRead    WorkloadMetrics `json:"baseline_rand_4k_read"`
	BaselineRandWrt     WorkloadMetrics `json:"baseline_rand_4k_write"`
	BaselineSyncWrt     WorkloadMetrics `json:"baseline_sync_4k_flush"`
	AccelRandRead       WorkloadMetrics `json:"accel_rand_4k_read"`
	AccelRandWrt        WorkloadMetrics `json:"accel_rand_4k_write"`
	AccelSyncWrt        WorkloadMetrics `json:"accel_sync_4k_flush"`
	ReadSpeedupX        float64         `json:"read_speedup_x"`
	WriteSpeedupX       float64         `json:"write_speedup_x"`
	SyncSpeedupX        float64         `json:"sync_speedup_x"`
	Torture             TortureResult   `json:"torture"`
}

// AllocAlignedBuffer returns a byte slice of exact length `size` whose starting virtual address
// is guaranteed aligned to `align` (must be power of 2, e.g. 4096 for Win32 FILE_FLAG_NO_BUFFERING).
func AllocAlignedBuffer(size int, align int) []byte {
	if align <= 1 {
		return make([]byte, size)
	}
	raw := make([]byte, size+align)
	addr := uintptr(unsafe.Pointer(&raw[0]))
	rem := int(addr & uintptr(align-1))
	off := 0
	if rem != 0 {
		off = align - rem
	}
	return raw[off : off+size]
}

// SplitMix64 is a fast deterministic 64-bit PRNG with zero lock contention per worker goroutine.
type SplitMix64 struct {
	state uint64
}

func NewSplitMix64(seed uint64) SplitMix64 {
	return SplitMix64{state: seed}
}

const splitMixStep = uint64(0x9e3779b97f4a7c15)

// Each worker consumes a disjoint slice of the same stream. Advancing by
// just one step per worker repeats nearly the entire preceding worker's I/O.
func workerStream(seed uint64, worker, draws int) SplitMix64 {
	return NewSplitMix64(seed + uint64(worker)*uint64(draws)*splitMixStep)
}

func (s *SplitMix64) Next() uint64 {
	s.state += splitMixStep
	z := s.state
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9
	z = (z ^ (z >> 27)) * 0x94d049bb133111eb
	return z ^ (z >> 31)
}

func gcd64(a, b uint64) uint64 {
	for b != 0 {
		a, b = b, a%b
	}
	return a
}

// CoprimeStride returns a stride relatively prime to numSlots so `(i * stride) % numSlots`
// for i = 0..numSlots-1 visits every 4 KiB slot once and only once in scattered non-sequential order.
func CoprimeStride(numSlots uint64) uint64 {
	if numSlots <= 2 {
		return 1
	}
	// Golden-ratio derived starting stride
	stride := (numSlots * 2654435761) >> 32
	if stride < 3 {
		stride = 3
	}
	stride |= 1
	for gcd64(stride, numSlots) != 1 || (stride%numSlots) <= 1 {
		stride += 2
	}
	return stride % numSlots
}

// ColdUnique4KSlot maps step (0..numBlocks16K-1) onto a scattered 4 KiB slot index whose enclosing
// 16 KiB Anertia cache block is pairwise distinct across all steps, guaranteeing 100% pure cold-miss
// reads (zero duplicate-block L1 hits) during Cold Random 4K (Q16) regression measurements.
func ColdUnique4KSlot(numBlocks16K, stride16K, step uint64) uint64 {
	if numBlocks16K == 0 {
		return 0
	}
	blockIdx := (step * stride16K) % numBlocks16K
	return blockIdx * (Block16KBytes / PageAlignBytes)
}

// ColdRand4KOpCount returns the maximum number of distinct-16KiB-block 4 KiB operations
// (rounded down to a multiple of threads when possible) that fit within totalBytes.
func ColdRand4KOpCount(totalBytes uint64, requestedOps int, threads int) int {
	if threads < 1 {
		threads = 1
	}
	numBlocks16K := int(totalBytes / Block16KBytes)
	if numBlocks16K <= 0 {
		return 0
	}
	ops := requestedOps
	if ops <= 0 || ops > numBlocks16K {
		ops = numBlocks16K
	}
	aligned := (ops / threads) * threads
	if aligned >= threads {
		return aligned
	}
	if numBlocks16K >= threads {
		return threads
	}
	return numBlocks16K
}

const slotStampMagic = uint64(0x414E455243484B31) // "ANERCHK1"

// FillDeterministicSlot4K populates a 4096-byte buffer with a unique, self-identifying pattern
// tied to (runSeed, slotIdx) so stale blocks, misdirected LBAs, or torn sectors are immediately caught.
func FillDeterministicSlot4K(buf []byte, runSeed uint64, slotIdx uint64) {
	if len(buf) < PageAlignBytes {
		panic("FillDeterministicSlot4K buffer < 4096 bytes")
	}
	rng := NewSplitMix64(runSeed ^ (slotIdx * 0x9E3779B97F4A7C15))
	binary.LittleEndian.PutUint64(buf[0:8], slotStampMagic)
	binary.LittleEndian.PutUint64(buf[8:16], runSeed)
	binary.LittleEndian.PutUint64(buf[16:24], slotIdx)
	var checksum uint64 = slotStampMagic ^ runSeed ^ slotIdx
	for off := 24; off <= PageAlignBytes-16; off += 8 {
		v := rng.Next()
		binary.LittleEndian.PutUint64(buf[off:off+8], v)
		checksum = (checksum * 1099511628211) ^ v
	}
	// Embed tail sentinel + FNV-mix checksum in final 8 bytes of the 4 KiB sector group
	binary.LittleEndian.PutUint64(buf[PageAlignBytes-8:PageAlignBytes], checksum)
}

// A generation writes the same bytes to a given slot regardless of which
// concurrent writer finishes last. The next generation uses fresh bytes.
func fillGeneration(buf []byte, seed, firstSlot uint64, generation uint32) {
	for offset := 0; offset < len(buf); offset += PageAlignBytes {
		FillDeterministicSlot4K(buf[offset:offset+PageAlignBytes], seed+uint64(generation), firstSlot+uint64(offset/PageAlignBytes))
	}
}

// ExpectedFileSHA256 computes the exact SHA-256 digest of a file stamped across 0..numSlots-1.
func ExpectedFileSHA256(runSeed uint64, numSlots int) string {
	h := sha256.New()
	var slot [PageAlignBytes]byte
	for i := 0; i < numSlots; i++ {
		FillDeterministicSlot4K(slot[:], runSeed, uint64(i))
		_, _ = h.Write(slot[:])
	}
	return hex.EncodeToString(h.Sum(nil))
}

// ComputeLatencyStats computes throughput, IOPS, mean, P50, and P99 latencies from per-op durations.
func ComputeLatencyStats(name string, opSize uint64, wallElapsed time.Duration, latNs []int64) WorkloadMetrics {
	ops := len(latNs)
	m := WorkloadMetrics{
		Name:  name,
		Ops:   ops,
		Bytes: uint64(ops) * opSize,
	}
	if ops == 0 {
		return m
	}
	sec := wallElapsed.Seconds()
	if sec <= 0 {
		sec = 1e-9
	}
	m.ElapsedMs = float64(wallElapsed.Nanoseconds()) / 1e6
	m.IOPS = float64(ops) / sec
	m.ThroughputMBs = (float64(m.Bytes) / (1024.0 * 1024.0)) / sec

	sorted := make([]int64, ops)
	copy(sorted, latNs)
	sort.Slice(sorted, func(i, j int) bool { return sorted[i] < sorted[j] })

	var sumNs int64
	for _, v := range sorted {
		sumNs += v
	}
	m.AvgLatUs = (float64(sumNs) / float64(ops)) / 1000.0
	p50Idx := (ops * 50) / 100
	if p50Idx >= ops {
		p50Idx = ops - 1
	}
	p99Idx := (ops * 99) / 100
	if p99Idx >= ops {
		p99Idx = ops - 1
	}
	m.P50LatUs = float64(sorted[p50Idx]) / 1000.0
	m.P99LatUs = float64(sorted[p99Idx]) / 1000.0
	return m
}

func safeSpeedup(after, before float64) float64 {
	if before <= 0 {
		return 0
	}
	return after / before
}

// FinalizeSpeedups computes the A/B speedup and cold-state regression ratios on Report.
func (r *Report) FinalizeSpeedups() {
	r.ColdSeq1MRatioX = safeSpeedup(r.AccelColdSeq1M.ThroughputMBs, r.BaselineColdSeq1M.ThroughputMBs)
	r.ColdSeq128KRatioX = safeSpeedup(r.AccelColdSeq128K.ThroughputMBs, r.BaselineColdSeq128K.ThroughputMBs)
	r.ColdRand4KRatioX = safeSpeedup(r.AccelColdRand4K.IOPS, r.BaselineColdRand4K.IOPS)
	r.ReadSpeedupX = safeSpeedup(r.AccelRandRead.IOPS, r.BaselineRandRead.IOPS)
	r.WriteSpeedupX = safeSpeedup(r.AccelRandWrt.IOPS, r.BaselineRandWrt.IOPS)
	r.SyncSpeedupX = safeSpeedup(r.AccelSyncWrt.IOPS, r.BaselineSyncWrt.IOPS)
}

// FormatReportTable renders a clean Before-vs-After (Paused Pass-Through vs Anertia Active) summary,
// explicitly separating Cold-State Regression (uncached reads & NCQ) from Warm-Cache & Write gains.
func FormatReportTable(r Report) string {
	var b strings.Builder
	fmt.Fprintf(&b, "=== Anertia Unbuffered Kernel A/B Benchmark (FILE_FLAG_NO_BUFFERING) ===\n")
	fmt.Fprintf(&b, "Target Volume : %s (Vol #%d) | File: %s (%d MiB) | Threads: %d\n\n",
		r.Drive, r.VolumeID, r.BenchFilePath, r.FileSizeMB, r.Threads)

	writeSeqRow := func(label string, base, acc WorkloadMetrics, ratio float64) {
		fmt.Fprintf(&b, "%-28s | %8.1f MiB/s (%6.0f op/s) | %8.1f MiB/s (%6.0f op/s) | %8.2fx\n",
			label,
			base.ThroughputMBs, base.IOPS,
			acc.ThroughputMBs, acc.IOPS,
			ratio)
		fmt.Fprintf(&b, "  %-26s | avg %7.1f / p99 %7.1f  | avg %7.1f / p99 %7.1f  |\n",
			"Latency (us)",
			base.AvgLatUs, base.P99LatUs,
			acc.AvgLatUs, acc.P99LatUs)
	}

	writeIopsRow := func(label string, base, acc WorkloadMetrics, unit string, speedup float64) {
		fmt.Fprintf(&b, "%-28s | %9.0f %-4s (%6.1fMiB/s) | %9.0f %-4s (%6.1fMiB/s) | %8.2fx\n",
			label,
			base.IOPS, unit, base.ThroughputMBs,
			acc.IOPS, unit, acc.ThroughputMBs,
			speedup)
		fmt.Fprintf(&b, "  %-26s | avg %7.1f / p99 %7.1f  | avg %7.1f / p99 %7.1f  |\n",
			"Latency (us)",
			base.AvgLatUs, base.P99LatUs,
			acc.AvgLatUs, acc.P99LatUs)
	}

	fmt.Fprintf(&b, "--- Cold-State Regression (Uncached Pass-Through vs Anertia Active) ---\n")
	fmt.Fprintf(&b, "%-28s | %-27s | %-27s | %-10s\n",
		"Cold Workload (Unbuffered)", "No-Cache (Paused=1)", "Anertia (Active)", "Ratio")
	fmt.Fprintf(&b, "%s\n", strings.Repeat("-", 101))
	writeSeqRow("Cold Seq 1 MB Read", r.BaselineColdSeq1M, r.AccelColdSeq1M, r.ColdSeq1MRatioX)
	writeSeqRow("Cold Seq 128 KB Read", r.BaselineColdSeq128K, r.AccelColdSeq128K, r.ColdSeq128KRatioX)
	writeIopsRow(fmt.Sprintf("Cold Rand 4K Read (Q%d)", r.Threads), r.BaselineColdRand4K, r.AccelColdRand4K, "IOPS", r.ColdRand4KRatioX)

	fmt.Fprintf(&b, "\n--- Warm-Cache & Write Acceleration ---\n")
	fmt.Fprintf(&b, "%-28s | %-27s | %-27s | %-10s\n",
		"Workload (Unbuffered)", "No-Cache (Paused=1)", "Anertia (Active)", "Speedup")
	fmt.Fprintf(&b, "%s\n", strings.Repeat("-", 101))
	writeIopsRow(fmt.Sprintf("%dT Warm Rand 4K Read", r.Threads), r.BaselineRandRead, r.AccelRandRead, "IOPS", r.ReadSpeedupX)
	writeIopsRow(fmt.Sprintf("%dT Random 4K Write", r.Threads), r.BaselineRandWrt, r.AccelRandWrt, "IOPS", r.WriteSpeedupX)
	writeIopsRow("1T Sync 4K + FlushBuffers", r.BaselineSyncWrt, r.AccelSyncWrt, "cm/s", r.SyncSpeedupX)

	fmt.Fprintf(&b, "\n=== %d-Thread Concurrent Integrity Test ===\n", r.Torture.ChaosThreads)
	fmt.Fprintf(&b, "Mixed Chaos Storm : %d concurrent unbuffered 4K/16K/64K/1.5MiB overlapping writes (write-around=%d)\n",
		r.Torture.ChaosMixedWrites, r.Torture.WriteAroundOps)
	fmt.Fprintf(&b, "Kernel Deltas     : absorbed=+%d, coalesced=+%d, write_around=+%d, cow_logged=+%d\n",
		r.Torture.WriteAbsorbedDelta, r.Torture.WriteCoalescedDelta, r.Torture.WriteAroundDelta, r.Torture.CowBlocksLoggedDelta)
	fmt.Fprintf(&b, "Stamped 4K Slots  : %d slots (%d MiB) -> mixed writes -> destage -> paused unbuffered read\n",
		r.Torture.StampedSlots4K, r.FileSizeMB)
	fmt.Fprintf(&b, "Expected SHA-256  : %s\n", r.Torture.ExpectedSHA256)
	fmt.Fprintf(&b, "Readback SHA-256  : %s\n", r.Torture.OnPlatterSHA256)
	if r.Torture.Passed {
		fmt.Fprintf(&b, "[INTEGRITY_VERIFIED] 100%% byte-exact match across all %d unbuffered 4K slots (0 mismatches, %.1f ms)!\n",
			r.Torture.StampedSlots4K, r.Torture.ElapsedMs)
	} else {
		fmt.Fprintf(&b, "[INTEGRITY_FAILED] %d slot mismatches detected!\n", r.Torture.SlotMismatches)
	}
	return b.String()
}
