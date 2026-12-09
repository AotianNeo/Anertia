package bench

import (
	"bytes"
	"strings"
	"testing"
	"time"
	"unsafe"
)

func TestAllocAlignedBuffer4096(t *testing.T) {
	for _, sz := range []int{4096, 16384, 65536, WriteAroundChunkSize} {
		for trial := 0; trial < 16; trial++ {
			buf := AllocAlignedBuffer(sz, PageAlignBytes)
			if len(buf) != sz {
				t.Fatalf("len(buf) = %d, want %d", len(buf), sz)
			}
			addr := uintptr(unsafe.Pointer(&buf[0]))
			if (addr & uintptr(PageAlignBytes-1)) != 0 {
				t.Fatalf("buffer address 0x%x is not %d-byte aligned", addr, PageAlignBytes)
			}
		}
	}
}

func TestCoprimeStrideBijection(t *testing.T) {
	for _, n := range []uint64{64, 1000, 4096, 12288, 65536} {
		stride := CoprimeStride(n)
		seen := make([]bool, n)
		for i := uint64(0); i < n; i++ {
			slot := (i * stride) % n
			if seen[slot] {
				t.Fatalf("duplicate slot %d at step %d for n=%d stride=%d", slot, i, n, stride)
			}
			seen[slot] = true
		}
		// Ensure non-trivial scatter (not sequential +1)
		if n > 8 && stride == 1 {
			t.Fatalf("expected non-sequential stride > 1 for n=%d", n)
		}
	}
}

func TestDeterministicSlot4KAndSHA256(t *testing.T) {
	const seed = uint64(0xCAFEBABE12345678)
	var b0, b0Copy, b1 [PageAlignBytes]byte
	FillDeterministicSlot4K(b0[:], seed, 0)
	FillDeterministicSlot4K(b0Copy[:], seed, 0)
	FillDeterministicSlot4K(b1[:], seed, 1)

	if !bytes.Equal(b0[:], b0Copy[:]) {
		t.Fatal("FillDeterministicSlot4K not deterministic for identical (seed, slot)")
	}
	if bytes.Equal(b0[:], b1[:]) {
		t.Fatal("distinct slots produced identical 4 KiB blocks")
	}

	h1 := ExpectedFileSHA256(seed, 16)
	h2 := ExpectedFileSHA256(seed, 16)
	h3 := ExpectedFileSHA256(seed^1, 16)
	if len(h1) != 64 || h1 != h2 || h1 == h3 {
		t.Fatalf("unexpected SHA-256 behavior: h1=%s h2=%s h3=%s", h1, h2, h3)
	}
}

func TestComputeLatencyStatsAndReportTable(t *testing.T) {
	lats := make([]int64, 100)
	for i := 0; i < 100; i++ {
		lats[i] = int64(i+1) * 1000 // 1 us .. 100 us
	}
	m := ComputeLatencyStats("16T Random 4K Read", 4096, 10*time.Millisecond, lats)
	if m.Ops != 100 || m.Bytes != 409600 {
		t.Fatalf("unexpected ops/bytes: %+v", m)
	}
	if m.IOPS < 9999 || m.IOPS > 10001 {
		t.Fatalf("IOPS = %.2f, want 10000", m.IOPS)
	}
	if m.P50LatUs != 51.0 || m.P99LatUs != 100.0 {
		t.Fatalf("P50=%.1f P99=%.1f, want 51.0 / 100.0", m.P50LatUs, m.P99LatUs)
	}

	rep := Report{
		Drive:            "C:",
		VolumeID:         3,
		BenchFilePath:    `C:\AnertiaBench\bench.dat`,
		FileSizeMB:       256,
		Threads:          16,
		BaselineRandRead: m,
		BaselineRandWrt:  m,
		BaselineSyncWrt:  m,
		AccelRandRead:    WorkloadMetrics{IOPS: 120000, ThroughputMBs: 468.8, AvgLatUs: 8.1, P99LatUs: 22.0},
		AccelRandWrt:     WorkloadMetrics{IOPS: 95000, ThroughputMBs: 371.1, AvgLatUs: 10.4, P99LatUs: 31.0},
		AccelSyncWrt:     WorkloadMetrics{IOPS: 15000, ThroughputMBs: 58.6, AvgLatUs: 66.0, P99LatUs: 110.0},
		Torture: TortureResult{
			ChaosThreads:    16,
			StampedSlots4K:  65536,
			ExpectedSHA256:  strings.Repeat("a", 64),
			OnPlatterSHA256: strings.Repeat("a", 64),
			Passed:          true,
		},
	}
	rep.FinalizeSpeedups()
	if rep.ReadSpeedupX < 11.9 || rep.ReadSpeedupX > 12.1 {
		t.Fatalf("ReadSpeedupX = %.2f, want 12.0", rep.ReadSpeedupX)
	}
	txt := FormatReportTable(rep)
	if !strings.Contains(txt, "[INTEGRITY_VERIFIED]") || !strings.Contains(txt, "12.00x") {
		t.Fatalf("FormatReportTable missing expected markers:\n%s", txt)
	}
}
