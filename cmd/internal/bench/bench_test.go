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
	for _, n := range []uint64{1, 2, 3, 64, 1000, 4096, 12288, 65536} {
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

func TestColdUnique4KSlotAndOpCount(t *testing.T) {
	// Default 256 MiB file has 16384 distinct 16 KiB blocks; 16000 ops across 16 threads
	// must hit 16000 pairwise distinct 16 KiB blocks (0 duplicate-block L1 hits!).
	const totalBytes = uint64(256) * 1024 * 1024
	numBlocks16K := totalBytes / Block16KBytes
	ops := ColdRand4KOpCount(totalBytes, DefaultOps, DefaultThreads)
	if ops != DefaultOps {
		t.Fatalf("ColdRand4KOpCount(256MiB, 16000, 16) = %d, want %d", ops, DefaultOps)
	}
	// Smaller 16 MiB file has 1024 blocks -> must cap cleanly at 1024 (not 16000!)
	smallOps := ColdRand4KOpCount(16*1024*1024, DefaultOps, DefaultThreads)
	if smallOps != 1024 {
		t.Fatalf("ColdRand4KOpCount(16MiB, 16000, 16) = %d, want 1024", smallOps)
	}

	stride := CoprimeStride(numBlocks16K)
	seenBlocks := make([]bool, numBlocks16K)
	maxSlot := totalBytes / PageAlignBytes
	for step := uint64(0); step < uint64(ops); step++ {
		slot := ColdUnique4KSlot(numBlocks16K, stride, step)
		if slot >= maxSlot {
			t.Fatalf("slot %d out of bounds (max %d)", slot, maxSlot)
		}
		if (slot % (Block16KBytes / PageAlignBytes)) != 0 {
			t.Fatalf("slot %d not aligned to 16 KiB block boundary", slot)
		}
		bidx := slot / (Block16KBytes / PageAlignBytes)
		if seenBlocks[bidx] {
			t.Fatalf("duplicate 16 KiB cache block %d at step %d", bidx, step)
		}
		seenBlocks[bidx] = true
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
		Drive:               "C:",
		VolumeID:            3,
		BenchFilePath:       `C:\AnertiaBench-123.dat`,
		FileSizeMB:          256,
		Threads:             16,
		BaselineColdSeq1M:   WorkloadMetrics{IOPS: 1952, ThroughputMBs: 1952.0, AvgLatUs: 512.0, P99LatUs: 820.0},
		BaselineColdSeq128K: WorkloadMetrics{IOPS: 6428, ThroughputMBs: 803.5, AvgLatUs: 155.0, P99LatUs: 310.0},
		BaselineColdRand4K:  WorkloadMetrics{IOPS: 31200, ThroughputMBs: 121.9, AvgLatUs: 510.0, P99LatUs: 980.0},
		AccelColdSeq1M:      WorkloadMetrics{IOPS: 1913, ThroughputMBs: 1913.0, AvgLatUs: 522.0, P99LatUs: 840.0},
		AccelColdSeq128K:    WorkloadMetrics{IOPS: 6188, ThroughputMBs: 773.5, AvgLatUs: 161.0, P99LatUs: 325.0},
		AccelColdRand4K:     WorkloadMetrics{IOPS: 29640, ThroughputMBs: 115.8, AvgLatUs: 538.0, P99LatUs: 1020.0},
		BaselineRandRead:    m,
		BaselineRandWrt:     m,
		BaselineSyncWrt:     m,
		AccelRandRead:       WorkloadMetrics{IOPS: 120000, ThroughputMBs: 468.8, AvgLatUs: 8.1, P99LatUs: 22.0},
		AccelRandWrt:        WorkloadMetrics{IOPS: 95000, ThroughputMBs: 371.1, AvgLatUs: 10.4, P99LatUs: 31.0},
		AccelSyncWrt:        WorkloadMetrics{IOPS: 15000, ThroughputMBs: 58.6, AvgLatUs: 66.0, P99LatUs: 110.0},
		Torture: TortureResult{
			ChaosThreads:    16,
			StampedSlots4K:  65536,
			ExpectedSHA256:  strings.Repeat("a", 64),
			OnPlatterSHA256: strings.Repeat("a", 64),
			Passed:          true,
		},
	}
	rep.FinalizeSpeedups()
	if rep.ColdSeq1MRatioX < 0.97 || rep.ColdSeq1MRatioX > 0.99 {
		t.Fatalf("ColdSeq1MRatioX = %.3f, want ~0.980", rep.ColdSeq1MRatioX)
	}
	if rep.ColdSeq128KRatioX < 0.95 || rep.ColdSeq128KRatioX > 0.97 {
		t.Fatalf("ColdSeq128KRatioX = %.3f, want ~0.963", rep.ColdSeq128KRatioX)
	}
	if rep.ColdRand4KRatioX < 0.94 || rep.ColdRand4KRatioX > 0.96 {
		t.Fatalf("ColdRand4KRatioX = %.3f, want ~0.950", rep.ColdRand4KRatioX)
	}
	if rep.ReadSpeedupX < 11.9 || rep.ReadSpeedupX > 12.1 {
		t.Fatalf("ReadSpeedupX = %.2f, want 12.0", rep.ReadSpeedupX)
	}
	txt := FormatReportTable(rep)
	for _, want := range []string{
		"Cold-State Regression",
		"Cold Seq 1 MB Read",
		"Cold Seq 128 KB Read",
		"Cold Rand 4K Read (Q16)",
		"0.98x",
		"0.96x",
		"0.95x",
		"16T Warm Rand 4K Read",
		"12.00x",
		"[INTEGRITY_VERIFIED]",
	} {
		if !strings.Contains(txt, want) {
			t.Fatalf("FormatReportTable missing expected marker %q:\n%s", want, txt)
		}
	}
}

func TestWorkerStreamsCoverOneContiguousSequence(t *testing.T) {
	const seed = 0xB22DF112C113D114
	serial := NewSplitMix64(seed)
	seen := make(map[uint64]bool)
	draws := DefaultOps / DefaultThreads
	for id := 0; id < DefaultThreads; id++ {
		rng := workerStream(seed, id, draws)
		for n := 0; n < draws; n++ {
			x := rng.Next()
			if x != serial.Next() {
				t.Fatalf("discontinuous stream at worker %d draw %d", id, n)
			}
			seen[x%(DefaultSizeMB*1024*1024/PageAlignBytes)] = true
		}
	}
	if len(seen) < 13000 {
		t.Fatalf("low default slot coverage: %d", len(seen))
	}
}

func TestGenerationOverlapAndStaleDetection(t *testing.T) {
	var buf [3 * PageAlignBytes]byte
	var one [PageAlignBytes]byte
	fillGeneration(buf[:], 71, 4, 1)
	fillGeneration(one[:], 71, 5, 1)
	middle := buf[PageAlignBytes : 2*PageAlignBytes]
	if !bytes.Equal(middle, one[:]) {
		t.Fatal("overlap in a generation must be deterministic")
	}
	fillGeneration(one[:], 71, 5, 2)
	if bytes.Equal(middle, one[:]) {
		t.Fatal("stale generation was accepted")
	}
	first := buf[:PageAlignBytes]
	if bytes.Equal(first, middle) {
		t.Fatal("misdirected slot was accepted")
	}
}
