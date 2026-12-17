package ml

import (
	"log"
	"os"
	"sync"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

// DriverClient abstracts the kernel ML IOCTL calls implemented by *ioctl.Client.
type DriverClient interface {
	GetMLStats(volumeID uint32) (ioctl.MLStats, error)
	ReadMLTrace(volumeID uint32, maxEntries uint32) (ioctl.MLTraceResponseHeader, []ioctl.MLTraceEvent, error)
	SetMLModel(req ioctl.MLSetModelRequest) error
	PrefetchBlocks(volumeID uint32, blocks []uint64) error
}

// ControllerConfig controls the background ML control-plane loop in anertia-svc.
type ControllerConfig struct {
	VolumeID         uint32
	StorePath        string
	BootQuietDelay   time.Duration // Default 30s: zero impact during first 30s of boot
	IdleDrainPeriod  time.Duration // Default 500ms when idle
	BurstDrainPeriod time.Duration // Default 100ms while active I/O trace events are arriving
	DisabledPeriod   time.Duration // Default 1s polling interval while ml_enabled==0
	RetrainInterval  time.Duration // Default 60s minimum interval between GBDT retrains
	MinRetrainEvents int           // Default 2048 new trace events required before retraining
	TraceWindowSize  int           // Default 16384 rolling events kept for LRB training
	MaxDrainBatch    uint32        // Default 4096 (MLTraceRingCapacity)
	Markov           MarkovConfig
	GBDT             GBDTConfig
	Logger           func(format string, args ...any)
}

// DefaultControllerConfig returns production defaults for anertia-svc.
func DefaultControllerConfig(volumeID uint32, storePath string) ControllerConfig {
	return ControllerConfig{
		VolumeID:         volumeID,
		StorePath:        storePath,
		BootQuietDelay:   30 * time.Second,
		IdleDrainPeriod:  500 * time.Millisecond,
		BurstDrainPeriod: 100 * time.Millisecond,
		DisabledPeriod:   1 * time.Second,
		RetrainInterval:  60 * time.Second,
		MinRetrainEvents: 2048,
		TraceWindowSize:  16384,
		MaxDrainBatch:    ioctl.MLTraceRingCapacity,
		Markov:           DefaultMarkovConfig(),
		GBDT:             DefaultGBDTConfig(),
		Logger:           log.Printf,
	}
}

func (c ControllerConfig) normalized() ControllerConfig {
	def := DefaultControllerConfig(c.VolumeID, c.StorePath)
	if c.BootQuietDelay < 0 {
		c.BootQuietDelay = def.BootQuietDelay
	}
	if c.IdleDrainPeriod <= 0 {
		c.IdleDrainPeriod = def.IdleDrainPeriod
	}
	if c.BurstDrainPeriod <= 0 {
		c.BurstDrainPeriod = def.BurstDrainPeriod
	}
	if c.BurstDrainPeriod > c.IdleDrainPeriod {
		c.BurstDrainPeriod = c.IdleDrainPeriod
	}
	if c.DisabledPeriod <= 0 {
		c.DisabledPeriod = def.DisabledPeriod
	}
	if c.RetrainInterval <= 0 {
		c.RetrainInterval = def.RetrainInterval
	}
	if c.MinRetrainEvents <= 0 {
		c.MinRetrainEvents = def.MinRetrainEvents
	}
	if c.TraceWindowSize <= 0 {
		c.TraceWindowSize = def.TraceWindowSize
	}
	if c.MaxDrainBatch == 0 || c.MaxDrainBatch > ioctl.MLTraceRingCapacity {
		c.MaxDrainBatch = def.MaxDrainBatch
	}
	if c.Logger == nil {
		c.Logger = func(string, ...any) {}
	}
	c.Markov = c.Markov.normalized()
	c.GBDT = c.GBDT.normalized()
	return c
}

// Controller orchestrates the pure-Go user-mode ML control plane:
//   - Zero activity during the first BootQuietDelay (30s) of boot
//   - Respects live kernel ml_enabled toggle cleanly (0 side effects during Pure ARC A/B runs)
//   - Drains IC_ML_TRACE_EVENT ring, feeds Markov prefetcher, issues coalesced elevator-sorted PrefetchBlocks
//   - Retrains fixed-point Q10 GBDT via LRB every RetrainInterval (60s) when >= 2048 new events arrive
//   - Persists/reloads learned GBDT + Markov state atomically to ml_model.bin
type Controller struct {
	client DriverClient
	cfg    ControllerConfig

	mu                 sync.Mutex
	markov             *MarkovPrefetcher
	trainer            *OnlineTrainer
	loaded             bool
	lastTrainAt        time.Time
	lastStatsCheck     time.Time
	mlEnabledCache     bool
	hasStatsCache      bool
	kernelModelVersion uint32
	emptyBursts        int
	dirtyState         bool
	lastDropped        uint64
	traceGap           bool

	// The trainer may have a newly accepted model whose IOCTL failed.
	// Only checkpoint the last published model, or one loaded from disk.
	publishedModel *ioctl.MLModelBlob
	saveMu         sync.Mutex
	saveDone       chan struct{}
	saveRequested  bool
}

// NewController constructs a new ML Controller for a single active HDD volume.
func NewController(client DriverClient, cfg ControllerConfig) *Controller {
	cfg = cfg.normalized()
	return &Controller{
		client:  client,
		cfg:     cfg,
		markov:  NewMarkovPrefetcher(cfg.Markov),
		trainer: NewOnlineTrainer(cfg.GBDT, cfg.TraceWindowSize),
	}
}

// Run executes the background ML control-plane loop until stopCh is closed.
// Intended to run in a dedicated low-priority goroutine in anertia-svc.
func (c *Controller) Run(stopCh <-chan struct{}) {
	if c.client == nil {
		return
	}

	// Zero impact during the first 30s of boot so Windows boot & HotPack remain contention-free.
	if c.cfg.BootQuietDelay > 0 {
		timer := time.NewTimer(c.cfg.BootQuietDelay)
		select {
		case <-stopCh:
			timer.Stop()
			return
		case <-timer.C:
		}
	}

	defer c.waitForCheckpoint()
	c.loadPersistedState()

	nextWait := c.cfg.IdleDrainPeriod
	timer := time.NewTimer(nextWait)
	defer timer.Stop()

	for {
		select {
		case <-stopCh:
			return
		case <-timer.C:
			nextWait = c.Step(time.Now())
			timer.Reset(nextWait)
		}
	}
}

// Step performs one drain + Markov prefetch + optional GBDT retrain cycle and returns the
// recommended delay before the next cycle. Exported for deterministic unit tests.
func (c *Controller) Step(now time.Time) time.Duration {
	if c.client == nil {
		return c.cfg.IdleDrainPeriod
	}
	reenabled := false
	maxDrain := c.cfg.MaxDrainBatch

	// Check kernel ml_enabled state periodically (every 1s or whenever previously disabled)
	// so `anertia-ctl ml-toggle --disable` immediately silences Markov prefetching & model pushes
	// and `--reset-default` clears the persisted user-mode GBDT baseline!
	if !c.hasStatsCache || !c.mlEnabledCache || now.Sub(c.lastStatsCheck) >= time.Second {
		prevKnown := c.hasStatsCache
		prevEnabled := c.mlEnabledCache
		st, err := c.client.GetMLStats(c.cfg.VolumeID)
		if err != nil {
			// Driver might not support ML IOCTLs yet or volume detached; back off gently.
			return c.cfg.DisabledPeriod
		}
		c.mlEnabledCache = st.MLEnabled != 0
		c.hasStatsCache = true
		c.lastStatsCheck = now

		if st.ModelVersion == 0 {
			if c.kernelModelVersion > 0 {
				// Kernel model version transitioned from >0 to 0 -> external `--reset-default`.
				c.kernelModelVersion = 0
				c.mu.Lock()
				if c.trainer.CurrentModel() != nil {
					c.trainer.ClearCurrentModel()
					c.publishLocked(nil)
					c.cfg.Logger("Detected kernel ML model reset-default (vol #%d); cleared persisted GBDT baseline", c.cfg.VolumeID)
				}
				c.mu.Unlock()
			}
		} else {
			c.kernelModelVersion = st.ModelVersion
		}

		if prevKnown && !prevEnabled && c.mlEnabledCache {
			// New kernels flush on toggle and mark the first fresh event.
			// Drain the entire ring once for compatibility with older kernels.
			reenabled = true
			maxDrain = ioctl.MLTraceRingCapacity
			c.markov.ResetTransientState()
			c.traceGap = true
		}
	}

	if !c.mlEnabledCache {
		// Pure ARC A/B mode: do NOT issue prefetches or push models.
		return c.cfg.DisabledPeriod
	}

	// Retry/sync any persisted or newly trained GBDT model not yet active in kernel.
	c.syncPendingModelToKernel()

	hdr, events, err := c.client.ReadMLTrace(c.cfg.VolumeID, maxDrain)
	if err != nil {
		c.traceGap = true
		return c.cfg.IdleDrainPeriod
	}
	// FIFO overwrite removes a prefix of the next batch. Keep this
	// discontinuity pending across empty reads and driver restarts.
	if hdr.DroppedTotal != c.lastDropped {
		c.traceGap = true
		c.lastDropped = hdr.DroppedTotal
	}
	if reenabled && (len(events) == 0 || events[0].Flags&ioctl.MLEvtGapBefore == 0) {
		// Unmarked events may have accumulated during an old driver's disabled period.
		return c.cfg.BurstDrainPeriod
	}
	if len(events) > 0 && c.traceGap {
		events[0].Flags |= ioctl.MLEvtGapBefore
		c.traceGap = false
	}

	if len(events) > 0 {
		c.emptyBursts = 0
		c.mu.Lock()
		preds := c.markov.ObserveTraceEvents(events, now)
		c.trainer.AppendEvents(events)
		c.dirtyState = true
		c.mu.Unlock()

		if len(preds) > 0 {
			if perr := c.client.PrefetchBlocks(c.cfg.VolumeID, preds); perr != nil {
				c.cfg.Logger("ML Markov prefetch note (vol #%d, %d blks): %v", c.cfg.VolumeID, len(preds), perr)
			}
		}
	} else {
		c.emptyBursts++
	}

	// Retrain & hot-push GBDT every RetrainInterval (60s) once >= MinRetrainEvents (2048) arrived.
	if c.lastTrainAt.IsZero() || now.Sub(c.lastTrainAt) >= c.cfg.RetrainInterval {
		c.maybeRetrainAndPush(now)
	}

	if len(events) > 0 || c.emptyBursts < 2 {
		return c.cfg.BurstDrainPeriod
	}
	return c.cfg.IdleDrainPeriod
}

func (c *Controller) syncPendingModelToKernel() {
	c.mu.Lock()
	m := c.trainer.CurrentModel()
	c.mu.Unlock()
	if m == nil || c.kernelModelVersion >= m.Version {
		return
	}
	req := ioctl.MLSetModelRequest{
		VolumeID: c.cfg.VolumeID,
		SetMask:  ioctl.MLSetModel, // never override user's ml_enabled toggle
		Model:    *m,
	}
	if err := c.client.SetMLModel(req); err != nil {
		c.cfg.Logger("ML GBDT sync push note (vol #%d, v%d): %v", c.cfg.VolumeID, m.Version, err)
		return
	}
	c.kernelModelVersion = m.Version
	c.mu.Lock()
	c.publishLocked(m)
	c.mu.Unlock()
	c.cfg.Logger("Synced persisted/pending GBDT v%d to kernel (vol #%d)", m.Version, c.cfg.VolumeID)
}

func (c *Controller) loadPersistedState() {
	if c.cfg.StorePath == "" {
		return
	}
	c.mu.Lock()
	if c.loaded {
		c.mu.Unlock()
		return
	}
	c.loaded = true
	model, meta, err := LoadState(c.cfg.StorePath, c.markov)
	if err != nil {
		c.mu.Unlock()
		if !os.IsNotExist(err) {
			c.cfg.Logger("ML persisted state load note (%s): %v", c.cfg.StorePath, err)
		}
		return
	}
	if model != nil {
		c.trainer.SetCurrentModel(model)
		c.publishedModel = model
	}
	c.mu.Unlock()

	st, serr := c.client.GetMLStats(c.cfg.VolumeID)
	if serr == nil {
		c.mlEnabledCache = st.MLEnabled != 0
		c.hasStatsCache = true
		c.lastStatsCheck = time.Now()
		c.kernelModelVersion = st.ModelVersion
	}

	if model != nil && c.mlEnabledCache {
		req := ioctl.MLSetModelRequest{
			VolumeID: c.cfg.VolumeID,
			SetMask:  ioctl.MLSetModel, // never override user's ml_enabled toggle
			Model:    *model,
		}
		if err := c.client.SetMLModel(req); err != nil {
			c.cfg.Logger("ML persisted GBDT push note (vol #%d): %v", c.cfg.VolumeID, err)
		} else {
			c.kernelModelVersion = model.Version
			c.cfg.Logger("Loaded persisted ML state (%s): GBDT v%d active, Markov=%dB",
				c.cfg.StorePath, model.Version, meta.MarkovByteLen)
		}
	} else if meta.HasMarkov {
		c.cfg.Logger("Loaded persisted Markov app-launch graph (%s, %dB)", c.cfg.StorePath, meta.MarkovByteLen)
	}
}

func (c *Controller) maybeRetrainAndPush(now time.Time) {
	c.mu.Lock()
	if c.trainer.PendingNewEvents() < c.cfg.MinRetrainEvents {
		c.mu.Unlock()
		return
	}
	res, ran, err := c.trainer.MaybeTrain(c.cfg.MinRetrainEvents)
	c.mu.Unlock()

	if !ran {
		return
	}
	c.lastTrainAt = now
	if err != nil {
		c.cfg.Logger("ML GBDT training error (vol #%d): %v", c.cfg.VolumeID, err)
		return
	}
	if !res.Accepted {
		c.cfg.Logger("ML GBDT retrain skipped push (vol #%d): %s (events=%d, AUC=%.4f, %v)",
			c.cfg.VolumeID, res.RejectReason, res.TotalEvents, res.HoldoutAUC, res.TrainDuration)
		return
	}

	req := ioctl.MLSetModelRequest{
		VolumeID: c.cfg.VolumeID,
		SetMask:  ioctl.MLSetModel, // preserve current ml_enabled toggle
		Model:    res.Blob,
	}
	if perr := c.client.SetMLModel(req); perr != nil {
		c.cfg.Logger("ML GBDT hot-push failed (vol #%d, v%d): %v", c.cfg.VolumeID, res.Blob.Version, perr)
		return
	}
	c.kernelModelVersion = res.Blob.Version
	c.mu.Lock()
	c.publishLocked(&res.Blob)
	c.mu.Unlock()

	c.cfg.Logger("ML GBDT hot-pushed v%d (vol #%d): AUC=%.4f (base=%.4f), thr=%d, trueBypass=%.1f%%, falseBypass=%.1f%%, trained in %v",
		res.Blob.Version, c.cfg.VolumeID, res.HoldoutAUC, res.BaselineAUC,
		res.Blob.AdmitThreshold, res.HoldoutTrueBypassPct*100, res.HoldoutFalseBypassPct*100, res.TrainDuration)
}

// publishLocked runs after a successful model push (including retries) or
// an explicit reset. A single writer per volume coalesces overlapping saves.
// Only immutable model copies are shared with the writer. Markov serializes
// its own snapshot under its own mutex before any file I/O.
func (c *Controller) publishLocked(model *ioctl.MLModelBlob) {
	if model != nil {
		cp := *model
		model = &cp
	}
	c.publishedModel = model
	c.dirtyState = true
	if c.cfg.StorePath == "" {
		return
	}
	c.saveRequested = true
	if c.saveDone != nil {
		return
	}
	c.saveDone = make(chan struct{})
	go func() {
		c.mu.Lock()
		for c.saveRequested {
			c.saveRequested = false
			c.mu.Unlock()
			_ = c.saveCheckpointNow("model")
			c.mu.Lock()
		}
		close(c.saveDone)
		c.saveDone = nil
		c.mu.Unlock()
	}()
}

func (c *Controller) waitForCheckpoint() {
	c.mu.Lock()
	done := c.saveDone
	c.mu.Unlock()
	if done != nil {
		<-done
	}
}

// SaveCheckpoint atomically persists learned GBDT model & Markov graph to StorePath.
// Safe to call concurrently from anertia-svc periodic checkpoint & shutdown hooks.
func (c *Controller) SaveCheckpoint(reason string) error {
	if c == nil || c.cfg.StorePath == "" {
		return nil
	}
	c.waitForCheckpoint()
	return c.saveCheckpointNow(reason)
}

func (c *Controller) saveCheckpointNow(reason string) error {
	// Serialize periodic and hot-push writers before taking their snapshots.
	// Never hold the controller lock during sync/rename on a slow disk.
	c.saveMu.Lock()
	defer c.saveMu.Unlock()
	c.mu.Lock()
	model := c.publishedModel
	dirty := c.dirtyState
	c.dirtyState = false
	c.mu.Unlock()
	if !dirty && model == nil && c.markov.Stats().Order1States == 0 {
		return nil
	}
	err := SaveState(c.cfg.StorePath, model, c.markov)
	if err != nil {
		c.mu.Lock()
		c.dirtyState = true
		c.mu.Unlock()
		c.cfg.Logger("ML state checkpoint (%s) failed: %v", reason, err)
		return err
	}
	mst := c.markov.Stats()
	ver := uint32(0)
	if model != nil {
		ver = model.Version
	}
	c.cfg.Logger("ML state checkpoint (%s): saved %s (GBDT v%d, Markov o1=%d o2=%d edges=%d)",
		reason, c.cfg.StorePath, ver, mst.Order1States, mst.Order2States, mst.TotalEdges)
	return nil
}
