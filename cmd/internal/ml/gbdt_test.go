package ml

import (
	"math"
	"math/rand"
	"testing"
	"time"
	"unsafe"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func TestMLABISizesOffsetsAndCodes(t *testing.T) {
	if ioctl.IoctlSetMLModel != 0x8055A02C {
		t.Fatalf("IoctlSetMLModel = 0x%08x, want 0x8055A02C", ioctl.IoctlSetMLModel)
	}
	if ioctl.IoctlReadMLTrace != 0x80556030 {
		t.Fatalf("IoctlReadMLTrace = 0x%08x, want 0x80556030", ioctl.IoctlReadMLTrace)
	}
	if ioctl.IoctlGetMLStats != 0x80556034 {
		t.Fatalf("IoctlGetMLStats = 0x%08x, want 0x80556034", ioctl.IoctlGetMLStats)
	}
	if ioctl.VolFlagMLEnabled != (1 << 17) {
		t.Fatalf("VolFlagMLEnabled = 0x%x, want 0x%x", ioctl.VolFlagMLEnabled, 1<<17)
	}
	if unsafe.Sizeof(ioctl.MLNode{}) != 8 ||
		unsafe.Sizeof(ioctl.MLTree{}) != 256 ||
		unsafe.Sizeof(ioctl.MLModelBlob{}) != 4128 ||
		unsafe.Sizeof(ioctl.MLSetModelRequest{}) != 4144 ||
		unsafe.Sizeof(ioctl.MLTraceEvent{}) != 16 ||
		unsafe.Sizeof(ioctl.MLTraceRequest{}) != 8 ||
		unsafe.Sizeof(ioctl.MLTraceResponseHeader{}) != 40 ||
		unsafe.Sizeof(ioctl.MLStatsRequest{}) != 8 ||
		unsafe.Sizeof(ioctl.MLStats{}) != 88 {
		t.Fatalf("unexpected ML ABI struct size mismatch")
	}
}

func TestExtractFeaturesExactContract(t *testing.T) {
	ev := ioctl.MLTraceEvent{
		BlockIdx:       1005,
		Sectors:        96, // 3 x 16 KiB blocks
		Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss | ioctl.MLEvtBootWindow,
		DeltaOpsBucket: 7, // floor(log2(7+1)) = 3
		ZonePct:        42,
		FillPct:        91,
	}
	f := ExtractFeatures(ev, 1004, true, 5)
	want := [ioctl.MLNumFeatures]int32{
		3,  // IO_BLOCKS = (96+31)>>5 = 3
		0,  // IS_WRITE = 0
		42, // LBA_ZONE_PCT
		1,  // LBA_DELTA_LOG2 = floor(log2(|1005-1004|+1)) = floor(log2(2)) = 1
		3,  // GHOST_REUSE_LOG2 = floor(log2(7+1)) = 3
		5,  // FREQ_SKETCH
		1,  // IN_BOOT_WINDOW
		91, // FILL_PCT
	}
	if f != want {
		t.Fatalf("ExtractFeatures = %v, want %v", f, want)
	}

	// Unseen block -> DeltaOpsBucket = 0xFFFF -> GhostReuseLog2 = 31
	ev2 := ioctl.MLTraceEvent{
		BlockIdx:       5000,
		Sectors:        8, // 4 KiB -> 1 block
		Flags:          ioctl.MLEvtWrite | ioctl.MLEvtMiss,
		DeltaOpsBucket: 0xFFFF,
		ZonePct:        150, // clamped to 100
		FillPct:        120, // clamped to 100
	}
	f2 := ExtractFeatures(ev2, 0, false, 99)
	if f2[ioctl.MLFeatIOBlocks] != 1 ||
		f2[ioctl.MLFeatIsWrite] != 1 ||
		f2[ioctl.MLFeatLBAZonePct] != 100 ||
		f2[ioctl.MLFeatLBADeltaLog2] != 31 ||
		f2[ioctl.MLFeatGhostReuseLog2] != 31 ||
		f2[ioctl.MLFeatFreqSketch] != 15 ||
		f2[ioctl.MLFeatInBootWindow] != 0 ||
		f2[ioctl.MLFeatFillPct] != 100 {
		t.Fatalf("ExtractFeatures clamping failed: %v", f2)
	}
}

func TestBinThresholdConsistency(t *testing.T) {
	// For every feature and every valid raw integer value, verify:
	//   (rawVal <= binMaxThreshold(feat, b))  <==>  (featureToBin(feat, rawVal) <= b)
	maxVals := [ioctl.MLNumFeatures]int32{256, 1, 100, 31, 31, 15, 1, 100}
	minVals := [ioctl.MLNumFeatures]int32{1, 0, 0, 0, 0, 0, 0, 0}

	for feat := 0; feat < ioctl.MLNumFeatures; feat++ {
		nb := featBinCounts[feat]
		for b := 0; b < nb; b++ {
			thr := binMaxThreshold(feat, b)
			for v := minVals[feat]; v <= maxVals[feat]; v++ {
				inLeftBin := int(featureToBin(feat, v)) <= b
				inLeftThr := v <= thr
				if inLeftBin != inLeftThr {
					t.Fatalf("feat %d bin %d (thr=%d) mismatch on raw val %d: bin=%d",
						feat, b, thr, v, featureToBin(feat, v))
				}
			}
		}
	}
}

func generateScanPlusHotTrace(n int, seed int64) []ioctl.MLTraceEvent {
	rng := rand.New(rand.NewSource(seed))
	events := make([]ioctl.MLTraceEvent, 0, n)
	lastSeen := make(map[uint64]int, 512)
	scanLBA := uint64(10_000_000)

	for i := 0; i < n; i++ {
		var ev ioctl.MLTraceEvent
		if i%2 == 0 {
			// Hot Zipf-like OS/App working set (small random reads in outer zone [0..25%])
			blk := uint64(1000 + rng.Intn(180))
			delta := uint16(0xFFFF)
			if prev, ok := lastSeen[blk]; ok {
				d := i - prev
				if d < 0xFFFF {
					delta = uint16(d)
				}
			}
			lastSeen[blk] = i
			ev = ioctl.MLTraceEvent{
				BlockIdx:       blk,
				Sectors:        32, // 16 KiB
				Flags:          ioctl.MLEvtRead | ioctl.MLEvtHit,
				DeltaOpsBucket: delta,
				ZonePct:        uint8(blk % 25),
				FillPct:        92,
			}
		} else {
			// Cold Defender/Backup one-shot large sequential scan in outer/mid platter
			blk := scanLBA
			scanLBA++
			ev = ioctl.MLTraceEvent{
				BlockIdx:       blk,
				Sectors:        256, // 128 KiB (8 blocks)
				Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss,
				DeltaOpsBucket: 0xFFFF,
				ZonePct:        uint8(50 + (i % 45)),
				FillPct:        95,
			}
		}
		events = append(events, ev)
	}
	return events
}

func TestTrainGBDTScanPlusHotHighAUCAndFast(t *testing.T) {
	events := generateScanPlusHotTrace(16384, 42)
	cfg := DefaultGBDTConfig()
	cfg.ModelVersion = 7

	res, err := TrainGBDT(events, cfg, nil)
	if err != nil {
		t.Fatalf("TrainGBDT error: %v", err)
	}
	if !res.Accepted {
		t.Fatalf("expected model accepted, got rejected: %s (holdoutAUC=%.4f)", res.RejectReason, res.HoldoutAUC)
	}
	if res.HoldoutAUC < 0.90 {
		t.Fatalf("expected holdout AUC >= 0.90 on scan+hot trace, got %.4f", res.HoldoutAUC)
	}
	if res.HoldoutTrueBypassPct < 0.80 {
		t.Fatalf("expected true bypass rate >= 80%% on one-shot scan, got %.1f%%", res.HoldoutTrueBypassPct*100)
	}
	if res.HoldoutFalseBypassPct > 0.03 {
		t.Fatalf("false bypass rate %.1f%% exceeded 3%% cap", res.HoldoutFalseBypassPct*100)
	}
	if res.Blob.Version != 7 {
		t.Fatalf("Blob.Version = %d, want 7", res.Blob.Version)
	}
	if err := ioctl.ValidateMLModelBlob(&res.Blob); err != nil {
		t.Fatalf("ValidateMLModelBlob failed: %v", err)
	}

	// Verify round-trip binary marshal/unmarshal preserves CRC32C and exact scores
	raw := ioctl.MarshalMLModelBlob(&res.Blob)
	if len(raw) != ioctl.MLModelBlobByteSize {
		t.Fatalf("MarshalMLModelBlob len = %d, want %d", len(raw), ioctl.MLModelBlobByteSize)
	}
	decoded, err := ioctl.UnmarshalMLModelBlob(raw)
	if err != nil {
		t.Fatalf("UnmarshalMLModelBlob failed: %v", err)
	}

	hotFeat := [ioctl.MLNumFeatures]int32{1, 0, 10, 8, 5, 6, 0, 92}
	scanFeat := [ioctl.MLNumFeatures]int32{8, 0, 75, 1, 31, 0, 0, 95}
	hotScore := ioctl.ScoreMLModel(&decoded, hotFeat)
	scanScore := ioctl.ScoreMLModel(&decoded, scanFeat)
	if hotScore <= scanScore {
		t.Fatalf("expected hotScore (%d) > scanScore (%d)", hotScore, scanScore)
	}
	if hotScore < decoded.AdmitThreshold {
		t.Fatalf("hot block falsely bypassed: score %d < thr %d", hotScore, decoded.AdmitThreshold)
	}
	if scanScore >= decoded.AdmitThreshold {
		t.Fatalf("cold scan block not bypassed: score %d >= thr %d", scanScore, decoded.AdmitThreshold)
	}

	// Verify CRC32C tamper rejection
	raw[200] ^= 0x01
	if _, err := ioctl.UnmarshalMLModelBlob(raw); err == nil {
		t.Fatalf("expected tampered MLModelBlob to fail CRC32C check")
	}

	t.Logf("16K trace trained in %v | Holdout AUC=%.4f | TrueBypass=%.1f%% | FalseBypass=%.1f%% | Thr=%d",
		res.TrainDuration, res.HoldoutAUC, res.HoldoutTrueBypassPct*100, res.HoldoutFalseBypassPct*100, res.Blob.AdmitThreshold)
}

func TestTrainGBDTRejectsPureNoiseAndDegenerateTraces(t *testing.T) {
	// 1. Pure one-shot cold scan (0% positive rate) -> must safely reject
	cold := make([]ioctl.MLTraceEvent, 4096)
	for i := range cold {
		cold[i] = ioctl.MLTraceEvent{
			BlockIdx:       uint64(i + 1),
			Sectors:        32,
			Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss,
			DeltaOpsBucket: 0xFFFF,
			ZonePct:        50,
			FillPct:        90,
		}
	}
	resCold, err := TrainGBDT(cold, DefaultGBDTConfig(), nil)
	if err != nil {
		t.Fatalf("TrainGBDT cold error: %v", err)
	}
	if resCold.Accepted {
		t.Fatalf("expected degenerate all-negative trace rejected")
	}

	// 2. Pure uniform random over 1000 blocks (all features independent of next reuse!) -> AUC ~ 0.50 -> reject
	rng := rand.New(rand.NewSource(99))
	noise := make([]ioctl.MLTraceEvent, 4096)
	for i := range noise {
		noise[i] = ioctl.MLTraceEvent{
			BlockIdx:       uint64(rng.Intn(1200)),
			Sectors:        32,
			Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss,
			DeltaOpsBucket: 0xFFFF,
			ZonePct:        uint8(rng.Intn(100)),
			FillPct:        90,
		}
	}
	resNoise, err := TrainGBDT(noise, DefaultGBDTConfig(), nil)
	if err != nil {
		t.Fatalf("TrainGBDT noise error: %v", err)
	}
	if resNoise.Accepted {
		t.Fatalf("expected uninformative random trace rejected, got accepted with AUC=%.4f", resNoise.HoldoutAUC)
	}
}

func TestOnlineTrainerRollingWindowAndVersionBump(t *testing.T) {
	ot := NewOnlineTrainer(DefaultGBDTConfig(), 8192)
	events := generateScanPlusHotTrace(6000, 123)

	ot.AppendEvents(events[:1000])
	if _, ran, _ := ot.MaybeTrain(2048); ran {
		t.Fatalf("should not train before 2048 new events accumulated")
	}

	ot.AppendEvents(events[1000:4000])
	res1, ran1, err1 := ot.MaybeTrain(2048)
	if err1 != nil || !ran1 || !res1.Accepted {
		t.Fatalf("first OnlineTrainer run failed: ran=%v accepted=%v reason=%q err=%v", ran1, res1.Accepted, res1.RejectReason, err1)
	}
	if res1.Blob.Version != 1 {
		t.Fatalf("first version = %d, want 1", res1.Blob.Version)
	}

	ot.AppendEvents(events[4000:])
	// 2000 new events < 2048 -> should wait
	if _, ran, _ := ot.MaybeTrain(2048); ran {
		t.Fatalf("should not retrain with only 2000 new events")
	}
	ot.AppendEvents(generateScanPlusHotTrace(512, 456))
	res2, ran2, err2 := ot.MaybeTrain(2048)
	if err2 != nil || !ran2 || !res2.Accepted {
		t.Fatalf("second OnlineTrainer run failed: ran=%v accepted=%v reason=%q err=%v", ran2, res2.Accepted, res2.RejectReason, err2)
	}
	if res2.Blob.Version != 2 {
		t.Fatalf("second version = %d, want 2", res2.Blob.Version)
	}
}

func TestTinyLFUSketchDecayAndSaturation(t *testing.T) {
	s := NewTinyLFUSketch()
	for i := 0; i < 20; i++ {
		s.Increment(777)
	}
	if got := s.Estimate(777); got != 15 {
		t.Fatalf("saturated TinyLFU estimate = %d, want 15", got)
	}
	// Trigger halving at 65536 total increments
	for i := 20; i < 65536; i++ {
		s.Increment(uint64(100000 + i))
	}
	if got := s.Estimate(777); got != 7 {
		t.Fatalf("post-decay TinyLFU estimate = %d, want 7", got)
	}
}

func TestMarkovObserveTraceEventsFiltersNonReads(t *testing.T) {
	m := NewMarkovPrefetcher(DefaultMarkovConfig())
	base := time.Date(2026, 12, 9, 12, 0, 0, 0, time.UTC)

	batch := []ioctl.MLTraceEvent{
		{BlockIdx: 500, Flags: ioctl.MLEvtRead | ioctl.MLEvtMiss},
		{BlockIdx: 999, Flags: ioctl.MLEvtWrite | ioctl.MLEvtMiss},   // ignored
		{BlockIdx: 888, Flags: ioctl.MLEvtRead | ioctl.MLEvtEvict},   // ignored
		{BlockIdx: 777, Flags: ioctl.MLEvtPrefetch},                  // ignored (prefetch fill)
		{BlockIdx: 200, Flags: ioctl.MLEvtRead | ioctl.MLEvtMiss},
		{BlockIdx: 300, Flags: ioctl.MLEvtRead | ioctl.MLEvtHit | ioctl.MLEvtPrefetch}, // prefetch hit counts!
	}

	for run := 0; run < 3; run++ {
		_ = m.ObserveTraceEvents(batch, base.Add(time.Duration(run*10)*time.Second))
	}

	preds := m.ObserveTraceEvents([]ioctl.MLTraceEvent{
		{BlockIdx: 500, Flags: ioctl.MLEvtRead | ioctl.MLEvtMiss},
	}, base.Add(60*time.Second))

	if len(preds) != 2 || preds[0] != 200 || preds[1] != 300 {
		t.Fatalf("ObserveTraceEvents preds = %v, want [200 300]", preds)
	}
}

func TestTrainGBDTFiltersBootWindowEvents(t *testing.T) {
	// All events tagged MLEvtBootWindow must be filtered out from both TrainGBDT and OnlineTrainer!
	bootEvs := generateScanPlusHotTrace(4096, 101)
	for i := range bootEvs {
		bootEvs[i].Flags |= ioctl.MLEvtBootWindow
	}
	res, err := TrainGBDT(bootEvs, DefaultGBDTConfig(), nil)
	if err != nil {
		t.Fatalf("TrainGBDT boot-only error: %v", err)
	}
	if res.Accepted {
		t.Fatalf("boot-window-only trace must be filtered out and rejected")
	}

	ot := NewOnlineTrainer(DefaultGBDTConfig(), 8192)
	ot.AppendEvents(bootEvs)
	if ot.PendingNewEvents() != 0 || ot.BufferedEvents() != 0 {
		t.Fatalf("OnlineTrainer must ignore MLEvtBootWindow events: pending=%d buffered=%d",
			ot.PendingNewEvents(), ot.BufferedEvents())
	}
}

func TestTrainGBDTDesktopWithoutScansStillBypassesColdSeqScan(t *testing.T) {
	// Realistic post-boot Windows desktop trace: hot working set + scattered cold DLL reads,
	// ZERO large sequential scans in training data!
	rng := rand.New(rand.NewSource(2026))
	const n = 8192
	events := make([]ioctl.MLTraceEvent, 0, n)
	lastSeen := make(map[uint64]int, 512)
	coldScatter := uint64(5_000_000)

	for i := 0; i < n; i++ {
		if i%2 == 0 {
			blk := uint64(2000 + rng.Intn(160))
			delta := uint16(0xFFFF)
			if prev, ok := lastSeen[blk]; ok && i-prev < 0xFFFF {
				delta = uint16(i - prev)
			}
			lastSeen[blk] = i
			events = append(events, ioctl.MLTraceEvent{
				BlockIdx:       blk,
				Sectors:        32, // 16 KiB
				Flags:          ioctl.MLEvtRead | ioctl.MLEvtHit,
				DeltaOpsBucket: delta,
				ZonePct:        uint8(5 + (blk % 20)),
				FillPct:        92,
			})
		} else {
			coldScatter += uint64(47 + rng.Intn(200))
			events = append(events, ioctl.MLTraceEvent{
				BlockIdx:       coldScatter,
				Sectors:        32, // 16 KiB scattered cold OS read (NO sequential large scans!)
				Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss,
				DeltaOpsBucket: 0xFFFF,
				ZonePct:        uint8(30 + (i % 50)),
				FillPct:        92,
			})
		}
	}

	res, err := TrainGBDT(events, DefaultGBDTConfig(), nil)
	if err != nil {
		t.Fatalf("TrainGBDT desktop error: %v", err)
	}
	if !res.Accepted {
		t.Fatalf("expected desktop trace accepted, got rejected: %s (AUC=%.4f)", res.RejectReason, res.HoldoutAUC)
	}
	if res.HoldoutFalseBypassPct > 0.03 {
		t.Fatalf("holdout false bypass %.2f%% exceeded 3%% cap", res.HoldoutFalseBypassPct*100)
	}

	// Unseen 64 KiB cold sequential scan (io_blocks=4, freq=0, lba_delta_log2=1, fill_pct=95) MUST be bypassed!
	coldSeqScan := [ioctl.MLNumFeatures]int32{4, 0, 60, 1, 31, 0, 0, 95}
	hotOSRead := [ioctl.MLNumFeatures]int32{1, 0, 12, 8, 4, 6, 0, 95}
	freeRamRead := [ioctl.MLNumFeatures]int32{4, 0, 60, 1, 31, 0, 0, 69}

	scanScore := ioctl.ScoreMLModel(&res.Blob, coldSeqScan)
	hotScore := ioctl.ScoreMLModel(&res.Blob, hotOSRead)
	freeScore := ioctl.ScoreMLModel(&res.Blob, freeRamRead)

	t.Logf("Desktop-trained model (no scans in train): AUC=%.4f Thr=%d | coldSeqScan=%d | hotOS=%d | freeRAM69%%=%d | fb=%.2f%%",
		res.HoldoutAUC, res.Blob.AdmitThreshold, scanScore, hotScore, freeScore, res.HoldoutFalseBypassPct*100)

	if scanScore >= res.Blob.AdmitThreshold {
		t.Fatalf("unseen cold 64 KiB seq scan NOT bypassed: score %d >= thr %d", scanScore, res.Blob.AdmitThreshold)
	}
	if hotScore < res.Blob.AdmitThreshold {
		t.Fatalf("hot OS block falsely bypassed: score %d < thr %d", hotScore, res.Blob.AdmitThreshold)
	}
	if freeScore < res.Blob.AdmitThreshold {
		t.Fatalf("free-RAM (fill=69%%) read falsely bypassed: score %d < thr %d", freeScore, res.Blob.AdmitThreshold)
	}
}

func TestTrainGBDTEnforcesMinAUCFloorEvenAgainstBadPrevModel(t *testing.T) {
	// Build an intentionally inverted bad previous model (AUC ~ 0.05 < 0.50).
	var badPrev ioctl.MLModelBlob
	badPrev.Magic = ioctl.MLModelMagic
	badPrev.Version = 1
	badPrev.Flags = ioctl.MLModelFlagAll
	badPrev.EvictK = ioctl.MLDefaultEvictK
	badPrev.TreeCount = 1
	badPrev.Trees[0].NodeCount = 3
	badPrev.Trees[0].Nodes[0] = ioctl.MLNode{ThresholdOrLeaf: 0, FeatureIdx: ioctl.MLFeatFreqSketch, LeftChild: 1, RightChild: 2}
	badPrev.Trees[0].Nodes[1] = ioctl.MLNode{ThresholdOrLeaf: 2048, FeatureIdx: ioctl.MLNodeLeaf}  // inverted: cold high
	badPrev.Trees[0].Nodes[2] = ioctl.MLNode{ThresholdOrLeaf: -2048, FeatureIdx: ioctl.MLNodeLeaf} // inverted: hot low
	ioctl.SealMLModelBlob(&badPrev)

	// Pure uniform random noise must STILL be rejected (>= 0.65 floor), never accepted just because prev was 0.41!
	rng := rand.New(rand.NewSource(777))
	noise := make([]ioctl.MLTraceEvent, 4096)
	for i := range noise {
		noise[i] = ioctl.MLTraceEvent{
			BlockIdx:       uint64(rng.Intn(1200)),
			Sectors:        32,
			Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss,
			DeltaOpsBucket: 0xFFFF,
			ZonePct:        uint8(rng.Intn(100)),
			FillPct:        95,
		}
	}
	cfg := DefaultGBDTConfig()
	cfg.MinHoldoutAUC = 0.52 // even if caller tries lowering below hard floor, 0.65 floor still guards!
	res, err := TrainGBDT(noise, cfg, &badPrev)
	if err != nil {
		t.Fatalf("TrainGBDT error: %v", err)
	}
	if res.Accepted {
		t.Fatalf("noise trace must NOT be accepted against bad prevModel (AUC=%.4f base=%.4f)", res.HoldoutAUC, res.BaselineAUC)
	}
}

func TestTrainGBDTLargeHotWorkingSetBeyondShortHorizon(t *testing.T) {
	// Mirrors live Win10 Test (b): 5,150-event trace window mixing a 64 MiB (4,096-block) hot System32
	// working set (true reuse distance 4,096..8,000 ops > horizon=1,287!) with 300 MiB cold 64 KiB scan.
	// With kernel-proven hit/reuse labeling, Holdout AUC must be >> 0.65 (accepted as ModelVersion >= 1)!
	const n = 5150
	events := make([]ioctl.MLTraceEvent, 0, n)
	scanLBA := uint64(20_000_000)
	hotCursor := 0

	for i := 0; i < n; i++ {
		if i%2 == 0 {
			// Cycle sequentially through 4,096 distinct hot System32 blocks -> forward reuse distance = 8,192 > n!
			// Kernel already cached them -> MLEvtHit + DeltaOpsBucket = 4096 (proving cache-lifetime reuse!)
			blk := uint64(50_000 + (hotCursor%4096)*13)
			hotCursor++
			events = append(events, ioctl.MLTraceEvent{
				BlockIdx:       blk,
				Sectors:        32,
				Flags:          ioctl.MLEvtRead | ioctl.MLEvtHit,
				DeltaOpsBucket: 4096,
				ZonePct:        uint8(5 + (hotCursor % 20)),
				FillPct:        96,
			})
		} else {
			// Cold 64 KiB sequential scan blocks (never reused, bypassed)
			events = append(events, ioctl.MLTraceEvent{
				BlockIdx:       scanLBA,
				Sectors:        128, // 64 KiB = 4 blocks
				Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss | ioctl.MLEvtBypass,
				DeltaOpsBucket: 0xFFFF,
				ZonePct:        uint8(55 + (i % 35)),
				FillPct:        96,
			})
			scanLBA++
		}
	}

	res, err := TrainGBDT(events, DefaultGBDTConfig(), nil)
	if err != nil {
		t.Fatalf("TrainGBDT error: %v", err)
	}
	t.Logf("Live-like 64MiB Hot (reuse>horizon) + 300MiB Scan (5150 evs): accepted=%v AUC=%.4f Thr=%d TB=%.1f%% FB=%.1f%% (%v)",
		res.Accepted, res.HoldoutAUC, res.Blob.AdmitThreshold, res.HoldoutTrueBypassPct*100, res.HoldoutFalseBypassPct*100, res.TrainDuration)
	if !res.Accepted {
		t.Fatalf("expected large hot-working-set + scan trace accepted, got rejected: %s (AUC=%.4f)", res.RejectReason, res.HoldoutAUC)
	}
	if res.HoldoutAUC < 0.90 {
		t.Fatalf("expected holdout AUC >= 0.90, got %.4f", res.HoldoutAUC)
	}
	if res.HoldoutFalseBypassPct > 0.03 {
		t.Fatalf("false bypass %.2f%% exceeded 3%% cap", res.HoldoutFalseBypassPct*100)
	}
}

func TestU08_GBDTLeafClampAndExtremeInt32ThresholdCalibration(t *testing.T) {
	// Verify leaf clamp protects against extreme/NaN/Inf gradients
	if q := quantizeLeafQ10(-1e9, 1.0, 0.25, 4.0); q != 4096 {
		t.Fatalf("quantizeLeafQ10(+extreme) = %d, want 4096", q)
	}
	if q := quantizeLeafQ10(1e9, 1.0, 0.25, 4.0); q != -4096 {
		t.Fatalf("quantizeLeafQ10(-extreme) = %d, want -4096", q)
	}
	if q := quantizeLeafQ10(math.NaN(), 1.0, 0.25, 4.0); q != 0 {
		t.Fatalf("quantizeLeafQ10(NaN) = %d, want 0", q)
	}

	// Verify calibrateAdmitThreshold never overflows int32 on math.MinInt32..math.MaxInt32 scores
	scores := []int32{math.MinInt32, math.MinInt32 + 100, -5000, 1000, math.MaxInt32}
	labels := []uint8{0, 0, 0, 1, 1}
	thr, tb, fb := calibrateAdmitThreshold(scores, labels)
	if fb > maxHoldoutFalseBypassRate || tb <= 0 || thr < math.MinInt32 || thr > 0 {
		t.Fatalf("extreme int32 calibrateAdmitThreshold returned (thr=%d, tb=%.2f, fb=%.2f)", thr, tb, fb)
	}
}
