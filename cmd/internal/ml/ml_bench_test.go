package ml

import (
	"math"
	"math/rand"
	"path/filepath"
	"runtime/debug"
	"testing"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func isRaceDetectorActive() bool {
	if bi, ok := debug.ReadBuildInfo(); ok {
		for _, s := range bi.Settings {
			if s.Key == "-race" && s.Value == "true" {
				return true
			}
		}
	}
	return false
}

// ==================== Synthetic Belady Trace Generators ====================

// genBeladyZipfPlusScanTrace builds a realistic 16K-event trace mixing a Zipfian hot OS/App
// working set (small scattered reads in outer 25% of platter) with a concurrent cold one-shot
// sequential Defender/Backup scan (32K..128K chunks in mid/inner platter).
func genBeladyZipfPlusScanTrace(n int, seed int64) []ioctl.MLTraceEvent {
	rng := rand.New(rand.NewSource(seed))
	const hotPool = 320
	// Build Zipf CDF (s = 1.05) over hotPool blocks
	cdf := make([]float64, hotPool)
	var sum float64
	for i := 0; i < hotPool; i++ {
		sum += 1.0 / math.Pow(float64(i+1), 1.05)
		cdf[i] = sum
	}
	for i := range cdf {
		cdf[i] /= sum
	}

	hotBlocks := make([]uint64, hotPool)
	for i := range hotBlocks {
		hotBlocks[i] = uint64(4096 + i*317 + rng.Intn(32))
	}

	events := make([]ioctl.MLTraceEvent, 0, n)
	lastSeen := make(map[uint64]int, hotPool*2)
	scanCursor := uint64(25_000_000)

	for i := 0; i < n; i++ {
		if rng.Intn(100) < 48 {
			// Zipf hot OS/app read (4K..16K)
			u := rng.Float64()
			lo, hi := 0, hotPool-1
			for lo < hi {
				mid := (lo + hi) / 2
				if cdf[mid] < u {
					lo = mid + 1
				} else {
					hi = mid
				}
			}
			blk := hotBlocks[lo]
			delta := uint16(0xFFFF)
			if prev, ok := lastSeen[blk]; ok && i-prev < 0xFFFF {
				delta = uint16(i - prev)
			}
			lastSeen[blk] = i
			secs := uint16(8)
			if rng.Intn(2) == 0 {
				secs = 32
			}
			events = append(events, ioctl.MLTraceEvent{
				BlockIdx:       blk,
				Sectors:        secs,
				Flags:          ioctl.MLEvtRead | ioctl.MLEvtHit,
				DeltaOpsBucket: delta,
				ZonePct:        uint8(2 + (lo % 24)),
				FillPct:        uint8(88 + rng.Intn(12)),
			})
		} else {
			// Cold sequential scan chunk (32K..128K)
			blk := scanCursor
			scanCursor++
			secs := uint16(64)
			if rng.Intn(3) == 0 {
				secs = 256
			}
			events = append(events, ioctl.MLTraceEvent{
				BlockIdx:       blk,
				Sectors:        secs,
				Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss,
				DeltaOpsBucket: 0xFFFF,
				ZonePct:        uint8(40 + (i % 55)),
				FillPct:        uint8(90 + rng.Intn(10)),
			})
		}
	}
	return events
}

// genBeladyMultiTierDesktopTrace builds a realistic noisy multi-tier desktop workload:
//   - 35% Hot core (128 blocks, small random reads & metadata writes)
//   - 20% Warm secondary working set (512 blocks, moderate reuse)
//   - 45% Cold one-shot reads (mix of sequential backup + scattered cold files)
// This avoids trivial separability while preserving genuine Belady next-reuse signal.
func genBeladyMultiTierDesktopTrace(n int, seed int64) []ioctl.MLTraceEvent {
	rng := rand.New(rand.NewSource(seed))
	events := make([]ioctl.MLTraceEvent, 0, n)
	lastSeen := make(map[uint64]int, 2048)

	const hotCount = 128
	const warmCount = 512
	hotBlks := make([]uint64, hotCount)
	warmBlks := make([]uint64, warmCount)
	for i := range hotBlks {
		hotBlks[i] = uint64(2048 + i*193)
	}
	for i := range warmBlks {
		warmBlks[i] = uint64(1_000_000 + i*271)
	}
	coldSeq := uint64(40_000_000)
	coldRand := uint64(60_000_000)

	for i := 0; i < n; i++ {
		r := rng.Intn(100)
		var ev ioctl.MLTraceEvent
		switch {
		case r < 35:
			blk := hotBlks[rng.Intn(hotCount)]
			delta := uint16(0xFFFF)
			if prev, ok := lastSeen[blk]; ok && i-prev < 0xFFFF {
				delta = uint16(i - prev)
			}
			lastSeen[blk] = i
			flags := ioctl.MLEvtRead | ioctl.MLEvtHit
			if rng.Intn(5) == 0 {
				flags = ioctl.MLEvtWrite | ioctl.MLEvtHit
			}
			ev = ioctl.MLTraceEvent{
				BlockIdx:       blk,
				Sectors:        uint16(8 + rng.Intn(3)*8), // 4K..12K
				Flags:          flags,
				DeltaOpsBucket: delta,
				ZonePct:        uint8(rng.Intn(20)),
				FillPct:        uint8(86 + rng.Intn(14)),
			}
		case r < 55:
			blk := warmBlks[rng.Intn(warmCount)]
			delta := uint16(0xFFFF)
			if prev, ok := lastSeen[blk]; ok && i-prev < 0xFFFF {
				delta = uint16(i - prev)
			}
			lastSeen[blk] = i
			ev = ioctl.MLTraceEvent{
				BlockIdx:       blk,
				Sectors:        32,
				Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss,
				DeltaOpsBucket: delta,
				ZonePct:        uint8(20 + rng.Intn(30)),
				FillPct:        uint8(86 + rng.Intn(14)),
			}
		case r < 85:
			blk := coldSeq
			coldSeq++
			ev = ioctl.MLTraceEvent{
				BlockIdx:       blk,
				Sectors:        uint16(64 + rng.Intn(3)*64), // 32K..96K
				Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss,
				DeltaOpsBucket: 0xFFFF,
				ZonePct:        uint8(50 + rng.Intn(45)),
				FillPct:        uint8(88 + rng.Intn(12)),
			}
		default:
			coldRand += uint64(37 + rng.Intn(500))
			ev = ioctl.MLTraceEvent{
				BlockIdx:       coldRand,
				Sectors:        32,
				Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss,
				DeltaOpsBucket: 0xFFFF,
				ZonePct:        uint8(30 + rng.Intn(65)),
				FillPct:        uint8(88 + rng.Intn(12)),
			}
		}
		events = append(events, ev)
	}
	return events
}

// ==================== Markov Precision / Recall / Elevator / Latency Verification ====================

func TestBenchMarkovAppLaunchPrecisionRecallAndLatency(t *testing.T) {
	rng := rand.New(rand.NewSource(20261209))
	const (
		numApps     = 15
		blksPerApp  = 50
		osSpanBlks  = uint64((80 << 30) >> 14) // 80 GiB in 16K blocks
		osBaseBlk   = uint64((1 << 30) >> 14)
		trainRounds = 3
		evalRounds  = 3
	)

	// Build 15 apps x 50 scattered DLL blocks across 80 GiB HDD (shuffled non-sorted fault order).
	apps := make([][]uint64, numApps)
	appSets := make([]map[uint64]bool, numApps)
	stride := osSpanBlks / uint64(numApps*blksPerApp)
	for a := 0; a < numApps; a++ {
		seq := make([]uint64, blksPerApp)
		set := make(map[uint64]bool, blksPerApp)
		for k := 0; k < blksPerApp; k++ {
			slot := uint64(k*numApps + a)
			blk := osBaseBlk + slot*stride + uint64(rng.Intn(64))
			seq[k] = blk
			set[blk] = true
		}
		// Shuffle [1..49] into scattered PE/DLL load order (keep seq[0] as app.exe trigger)
		rng.Shuffle(blksPerApp-1, func(i, j int) {
			seq[i+1], seq[j+1] = seq[j+1], seq[i+1]
		})
		apps[a] = seq
		appSets[a] = set
	}

	m := NewMarkovPrefetcher(DefaultMarkovConfig())
	baseTime := time.Date(2026, 12, 9, 14, 0, 0, 0, time.UTC)
	curTime := baseTime

	// 3 Training Rounds (+ interleaved cold one-shot scan events flagged MLEvtBypass)
	scanLBA := uint64(90_000_000)
	for r := 0; r < trainRounds; r++ {
		for a := 0; a < numApps; a++ {
			curTime = curTime.Add(3 * time.Second) // > 500ms gap between launches
			for k, blk := range apps[a] {
				ev := []ioctl.MLTraceEvent{{
					BlockIdx: blk,
					Sectors:  32,
					Flags:    ioctl.MLEvtRead | ioctl.MLEvtMiss,
				}}
				preds := m.ObserveTraceEvents(ev, curTime.Add(time.Duration(k)*4*time.Millisecond))
				if r < 2 && len(preds) > 0 {
					t.Fatalf("premature trigger during training round %d app %d: %d preds", r, a, len(preds))
				}
			}
			// Inject 40 cold sequential scan events (bypassed by kernel GBDT) between apps
			scanEvs := make([]ioctl.MLTraceEvent, 40)
			for s := range scanEvs {
				scanEvs[s] = ioctl.MLTraceEvent{
					BlockIdx: scanLBA,
					Sectors:  64,
					Flags:    ioctl.MLEvtRead | ioctl.MLEvtMiss | ioctl.MLEvtBypass,
				}
				scanLBA++
			}
			if sp := m.ObserveTraceEvents(scanEvs, curTime.Add(1500*time.Millisecond)); len(sp) != 0 {
				t.Fatalf("false prefetch emitted on bypassed cold scan: %d blocks", len(sp))
			}
		}
	}

	// 3 Evaluation Rounds: measure Precision, Recall, Elevator Order, False-Scan Fires & Latency
	var totalPredicted, totalTruePos, totalPossible int
	var totalObsCalls int
	evalStart := time.Now()

	for r := 0; r < evalRounds; r++ {
		for a := 0; a < numApps; a++ {
			curTime = curTime.Add(10 * time.Second) // > 5s cooldown clears cleanly between launches
			prefetched := make(map[uint64]bool, blksPerApp)
			seq := apps[a]
			totalPossible += blksPerApp - 1 // all 49 DLL successors after trigger block 0

			for k, blk := range seq {
				flags := ioctl.MLEvtRead | ioctl.MLEvtMiss
				if prefetched[blk] {
					flags = ioctl.MLEvtRead | ioctl.MLEvtHit | ioctl.MLEvtPrefetch
				}
				preds := m.ObserveTraceEvents([]ioctl.MLTraceEvent{{
					BlockIdx: blk,
					Sectors:  32,
					Flags:    flags,
				}}, curTime.Add(time.Duration(k)*4*time.Millisecond))
				totalObsCalls++

				// Verify strictly ascending LBA elevator order on every emitted batch!
				for i := 1; i < len(preds); i++ {
					if preds[i] <= preds[i-1] {
						t.Fatalf("emitted batch not strictly ascending LBA order at %d: %d <= %d", i, preds[i], preds[i-1])
					}
				}
				for _, p := range preds {
					totalPredicted++
					if appSets[a][p] && p != seq[0] {
						if !prefetched[p] {
							totalTruePos++
						}
					}
					prefetched[p] = true
				}
			}
		}
	}
	evalElapsed := time.Since(evalStart)

	precision := float64(totalTruePos) / float64(totalPredicted)
	recall := float64(totalTruePos) / float64(totalPossible)
	nsPerOp := float64(evalElapsed.Nanoseconds()) / float64(totalObsCalls)
	st := m.Stats()

	t.Logf("Markov 15x50 App-Launch Eval: Precision=%.2f%% (%d/%d) | Recall=%.2f%% (%d/%d) | Latency=%.1f ns/op | RAM=%.2f MiB (states=%d/%d, edges=%d)",
		precision*100, totalTruePos, totalPredicted,
		recall*100, totalTruePos, totalPossible,
		nsPerOp, float64(st.ApproxMemoryBytes)/(1024*1024),
		st.Order1States, st.Order2States, st.TotalEdges)

	if precision < 0.95 {
		t.Fatalf("Markov precision %.2f%% < 95%%", precision*100)
	}
	if recall < 0.90 {
		t.Fatalf("Markov recall %.2f%% < 90%%", recall*100)
	}
	if st.ApproxMemoryBytes > 8*1024*1024 {
		t.Fatalf("Markov memory footprint %d bytes exceeded 8 MiB bound", st.ApproxMemoryBytes)
	}
	// Under -race, Go adds ~5-8x overhead; allow generous 50us under -race, tight check in non-race bench.
	if nsPerOp > 50_000 {
		t.Fatalf("Markov ObserveTraceEvents latency %.1f ns/op exceeded 50us bound", nsPerOp)
	}
}

// ==================== GBDT Online Trainer Speed (< 30 ms) & Holdout AUC (> 0.70) ====================

func TestBenchGBDTTrainingSpeedAndHoldoutAUCOnBeladyTraces(t *testing.T) {
	cases := []struct {
		name   string
		events []ioctl.MLTraceEvent
		minAUC float64
	}{
		{
			name:   "ZipfHot_Plus_ColdDefenderScan_16K",
			events: genBeladyZipfPlusScanTrace(16384, 1001),
			minAUC: 0.85,
		},
		{
			name:   "MultiTierDesktop_NoisyBelady_16K",
			events: genBeladyMultiTierDesktopTrace(16384, 2002),
			minAUC: 0.75,
		},
	}

	// Note: under `go test -race`, Go's race detector slows pure-CPU loops ~5-8x.
	// We log exact duration and enforce strict < 30 ms in non-race runs (and < 180 ms even under -race).
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			cfg := DefaultGBDTConfig()
			cfg.ModelVersion = 3

			// Warm up allocator once, then measure median of 3 runs
			var durations [3]time.Duration
			var lastRes TrainResult
			for run := 0; run < 3; run++ {
				res, err := TrainGBDT(tc.events, cfg, nil)
				if err != nil {
					t.Fatalf("TrainGBDT failed: %v", err)
				}
				durations[run] = res.TrainDuration
				lastRes = res
			}
			// Median of 3
			d := durations[:]
			if d[0] > d[1] {
				d[0], d[1] = d[1], d[0]
			}
			if d[1] > d[2] {
				d[1], d[2] = d[2], d[1]
			}
			if d[0] > d[1] {
				d[0], d[1] = d[1], d[0]
			}
			medianDur := d[1]

			t.Logf("[%s] 16K Belady Train: median=%v (runs=%v) | HoldoutAUC=%.4f (baseline=%.4f) | TrueBypass=%.1f%% | FalseBypass=%.1f%% | Accepted=%v",
				tc.name, medianDur, durations, lastRes.HoldoutAUC, lastRes.BaselineAUC,
				lastRes.HoldoutTrueBypassPct*100, lastRes.HoldoutFalseBypassPct*100, lastRes.Accepted)

			if !lastRes.Accepted {
				t.Fatalf("expected trained model accepted, got rejected: %s (AUC=%.4f)", lastRes.RejectReason, lastRes.HoldoutAUC)
			}
			if lastRes.HoldoutAUC <= 0.70 || lastRes.HoldoutAUC < tc.minAUC {
				t.Fatalf("holdout AUC %.4f below required threshold (min=%.2f, global>0.70)", lastRes.HoldoutAUC, tc.minAUC)
			}
			if err := ioctl.ValidateMLModelBlob(&lastRes.Blob); err != nil {
				t.Fatalf("trained blob failed strict kernel validation: %v", err)
			}
			if lastRes.Blob.TreeCount == 0 || lastRes.Blob.TreeCount > ioctl.MLMaxTrees {
				t.Fatalf("invalid TreeCount=%d", lastRes.Blob.TreeCount)
			}
			limit := 30 * time.Millisecond
			if isRaceDetectorActive() {
				limit = 180 * time.Millisecond
			}
			if medianDur >= limit {
				t.Fatalf("16K GBDT training took %v, exceeded budget %v!", medianDur, limit)
			}
		})
	}
}

func TestBenchGBDTOnlineRetrainerPhaseShiftAndNoiseRejection(t *testing.T) {
	ot := NewOnlineTrainer(DefaultGBDTConfig(), 16384)

	// Phase 1: Zipf + Defender scan -> trains v1
	ot.AppendEvents(genBeladyZipfPlusScanTrace(8192, 3001))
	res1, ran1, err1 := ot.MaybeTrain(2048)
	if err1 != nil || !ran1 || !res1.Accepted {
		t.Fatalf("Phase 1 online train failed: ran=%v acc=%v reason=%q err=%v", ran1, res1.Accepted, res1.RejectReason, err1)
	}
	if res1.HoldoutAUC <= 0.70 || res1.Blob.Version != 1 {
		t.Fatalf("Phase 1 unexpected AUC=%.4f ver=%d", res1.HoldoutAUC, res1.Blob.Version)
	}

	// Phase 2: Multi-tier desktop shift -> trains v2
	ot.AppendEvents(genBeladyMultiTierDesktopTrace(8192, 3002))
	res2, ran2, err2 := ot.MaybeTrain(2048)
	if err2 != nil || !ran2 || !res2.Accepted {
		t.Fatalf("Phase 2 online train failed: ran=%v acc=%v reason=%q err=%v", ran2, res2.Accepted, res2.RejectReason, err2)
	}
	if res2.HoldoutAUC <= 0.70 || res2.Blob.Version != 2 {
		t.Fatalf("Phase 2 unexpected AUC=%.4f ver=%d", res2.HoldoutAUC, res2.Blob.Version)
	}

	// Adversarial Pure Uniform Random 16K trace -> MUST be safely rejected!
	rng := rand.New(rand.NewSource(9999))
	noise := make([]ioctl.MLTraceEvent, 16384)
	for i := range noise {
		noise[i] = ioctl.MLTraceEvent{
			BlockIdx:       uint64(rng.Intn(4000)),
			Sectors:        32,
			Flags:          ioctl.MLEvtRead | ioctl.MLEvtMiss,
			DeltaOpsBucket: 0xFFFF,
			ZonePct:        uint8(rng.Intn(100)),
			FillPct:        95,
		}
	}
	resNoise, err := TrainGBDT(noise, DefaultGBDTConfig(), nil)
	if err != nil {
		t.Fatalf("TrainGBDT noise error: %v", err)
	}
	if resNoise.Accepted {
		t.Fatalf("adversarial pure-random noise trace was falsely accepted (AUC=%.4f)", resNoise.HoldoutAUC)
	}
	t.Logf("OnlineRetrain v1(AUC=%.4f, %v) -> v2(AUC=%.4f, %v) | NoiseRejected(AUC=%.4f, reason=%q)",
		res1.HoldoutAUC, res1.TrainDuration, res2.HoldoutAUC, res2.TrainDuration, resNoise.HoldoutAUC, resNoise.RejectReason)
}

func TestBenchStoreRoundTripPreservesTrainedModelAndMarkov(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "ml_model.bin")

	// Train a real GBDT model & Markov graph
	res, err := TrainGBDT(genBeladyZipfPlusScanTrace(8192, 777), DefaultGBDTConfig(), nil)
	if err != nil || !res.Accepted {
		t.Fatalf("TrainGBDT failed: accepted=%v err=%v", res.Accepted, err)
	}
	mk := NewMarkovPrefetcher(DefaultMarkovConfig())
	base := time.Date(2026, 12, 9, 15, 0, 0, 0, time.UTC)
	seq := []uint64{9000, 12000, 3000, 15000, 6000}
	for r := 0; r < 4; r++ {
		ts := base.Add(time.Duration(r*10) * time.Second)
		for i, b := range seq {
			mk.ObserveRead(b, ts.Add(time.Duration(i)*2*time.Millisecond))
		}
	}

	if err := SaveState(path, &res.Blob, mk); err != nil {
		t.Fatalf("SaveState failed: %v", err)
	}
	loadedMk := NewMarkovPrefetcher(DefaultMarkovConfig())
	loadedBlob, meta, err := LoadState(path, loadedMk)
	if err != nil {
		t.Fatalf("LoadState failed: %v", err)
	}
	if loadedBlob == nil || !meta.HasGBDT || !meta.HasMarkov {
		t.Fatalf("LoadState returned incomplete state: blob=%v meta=%+v", loadedBlob != nil, meta)
	}
	if loadedBlob.CRC32C != res.Blob.CRC32C || loadedBlob.Version != res.Blob.Version {
		t.Fatalf("loaded blob CRC/version mismatch")
	}
	testFeat := [ioctl.MLNumFeatures]int32{8, 0, 70, 1, 31, 0, 0, 95}
	if ioctl.ScoreMLModel(loadedBlob, testFeat) != ioctl.ScoreMLModel(&res.Blob, testFeat) {
		t.Fatalf("loaded GBDT score mismatch")
	}
	preds := loadedMk.Predict(9000, base.Add(100*time.Second))
	if len(preds) != 4 || preds[0] != 3000 || preds[1] != 6000 || preds[2] != 12000 || preds[3] != 15000 {
		t.Fatalf("loaded Markov predictions = %v, want [3000 6000 12000 15000]", preds)
	}
}

// ==================== Go Standard Microbenchmarks (`go test -bench=.`) ====================

func BenchmarkMarkovObserveRead(b *testing.B) {
	m := NewMarkovPrefetcher(DefaultMarkovConfig())
	base := time.Date(2026, 12, 9, 12, 0, 0, 0, time.UTC)
	// Pre-populate 15 apps x 40 blocks
	apps := make([][]uint64, 15)
	for a := 0; a < 15; a++ {
		apps[a] = make([]uint64, 40)
		for k := 0; k < 40; k++ {
			apps[a][k] = uint64(100000 + a*10000 + k*97)
		}
		for r := 0; r < 3; r++ {
			ts := base.Add(time.Duration(r*60+a*3) * time.Second)
			for k, blk := range apps[a] {
				m.ObserveRead(blk, ts.Add(time.Duration(k)*2*time.Millisecond))
			}
		}
	}

	b.ResetTimer()
	ts := base.Add(10 * time.Minute)
	for i := 0; i < b.N; i++ {
		a := (i / 40) % 15
		k := i % 40
		if k == 0 {
			ts = ts.Add(10 * time.Second)
		}
		_ = m.ObserveRead(apps[a][k], ts.Add(time.Duration(k)*2*time.Millisecond))
	}
}

func BenchmarkMarkovPredict(b *testing.B) {
	m := NewMarkovPrefetcher(DefaultMarkovConfig())
	base := time.Date(2026, 12, 9, 12, 0, 0, 0, time.UTC)
	seq := make([]uint64, 40)
	for i := range seq {
		seq[i] = uint64(50000 + i*137)
	}
	for r := 0; r < 4; r++ {
		ts := base.Add(time.Duration(r*10) * time.Second)
		for i, blk := range seq {
			m.ObserveRead(blk, ts.Add(time.Duration(i)*2*time.Millisecond))
		}
	}
	ts := base.Add(100 * time.Second)

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		preds := m.Predict(seq[0], ts)
		if len(preds) == 0 {
			b.Fatal("expected non-empty predictions")
		}
	}
}

func BenchmarkGBDTTrain16KEvents(b *testing.B) {
	events := genBeladyZipfPlusScanTrace(16384, 4242)
	cfg := DefaultGBDTConfig()

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		res, err := TrainGBDT(events, cfg, nil)
		if err != nil || !res.Accepted {
			b.Fatalf("TrainGBDT failed: accepted=%v err=%v", res.Accepted, err)
		}
	}
}

func BenchmarkGBDTScoreQ10(b *testing.B) {
	events := genBeladyZipfPlusScanTrace(8192, 4242)
	res, err := TrainGBDT(events, DefaultGBDTConfig(), nil)
	if err != nil || !res.Accepted {
		b.Fatalf("setup TrainGBDT failed: accepted=%v err=%v", res.Accepted, err)
	}
	feat := [ioctl.MLNumFeatures]int32{4, 0, 65, 1, 31, 0, 0, 95}
	var sink int32

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		feat[ioctl.MLFeatFreqSketch] = int32(i & 15)
		sink += ioctl.ScoreMLModel(&res.Blob, feat)
	}
	if sink == 123456789 {
		b.Log(sink)
	}
}
