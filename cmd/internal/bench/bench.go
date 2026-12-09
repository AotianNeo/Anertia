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
	WriteAroundChunkSize = 1536 * 1024 // 1.5 MiB (> 1 MiB IC_WRITE_AROUND_THRESHOLD, 4 KiB aligned)
	SeqSweepChunkSize    = 1024 * 1024 // 1.0 MiB sequential warm/verify buffer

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
	Drive            string          `json:"drive"`
	VolumeID         uint32          `json:"volume_id"`
	BenchFilePath    string          `json:"bench_file_path"`
	FileSizeMB       int             `json:"file_size_mb"`
	Threads          int             `json:"threads"`
	BaselineRandRead WorkloadMetrics `json:"baseline_rand_4k_read"`
	BaselineRandWrt  WorkloadMetrics `json:"baseline_rand_4k_write"`
	BaselineSyncWrt  WorkloadMetrics `json:"baseline_sync_4k_flush"`
	AccelRandRead    WorkloadMetrics `json:"accel_rand_4k_read"`
	AccelRandWrt     WorkloadMetrics `json:"accel_rand_4k_write"`
	AccelSyncWrt     WorkloadMetrics `json:"accel_sync_4k_flush"`
	ReadSpeedupX     float64         `json:"read_speedup_x"`
	WriteSpeedupX    float64         `json:"write_speedup_x"`
	SyncSpeedupX     float64         `json:"sync_speedup_x"`
	Torture          TortureResult   `json:"torture"`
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

func (s *SplitMix64) Next() uint64 {
	s.state += 0x9e3779b97f4a7c15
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
	if numSlots <= 1 {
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
		checksum = (checksum*1099511628211) ^ v
	}
	// Embed tail sentinel + FNV-mix checksum in final 8 bytes of the 4 KiB sector group
	binary.LittleEndian.PutUint64(buf[PageAlignBytes-8:PageAlignBytes], checksum)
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

// FinalizeSpeedups computes the A/B speedup multipliers on Report.
func (r *Report) FinalizeSpeedups() {
	r.ReadSpeedupX = safeSpeedup(r.AccelRandRead.IOPS, r.BaselineRandRead.IOPS)
	r.WriteSpeedupX = safeSpeedup(r.AccelRandWrt.IOPS, r.BaselineRandWrt.IOPS)
	r.SyncSpeedupX = safeSpeedup(r.AccelSyncWrt.IOPS, r.BaselineSyncWrt.IOPS)
}

// FormatReportTable renders a clean Before-vs-After (Paused Pass-Through vs Anertia Active) summary.
func FormatReportTable(r Report) string {
	var b strings.Builder
	fmt.Fprintf(&b, "=== Anertia Unbuffered Kernel A/B Benchmark (FILE_FLAG_NO_BUFFERING) ===\n")
	fmt.Fprintf(&b, "Target Volume : %s (Vol #%d) | File: %s (%d MiB) | Threads: %d\n\n",
		r.Drive, r.VolumeID, r.BenchFilePath, r.FileSizeMB, r.Threads)

	fmt.Fprintf(&b, "%-28s | %-22s | %-22s | %-10s\n",
		"Workload (Unbuffered)", "No-Cache (Paused=1)", "Anertia (Active)", "Speedup")
	fmt.Fprintf(&b, "%s\n", strings.Repeat("-", 91))

	writeRow := func(label string, base, acc WorkloadMetrics, unit string, speedup float64) {
		fmt.Fprintf(&b, "%-28s | %9.0f %-4s (%5.1fMB/s) | %9.0f %-4s (%5.1fMB/s) | %8.2fx\n",
			label,
			base.IOPS, unit, base.ThroughputMBs,
			acc.IOPS, unit, acc.ThroughputMBs,
			speedup)
		fmt.Fprintf(&b, "  %-26s | avg %7.1f us / p99 %7.1f | avg %7.1f us / p99 %7.1f |\n",
			"Latency (us)",
			base.AvgLatUs, base.P99LatUs,
			acc.AvgLatUs, acc.P99LatUs)
	}

	writeRow(fmt.Sprintf("%dT Random 4K Read", r.Threads), r.BaselineRandRead, r.AccelRandRead, "IOPS", r.ReadSpeedupX)
	writeRow(fmt.Sprintf("%dT Random 4K Write", r.Threads), r.BaselineRandWrt, r.AccelRandWrt, "IOPS", r.WriteSpeedupX)
	writeRow("1T Sync 4K + FlushBuffers", r.BaselineSyncWrt, r.AccelSyncWrt, "cm/s", r.SyncSpeedupX)

	fmt.Fprintf(&b, "\n=== %d-Thread Adversarial On-Platter Integrity Torture ===\n", r.Torture.ChaosThreads)
	fmt.Fprintf(&b, "Mixed Chaos Storm : %d concurrent unbuffered 4K/16K/64K/1.5MiB overlapping writes (write-around=%d)\n",
		r.Torture.ChaosMixedWrites, r.Torture.WriteAroundOps)
	fmt.Fprintf(&b, "Kernel Deltas     : absorbed=+%d, coalesced=+%d, write_around=+%d, cow_logged=+%d\n",
		r.Torture.WriteAbsorbedDelta, r.Torture.WriteCoalescedDelta, r.Torture.WriteAroundDelta, r.Torture.CowBlocksLoggedDelta)
	fmt.Fprintf(&b, "Stamped 4K Slots  : %d slots (%d MiB) -> FlushVolume(destage=true) -> Paused=true Raw Disk Read\n",
		r.Torture.StampedSlots4K, r.FileSizeMB)
	fmt.Fprintf(&b, "Expected SHA-256  : %s\n", r.Torture.ExpectedSHA256)
	fmt.Fprintf(&b, "On-Platter SHA-256: %s\n", r.Torture.OnPlatterSHA256)
	if r.Torture.Passed {
		fmt.Fprintf(&b, "[INTEGRITY_VERIFIED] 100%% byte-exact match across all %d unbuffered 4K slots (0 mismatches, %.1f ms)!\n",
			r.Torture.StampedSlots4K, r.Torture.ElapsedMs)
	} else {
		fmt.Fprintf(&b, "[INTEGRITY_FAILED] %d slot mismatches detected!\n", r.Torture.SlotMismatches)
	}
	return b.String()
}
