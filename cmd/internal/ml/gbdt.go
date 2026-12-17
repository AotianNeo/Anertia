package ml

import (
	"errors"
	"fmt"
	"math"
	"math/bits"
	"sort"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

// Default GBDT training parameters tuned for < 30 ms pure-Go training on 4K..32K trace windows.
const (
	DefaultGBDTNumTrees        = 8
	DefaultGBDTMaxDepth        = 4
	DefaultGBDTLearningRate    = 0.25
	DefaultGBDTL2Lambda        = 4.0
	DefaultGBDTMinSplitGain    = 1.0
	DefaultGBDTMinChildSamples = 16
	DefaultGBDTMinChildWeight  = 4.0
	DefaultGBDTMinSamples      = 256
	DefaultGBDTMinHoldoutAUC   = 0.65
	DefaultGBDTEvictK          = ioctl.MLDefaultEvictK

	hardMinHoldoutAUC         = 0.65
	maxHoldoutFalseBypassRate = 0.03
	falseBypassUtilityPenalty = 6.0
	coldScanFallbackFloorQ10  = int32(-1536) // guarantees unseen -2048 cold seq scans are bypassed when fbRate <= 3%
)

// GBDTConfig configures the online Relaxed-Belady (LRB) Fixed-Point Integer GBDT Trainer.
type GBDTConfig struct {
	NumTrees        int
	MaxDepth        int
	LearningRate    float64
	L2Lambda        float64
	MinSplitGain    float64
	MinChildSamples int
	MinChildWeight  float64
	HorizonOps      int     // 0 = auto-selected from trace length (clamp(M/4, 256, 2048))
	MinSamples      int     // Minimum labeled samples required to train
	MinHoldoutAUC   float64 // Minimum quantized holdout ROC-AUC to accept model
	EvictK          uint32
	ModelVersion    uint32
	Flags           uint32
}

// DefaultGBDTConfig returns production defaults for online LRB GBDT training.
func DefaultGBDTConfig() GBDTConfig {
	return GBDTConfig{
		NumTrees:        DefaultGBDTNumTrees,
		MaxDepth:        DefaultGBDTMaxDepth,
		LearningRate:    DefaultGBDTLearningRate,
		L2Lambda:        DefaultGBDTL2Lambda,
		MinSplitGain:    DefaultGBDTMinSplitGain,
		MinChildSamples: DefaultGBDTMinChildSamples,
		MinChildWeight:  DefaultGBDTMinChildWeight,
		HorizonOps:      0,
		MinSamples:      DefaultGBDTMinSamples,
		MinHoldoutAUC:   DefaultGBDTMinHoldoutAUC,
		EvictK:          DefaultGBDTEvictK,
		ModelVersion:    1,
		Flags:           ioctl.MLModelFlagAll,
	}
}

func (c GBDTConfig) normalized() GBDTConfig {
	def := DefaultGBDTConfig()
	if c.NumTrees <= 0 {
		c.NumTrees = def.NumTrees
	}
	if c.NumTrees > ioctl.MLMaxTrees {
		c.NumTrees = ioctl.MLMaxTrees
	}
	if c.MaxDepth <= 0 {
		c.MaxDepth = def.MaxDepth
	}
	if c.MaxDepth > ioctl.MLMaxTreeDepth {
		c.MaxDepth = ioctl.MLMaxTreeDepth
	}
	if c.LearningRate <= 0 || c.LearningRate > 1.0 {
		c.LearningRate = def.LearningRate
	}
	if c.L2Lambda <= 0 {
		c.L2Lambda = def.L2Lambda
	}
	if c.MinSplitGain < 0 {
		c.MinSplitGain = def.MinSplitGain
	}
	if c.MinChildSamples <= 0 {
		c.MinChildSamples = def.MinChildSamples
	}
	if c.MinChildWeight <= 0 {
		c.MinChildWeight = def.MinChildWeight
	}
	if c.MinSamples <= 0 {
		c.MinSamples = def.MinSamples
	}
	if c.MinHoldoutAUC <= 0 || c.MinHoldoutAUC >= 1.0 {
		c.MinHoldoutAUC = def.MinHoldoutAUC
	}
	if c.EvictK < 1 || c.EvictK > ioctl.MLMaxEvictK {
		c.EvictK = def.EvictK
	}
	if c.Flags == 0 {
		c.Flags = def.Flags
	}
	if c.ModelVersion == 0 {
		c.ModelVersion = 1
	}
	return c
}

// TrainResult summarizes an online GBDT training & holdout validation run.
type TrainResult struct {
	Blob                  ioctl.MLModelBlob
	Accepted              bool
	RejectReason          string
	TotalEvents           int
	LabeledSamples        int
	TrainSamples          int
	HoldoutSamples        int
	HorizonOps            int
	PositiveRate          float64
	HoldoutAUC            float64
	BaselineAUC           float64
	HoldoutTrueBypassPct  float64 // Fraction of one-shot/no-reuse holdout blocks correctly bypassed
	HoldoutFalseBypassPct float64 // Fraction of reusable holdout blocks falsely bypassed
	TrainDuration         time.Duration
}

// TinyLFUSketch is a 64 KiB 4-bit saturating 2-hash Count-Min frequency sketch with
// periodic halving every 65,536 accesses, mirroring core/ml_cache.c.
type TinyLFUSketch struct {
	row0 [32768]byte // 65536 4-bit nibbles
	row1 [32768]byte // 65536 4-bit nibbles
	ops  uint32
}

// NewTinyLFUSketch allocates a zeroed 64 KiB TinyLFU frequency sketch.
func NewTinyLFUSketch() *TinyLFUSketch {
	return &TinyLFUSketch{}
}

func tinyLFUHashes(blockIdx uint64) (uint32, uint32) {
	// Exact Murmur3 + SplitMix64 hash pair matching core/ml_cache.c (ml_hash_row0 / ml_hash_row1)
	x0 := blockIdx
	x0 ^= x0 >> 33
	x0 *= 0xff51afd7ed558ccd
	x0 ^= x0 >> 33
	x0 *= 0xc4ceb9fe1a85ec53
	x0 ^= x0 >> 33

	x1 := blockIdx + 0x9e3779b97f4a7c15
	x1 = (x1 ^ (x1 >> 30)) * 0xbf58476d1ce4e5b9
	x1 = (x1 ^ (x1 >> 27)) * 0x94d049bb133111eb
	x1 ^= x1 >> 31
	return uint32(x0 & 0xFFFF), uint32(x1 & 0xFFFF)
}

func getNibble(arr *[32768]byte, idx uint32) uint8 {
	b := arr[idx>>1]
	if (idx & 1) != 0 {
		return b >> 4
	}
	return b & 0x0F
}

func incNibble(arr *[32768]byte, idx uint32) {
	b := arr[idx>>1]
	if (idx & 1) != 0 {
		hi := b >> 4
		if hi < 15 {
			arr[idx>>1] = (b & 0x0F) | ((hi + 1) << 4)
		}
	} else {
		lo := b & 0x0F
		if lo < 15 {
			arr[idx>>1] = (b & 0xF0) | (lo + 1)
		}
	}
}

// Estimate returns the 4-bit saturating TinyLFU frequency estimate [0..15] for blockIdx.
func (s *TinyLFUSketch) Estimate(blockIdx uint64) int32 {
	h0, h1 := tinyLFUHashes(blockIdx)
	v0 := getNibble(&s.row0, h0)
	v1 := getNibble(&s.row1, h1)
	if v0 < v1 {
		return int32(v0)
	}
	return int32(v1)
}

// Increment bumps the 4-bit counters for blockIdx and halves the sketch every 65,536 accesses.
func (s *TinyLFUSketch) Increment(blockIdx uint64) {
	h0, h1 := tinyLFUHashes(blockIdx)
	incNibble(&s.row0, h0)
	incNibble(&s.row1, h1)
	s.ops++
	if s.ops >= 65536 {
		s.ops = 0
		for i := range s.row0 {
			b0 := s.row0[i]
			s.row0[i] = ((b0 >> 1) & 0x07) | (((b0 >> 5) & 0x07) << 4)
			b1 := s.row1[i]
			s.row1[i] = ((b1 >> 1) & 0x07) | (((b1 >> 5) & 0x07) << 4)
		}
	}
}

// Reset zeroes all counters in the sketch.
func (s *TinyLFUSketch) Reset() {
	*s = TinyLFUSketch{}
}

// FloorLog2Plus1 computes floor(log2(v + 1)) clamped to [0..31], matching core/ml_cache.c.
func FloorLog2Plus1(v uint64) int32 {
	if v == math.MaxUint64 {
		return 31
	}
	r := int32(bits.Len64(v+1) - 1)
	if r < 0 {
		return 0
	}
	if r > 31 {
		return 31
	}
	return r
}

// streamTracker mirrors core/ml_cache.c's 8-slot interleaved sequential stream tracker
// (ic_ml_track_lba_delta_log2) so concurrent scan + random workloads extract identical features.
type streamTracker struct {
	lbas     [8]uint64
	seq      [8]uint64
	lastBlk  uint64
	hasLast  bool
	totalOps uint64
}

func (st *streamTracker) track(blockIdx uint64) int32 {
	st.totalOps++
	if !st.hasLast {
		st.lastBlk = blockIdx
		st.hasLast = true
		st.lbas[0] = blockIdx
		st.seq[0] = st.totalOps
		return 31
	}
	var bestDelta uint64
	if blockIdx >= st.lastBlk {
		bestDelta = blockIdx - st.lastBlk
	} else {
		bestDelta = st.lastBlk - blockIdx
	}
	matched := -1
	oldest := 0
	oldestSeq := st.seq[0]
	for i := 0; i < 8; i++ {
		if st.seq[i] != 0 {
			var d uint64
			if blockIdx >= st.lbas[i] {
				d = blockIdx - st.lbas[i]
			} else {
				d = st.lbas[i] - blockIdx
			}
			if d <= 8 && d <= bestDelta {
				bestDelta = d
				matched = i
			}
		}
		if st.seq[i] < oldestSeq {
			oldestSeq = st.seq[i]
			oldest = i
		}
	}
	dst := oldest
	if matched >= 0 {
		dst = matched
	}
	st.lbas[dst] = blockIdx
	st.seq[dst] = st.totalOps
	st.lastBlk = blockIdx
	return FloorLog2Plus1(bestDelta)
}

// ExtractFeatures extracts the exact 8-feature integer contract shared with core/ml_cache.c
// from an IC_ML_TRACE_EVENT, prior block index, and pre-increment TinyLFU frequency estimate.
func ExtractFeatures(ev ioctl.MLTraceEvent, prevBlockIdx uint64, hasPrev bool, freqSketch int32) [ioctl.MLNumFeatures]int32 {
	lbaDeltaLog2 := int32(31)
	if hasPrev {
		var diff uint64
		if ev.BlockIdx >= prevBlockIdx {
			diff = ev.BlockIdx - prevBlockIdx
		} else {
			diff = prevBlockIdx - ev.BlockIdx
		}
		lbaDeltaLog2 = FloorLog2Plus1(diff)
	}
	return extractFeaturesWithDelta(ev, lbaDeltaLog2, freqSketch)
}

func extractFeaturesWithDelta(ev ioctl.MLTraceEvent, lbaDeltaLog2 int32, freqSketch int32) [ioctl.MLNumFeatures]int32 {
	var f [ioctl.MLNumFeatures]int32

	// 0: IO_BLOCKS = ceil(sectors / 32), clamped [1..256]
	ioBlks := (int32(ev.Sectors) + 31) >> 5
	if ioBlks < 1 {
		ioBlks = 1
	} else if ioBlks > 256 {
		ioBlks = 256
	}
	f[ioctl.MLFeatIOBlocks] = ioBlks

	// 1: IS_WRITE (0 or 1)
	if (ev.Flags & ioctl.MLEvtWrite) != 0 {
		f[ioctl.MLFeatIsWrite] = 1
	}

	// 2: LBA_ZONE_PCT [0..100]
	zp := int32(ev.ZonePct)
	if zp > 100 {
		zp = 100
	}
	f[ioctl.MLFeatLBAZonePct] = zp

	// 3: LBA_DELTA_LOG2 [0..31]
	if lbaDeltaLog2 < 0 {
		lbaDeltaLog2 = 0
	} else if lbaDeltaLog2 > 31 {
		lbaDeltaLog2 = 31
	}
	f[ioctl.MLFeatLBADeltaLog2] = lbaDeltaLog2

	// 4: GHOST_REUSE_LOG2 = floor(log2(reuse_ops + 1)) if seen, else 31
	if ev.DeltaOpsBucket == 0xFFFF {
		f[ioctl.MLFeatGhostReuseLog2] = 31
	} else {
		f[ioctl.MLFeatGhostReuseLog2] = FloorLog2Plus1(uint64(ev.DeltaOpsBucket))
	}

	// 5: FREQ_SKETCH [0..15]
	if freqSketch < 0 {
		freqSketch = 0
	} else if freqSketch > 15 {
		freqSketch = 15
	}
	f[ioctl.MLFeatFreqSketch] = freqSketch

	// 6: IN_BOOT_WINDOW (0 or 1)
	if (ev.Flags & ioctl.MLEvtBootWindow) != 0 {
		f[ioctl.MLFeatInBootWindow] = 1
	}

	// 7: FILL_PCT [0..100]
	fp := int32(ev.FillPct)
	if fp > 100 {
		fp = 100
	}
	f[ioctl.MLFeatFillPct] = fp

	return f
}

// Feature binning layout: lossless for 6 of 8 features, fine-grained 26-32 bins for the rest.
// Total bins across all 8 features = 32 + 2 + 26 + 32 + 32 + 16 + 2 + 26 = 168!
const (
	binsFeat0 = 32 // IOBlocks: 1..16 exact (bins 0..15), then width-16 up to 256 (bins 16..31)
	binsFeat1 = 2  // IsWrite: 0, 1
	binsFeat2 = 26 // LBAZonePct: [0..3], [4..7], ..., [96..99], [100]
	binsFeat3 = 32 // LBADeltaLog2: 0..31 exact
	binsFeat4 = 32 // GhostReuseLog2: 0..31 exact
	binsFeat5 = 16 // FreqSketch: 0..15 exact
	binsFeat6 = 2  // InBootWindow: 0, 1
	binsFeat7 = 26 // FillPct: [0..3], [4..7], ..., [96..99], [100]
	totalBins = binsFeat0 + binsFeat1 + binsFeat2 + binsFeat3 + binsFeat4 + binsFeat5 + binsFeat6 + binsFeat7
)

var (
	featBinCounts  = [ioctl.MLNumFeatures]int{binsFeat0, binsFeat1, binsFeat2, binsFeat3, binsFeat4, binsFeat5, binsFeat6, binsFeat7}
	featBinOffsets = [ioctl.MLNumFeatures]int{
		0,
		binsFeat0,
		binsFeat0 + binsFeat1,
		binsFeat0 + binsFeat1 + binsFeat2,
		binsFeat0 + binsFeat1 + binsFeat2 + binsFeat3,
		binsFeat0 + binsFeat1 + binsFeat2 + binsFeat3 + binsFeat4,
		binsFeat0 + binsFeat1 + binsFeat2 + binsFeat3 + binsFeat4 + binsFeat5,
		binsFeat0 + binsFeat1 + binsFeat2 + binsFeat3 + binsFeat4 + binsFeat5 + binsFeat6,
	}
)

func featureToBin(feat int, val int32) uint8 {
	switch feat {
	case ioctl.MLFeatIOBlocks:
		if val <= 1 {
			return 0
		}
		if val <= 16 {
			return uint8(val - 1) // 1..16 -> bins 0..15 exact
		}
		if val >= 256 {
			return 31
		}
		// 17..255 -> bins 16..30 (15 bins covering 239 values, width 16: [17..32]=16, ..., [241..255]=30)
		b := 16 + (val-17)/16
		if b > 30 {
			b = 30
		}
		return uint8(b)
	case ioctl.MLFeatIsWrite, ioctl.MLFeatInBootWindow:
		if val > 0 {
			return 1
		}
		return 0
	case ioctl.MLFeatLBAZonePct, ioctl.MLFeatFillPct:
		if val <= 0 {
			return 0
		}
		if val >= 100 {
			return 25
		}
		return uint8(val / 4)
	case ioctl.MLFeatLBADeltaLog2, ioctl.MLFeatGhostReuseLog2:
		if val <= 0 {
			return 0
		}
		if val >= 31 {
			return 31
		}
		return uint8(val)
	case ioctl.MLFeatFreqSketch:
		if val <= 0 {
			return 0
		}
		if val >= 15 {
			return 15
		}
		return uint8(val)
	default:
		return 0
	}
}

// binMaxThreshold returns the exact inclusive integer upper bound of bin b for feature feat
// so `rawVal <= threshold` matches `featureToBin(feat, rawVal) <= b` with zero discrepancy.
func binMaxThreshold(feat int, b int) int32 {
	switch feat {
	case ioctl.MLFeatIOBlocks:
		if b <= 15 {
			return int32(b + 1)
		}
		if b >= 31 {
			return 256
		}
		v := int32(16 + (b-15)*16) // bin 16 -> 32, bin 30 -> 256 (clamped 255)
		if v > 255 {
			return 255
		}
		return v
	case ioctl.MLFeatIsWrite, ioctl.MLFeatInBootWindow:
		return int32(b)
	case ioctl.MLFeatLBAZonePct, ioctl.MLFeatFillPct:
		if b >= 25 {
			return 100
		}
		return int32(b*4 + 3)
	case ioctl.MLFeatLBADeltaLog2, ioctl.MLFeatGhostReuseLog2, ioctl.MLFeatFreqSketch:
		return int32(b)
	default:
		return 0
	}
}

type histBin struct {
	g     float64
	h     float64
	count int32
}

type nodeHist [totalBins]histBin

// TrainGBDT trains a fixed-point Q10 GBDT model (up to 16 trees, depth <= 4) from a drained trace
// window using exact retroactive Belady next-reuse labels (LRB), validates holdout ROC-AUC and
// bypass quality on the quantized integer model against prevModel (if non-nil) and MinHoldoutAUC,
// and seals the resulting IC_ML_MODEL_BLOB with Castagnoli CRC32C.
func TrainGBDT(events []ioctl.MLTraceEvent, cfg GBDTConfig, prevModel *ioctl.MLModelBlob) (TrainResult, error) {
	return trainGBDTWithSketch(events, cfg, prevModel, nil)
}

// OnlineTrainer maintains a persistent TinyLFU sketch and rolling trace buffer for continuous
// low-overhead online retraining in anertia-svc.
type OnlineTrainer struct {
	cfg        GBDTConfig
	sketch     *TinyLFUSketch
	version    uint32
	current    *ioctl.MLModelBlob
	buf        []ioctl.MLTraceEvent
	maxBuf     int
	newCount   int
	gapPending bool
}

// NewOnlineTrainer creates a stateful online trainer retaining up to maxWindow events (default 16384).
func NewOnlineTrainer(cfg GBDTConfig, maxWindow int) *OnlineTrainer {
	cfg = cfg.normalized()
	if maxWindow < 4096 {
		maxWindow = 16384
	}
	if maxWindow > 32768 {
		maxWindow = 32768
	}
	return &OnlineTrainer{
		cfg:     cfg,
		sketch:  NewTinyLFUSketch(),
		version: cfg.ModelVersion,
		buf:     make([]ioctl.MLTraceEvent, 0, maxWindow),
		maxBuf:  maxWindow,
	}
}

// SetCurrentModel installs a previously persisted model as the active baseline.
func (ot *OnlineTrainer) SetCurrentModel(blob *ioctl.MLModelBlob) {
	if blob == nil {
		return
	}
	cp := *blob
	ot.current = &cp
	if cp.Version >= ot.version {
		ot.version = cp.Version + 1
	}
}

// CurrentModel returns a copy of the latest accepted model (or nil if none yet).
func (ot *OnlineTrainer) CurrentModel() *ioctl.MLModelBlob {
	if ot.current == nil {
		return nil
	}
	cp := *ot.current
	return &cp
}

// ClearCurrentModel drops the cached user-mode model baseline (e.g., after an external
// `anertia-ctl ml-toggle --reset-default` resets kernel model_version to 0).
func (ot *OnlineTrainer) ClearCurrentModel() {
	ot.current = nil
}

// A sampling boundary can land on a discarded event or at the end of a batch.
func steadyEvents(events []ioctl.MLTraceEvent, gapPending bool) ([]ioctl.MLTraceEvent, bool) {
	steady := make([]ioctl.MLTraceEvent, 0, len(events))
	for _, ev := range events {
		if ev.Flags&ioctl.MLEvtGapBefore != 0 {
			gapPending = true
		}
		if (ev.Flags & (ioctl.MLEvtEvict | ioctl.MLEvtBootWindow)) != 0 {
			continue
		}
		if (ev.Flags & (ioctl.MLEvtRead | ioctl.MLEvtWrite)) == 0 {
			continue
		}
		if gapPending {
			ev.Flags |= ioctl.MLEvtGapBefore
			gapPending = false
		}
		steady = append(steady, ev)
	}
	return steady, gapPending
}

// AppendEvents adds steady-state drained trace events to the rolling training window,
// filtering out boot-window (MLEvtBootWindow) and non-I/O records so Windows boot bursts
// never poison steady-state GBDT admission models.
func (ot *OnlineTrainer) AppendEvents(events []ioctl.MLTraceEvent) {
	steady, pending := steadyEvents(events, ot.gapPending)
	ot.gapPending = pending
	if len(steady) == 0 {
		return
	}
	ot.newCount += len(steady)
	if len(steady) >= ot.maxBuf {
		ot.buf = append(ot.buf[:0], steady[len(steady)-ot.maxBuf:]...)
		return
	}
	overflow := len(ot.buf) + len(steady) - ot.maxBuf
	if overflow > 0 {
		copy(ot.buf, ot.buf[overflow:])
		ot.buf = ot.buf[:len(ot.buf)-overflow]
	}
	ot.buf = append(ot.buf, steady...)
}

// PendingNewEvents returns the number of new trace events accumulated since the last training run.
func (ot *OnlineTrainer) PendingNewEvents() int {
	return ot.newCount
}

// BufferedEvents returns the current rolling trace window size.
func (ot *OnlineTrainer) BufferedEvents() int {
	return len(ot.buf)
}

// MaybeTrain retrains if at least minNewEvents have accumulated since the previous training attempt.
// Returns (result, ran, err).
func (ot *OnlineTrainer) MaybeTrain(minNewEvents int) (TrainResult, bool, error) {
	if minNewEvents <= 0 {
		minNewEvents = 2048
	}
	if ot.newCount < minNewEvents || len(ot.buf) < ot.cfg.MinSamples {
		return TrainResult{}, false, nil
	}
	ot.newCount = 0
	cfg := ot.cfg
	cfg.ModelVersion = ot.version
	// Use a fresh copy of the sketch so training over the rolling window starts cleanly
	// without double-counting events that remained in the sliding buffer.
	res, err := trainGBDTWithSketch(ot.buf, cfg, ot.current, nil)
	if err != nil {
		return res, true, err
	}
	if res.Accepted {
		cp := res.Blob
		ot.current = &cp
		ot.version++
	}
	return res, true, nil
}

func trainGBDTWithSketch(
	events []ioctl.MLTraceEvent,
	cfg GBDTConfig,
	prevModel *ioctl.MLModelBlob,
	externalSketch *TinyLFUSketch,
) (TrainResult, error) {
	startTime := time.Now()
	cfg = cfg.normalized()

	res := TrainResult{
		TotalEvents: len(events),
	}

	// 1. Filter to steady-state read/write I/O events (ignore evict, prefetch-fill, and boot-window bursts).
	filtered, _ := steadyEvents(events, false)
	M := len(filtered)
	if M < cfg.MinSamples+64 {
		res.RejectReason = fmt.Sprintf("insufficient I/O events (%d < %d)", M, cfg.MinSamples+64)
		res.TrainDuration = time.Since(startTime)
		return res, nil
	}

	// 2. Compute exact retroactive Belady next-reuse distance in a single O(M) reverse pass.
	nextReuse := make([]int32, M)
	lookahead := make([]int32, M)
	nextPos := make(map[uint64]int, minInt(M, 8192))
	// Sampling gaps split the timeline. Never infer short reuse from
	// two reads separated by an unknown number of omitted operations.
	segmentEnd := M
	for i := M - 1; i >= 0; i-- {
		blk := filtered[i].BlockIdx
		lookahead[i] = int32(segmentEnd - i - 1)
		if j, ok := nextPos[blk]; ok && j < segmentEnd {
			nextReuse[i] = int32(j - i)
		} else {
			nextReuse[i] = -1 // never reused within window
		}
		nextPos[blk] = i
		if filtered[i].Flags&ioctl.MLEvtGapBefore != 0 {
			segmentEnd = i
		}
	}

	// 3. Choose Belady horizon H so every labeled sample has a full H-op lookahead window,
	//    adapting H downward if a dense hot loop saturates positive rate > 95%.
	horizon := cfg.HorizonOps
	if horizon <= 0 {
		horizon = M / 4
		if horizon < 256 {
			horizon = 256
		}
		if horizon > 2048 {
			horizon = 2048
		}
	}
	if horizon >= M-cfg.MinSamples {
		horizon = M / 4
	}
	if horizon < 32 {
		horizon = 32
	}

	// A short sampled segment cannot prove that a block is cold. Label only
	// complete lookahead windows, retaining the original row for each label.
	rows := make([]int, 0, M)
	labels := make([]uint8, M)
	var L int
	var posCount int
	for {
		rows = rows[:0]
		for i := 0; i < M-horizon; i++ {
			if int(lookahead[i]) >= horizon {
				rows = append(rows, i)
			}
		}
		L = len(rows)
		if L < cfg.MinSamples {
			if cfg.HorizonOps == 0 && horizon > 64 {
				horizon /= 2
				continue
			}
			res.RejectReason = fmt.Sprintf("labeled window %d < min_samples %d", L, cfg.MinSamples)
			res.TrainDuration = time.Since(startTime)
			return res, nil
		}
		posCount = 0
		for row, i := range rows {
			labels[row] = 0
			ev := filtered[i]
			d := nextReuse[i]
			reusedForward := d > 0 && int(d) <= horizon
			// Also credit kernel-proven reuse within cache lifetime (RAM hit, partial/shadow hit,
			// or non-bypassed prior-seen DeltaOpsBucket) so large hot working sets (e.g., 64 MiB
			// System32 = 4096 blocks with reuse distance > 2048 ops) are not mislabeled as cold scans!
			provenHit := (ev.Flags & (ioctl.MLEvtHit | ioctl.MLEvtPartialHit | ioctl.MLEvtShadowHit)) != 0
			provenPriorReuse := ev.DeltaOpsBucket != 0xFFFF && (ev.Flags&ioctl.MLEvtBypass) == 0
			if reusedForward || provenHit || provenPriorReuse {
				labels[row] = 1
				posCount++
			}
		}
		posRate := float64(posCount) / float64(L)
		if cfg.HorizonOps == 0 && posRate > 0.95 && horizon > 64 {
			horizon /= 2
			continue
		}
		break
	}

	res.HorizonOps = horizon
	res.LabeledSamples = L
	posRate := float64(posCount) / float64(L)
	res.PositiveRate = posRate

	if posCount < 16 || (L-posCount) < 16 {
		res.RejectReason = fmt.Sprintf("degenerate class balance (pos=%d neg=%d out of %d)", posCount, L-posCount, L)
		res.TrainDuration = time.Since(startTime)
		return res, nil
	}

	// 4. Extract exact 8 integer features & pre-bin into flat L*8 uint8 matrix (L2-cache friendly!).
	sketch := externalSketch
	if sketch == nil {
		sketch = NewTinyLFUSketch()
	}
	rawFeats := make([][ioctl.MLNumFeatures]int32, L)
	binned := make([]uint8, L*ioctl.MLNumFeatures)
	var tracker streamTracker
	for i, row := 0, 0; row < L; i++ {
		ev := filtered[i]
		if ev.Flags&ioctl.MLEvtGapBefore != 0 {
			tracker = streamTracker{}
		}
		freq := sketch.Estimate(ev.BlockIdx)
		lbaDeltaLog2 := tracker.track(ev.BlockIdx)
		f := extractFeaturesWithDelta(ev, lbaDeltaLog2, freq)
		sketch.Increment(ev.BlockIdx)

		if i != rows[row] {
			continue
		}
		rawFeats[row] = f
		base := row * ioctl.MLNumFeatures
		row++
		for k := 0; k < ioctl.MLNumFeatures; k++ {
			binned[base+k] = featureToBin(k, f[k])
		}
	}

	// 5. Chronological 80/20 split (fallback to deterministic 4:1 stride if holdout lacks both classes).
	splitPt := (L * 4) / 5
	holdoutPos := 0
	for i := splitPt; i < L; i++ {
		if labels[i] == 1 {
			holdoutPos++
		}
	}
	holdoutNeg := (L - splitPt) - holdoutPos

	var trainIDs []int
	var holdoutIDs []int
	if holdoutPos >= 8 && holdoutNeg >= 8 {
		trainIDs = make([]int, splitPt)
		for i := 0; i < splitPt; i++ {
			trainIDs[i] = i
		}
		holdoutIDs = make([]int, L-splitPt)
		for i := splitPt; i < L; i++ {
			holdoutIDs[i-splitPt] = i
		}
	} else {
		trainIDs = make([]int, 0, (L*4)/5+1)
		holdoutIDs = make([]int, 0, L/5+1)
		for i := 0; i < L; i++ {
			if i%5 == 4 {
				holdoutIDs = append(holdoutIDs, i)
			} else {
				trainIDs = append(trainIDs, i)
			}
		}
	}

	res.TrainSamples = len(trainIDs)
	res.HoldoutSamples = len(holdoutIDs)

	// 6. Initialize Q10 base log-odds score from training positive rate.
	trainPos := 0
	for _, id := range trainIDs {
		if labels[id] == 1 {
			trainPos++
		}
	}
	trainRate := float64(trainPos) / float64(len(trainIDs))
	if trainRate < 0.02 {
		trainRate = 0.02
	} else if trainRate > 0.98 {
		trainRate = 0.98
	}
	baseFloat := math.Log(trainRate / (1.0 - trainRate))
	baseQ10 := int32(math.Round(baseFloat * float64(ioctl.MLFixedScale)))
	baseQuantFloat := float64(baseQ10) / float64(ioctl.MLFixedScale)

	var blob ioctl.MLModelBlob
	blob.Magic = ioctl.MLModelMagic
	blob.Version = cfg.ModelVersion
	blob.Flags = cfg.Flags
	blob.BaseScore = baseQ10
	blob.EvictK = cfg.EvictK

	// Seed ensemble with 2 compact structural prior trees (depth <= 4) so unseen regimes
	// (cold >=32 KiB sequential scans, free RAM fill<85%, boot window, writes, freq>=2) retain
	// strong scan resistance & hot-set safety even when trained on a scan-free desktop window.
	// Data-driven trees boost directly on the exact Q10 residuals of this prior!
	priorTrees := [2]ioctl.MLTree{
		buildScanFreqPriorTree(),
		buildWriteBootPriorTree(),
	}
	blob.Trees[0] = priorTrees[0]
	blob.Trees[1] = priorTrees[1]
	activeTrees := uint32(2)

	scaleF := float64(ioctl.MLFixedScale)
	F := make([]float64, L)
	grads := make([]float64, L)
	hess := make([]float64, L)
	for _, id := range trainIDs {
		priorQ10 := evalMLTree(&blob.Trees[0], rawFeats[id]) + evalMLTree(&blob.Trees[1], rawFeats[id])
		F[id] = baseQuantFloat + float64(priorQ10)/scaleF
	}

	// Reusable scratch buffers for zero-GC tree building.
	workIdx := make([]int, len(trainIDs))
	var histPool [ioctl.MLMaxNodesPerTree]nodeHist

	maxDataTrees := cfg.NumTrees
	if int(activeTrees)+maxDataTrees > ioctl.MLMaxTrees {
		maxDataTrees = ioctl.MLMaxTrees - int(activeTrees)
	}
	for t := 0; t < maxDataTrees; t++ {
		// Compute logistic gradients & hessians on training samples.
		for _, id := range trainIDs {
			p := 1.0 / (1.0 + math.Exp(-F[id]))
			grads[id] = p - float64(labels[id])
			h := p * (1.0 - p)
			if h < 1e-6 {
				h = 1e-6
			}
			hess[id] = h
		}
		copy(workIdx, trainIDs)

		tree, madeSplit := buildHistogramTree(
			workIdx,
			binned,
			grads,
			hess,
			F,
			cfg,
			&histPool,
		)
		blob.Trees[activeTrees] = tree
		activeTrees++
		if !madeSplit && activeTrees >= 3 {
			break
		}
	}
	blob.TreeCount = activeTrees

	// 7. Evaluate quantized integer model on holdout set via exact ScoreMLModel!
	holdoutScores := make([]int32, len(holdoutIDs))
	holdoutLabels := make([]uint8, len(holdoutIDs))
	for i, id := range holdoutIDs {
		holdoutScores[i] = ioctl.ScoreMLModel(&blob, rawFeats[id])
		holdoutLabels[i] = labels[id]
	}

	holdoutAUC := computeROCAUC(holdoutScores, holdoutLabels)
	res.HoldoutAUC = holdoutAUC

	// Calibrate conservative Q10 admission threshold on holdout set.
	admitThr, trueBypassPct, falseBypassPct := calibrateAdmitThreshold(holdoutScores, holdoutLabels)
	blob.AdmitThreshold = admitThr
	res.HoldoutTrueBypassPct = trueBypassPct
	res.HoldoutFalseBypassPct = falseBypassPct

	// Seal CRC32C and validate full ABI integrity.
	ioctl.SealMLModelBlob(&blob)
	if err := ioctl.ValidateMLModelBlob(&blob); err != nil {
		return res, fmt.Errorf("trained model failed self-validation: %w", err)
	}
	res.Blob = blob

	// 8. Holdout validation gate against baseline (never let a stale sub-0.50 model lower the bar!).
	baselineAUC := 0.50
	if prevModel != nil && ioctl.ValidateMLModelBlob(prevModel) == nil {
		prevScores := make([]int32, len(holdoutIDs))
		for i, id := range holdoutIDs {
			prevScores[i] = ioctl.ScoreMLModel(prevModel, rawFeats[id])
		}
		baselineAUC = computeROCAUC(prevScores, holdoutLabels)
	}
	res.BaselineAUC = baselineAUC
	res.TrainDuration = time.Since(startTime)

	effectiveMinAUC := cfg.MinHoldoutAUC
	if effectiveMinAUC < hardMinHoldoutAUC {
		effectiveMinAUC = hardMinHoldoutAUC
	}
	if holdoutAUC < effectiveMinAUC {
		res.Accepted = false
		res.RejectReason = fmt.Sprintf("holdout AUC %.4f < min %.4f", holdoutAUC, effectiveMinAUC)
		return res, nil
	}
	effectiveBaseline := baselineAUC
	if effectiveBaseline < 0.50 {
		effectiveBaseline = 0.50
	}
	if prevModel != nil && holdoutAUC+0.01 < effectiveBaseline {
		res.Accepted = false
		res.RejectReason = fmt.Sprintf("holdout AUC %.4f regressed vs baseline %.4f", holdoutAUC, effectiveBaseline)
		return res, nil
	}

	res.Accepted = true
	return res, nil
}

// buildScanFreqPriorTree builds a depth-4 structural prior tree anchoring:
//   - fill_pct <= 84 -> +4096 (admit while RAM has free headroom, defense-in-depth with kernel guard)
//   - freq_sketch >= 2 -> +512, freq_sketch == 1 -> +128 (protect warm/hot blocks)
//   - freq == 0 & fill >= 85 & io_blocks >= 2 & lba_delta_log2 <= 2 -> -2048 (bypass cold seq scans)
//   - freq == 0 & fill >= 85 & io_blocks == 1 & random (delta > 1) -> 0 (neutral on random OS reads)
func buildScanFreqPriorTree() ioctl.MLTree {
	var tr ioctl.MLTree
	tr.NodeCount = 13
	tr.Nodes[0] = ioctl.MLNode{ThresholdOrLeaf: 0, FeatureIdx: ioctl.MLFeatFreqSketch, LeftChild: 1, RightChild: 2}
	tr.Nodes[1] = ioctl.MLNode{ThresholdOrLeaf: 84, FeatureIdx: ioctl.MLFeatFillPct, LeftChild: 3, RightChild: 4}
	tr.Nodes[2] = ioctl.MLNode{ThresholdOrLeaf: 1, FeatureIdx: ioctl.MLFeatFreqSketch, LeftChild: 5, RightChild: 6}
	tr.Nodes[3] = ioctl.MLNode{ThresholdOrLeaf: 4096, FeatureIdx: ioctl.MLNodeLeaf}
	tr.Nodes[4] = ioctl.MLNode{ThresholdOrLeaf: 1, FeatureIdx: ioctl.MLFeatIOBlocks, LeftChild: 7, RightChild: 8}
	tr.Nodes[5] = ioctl.MLNode{ThresholdOrLeaf: 128, FeatureIdx: ioctl.MLNodeLeaf}
	tr.Nodes[6] = ioctl.MLNode{ThresholdOrLeaf: 512, FeatureIdx: ioctl.MLNodeLeaf}
	tr.Nodes[7] = ioctl.MLNode{ThresholdOrLeaf: 1, FeatureIdx: ioctl.MLFeatLBADeltaLog2, LeftChild: 9, RightChild: 10}
	tr.Nodes[8] = ioctl.MLNode{ThresholdOrLeaf: 2, FeatureIdx: ioctl.MLFeatLBADeltaLog2, LeftChild: 11, RightChild: 12}
	tr.Nodes[9] = ioctl.MLNode{ThresholdOrLeaf: -1024, FeatureIdx: ioctl.MLNodeLeaf}
	tr.Nodes[10] = ioctl.MLNode{ThresholdOrLeaf: 0, FeatureIdx: ioctl.MLNodeLeaf}
	tr.Nodes[11] = ioctl.MLNode{ThresholdOrLeaf: -2048, FeatureIdx: ioctl.MLNodeLeaf}
	tr.Nodes[12] = ioctl.MLNode{ThresholdOrLeaf: -1024, FeatureIdx: ioctl.MLNodeLeaf}
	return tr
}

// buildWriteBootPriorTree builds a depth-2 safety prior protecting writes (+512) and boot reads (+3072).
func buildWriteBootPriorTree() ioctl.MLTree {
	var tr ioctl.MLTree
	tr.NodeCount = 5
	tr.Nodes[0] = ioctl.MLNode{ThresholdOrLeaf: 0, FeatureIdx: ioctl.MLFeatIsWrite, LeftChild: 1, RightChild: 2}
	tr.Nodes[1] = ioctl.MLNode{ThresholdOrLeaf: 0, FeatureIdx: ioctl.MLFeatInBootWindow, LeftChild: 3, RightChild: 4}
	tr.Nodes[2] = ioctl.MLNode{ThresholdOrLeaf: 512, FeatureIdx: ioctl.MLNodeLeaf}
	tr.Nodes[3] = ioctl.MLNode{ThresholdOrLeaf: 0, FeatureIdx: ioctl.MLNodeLeaf}
	tr.Nodes[4] = ioctl.MLNode{ThresholdOrLeaf: 3072, FeatureIdx: ioctl.MLNodeLeaf}
	return tr
}

func evalMLTree(tr *ioctl.MLTree, feats [ioctl.MLNumFeatures]int32) int32 {
	idx := uint32(0)
	for step := 0; step <= ioctl.MLMaxTreeDepth; step++ {
		if idx >= tr.NodeCount || idx >= ioctl.MLMaxNodesPerTree {
			break
		}
		nd := &tr.Nodes[idx]
		if nd.FeatureIdx == ioctl.MLNodeLeaf {
			return nd.ThresholdOrLeaf
		}
		if nd.FeatureIdx >= ioctl.MLNumFeatures {
			break
		}
		if feats[nd.FeatureIdx] <= nd.ThresholdOrLeaf {
			idx = uint32(nd.LeftChild)
		} else {
			idx = uint32(nd.RightChild)
		}
	}
	return 0
}

func quantizeLeafQ10(sumG, sumH, lr, l2 float64) int32 {
	leafFloat := -lr * sumG / (sumH + l2)
	if math.IsNaN(leafFloat) || math.IsInf(leafFloat, 0) {
		return 0
	}
	if leafFloat > 4.0 {
		leafFloat = 4.0
	} else if leafFloat < -4.0 {
		leafFloat = -4.0
	}
	return int32(math.Round(leafFloat * float64(ioctl.MLFixedScale)))
}

type buildNodeTask struct {
	nodeIdx int
	depth   int
	start   int
	end     int
	sumG    float64
	sumH    float64
}

func buildHistogramTree(
	sampleIdx []int,
	binned []uint8,
	grads []float64,
	hess []float64,
	F []float64,
	cfg GBDTConfig,
	histPool *[ioctl.MLMaxNodesPerTree]nodeHist,
) (ioctl.MLTree, bool) {
	var tree ioctl.MLTree
	tree.NodeCount = 1

	rootG := 0.0
	rootH := 0.0
	for _, id := range sampleIdx {
		rootG += grads[id]
		rootH += hess[id]
	}

	buildNodeHistogram(sampleIdx, binned, grads, hess, &histPool[0])

	queue := make([]buildNodeTask, 0, ioctl.MLMaxNodesPerTree)
	queue = append(queue, buildNodeTask{
		nodeIdx: 0,
		depth:   0,
		start:   0,
		end:     len(sampleIdx),
		sumG:    rootG,
		sumH:    rootH,
	})

	madeSplit := false
	scaleF := float64(ioctl.MLFixedScale)

	for head := 0; head < len(queue); head++ {
		task := queue[head]
		nCount := task.end - task.start

		canSplit := task.depth < cfg.MaxDepth &&
			nCount >= 2*cfg.MinChildSamples &&
			int(tree.NodeCount)+2 <= ioctl.MLMaxNodesPerTree

		bestGain := 0.0
		bestFeat := -1
		bestBin := -1
		var bestLeftG, bestLeftH float64

		if canSplit {
			parentHist := &histPool[task.nodeIdx]
			parentScore := (task.sumG * task.sumG) / (task.sumH + cfg.L2Lambda)

			for feat := 0; feat < ioctl.MLNumFeatures; feat++ {
				off := featBinOffsets[feat]
				nb := featBinCounts[feat]
				leftG := 0.0
				leftH := 0.0
				var leftC int32
				for b := 0; b < nb-1; b++ {
					bin := parentHist[off+b]
					leftG += bin.g
					leftH += bin.h
					leftC += bin.count
					rightC := int32(nCount) - leftC
					if int(leftC) < cfg.MinChildSamples || int(rightC) < cfg.MinChildSamples {
						continue
					}
					rightH := task.sumH - leftH
					if leftH < cfg.MinChildWeight || rightH < cfg.MinChildWeight {
						continue
					}
					rightG := task.sumG - leftG
					gain := 0.5*((leftG*leftG)/(leftH+cfg.L2Lambda)+(rightG*rightG)/(rightH+cfg.L2Lambda)-parentScore) - cfg.MinSplitGain
					if gain > bestGain {
						bestGain = gain
						bestFeat = feat
						bestBin = b
						bestLeftG = leftG
						bestLeftH = leftH
					}
				}
			}
		}

		if bestFeat < 0 {
			// Leaf node: compute regularized Newton step and quantize to Q10.
			leafQ10 := quantizeLeafQ10(task.sumG, task.sumH, cfg.LearningRate, cfg.L2Lambda)
			tree.Nodes[task.nodeIdx] = ioctl.MLNode{
				ThresholdOrLeaf: leafQ10,
				FeatureIdx:      ioctl.MLNodeLeaf,
			}
			quantDelta := float64(leafQ10) / scaleF
			for i := task.start; i < task.end; i++ {
				F[sampleIdx[i]] += quantDelta
			}
			continue
		}

		madeSplit = true
		// Partition sampleIdx[task.start:task.end] in-place on binned[id*8 + bestFeat] <= bestBin.
		mid := partitionSamples(sampleIdx[task.start:task.end], binned, bestFeat, uint8(bestBin)) + task.start
		if mid <= task.start || mid >= task.end {
			// Defensive guard against degenerate partition -> emit clamped Q10 leaf.
			leafQ10 := quantizeLeafQ10(task.sumG, task.sumH, cfg.LearningRate, cfg.L2Lambda)
			tree.Nodes[task.nodeIdx] = ioctl.MLNode{
				ThresholdOrLeaf: leafQ10,
				FeatureIdx:      ioctl.MLNodeLeaf,
			}
			quantDelta := float64(leafQ10) / scaleF
			for i := task.start; i < task.end; i++ {
				F[sampleIdx[i]] += quantDelta
			}
			continue
		}

		leftIdx := int(tree.NodeCount)
		rightIdx := leftIdx + 1
		tree.NodeCount += 2

		tree.Nodes[task.nodeIdx] = ioctl.MLNode{
			ThresholdOrLeaf: binMaxThreshold(bestFeat, bestBin),
			FeatureIdx:      uint8(bestFeat),
			LeftChild:       uint8(leftIdx),
			RightChild:      uint8(rightIdx),
		}

		// Histogram subtraction: only build histogram for the smaller child if children can still split.
		if task.depth+1 < cfg.MaxDepth {
			leftLen := mid - task.start
			rightLen := task.end - mid
			if leftLen <= rightLen {
				buildNodeHistogram(sampleIdx[task.start:mid], binned, grads, hess, &histPool[leftIdx])
				subtractHistogram(&histPool[task.nodeIdx], &histPool[leftIdx], &histPool[rightIdx])
			} else {
				buildNodeHistogram(sampleIdx[mid:task.end], binned, grads, hess, &histPool[rightIdx])
				subtractHistogram(&histPool[task.nodeIdx], &histPool[rightIdx], &histPool[leftIdx])
			}
		}

		rightG := task.sumG - bestLeftG
		rightH := task.sumH - bestLeftH
		queue = append(queue,
			buildNodeTask{
				nodeIdx: leftIdx,
				depth:   task.depth + 1,
				start:   task.start,
				end:     mid,
				sumG:    bestLeftG,
				sumH:    bestLeftH,
			},
			buildNodeTask{
				nodeIdx: rightIdx,
				depth:   task.depth + 1,
				start:   mid,
				end:     task.end,
				sumG:    rightG,
				sumH:    rightH,
			},
		)
	}

	return tree, madeSplit
}

func buildNodeHistogram(indices []int, binned []uint8, grads, hess []float64, out *nodeHist) {
	*out = nodeHist{}
	for _, id := range indices {
		g := grads[id]
		h := hess[id]
		base := id * ioctl.MLNumFeatures
		// Unrolled across all 8 features for maximum pure-Go throughput
		b0 := featBinOffsets[0] + int(binned[base+0])
		out[b0].g += g
		out[b0].h += h
		out[b0].count++

		b1 := featBinOffsets[1] + int(binned[base+1])
		out[b1].g += g
		out[b1].h += h
		out[b1].count++

		b2 := featBinOffsets[2] + int(binned[base+2])
		out[b2].g += g
		out[b2].h += h
		out[b2].count++

		b3 := featBinOffsets[3] + int(binned[base+3])
		out[b3].g += g
		out[b3].h += h
		out[b3].count++

		b4 := featBinOffsets[4] + int(binned[base+4])
		out[b4].g += g
		out[b4].h += h
		out[b4].count++

		b5 := featBinOffsets[5] + int(binned[base+5])
		out[b5].g += g
		out[b5].h += h
		out[b5].count++

		b6 := featBinOffsets[6] + int(binned[base+6])
		out[b6].g += g
		out[b6].h += h
		out[b6].count++

		b7 := featBinOffsets[7] + int(binned[base+7])
		out[b7].g += g
		out[b7].h += h
		out[b7].count++
	}
}

func subtractHistogram(parent, child, other *nodeHist) {
	for i := 0; i < totalBins; i++ {
		other[i].g = parent[i].g - child[i].g
		other[i].h = parent[i].h - child[i].h
		other[i].count = parent[i].count - child[i].count
	}
}

func partitionSamples(indices []int, binned []uint8, feat int, maxBin uint8) int {
	lo := 0
	hi := len(indices) - 1
	for lo <= hi {
		for lo <= hi && binned[indices[lo]*ioctl.MLNumFeatures+feat] <= maxBin {
			lo++
		}
		for lo <= hi && binned[indices[hi]*ioctl.MLNumFeatures+feat] > maxBin {
			hi--
		}
		if lo < hi {
			indices[lo], indices[hi] = indices[hi], indices[lo]
			lo++
			hi--
		}
	}
	return lo
}

// computeROCAUC computes exact tie-aware ROC-AUC for integer scores and binary labels {0, 1}.
func computeROCAUC(scores []int32, labels []uint8) float64 {
	n := len(scores)
	if n == 0 || len(labels) != n {
		return 0.5
	}
	type pair struct {
		score int32
		label uint8
	}
	pairs := make([]pair, n)
	totalPos := 0
	for i := 0; i < n; i++ {
		pairs[i] = pair{score: scores[i], label: labels[i]}
		if labels[i] != 0 {
			totalPos++
		}
	}
	totalNeg := n - totalPos
	if totalPos == 0 || totalNeg == 0 {
		return 0.5
	}
	sort.Slice(pairs, func(i, j int) bool {
		return pairs[i].score > pairs[j].score
	})

	var aucNum float64
	tpBefore := 0
	for i := 0; i < n; {
		j := i + 1
		for j < n && pairs[j].score == pairs[i].score {
			j++
		}
		tpGroup := 0
		fpGroup := 0
		for k := i; k < j; k++ {
			if pairs[k].label != 0 {
				tpGroup++
			} else {
				fpGroup++
			}
		}
		if fpGroup > 0 {
			aucNum += float64(fpGroup) * (float64(tpBefore) + 0.5*float64(tpGroup))
		}
		tpBefore += tpGroup
		i = j
	}
	return aucNum / (float64(totalPos) * float64(totalNeg))
}

// calibrateAdmitThreshold picks a conservative max-margin Q10 admission cutoff on the holdout set:
// maximizes (trueBypass - 6.0*falseBypass) while strictly enforcing holdout false-bypass rate <= 3%
// and never bypassing blocks with P(reuse) > 50% (score > 0). Among thresholds achieving >= 99.5%
// of optimal utility, it selects the midpoint of the optimal plateau for maximum generalization margin.
func calibrateAdmitThreshold(scores []int32, labels []uint8) (thr int32, trueBypassPct float64, falseBypassPct float64) {
	const defaultConservativeThr = int32(-512) // P(reuse) ~= 0.377
	if len(scores) == 0 {
		return defaultConservativeThr, 0, 0
	}
	totalPos := 0
	totalNeg := 0
	minS := scores[0]
	maxS := scores[0]
	for i, s := range scores {
		if labels[i] != 0 {
			totalPos++
		} else {
			totalNeg++
		}
		if s < minS {
			minS = s
		}
		if s > maxS {
			maxS = s
		}
	}
	clampI32 := func(v int64) int32 {
		if v < math.MinInt32 {
			return math.MinInt32
		}
		if v > math.MaxInt32 {
			return math.MaxInt32
		}
		return int32(v)
	}

	if totalPos == 0 || totalNeg == 0 {
		return clampI32(int64(minS) - 64), 0, 0
	}

	evalAt := func(cand int32) (tbRate, fbRate, util float64) {
		tb := 0
		fb := 0
		for i, s := range scores {
			if s < cand {
				if labels[i] == 0 {
					tb++
				} else {
					fb++
				}
			}
		}
		tbRate = float64(tb) / float64(totalNeg)
		fbRate = float64(fb) / float64(totalPos)
		util = float64(tb) - falseBypassUtilityPenalty*float64(fb)
		return tbRate, fbRate, util
	}

	if minS >= 0 {
		// All observed holdout blocks had positive log-odds (e.g., scan-free warm desktop window).
		// Anchor cutoff at coldScanFallbackFloorQ10 (-1536) so unseen -2048 cold sequential scans
		// are still reliably bypassed with 0% false bypass on observed warm traffic!
		tbR, fbR, _ := evalAt(coldScanFallbackFloorQ10)
		return coldScanFallbackFloorQ10, tbR, fbR
	}

	minS64 := int64(minS)
	upper64 := int64(maxS)
	if upper64 > 0 {
		upper64 = 0
	}
	step64 := (upper64 - minS64) / 64
	if step64 < 16 {
		step64 = 16
	}

	type candEval struct {
		thr    int32
		util   float64
		tbRate float64
		fbRate float64
	}
	var evals []candEval
	bestUtil := 0.0

	for cand64 := minS64; cand64 <= upper64; cand64 += step64 {
		cand := clampI32(cand64)
		tbRate, fbRate, util := evalAt(cand)
		if fbRate > maxHoldoutFalseBypassRate {
			continue
		}
		if util > 0 {
			evals = append(evals, candEval{thr: cand, util: util, tbRate: tbRate, fbRate: fbRate})
			if util > bestUtil {
				bestUtil = util
			}
		}
	}

	if len(evals) == 0 || bestUtil <= 0 {
		// Fallback: admit observed traffic safely, while anchoring at -1536 if that incurs <= 3% false bypass
		// so unseen -2048 cold sequential scans are still rejected cleanly.
		fallback := clampI32(minS64 - 64)
		if fallback < coldScanFallbackFloorQ10 {
			tbR, fbR, _ := evalAt(coldScanFallbackFloorQ10)
			if fbR <= maxHoldoutFalseBypassRate {
				return coldScanFallbackFloorQ10, tbR, fbR
			}
		}
		return fallback, 0, 0
	}

	// Select the midpoint of the optimal utility plateau (>= 99.5% of bestUtil) for max margin.
	plateauCut := bestUtil * 0.995
	firstIdx := -1
	lastIdx := -1
	for i, e := range evals {
		if e.util >= plateauCut {
			if firstIdx < 0 {
				firstIdx = i
			}
			lastIdx = i
		}
	}
	midIdx := (firstIdx + lastIdx) / 2
	chosen := evals[midIdx]
	return chosen.thr, chosen.tbRate, chosen.fbRate
}

// ValidateBlobConsistency sanity-checks that a model blob passes structural + CRC32C verification.
func ValidateBlobConsistency(blob *ioctl.MLModelBlob) error {
	if blob == nil {
		return errors.New("nil model blob")
	}
	return ioctl.ValidateMLModelBlob(blob)
}
