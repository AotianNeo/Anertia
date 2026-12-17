//go:build windows

package bench

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"math"
	"os"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/tuner"
)

const (
	fileFlagNoBuffering = uint32(0x20000000)
)

func openUnbufferedHandle(filePath string, writeAccess bool) (syscall.Handle, error) {
	p, err := syscall.UTF16PtrFromString(filePath)
	if err != nil {
		return syscall.InvalidHandle, err
	}
	access := uint32(syscall.GENERIC_READ)
	if writeAccess {
		access |= syscall.GENERIC_WRITE
	}
	h, err := syscall.CreateFile(
		p,
		access,
		syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE|syscall.FILE_SHARE_DELETE,
		nil,
		syscall.OPEN_EXISTING,
		syscall.FILE_ATTRIBUTE_NORMAL|fileFlagNoBuffering,
		0,
	)
	if err != nil {
		return syscall.InvalidHandle, fmt.Errorf("CreateFile(FILE_FLAG_NO_BUFFERING) %s failed: %w", filePath, err)
	}
	return h, nil
}

func unbufferedPread(h syscall.Handle, buf []byte, offset uint64) error {
	var done uint32
	ov := syscall.Overlapped{
		Offset:     uint32(offset),
		OffsetHigh: uint32(offset >> 32),
	}
	if err := syscall.ReadFile(h, buf, &done, &ov); err != nil {
		return err
	}
	if int(done) != len(buf) {
		return fmt.Errorf("short unbuffered read at 0x%x: got %d, want %d", offset, done, len(buf))
	}
	return nil
}

func unbufferedPwrite(h syscall.Handle, buf []byte, offset uint64) error {
	var done uint32
	ov := syscall.Overlapped{
		Offset:     uint32(offset),
		OffsetHigh: uint32(offset >> 32),
	}
	if err := syscall.WriteFile(h, buf, &done, &ov); err != nil {
		return err
	}
	if int(done) != len(buf) {
		return fmt.Errorf("short unbuffered write at 0x%x: got %d, want %d", offset, done, len(buf))
	}
	return nil
}

func setVolumePaused(c *ioctl.Client, volID uint32, paused bool) error {
	req := ioctl.PolicyRequest{
		VolumeID: volID,
		SetMask:  ioctl.PolicySetPaused,
	}
	if paused {
		req.Paused = 1
	}
	return c.SetPolicy(req)
}

// resetCacheCold toggles Paused true -> false so anertia.sys drains any in-flight async I/O
// and invalidates 100% of clean L1 blocks & ARC ghosts before the next cold-state measurement.
func resetCacheCold(c *ioctl.Client, volID uint32) error {
	if err := setVolumePaused(c, volID, true); err != nil {
		return fmt.Errorf("resetCacheCold(pause) failed: %w", err)
	}
	if err := setVolumePaused(c, volID, false); err != nil {
		return fmt.Errorf("resetCacheCold(resume) failed: %w", err)
	}
	return nil
}

func preparePreallocatedBenchFile(f *os.File, sizeMB int) (retErr error) {
	defer func() { retErr = errors.Join(retErr, f.Close()) }()

	wantBytes := int64(sizeMB) * 1024 * 1024
	_ = ioctl.PreallocateFileAllocationSize(f.Fd(), wantBytes)

	// Fill non-zero deterministic pattern so NTFS allocates real clusters and advances ValidDataLength
	chunk := make([]byte, 1024*1024)
	rng := NewSplitMix64(0x123456789ABCDEF0)
	for off := 0; off < len(chunk); off += 8 {
		binary.LittleEndian.PutUint64(chunk[off:off+8], rng.Next())
	}
	for i := 0; i < sizeMB; i++ {
		binary.LittleEndian.PutUint64(chunk[0:8], uint64(i))
		if _, err := f.Write(chunk); err != nil {
			return err
		}
	}
	return f.Sync()
}

func runParallelRandom4K(
	name string,
	filePath string,
	threads int,
	totalOps int,
	numSlots uint64,
	isWrite bool,
	baseSeed uint64,
) (WorkloadMetrics, error) {
	opsPerThread := totalOps / threads
	if opsPerThread < 1 {
		opsPerThread = 1
	}
	actualOps := opsPerThread * threads
	latNs := make([]int64, actualOps)

	// Pre-open 1 dedicated FILE_FLAG_NO_BUFFERING handle per thread so ntoskrnl FileObject->Lock
	// never serializes concurrent goroutines!
	handles := make([]syscall.Handle, threads)
	for t := 0; t < threads; t++ {
		h, err := openUnbufferedHandle(filePath, isWrite)
		if err != nil {
			for k := 0; k < t; k++ {
				_ = syscall.CloseHandle(handles[k])
			}
			return WorkloadMetrics{}, err
		}
		handles[t] = h
	}
	defer func() {
		for _, h := range handles {
			_ = syscall.CloseHandle(h)
		}
	}()

	buffers := make([][]byte, threads)
	for t := 0; t < threads; t++ {
		buf := AllocAlignedBuffer(PageAlignBytes, PageAlignBytes)
		if isWrite {
			FillDeterministicSlot4K(buf, baseSeed^uint64(t), uint64(t))
		}
		buffers[t] = buf
	}

	var startGate sync.WaitGroup
	startGate.Add(1)
	var wg sync.WaitGroup
	wg.Add(threads)
	var firstErr error
	var errOnce sync.Once

	for t := 0; t < threads; t++ {
		tid := t
		go func() {
			defer wg.Done()
			rng := workerStream(baseSeed, tid, opsPerThread)
			h := handles[tid]
			buf := buffers[tid]
			baseIdx := tid * opsPerThread

			startGate.Wait()
			for i := 0; i < opsPerThread; i++ {
				slot := rng.Next() % numSlots
				off := slot * PageAlignBytes
				if isWrite {
					binary.LittleEndian.PutUint64(buf[16:24], slot)
				}
				t0 := time.Now()
				var ioErr error
				if isWrite {
					ioErr = unbufferedPwrite(h, buf, off)
				} else {
					ioErr = unbufferedPread(h, buf, off)
				}
				latNs[baseIdx+i] = time.Since(t0).Nanoseconds()
				if ioErr != nil {
					errOnce.Do(func() { firstErr = ioErr })
					return
				}
			}
		}()
	}

	wallStart := time.Now()
	startGate.Done()
	wg.Wait()
	wallElapsed := time.Since(wallStart)

	if firstErr != nil {
		return WorkloadMetrics{}, firstErr
	}
	return ComputeLatencyStats(name, PageAlignBytes, wallElapsed, latNs), nil
}

func runSync4KFlushCommits(name string, filePath string, commits int, numSlots uint64, seed uint64) (WorkloadMetrics, error) {
	h, err := openUnbufferedHandle(filePath, true)
	if err != nil {
		return WorkloadMetrics{}, err
	}
	defer syscall.CloseHandle(h)

	buf := AllocAlignedBuffer(PageAlignBytes, PageAlignBytes)
	FillDeterministicSlot4K(buf, seed, 0)
	rng := NewSplitMix64(seed)
	latNs := make([]int64, commits)

	wallStart := time.Now()
	for i := 0; i < commits; i++ {
		slot := rng.Next() % numSlots
		off := slot * PageAlignBytes
		binary.LittleEndian.PutUint64(buf[16:24], slot)

		t0 := time.Now()
		if err := unbufferedPwrite(h, buf, off); err != nil {
			return WorkloadMetrics{}, err
		}
		if err := syscall.FlushFileBuffers(h); err != nil {
			return WorkloadMetrics{}, fmt.Errorf("FlushFileBuffers failed at commit %d: %w", i, err)
		}
		latNs[i] = time.Since(t0).Nanoseconds()
	}
	wallElapsed := time.Since(wallStart)
	return ComputeLatencyStats(name, PageAlignBytes, wallElapsed, latNs), nil
}

func runSequentialUnbufferedRead(name string, filePath string, chunkSize uint64, totalBytes uint64) (WorkloadMetrics, error) {
	if chunkSize == 0 || totalBytes < chunkSize {
		return WorkloadMetrics{}, fmt.Errorf("invalid sequential read geometry: chunk=%d total=%d", chunkSize, totalBytes)
	}
	h, err := openUnbufferedHandle(filePath, false)
	if err != nil {
		return WorkloadMetrics{}, err
	}
	defer syscall.CloseHandle(h)

	numOps := int(totalBytes / chunkSize)
	buf := AllocAlignedBuffer(int(chunkSize), PageAlignBytes)
	latNs := make([]int64, numOps)

	wallStart := time.Now()
	for i := 0; i < numOps; i++ {
		off := uint64(i) * chunkSize
		t0 := time.Now()
		if err := unbufferedPread(h, buf, off); err != nil {
			return WorkloadMetrics{}, err
		}
		latNs[i] = time.Since(t0).Nanoseconds()
	}
	wallElapsed := time.Since(wallStart)
	return ComputeLatencyStats(name, chunkSize, wallElapsed, latNs), nil
}

// runColdParallelUniqueRandom4K executes `threads` concurrent unbuffered 4 KiB readers across
// pairwise distinct 16 KiB Anertia cache blocks (using ColdUnique4KSlot + CoprimeStride) so zero
// intra-run duplicate-block L1 hits can ever mask cold NCQ miss latency or throughput.
func runColdParallelUniqueRandom4K(
	name string,
	filePath string,
	threads int,
	requestedOps int,
	totalBytes uint64,
) (WorkloadMetrics, error) {
	numBlocks16K := totalBytes / Block16KBytes
	actualOps := ColdRand4KOpCount(totalBytes, requestedOps, threads)
	if actualOps <= 0 {
		return WorkloadMetrics{}, fmt.Errorf("benchmark file too small (%d bytes) for cold 4K Q%d", totalBytes, threads)
	}
	if threads > actualOps {
		threads = actualOps
	}
	stride16K := CoprimeStride(numBlocks16K)
	latNs := make([]int64, actualOps)

	handles := make([]syscall.Handle, threads)
	for t := 0; t < threads; t++ {
		h, err := openUnbufferedHandle(filePath, false)
		if err != nil {
			for k := 0; k < t; k++ {
				_ = syscall.CloseHandle(handles[k])
			}
			return WorkloadMetrics{}, err
		}
		handles[t] = h
	}
	defer func() {
		for _, h := range handles {
			_ = syscall.CloseHandle(h)
		}
	}()

	buffers := make([][]byte, threads)
	for t := 0; t < threads; t++ {
		buffers[t] = AllocAlignedBuffer(PageAlignBytes, PageAlignBytes)
	}

	var startGate sync.WaitGroup
	startGate.Add(1)
	var wg sync.WaitGroup
	wg.Add(threads)
	var firstErr error
	var errOnce sync.Once

	for t := 0; t < threads; t++ {
		tid := t
		go func() {
			defer wg.Done()
			h := handles[tid]
			buf := buffers[tid]

			startGate.Wait()
			for idx := tid; idx < actualOps; idx += threads {
				slot := ColdUnique4KSlot(numBlocks16K, stride16K, uint64(idx))
				off := slot * PageAlignBytes
				t0 := time.Now()
				ioErr := unbufferedPread(h, buf, off)
				latNs[idx] = time.Since(t0).Nanoseconds()
				if ioErr != nil {
					errOnce.Do(func() { firstErr = ioErr })
					return
				}
			}
		}()
	}

	wallStart := time.Now()
	startGate.Done()
	wg.Wait()
	wallElapsed := time.Since(wallStart)

	if firstErr != nil {
		return WorkloadMetrics{}, firstErr
	}
	return ComputeLatencyStats(name, PageAlignBytes, wallElapsed, latNs), nil
}

func warmSequentialUnbuffered(filePath string, totalBytes uint64) error {
	h, err := openUnbufferedHandle(filePath, false)
	if err != nil {
		return err
	}
	defer syscall.CloseHandle(h)

	// Warm using 128 KiB chunks (<= async CacheAfterRead cap & below 256 KiB IC_READ_AROUND_THRESHOLD)
	// so Anertia populates L1 RAM cleanly instead of bypassing via Large Sequential Read-Around!
	buf := AllocAlignedBuffer(Chunk128KBytes, PageAlignBytes)
	for off := uint64(0); off < totalBytes; off += Chunk128KBytes {
		rem := totalBytes - off
		slice := buf
		if rem < Chunk128KBytes {
			slice = buf[:rem]
		}
		if err := unbufferedPread(h, slice, off); err != nil {
			return err
		}
	}
	return nil
}

// Run executes the full 3-stage Unbuffered Kernel A/B Benchmark + Concurrent Integrity Test.
func Run(c *ioctl.Client, rawCfg Config, progress func(string)) (result Report, retErr error) {
	cfg := rawCfg.Normalized()
	if uint64(cfg.SizeMB) > math.MaxInt64/(1024*1024) {
		return Report{}, fmt.Errorf("benchmark file size exceeds the signed file offset range")
	}
	logStep := func(msg string) {
		if progress != nil {
			progress(msg)
		}
	}

	// Refuse a mismatched control ABI before creating the test file or
	// changing the volume's paused state, including GUI-initiated runs.
	st, err := c.GetGlobalStatus()
	if err != nil {
		return Report{}, fmt.Errorf("query driver before benchmark: %w", err)
	}
	if err := ioctl.CheckDriverABI(st); err != nil {
		return Report{}, err
	}
	vol, dinfo, err := tuner.MatchVolumeForDrive(c, cfg.Drive)
	if err != nil {
		return Report{}, err
	}
	if (vol.Flags & ioctl.VolFlagCachingActive) == 0 {
		return Report{}, fmt.Errorf("drive %s (Vol #%d) is not actively cached by Anertia", dinfo.DriveLetter, vol.VolumeID)
	}
	wasPaused := (vol.Flags & ioctl.VolFlagPaused) != 0

	// Create one exclusive, unpredictable file on the selected volume.
	// Never truncate or recursively remove a pre-existing benchmark directory.
	file, err := os.CreateTemp(dinfo.DriveLetter+"\\", "AnertiaBench-*.dat")
	if err != nil {
		return Report{}, fmt.Errorf("create benchmark file: %w", err)
	}
	benchFile := file.Name()
	totalBytes := uint64(cfg.SizeMB) * 1024 * 1024
	numSlots := totalBytes / PageAlignBytes

	rep := Report{
		Drive:         dinfo.DriveLetter,
		VolumeID:      vol.VolumeID,
		BenchFilePath: benchFile,
		FileSizeMB:    cfg.SizeMB,
		Threads:       cfg.Threads,
	}

	fileOpen, restoreML := true, false
	defer func() {
		if fileOpen {
			retErr = errors.Join(retErr, file.Close())
		}
		if restoreML {
			if e := c.ToggleML(vol.VolumeID, true); e != nil {
				retErr = errors.Join(retErr, fmt.Errorf("restore ML: %w", e))
			}
		}
		if e := setVolumePaused(c, vol.VolumeID, wasPaused); e != nil {
			retErr = errors.Join(retErr, fmt.Errorf("restore volume cache state: %w", e))
		}
		if !cfg.KeepFile {
			if e := os.Remove(benchFile); e != nil {
				retErr = errors.Join(retErr, fmt.Errorf("remove benchmark file: %w", e))
			}
		}
	}()

	// Ensure active caching during file preallocation so NTFS MFT/Bitmap allocation is 100% coherent
	if wasPaused {
		if err := setVolumePaused(c, vol.VolumeID, false); err != nil {
			return rep, err
		}
	}

	logStep(fmt.Sprintf("[0/3] Preparing %d MiB benchmark file (%s)...", cfg.SizeMB, benchFile))
	fileOpen = false // prepare takes ownership and closes the handle
	if err := preparePreallocatedBenchFile(file, cfg.SizeMB); err != nil {
		return rep, fmt.Errorf("prepare %s failed: %w", benchFile, err)
	}
	if err := c.FlushVolume(vol.VolumeID, true); err != nil {
		return rep, fmt.Errorf("pre-benchmark flush failed: %w", err)
	}

	// =========================================================================
	// PHASE 1: Baseline (Paused = true -> Pure Kernel Pass-Through, No Cache)
	// =========================================================================
	logStep("[1/3] Measuring Baseline (Paused=true, pure kernel pass-through + FILE_FLAG_NO_BUFFERING)...")
	if err := setVolumePaused(c, vol.VolumeID, true); err != nil {
		return rep, fmt.Errorf("pause volume for baseline failed: %w", err)
	}

	const (
		readSeed  = uint64(0xA11CE001B002C003)
		writeSeed = uint64(0xB22DF112C113D114)
		syncSeed  = uint64(0xC33EA223D224E225)
	)

	// 1A. Cold-State Baseline (1 MB Seq, 128 KB Seq, Unique Q16 Rand 4K)
	if rep.BaselineColdSeq1M, err = runSequentialUnbufferedRead("Baseline Cold Seq 1M Read", benchFile, SeqSweepChunkSize, totalBytes); err != nil {
		return rep, err
	}
	if rep.BaselineColdSeq128K, err = runSequentialUnbufferedRead("Baseline Cold Seq 128K Read", benchFile, Chunk128KBytes, totalBytes); err != nil {
		return rep, err
	}
	if rep.BaselineColdRand4K, err = runColdParallelUniqueRandom4K(fmt.Sprintf("Baseline Cold Rand 4K Q%d", cfg.Threads), benchFile, cfg.Threads, cfg.Ops, totalBytes); err != nil {
		return rep, err
	}

	// 1B. Standard Random 4K Read/Write + Sync Flush Baseline
	if rep.BaselineRandRead, err = runParallelRandom4K("Baseline Rand 4K Read", benchFile, cfg.Threads, cfg.Ops, numSlots, false, readSeed); err != nil {
		return rep, err
	}
	if rep.BaselineRandWrt, err = runParallelRandom4K("Baseline Rand 4K Write", benchFile, cfg.Threads, cfg.Ops, numSlots, true, writeSeed); err != nil {
		return rep, err
	}
	if rep.BaselineSyncWrt, err = runSync4KFlushCommits("Baseline Sync 4K+Flush", benchFile, cfg.SyncOps, numSlots, syncSeed); err != nil {
		return rep, err
	}

	// =========================================================================
	// PHASE 2A: Anertia Active Cold-State Regression (0% L1 residency before EACH test!)
	// =========================================================================
	logStep(fmt.Sprintf("[2/3] Measuring Anertia Active Cold-State Regression (1MiB Seq, 128KiB Seq, Q%d Cold 4K) + Warm-Cache & Write...", cfg.Threads))
	if err := setVolumePaused(c, vol.VolumeID, false); err != nil {
		return rep, fmt.Errorf("resume volume for cold-state run failed: %w", err)
	}
	if rep.AccelColdSeq1M, err = runSequentialUnbufferedRead("Anertia Cold Seq 1M Read", benchFile, SeqSweepChunkSize, totalBytes); err != nil {
		return rep, err
	}
	if err := resetCacheCold(c, vol.VolumeID); err != nil {
		return rep, err
	}
	if rep.AccelColdSeq128K, err = runSequentialUnbufferedRead("Anertia Cold Seq 128K Read", benchFile, Chunk128KBytes, totalBytes); err != nil {
		return rep, err
	}
	if err := resetCacheCold(c, vol.VolumeID); err != nil {
		return rep, err
	}
	if rep.AccelColdRand4K, err = runColdParallelUniqueRandom4K(fmt.Sprintf("Anertia Cold Rand 4K Q%d", cfg.Threads), benchFile, cfg.Threads, cfg.Ops, totalBytes); err != nil {
		return rep, err
	}

	// =========================================================================
	// PHASE 2B: Anertia Active Warm-Cache & Defer-Write Acceleration
	// =========================================================================
	// Temporarily disable ML admission gating around the single-pass 128 KiB sequential warm-up
	// so unseen blocks aren't bypassed as a cold sequential scan once L1 fill >= 85%, while
	// keeping ML active during all measured benchmark phases!
	mst, err := c.GetMLStats(vol.VolumeID)
	if err != nil {
		return rep, fmt.Errorf("query ML before warm pass: %w", err)
	}
	if mst.MLEnabled != 0 {
		if err := c.ToggleML(vol.VolumeID, false); err != nil {
			return rep, fmt.Errorf("disable ML during warm pass: %w", err)
		}
		restoreML = true
	}
	if err := warmSequentialUnbuffered(benchFile, totalBytes); err != nil {
		return rep, fmt.Errorf("warm pass failed: %w", err)
	}
	if restoreML {
		if err := c.ToggleML(vol.VolumeID, true); err != nil {
			return rep, fmt.Errorf("enable ML after warm pass: %w", err)
		}
		restoreML = false
	}

	if rep.AccelRandRead, err = runParallelRandom4K("Anertia Rand 4K Read", benchFile, cfg.Threads, cfg.Ops, numSlots, false, readSeed); err != nil {
		return rep, err
	}
	if rep.AccelRandWrt, err = runParallelRandom4K("Anertia Rand 4K Write", benchFile, cfg.Threads, cfg.Ops, numSlots, true, writeSeed); err != nil {
		return rep, err
	}
	if rep.AccelSyncWrt, err = runSync4KFlushCommits("Anertia Sync 4K+Flush", benchFile, cfg.SyncOps, numSlots, syncSeed); err != nil {
		return rep, err
	}
	rep.FinalizeSpeedups()

	// =========================================================================
	// PHASE 3: Concurrent Integrity Test
	// =========================================================================
	logStep(fmt.Sprintf("[3/3] Running %d-Thread Adversarial Overlapping 4K/16K/64K/1.5MiB Write-Around + Unbuffered SHA-256 Readback...", cfg.Threads))
	tortureStart := time.Now()

	volBefore, _, err := tuner.MatchVolumeForDrive(c, dinfo.DriveLetter)
	if err != nil {
		return rep, fmt.Errorf("query volume before integrity test: %w", err)
	}

	// 3a. Deterministic single-writer scattered 4 KiB stamp pass across ALL 4 KiB slots (0..numSlots-1)
	// in coprime bijective non-sequential order while Anertia is ACTIVE!
	runSeed := uint64(time.Now().UnixNano()) ^ 0x55AA55AA13579BDF
	generations := make([]uint32, numSlots)

	hStamp, err := openUnbufferedHandle(benchFile, true)
	if err != nil {
		return rep, err
	}
	stampBuf := AllocAlignedBuffer(PageAlignBytes, PageAlignBytes)
	stride := CoprimeStride(numSlots)
	for step := uint64(0); step < numSlots; step++ {
		slot := (step * stride) % numSlots
		FillDeterministicSlot4K(stampBuf, runSeed, slot)
		if err := unbufferedPwrite(hStamp, stampBuf, slot*PageAlignBytes); err != nil {
			_ = syscall.CloseHandle(hStamp)
			return rep, fmt.Errorf("stamp pass write failed at slot %d: %w", slot, err)
		}
	}
	if err := errors.Join(syscall.FlushFileBuffers(hStamp), syscall.CloseHandle(hStamp)); err != nil {
		return rep, fmt.Errorf("stamp flush/close: %w", err)
	}

	// 3b. Start with a known image and leave concurrent writes in place
	// for verification. Equal per-slot data within a generation removes
	// ambiguous write ordering. A barrier separates distinct generations.
	const draws = 32
	var totalChaosOps, writeAroundCount int64
	for round := uint32(1); round <= 5; round++ {
		generation := round
		var chaosErr error
		var chaosErrOnce sync.Once
		var chaosWG sync.WaitGroup
		chaosWG.Add(cfg.Threads)
		for t := 0; t < cfg.Threads; t++ {
			tid := t
			go func() {
				defer chaosWG.Done()
				h, herr := openUnbufferedHandle(benchFile, true)
				if herr != nil {
					chaosErrOnce.Do(func() { chaosErr = herr })
					return
				}
				defer func() {
					if cerr := syscall.CloseHandle(h); cerr != nil {
						chaosErrOnce.Do(func() { chaosErr = cerr })
					}
				}()
				bigBuf := AllocAlignedBuffer(WriteAroundChunkSize, PageAlignBytes)
				rng := workerStream(0xD44FB334E335F336, (int(generation)-1)*cfg.Threads+tid, draws)
				for i := 0; i < draws; i++ {
					var chunkLen uint64
					switch i & 15 {
					case 0:
						// 1.5 MiB (> 1 MiB IC_WRITE_AROUND_THRESHOLD -> triggers write-around + overlapping L1 invalidation!)
						chunkLen = WriteAroundChunkSize
						atomic.AddInt64(&writeAroundCount, 1)
					case 1, 2, 3:
						chunkLen = Chunk64KBytes // 64 KiB (4-block span)
					case 4, 5, 6, 7:
						chunkLen = Block16KBytes // 16 KiB (exact 1 cache block)
					default:
						chunkLen = PageAlignBytes // 4 KiB (sub-block 8-sector bitmask merge!)
					}
					maxSlot := (totalBytes - chunkLen) / PageAlignBytes
					slot := uint64(0)
					if maxSlot > 0 {
						slot = rng.Next() % (maxSlot + 1)
					}
					off := slot * PageAlignBytes
					fillGeneration(bigBuf[:chunkLen], runSeed, slot, generation)
					if werr := unbufferedPwrite(h, bigBuf[:chunkLen], off); werr != nil {
						chaosErrOnce.Do(func() { chaosErr = werr })
						return
					}
					atomic.AddInt64(&totalChaosOps, 1)
					for j := uint64(0); j < chunkLen/PageAlignBytes; j++ {
						atomic.StoreUint32(&generations[slot+j], generation)
					}
				}
				if ferr := syscall.FlushFileBuffers(h); ferr != nil {
					chaosErrOnce.Do(func() { chaosErr = fmt.Errorf("flush worker %d: %w", tid, ferr) })
				}
			}()
		}
		chaosWG.Wait()
		if chaosErr != nil {
			return rep, fmt.Errorf("adversarial chaos phase failed: %w", chaosErr)
		}
	}

	// 3c. Destage both dirty L1 data and outstanding CoW entries.
	if err := c.FlushVolume(vol.VolumeID, true); err != nil {
		return rep, fmt.Errorf("FlushVolume(destage=true) before raw verification failed: %w", err)
	}

	volAfter, _, err := tuner.MatchVolumeForDrive(c, dinfo.DriveLetter)
	if err != nil {
		return rep, fmt.Errorf("query volume after integrity test: %w", err)
	}

	// 3d. SetPaused(volID, true) -> 100% bypass Anertia L1 RAM!
	if err := setVolumePaused(c, vol.VolumeID, true); err != nil {
		return rep, fmt.Errorf("SetPaused(true) for raw disk verification failed: %w", err)
	}

	// 3e. Re-read the entire file with FILE_FLAG_NO_BUFFERING
	// and verify both every individual 4 KiB slot AND full-file SHA-256!
	hVerify, err := openUnbufferedHandle(benchFile, false)
	if err != nil {
		return rep, err
	}
	verifyChunk := AllocAlignedBuffer(SeqSweepChunkSize, PageAlignBytes)
	var expectSlot [PageAlignBytes]byte
	hasher := sha256.New()
	reference := sha256.New()
	mismatches := 0

	for off := uint64(0); off < totalBytes; off += SeqSweepChunkSize {
		rem := totalBytes - off
		slice := verifyChunk
		if rem < SeqSweepChunkSize {
			slice = verifyChunk[:rem]
		}
		if err := unbufferedPread(hVerify, slice, off); err != nil {
			_ = syscall.CloseHandle(hVerify)
			return rep, fmt.Errorf("raw unbuffered verification read failed at 0x%x: %w", off, err)
		}
		_, _ = hasher.Write(slice)

		for sub := uint64(0); sub < uint64(len(slice)); sub += PageAlignBytes {
			slotIdx := (off + sub) / PageAlignBytes
			fillGeneration(expectSlot[:], runSeed, slotIdx, generations[slotIdx])
			_, _ = reference.Write(expectSlot[:])
			if !bytes.Equal(slice[sub:sub+PageAlignBytes], expectSlot[:]) {
				mismatches++
			}
		}
	}
	_ = syscall.CloseHandle(hVerify)
	actualSHA := hex.EncodeToString(hasher.Sum(nil))

	expectedSHA := hex.EncodeToString(reference.Sum(nil))

	rep.Torture = TortureResult{
		ChaosThreads:     cfg.Threads,
		ChaosMixedWrites: int(totalChaosOps),
		WriteAroundOps:   int(writeAroundCount),
		StampedSlots4K:   int(numSlots),
		VerifiedBytes:    totalBytes,
		ExpectedSHA256:   expectedSHA,
		OnPlatterSHA256:  actualSHA,
		SlotMismatches:   mismatches,
		Passed:           mismatches == 0 && actualSHA == expectedSHA,
		ElapsedMs:        float64(time.Since(tortureStart).Nanoseconds()) / 1e6,
	}
	if volAfter.WriteAroundBypass >= volBefore.WriteAroundBypass {
		rep.Torture.WriteAroundDelta = volAfter.WriteAroundBypass - volBefore.WriteAroundBypass
	}
	if volAfter.WriteAbsorbed >= volBefore.WriteAbsorbed {
		rep.Torture.WriteAbsorbedDelta = volAfter.WriteAbsorbed - volBefore.WriteAbsorbed
	}
	if volAfter.WriteCoalesced >= volBefore.WriteCoalesced {
		rep.Torture.WriteCoalescedDelta = volAfter.WriteCoalesced - volBefore.WriteCoalesced
	}
	if volAfter.CowBlocksLogged >= volBefore.CowBlocksLogged {
		rep.Torture.CowBlocksLoggedDelta = volAfter.CowBlocksLogged - volBefore.CowBlocksLogged
	}

	if !rep.Torture.Passed {
		return rep, fmt.Errorf("unbuffered integrity check failed: %d slot mismatches (expected SHA256 %s, got %s)",
			mismatches, expectedSHA, actualSHA)
	}
	return rep, nil
}
