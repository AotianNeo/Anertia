package ml

import (
	"encoding/binary"
	"errors"
	"fmt"
	"sort"
	"sync"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

// Default bounds keep total Markov RAM strictly within ~4-6 MiB even under adversarial churn.
const (
	DefaultMarkovMaxOrder1States       = 8192
	DefaultMarkovMaxOrder2States       = 4096
	DefaultMarkovMaxSuccessorsPerState = 32
	DefaultMarkovMaxTotalEdges         = 200000
	DefaultMarkovBurstWindow           = 500 * time.Millisecond
	DefaultMarkovBurstMaxOps           = 64
	DefaultMarkovMinConfidence         = 0.65
	DefaultMarkovMinSupport            = 3
	DefaultMarkovMaxEmit               = 32
	DefaultMarkovDecayVisitThreshold   = 256
	DefaultMarkovCooldownWindow        = 5 * time.Second
	DefaultMarkovCooldownOps           = 128
	DefaultMarkovMaxCooldownEntries    = 16384

	markovSeqStreamSkipRunLen = 3     // Skip >= 3 consecutive +1/+2 sequential reads (handled by read-ahead/scan bypass)
	markovRecentProtectOps    = 16384 // Protect states active within last 16K ops from global edge-cap decay
	markovBinaryVersion       = 1
)

// MarkovConfig configures the bounded 1st/2nd-order LBA Markov transition & burst-correlation table.
type MarkovConfig struct {
	MaxOrder1States       int
	MaxOrder2States       int
	MaxSuccessorsPerState int
	MaxTotalEdges         int
	BurstWindow           time.Duration
	BurstMaxOps           uint64
	MinConfidence         float64
	MinSupport            uint16
	MaxEmit               int
	DecayVisitThreshold   uint16
	CooldownWindow        time.Duration
	CooldownOps           uint64
	MaxCooldownEntries    int
}

// DefaultMarkovConfig returns production defaults tuned for 7200-RPM HDD app-launch chains.
func DefaultMarkovConfig() MarkovConfig {
	return MarkovConfig{
		MaxOrder1States:       DefaultMarkovMaxOrder1States,
		MaxOrder2States:       DefaultMarkovMaxOrder2States,
		MaxSuccessorsPerState: DefaultMarkovMaxSuccessorsPerState,
		MaxTotalEdges:         DefaultMarkovMaxTotalEdges,
		BurstWindow:           DefaultMarkovBurstWindow,
		BurstMaxOps:           DefaultMarkovBurstMaxOps,
		MinConfidence:         DefaultMarkovMinConfidence,
		MinSupport:            DefaultMarkovMinSupport,
		MaxEmit:               DefaultMarkovMaxEmit,
		DecayVisitThreshold:   DefaultMarkovDecayVisitThreshold,
		CooldownWindow:        DefaultMarkovCooldownWindow,
		CooldownOps:           DefaultMarkovCooldownOps,
		MaxCooldownEntries:    DefaultMarkovMaxCooldownEntries,
	}
}

func (c MarkovConfig) normalized() MarkovConfig {
	def := DefaultMarkovConfig()
	if c.MaxOrder1States <= 0 {
		c.MaxOrder1States = def.MaxOrder1States
	}
	if c.MaxOrder2States <= 0 {
		c.MaxOrder2States = def.MaxOrder2States
	}
	if c.MaxSuccessorsPerState <= 0 {
		c.MaxSuccessorsPerState = def.MaxSuccessorsPerState
	}
	if c.MaxTotalEdges <= 0 {
		c.MaxTotalEdges = def.MaxTotalEdges
	}
	if c.BurstWindow <= 0 {
		c.BurstWindow = def.BurstWindow
	}
	if c.BurstMaxOps == 0 {
		c.BurstMaxOps = def.BurstMaxOps
	}
	if c.MinConfidence <= 0 || c.MinConfidence > 1.0 {
		c.MinConfidence = def.MinConfidence
	}
	if c.MinSupport == 0 {
		c.MinSupport = def.MinSupport
	}
	if c.MaxEmit <= 0 {
		c.MaxEmit = def.MaxEmit
	}
	if c.DecayVisitThreshold < 4 {
		c.DecayVisitThreshold = def.DecayVisitThreshold
	}
	if c.CooldownWindow <= 0 {
		c.CooldownWindow = def.CooldownWindow
	}
	if c.CooldownOps == 0 {
		c.CooldownOps = def.CooldownOps
	}
	if c.MaxCooldownEntries <= 0 {
		c.MaxCooldownEntries = def.MaxCooldownEntries
	}
	return c
}

// MarkovStats captures live telemetry & memory footprint of the Markov prefetcher.
type MarkovStats struct {
	Order1States      int
	Order2States      int
	TotalEdges        int
	CooldownEntries   int
	ApproxMemoryBytes int64
	EventsObserved    uint64
	TriggerFires      uint64
	BlocksEmitted     uint64
	DecayPasses       uint64
	Evictions         uint64
}

type order2Key struct {
	prev uint64
	cur  uint64
}

type markovEdge struct {
	block       uint64
	count       uint16
	lastVisitID uint32
}

type order1State struct {
	key     uint64
	visits  uint16
	visitID uint32
	lastOp  uint64
	edges   []markovEdge
}

type order2State struct {
	key     order2Key
	visits  uint16
	visitID uint32
	lastOp  uint64
	edges   []markovEdge
}

type burstEntry struct {
	block   uint64
	prevBlk uint64
	hasPrev bool
	opSeq   uint64
	tsNs    int64
	o1Slot  int
	o1Visit uint32
	o1Full  bool
	o2Slot  int
	o2Visit uint32
	o2Full  bool
}

type cooldownEntry struct {
	opSeq uint64
	tsNs  int64
}

type candScore struct {
	block      uint64
	confidence float64
	support    uint16
	order2     bool
}

// MarkovPrefetcher is a bounded, decay-aged 1st/2nd-order LBA Markov transition &
// burst-correlation table for predicting scattered cold app-launch block chains.
type MarkovPrefetcher struct {
	mu  sync.Mutex
	cfg MarkovConfig

	o1Index map[uint64]int
	o1Pool  []order1State
	o1Hand  int

	o2Index map[order2Key]int
	o2Pool  []order2State
	o2Hand  int

	totalEdges int
	opSeq      uint64

	burst         []burstEntry
	lastReadBlock uint64
	lastReadOp    uint64
	lastReadTsNs  int64
	hasLastRead   bool
	seqRunLen     int

	cooldown map[uint64]cooldownEntry

	eventsObserved uint64
	triggerFires   uint64
	blocksEmitted  uint64
	decayPasses    uint64
	evictions      uint64
}

// NewMarkovPrefetcher creates a new bounded MarkovPrefetcher.
func NewMarkovPrefetcher(cfg MarkovConfig) *MarkovPrefetcher {
	cfg = cfg.normalized()
	return &MarkovPrefetcher{
		cfg:      cfg,
		o1Index:  make(map[uint64]int, minInt(cfg.MaxOrder1States, 512)),
		o1Pool:   make([]order1State, 0, minInt(cfg.MaxOrder1States, 512)),
		o2Index:  make(map[order2Key]int, minInt(cfg.MaxOrder2States, 256)),
		o2Pool:   make([]order2State, 0, minInt(cfg.MaxOrder2States, 256)),
		burst:    make([]burstEntry, 0, int(minUint64(cfg.BurstMaxOps, 128))),
		cooldown: make(map[uint64]cooldownEntry, 256),
	}
}

func timeToNs(now time.Time) (int64, bool) {
	if now.IsZero() {
		return 0, false
	}
	return now.UnixNano(), true
}

// ObserveRead ingests a read block access, emits up to MaxEmit high-confidence predicted
// successor blocks sorted in ascending LBA elevator order (excluding cooldown blocks),
// and updates 1st/2nd-order burst correlations.
//
// Pass a zero time.Time in deterministic op-count-only tests/simulations to gate burst and
// cooldown strictly by op counts.
func (m *MarkovPrefetcher) ObserveRead(blockIdx uint64, now time.Time) []uint64 {
	m.mu.Lock()
	defer m.mu.Unlock()
	tsNs, hasTime := timeToNs(now)
	return m.observeReadLocked(blockIdx, tsNs, hasTime, m.cfg.MaxEmit)
}

// ObserveTraceEvents filters a batch of kernel IC_ML_TRACE_EVENT records to real application reads
// (excluding writes, evictions, GBDT-bypassed scans, and background prefetch-fill events), feeds
// them into the Markov transition table, and returns deduplicated elevator-sorted predicted blocks.
// Only cold misses, partial hits, and prefetch-hits (or untagged reads) emit prefetch batches so
// warm RAM-resident hot loops incur zero unnecessary prefetch IOCTLs.
func (m *MarkovPrefetcher) ObserveTraceEvents(events []ioctl.MLTraceEvent, now time.Time) []uint64 {
	if len(events) == 0 {
		return nil
	}
	m.mu.Lock()
	defer m.mu.Unlock()

	tsNs, hasTime := timeToNs(now)
	var merged []uint64
	var seen map[uint64]struct{}

	for _, ev := range events {
		// A sampling gap may precede a filtered write or eviction. Break the
		// sequence before filtering, without forgetting real issued I/O.
		if ev.Flags&ioctl.MLEvtGapBefore != 0 {
			m.breakSequenceLocked()
		}
		if (ev.Flags & ioctl.MLEvtRead) == 0 {
			continue
		}
		if (ev.Flags & ioctl.MLEvtEvict) != 0 {
			continue
		}
		// Skip pure prefetch-population records (MLEvtPrefetch without MLEvtHit/MLEvtMiss)
		if (ev.Flags&ioctl.MLEvtPrefetch) != 0 && (ev.Flags&(ioctl.MLEvtHit|ioctl.MLEvtMiss|ioctl.MLEvtPartialHit)) == 0 {
			continue
		}
		// Skip blocks explicitly flagged by kernel GBDT as one-shot scan bypass pollution
		if (ev.Flags & ioctl.MLEvtBypass) != 0 {
			continue
		}

		// Trigger prefetch on cold misses, partial hits, prefetch hits (for >32-block chaining),
		// or reads without explicit hit/miss tags. Plain RAM hits still update transition counts.
		canTrigger := (ev.Flags&(ioctl.MLEvtMiss|ioctl.MLEvtPartialHit|ioctl.MLEvtPrefetch)) != 0 ||
			(ev.Flags&ioctl.MLEvtHit) == 0

		remaining := 0
		if canTrigger {
			remaining = m.cfg.MaxEmit - len(merged)
		}
		preds := m.observeReadLocked(ev.BlockIdx, tsNs, hasTime, remaining)
		if len(preds) == 0 || len(merged) >= m.cfg.MaxEmit {
			continue
		}
		if merged == nil {
			merged = append(merged, preds...)
			if len(merged) > m.cfg.MaxEmit {
				merged = merged[:m.cfg.MaxEmit]
			}
			continue
		}
		if seen == nil {
			seen = make(map[uint64]struct{}, len(merged)+len(preds))
			for _, x := range merged {
				seen[x] = struct{}{}
			}
		}
		for _, p := range preds {
			if _, ok := seen[p]; ok {
				continue
			}
			seen[p] = struct{}{}
			merged = append(merged, p)
			if len(merged) >= m.cfg.MaxEmit {
				break
			}
		}
	}

	if len(merged) > 1 {
		sort.Slice(merged, func(i, j int) bool { return merged[i] < merged[j] })
	}
	return merged
}

// ObserveReadBatch processes a slice of read block indices observed at timestamp now and
// returns deduplicated predicted successor blocks sorted in strictly ascending LBA order
// (capped at MaxEmit per batch so a single coalesced IOCTL_ANERTIA_PREFETCH_BLOCKS call suffices).
func (m *MarkovPrefetcher) ObserveReadBatch(blocks []uint64, now time.Time) []uint64 {
	if len(blocks) == 0 {
		return nil
	}
	m.mu.Lock()
	defer m.mu.Unlock()

	tsNs, hasTime := timeToNs(now)
	var merged []uint64
	var seen map[uint64]struct{}

	for _, b := range blocks {
		preds := m.observeReadLocked(b, tsNs, hasTime, m.cfg.MaxEmit-len(merged))
		if len(preds) == 0 {
			continue
		}
		if merged == nil {
			merged = append(merged, preds...)
			if len(merged) >= m.cfg.MaxEmit {
				break
			}
			continue
		}
		if seen == nil {
			seen = make(map[uint64]struct{}, len(merged)+len(preds))
			for _, x := range merged {
				seen[x] = struct{}{}
			}
		}
		for _, p := range preds {
			if _, ok := seen[p]; ok {
				continue
			}
			seen[p] = struct{}{}
			merged = append(merged, p)
			if len(merged) >= m.cfg.MaxEmit {
				break
			}
		}
		if len(merged) >= m.cfg.MaxEmit {
			break
		}
	}

	if len(merged) > 1 {
		sort.Slice(merged, func(i, j int) bool { return merged[i] < merged[j] })
	}
	return merged
}

// Predict queries high-confidence successor blocks for blockIdx (using current 2nd-order
// context if available plus 1st-order state) without mutating learned transition counts.
// Does NOT modify the cooldown map.
func (m *MarkovPrefetcher) Predict(blockIdx uint64, now time.Time) []uint64 {
	m.mu.Lock()
	defer m.mu.Unlock()
	tsNs, hasTime := timeToNs(now)
	return m.predictLocked(blockIdx, tsNs, hasTime, m.cfg.MaxEmit, false)
}

// ResetCooldown clears the prefetch cooldown map (useful in tests or after explicit cache flush).
func (m *MarkovPrefetcher) ResetCooldown() {
	m.mu.Lock()
	defer m.mu.Unlock()
	clear(m.cooldown)
}

// ResetTransientState clears transient burst-window, last-read context, sequential-run state,
// and prefetch cooldown while preserving all learned 1st/2nd-order transition tables.
func (m *MarkovPrefetcher) ResetTransientState() {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.breakSequenceLocked()
	clear(m.cooldown)
}

func (m *MarkovPrefetcher) breakSequenceLocked() {
	m.burst = m.burst[:0]
	m.hasLastRead = false
	m.lastReadBlock = 0
	m.lastReadOp = 0
	m.lastReadTsNs = 0
	m.seqRunLen = 0
}

// Stats returns current state/edge counts, approximate RAM usage, and prediction counters.
func (m *MarkovPrefetcher) Stats() MarkovStats {
	m.mu.Lock()
	defer m.mu.Unlock()
	// Conservative accounting: state struct + map bucket overhead + edges + cooldown map
	approx := int64(len(m.o1Pool))*96 +
		int64(len(m.o2Pool))*112 +
		int64(m.totalEdges)*16 +
		int64(len(m.cooldown))*48 +
		int64(len(m.burst))*64
	return MarkovStats{
		Order1States:      len(m.o1Pool),
		Order2States:      len(m.o2Pool),
		TotalEdges:        m.totalEdges,
		CooldownEntries:   len(m.cooldown),
		ApproxMemoryBytes: approx,
		EventsObserved:    m.eventsObserved,
		TriggerFires:      m.triggerFires,
		BlocksEmitted:     m.blocksEmitted,
		DecayPasses:       m.decayPasses,
		Evictions:         m.evictions,
	}
}

func (m *MarkovPrefetcher) observeReadLocked(blockIdx uint64, tsNs int64, hasTime bool, remaining int) []uint64 {
	m.eventsObserved++
	burstNs := m.cfg.BurstWindow.Nanoseconds()

	// Coalesce consecutive sub-block reads to the exact same 16 KiB block inside a burst
	// so 4x 4 KiB reads inside one 16 KiB block don't dilute Visits or create noise.
	if m.hasLastRead && blockIdx == m.lastReadBlock {
		if !hasTime || m.lastReadTsNs == 0 || (tsNs-m.lastReadTsNs) <= burstNs {
			return nil
		}
	}

	// Detect contiguous sequential streaming reads (+1/+2 ascending LBA runs): once >= 3
	// consecutive sequential steps occur, skip inserting into Markov state/edge tables so large
	// sequential scans/copies never bloat the 200K edge budget or trigger global decay.
	prevWasSeqStream := m.seqRunLen >= markovSeqStreamSkipRunLen
	if m.hasLastRead && blockIdx > m.lastReadBlock && (blockIdx-m.lastReadBlock) <= 2 &&
		(!hasTime || m.lastReadTsNs == 0 || (tsNs-m.lastReadTsNs) <= burstNs) {
		m.seqRunLen++
		if m.seqRunLen >= markovSeqStreamSkipRunLen {
			m.lastReadBlock = blockIdx
			m.lastReadTsNs = tsNs
			return nil
		}
	} else {
		m.seqRunLen = 0
	}

	m.opSeq++
	op := m.opSeq

	// 1. Predict BEFORE incrementing Visits for this new occurrence of blockIdx so that
	//    confidence reflects completed prior bursts (support >= MinSupport & conf >= MinConfidence).
	var emitted []uint64
	if remaining > 0 {
		emitted = m.predictLocked(blockIdx, tsNs, hasTime, remaining, true)
	}

	// 2. Prune expired triggers from the sliding burst window (500ms / 64-op bound).
	keepIdx := 0
	for i := range m.burst {
		e := m.burst[i]
		if op-e.opSeq > m.cfg.BurstMaxOps {
			continue
		}
		if hasTime && e.tsNs != 0 && (tsNs-e.tsNs) > burstNs {
			continue
		}
		m.burst[keepIdx] = e
		keepIdx++
	}
	m.burst = m.burst[:keepIdx]

	// 3. Correlate active triggers in the burst window with current blockIdx.
	//    Order-1 correlates across the full 64-op/500ms burst window; Order-2 correlates
	//    the most recent 16 triggers for sharp contextual disambiguation with minimal CPU.
	o2Start := len(m.burst) - 16
	if o2Start < 0 {
		o2Start = 0
	}
	for i := range m.burst {
		e := &m.burst[i]
		if e.block == blockIdx {
			continue
		}
		if !e.o1Full && e.o1Slot >= 0 && e.o1Slot < len(m.o1Pool) && m.o1Pool[e.o1Slot].key == e.block {
			if m.addEdgeOrder1Locked(&m.o1Pool[e.o1Slot], blockIdx, e.o1Visit) {
				e.o1Full = true
			}
		}
		if i >= o2Start && !e.o2Full && e.hasPrev && e.o2Slot >= 0 && e.o2Slot < len(m.o2Pool) {
			k2 := order2Key{prev: e.prevBlk, cur: e.block}
			if m.o2Pool[e.o2Slot].key == k2 {
				if m.addEdgeOrder2Locked(&m.o2Pool[e.o2Slot], blockIdx, e.o2Visit) {
					e.o2Full = true
				}
			}
		}
	}

	// 4. Touch/create 1st-order and 2nd-order states for blockIdx as a new burst trigger.
	o1Slot, o1Visit := m.touchOrder1Locked(blockIdx, op)

	hasPrev := false
	var prevBlk uint64
	o2Slot := -1
	var o2Visit uint32
	if !prevWasSeqStream && m.hasLastRead && m.lastReadBlock != blockIdx && (op-m.lastReadOp) <= m.cfg.BurstMaxOps {
		if !hasTime || m.lastReadTsNs == 0 || (tsNs-m.lastReadTsNs) <= burstNs {
			hasPrev = true
			prevBlk = m.lastReadBlock
			o2Slot, o2Visit = m.touchOrder2Locked(order2Key{prev: prevBlk, cur: blockIdx}, op)
		}
	}

	newEntry := burstEntry{
		block:   blockIdx,
		prevBlk: prevBlk,
		hasPrev: hasPrev,
		opSeq:   op,
		tsNs:    tsNs,
		o1Slot:  o1Slot,
		o1Visit: o1Visit,
		o2Slot:  o2Slot,
		o2Visit: o2Visit,
	}

	// Keep at most ONE active burst trigger per blockIdx so a repeatedly-accessed hot block
	// inside the 64-op window can never double-credit a single arrival of an interleaved cold block!
	replaced := false
	for i := range m.burst {
		if m.burst[i].block == blockIdx {
			// Move refreshed entry to the tail so m.burst stays ordered by recency.
			copy(m.burst[i:], m.burst[i+1:])
			m.burst[len(m.burst)-1] = newEntry
			replaced = true
			break
		}
	}
	if !replaced {
		if uint64(len(m.burst)) >= m.cfg.BurstMaxOps && len(m.burst) > 0 {
			copy(m.burst, m.burst[1:])
			m.burst[len(m.burst)-1] = newEntry
		} else {
			m.burst = append(m.burst, newEntry)
		}
	}

	m.lastReadBlock = blockIdx
	m.lastReadOp = op
	m.lastReadTsNs = tsNs
	m.hasLastRead = true

	// Enforce hard global edge ceiling via periodic decay/pruning if needed.
	if m.totalEdges > m.cfg.MaxTotalEdges {
		m.globalDecayLocked()
	}

	return emitted
}

func (m *MarkovPrefetcher) predictLocked(blockIdx uint64, tsNs int64, hasTime bool, remaining int, recordCooldown bool) []uint64 {
	cands := make(map[uint64]candScore, m.cfg.MaxEmit)
	burstNs := m.cfg.BurstWindow.Nanoseconds()

	// 2nd-order lookup (higher contextual specificity for shared DLL/system blocks).
	if m.hasLastRead && m.lastReadBlock != blockIdx && (m.opSeq-m.lastReadOp) <= m.cfg.BurstMaxOps {
		if !hasTime || m.lastReadTsNs == 0 || (tsNs-m.lastReadTsNs) <= burstNs {
			if slot, ok := m.o2Index[order2Key{prev: m.lastReadBlock, cur: blockIdx}]; ok {
				st := &m.o2Pool[slot]
				m.collectCandidatesLocked(st.visits, st.edges, blockIdx, 1.0, true, tsNs, hasTime, cands)
			}
		}
	}

	// 1st-order lookup.
	if slot, ok := m.o1Index[blockIdx]; ok {
		st := &m.o1Pool[slot]
		m.collectCandidatesLocked(st.visits, st.edges, blockIdx, 1.0, false, tsNs, hasTime, cands)
	}

	if len(cands) == 0 {
		return nil
	}

	// Optional 1-hop chain expansion if direct burst successors < MaxEmit:
	// extends chain when combined confidence (c1 * c2) still meets MinConfidence.
	if len(cands) < m.cfg.MaxEmit {
		// Pick highest-confidence direct successor as chain seed.
		var bestSeed candScore
		for _, c := range cands {
			if c.confidence > bestSeed.confidence || (c.confidence == bestSeed.confidence && c.support > bestSeed.support) {
				bestSeed = c
			}
		}
		if bestSeed.confidence >= m.cfg.MinConfidence {
			if slot, ok := m.o1Index[bestSeed.block]; ok {
				st := &m.o1Pool[slot]
				m.collectCandidatesLocked(st.visits, st.edges, blockIdx, bestSeed.confidence, false, tsNs, hasTime, cands)
			}
		}
	}

	if len(cands) == 0 {
		return nil
	}

	scored := make([]candScore, 0, len(cands))
	for _, c := range cands {
		scored = append(scored, c)
	}

	// Limit candidates before cooldown accounting so discarded predictions never suppress later requests.
	if len(scored) > remaining {
		sort.Slice(scored, func(i, j int) bool {
			if scored[i].order2 != scored[j].order2 {
				return scored[i].order2
			}
			if scored[i].confidence != scored[j].confidence {
				return scored[i].confidence > scored[j].confidence
			}
			if scored[i].support != scored[j].support {
				return scored[i].support > scored[j].support
			}
			return scored[i].block < scored[j].block
		})
		scored = scored[:remaining]
	}

	out := make([]uint64, len(scored))
	for i, c := range scored {
		out[i] = c.block
	}
	// Sort in strictly ascending LBA elevator order for minimal mechanical HDD seek distance!
	sort.Slice(out, func(i, j int) bool { return out[i] < out[j] })

	if recordCooldown {
		m.recordCooldownLocked(out, tsNs)
		m.triggerFires++
		m.blocksEmitted += uint64(len(out))
	}
	return out
}

func (m *MarkovPrefetcher) collectCandidatesLocked(
	visits uint16,
	edges []markovEdge,
	triggerBlock uint64,
	scale float64,
	isOrder2 bool,
	tsNs int64,
	hasTime bool,
	out map[uint64]candScore,
) {
	if visits < m.cfg.MinSupport || len(edges) == 0 {
		return
	}
	invVisits := 1.0 / float64(visits)
	for _, e := range edges {
		if e.block == triggerBlock {
			continue
		}
		if e.count < m.cfg.MinSupport {
			continue
		}
		conf := float64(e.count) * invVisits * scale
		if conf < m.cfg.MinConfidence {
			continue
		}
		if m.isOnCooldownLocked(e.block, tsNs, hasTime) {
			continue
		}
		if prev, exists := out[e.block]; !exists ||
			(isOrder2 && !prev.order2) ||
			(isOrder2 == prev.order2 && (conf > prev.confidence || (conf == prev.confidence && e.count > prev.support))) {
			out[e.block] = candScore{
				block:      e.block,
				confidence: conf,
				support:    e.count,
				order2:     isOrder2,
			}
		}
	}
}

func (m *MarkovPrefetcher) isOnCooldownLocked(blockIdx uint64, tsNs int64, hasTime bool) bool {
	ce, ok := m.cooldown[blockIdx]
	if !ok {
		return false
	}
	if m.opSeq >= ce.opSeq && (m.opSeq-ce.opSeq) >= m.cfg.CooldownOps {
		delete(m.cooldown, blockIdx)
		return false
	}
	if hasTime && ce.tsNs != 0 && (tsNs-ce.tsNs) >= m.cfg.CooldownWindow.Nanoseconds() {
		delete(m.cooldown, blockIdx)
		return false
	}
	return true
}

func (m *MarkovPrefetcher) recordCooldownLocked(blocks []uint64, tsNs int64) {
	if len(m.cooldown)+len(blocks) > m.cfg.MaxCooldownEntries {
		// Evict expired entries first; if still over cap, reset map to keep bounded RAM.
		coolNs := m.cfg.CooldownWindow.Nanoseconds()
		for k, ce := range m.cooldown {
			if (m.opSeq >= ce.opSeq && m.opSeq-ce.opSeq >= m.cfg.CooldownOps) ||
				(tsNs != 0 && ce.tsNs != 0 && tsNs-ce.tsNs >= coolNs) {
				delete(m.cooldown, k)
			}
		}
		if len(m.cooldown)+len(blocks) > m.cfg.MaxCooldownEntries {
			clear(m.cooldown)
		}
	}
	entry := cooldownEntry{opSeq: m.opSeq, tsNs: tsNs}
	for _, b := range blocks {
		m.cooldown[b] = entry
	}
}

func (m *MarkovPrefetcher) touchOrder1Locked(key uint64, op uint64) (int, uint32) {
	if slot, ok := m.o1Index[key]; ok {
		st := &m.o1Pool[slot]
		st.visits++
		st.visitID++
		st.lastOp = op
		if st.visits >= m.cfg.DecayVisitThreshold {
			m.decayStateEdgesLocked(&st.visits, &st.edges)
		}
		return slot, st.visitID
	}

	var slot int
	if len(m.o1Pool) < m.cfg.MaxOrder1States {
		slot = len(m.o1Pool)
		m.o1Pool = append(m.o1Pool, order1State{})
	} else {
		slot = m.evictOrder1SlotLocked()
		old := &m.o1Pool[slot]
		m.totalEdges -= len(old.edges)
		delete(m.o1Index, old.key)
		m.evictions++
	}

	m.o1Pool[slot] = order1State{
		key:     key,
		visits:  1,
		visitID: 1,
		lastOp:  op,
	}
	m.o1Index[key] = slot
	return slot, 1
}

func (m *MarkovPrefetcher) touchOrder2Locked(key order2Key, op uint64) (int, uint32) {
	if slot, ok := m.o2Index[key]; ok {
		st := &m.o2Pool[slot]
		st.visits++
		st.visitID++
		st.lastOp = op
		if st.visits >= m.cfg.DecayVisitThreshold {
			m.decayStateEdgesLocked(&st.visits, &st.edges)
		}
		return slot, st.visitID
	}

	var slot int
	if len(m.o2Pool) < m.cfg.MaxOrder2States {
		slot = len(m.o2Pool)
		m.o2Pool = append(m.o2Pool, order2State{})
	} else {
		slot = m.evictOrder2SlotLocked()
		old := &m.o2Pool[slot]
		m.totalEdges -= len(old.edges)
		delete(m.o2Index, old.key)
		m.evictions++
	}

	m.o2Pool[slot] = order2State{
		key:     key,
		visits:  1,
		visitID: 1,
		lastOp:  op,
	}
	m.o2Index[key] = slot
	return slot, 1
}

func (m *MarkovPrefetcher) evictOrder1SlotLocked() int {
	n := len(m.o1Pool)
	const sampleSize = 16
	best := m.o1Hand % n
	bestOp := m.o1Pool[best].lastOp
	for i := 1; i < sampleSize && i < n; i++ {
		idx := (m.o1Hand + i) % n
		if m.o1Pool[idx].lastOp < bestOp {
			best = idx
			bestOp = m.o1Pool[idx].lastOp
		}
	}
	m.o1Hand = (m.o1Hand + sampleSize) % n
	return best
}

func (m *MarkovPrefetcher) evictOrder2SlotLocked() int {
	n := len(m.o2Pool)
	const sampleSize = 16
	best := m.o2Hand % n
	bestOp := m.o2Pool[best].lastOp
	for i := 1; i < sampleSize && i < n; i++ {
		idx := (m.o2Hand + i) % n
		if m.o2Pool[idx].lastOp < bestOp {
			best = idx
			bestOp = m.o2Pool[idx].lastOp
		}
	}
	m.o2Hand = (m.o2Hand + sampleSize) % n
	return best
}

func (m *MarkovPrefetcher) addEdgeOrder1Locked(st *order1State, target uint64, triggerVisitID uint32) bool {
	return m.addEdgeGenericLocked(&st.edges, st.visits, target, triggerVisitID)
}

func (m *MarkovPrefetcher) addEdgeOrder2Locked(st *order2State, target uint64, triggerVisitID uint32) bool {
	return m.addEdgeGenericLocked(&st.edges, st.visits, target, triggerVisitID)
}

// addEdgeGenericLocked records target under a trigger state and returns true iff the edge table
// is now saturated with edges from this same triggerVisitID (allowing callers to skip future scans).
func (m *MarkovPrefetcher) addEdgeGenericLocked(edges *[]markovEdge, stateVisits uint16, target uint64, triggerVisitID uint32) bool {
	sl := *edges
	replaceIdx := -1
	for i := range sl {
		if sl[i].block == target {
			if sl[i].lastVisitID == triggerVisitID {
				return false // already counted during this trigger's burst
			}
			sl[i].lastVisitID = triggerVisitID
			if sl[i].count < stateVisits {
				sl[i].count++
			}
			return false
		}
		if replaceIdx < 0 && sl[i].lastVisitID != triggerVisitID && sl[i].count <= 1 {
			replaceIdx = i
		}
	}

	if len(sl) < m.cfg.MaxSuccessorsPerState {
		*edges = append(sl, markovEdge{
			block:       target,
			count:       1,
			lastVisitID: triggerVisitID,
		})
		m.totalEdges++
		return false
	}

	// Table for this trigger is full: only replace a stale count<=1 edge from a PREVIOUS visit
	// so earlier immediate blocks in the current burst are never overwritten by later ones.
	if replaceIdx >= 0 {
		sl[replaceIdx] = markovEdge{
			block:       target,
			count:       1,
			lastVisitID: triggerVisitID,
		}
		return false
	}
	return true
}

func (m *MarkovPrefetcher) decayStateEdgesLocked(visits *uint16, edges *[]markovEdge) {
	*visits = (*visits + 1) >> 1
	if *visits == 0 {
		*visits = 1
	}
	sl := *edges
	keep := 0
	for i := range sl {
		c := sl[i].count >> 1
		if c > 0 {
			if c > *visits {
				c = *visits
			}
			sl[i].count = c
			sl[keep] = sl[i]
			keep++
		}
	}
	removed := len(sl) - keep
	if removed > 0 {
		m.totalEdges -= removed
		*edges = sl[:keep]
	}
}

func (m *MarkovPrefetcher) pruneWeakEdgesLocked(edges *[]markovEdge, maxDropCount uint16) {
	sl := *edges
	keep := 0
	for i := range sl {
		if sl[i].count > maxDropCount {
			sl[keep] = sl[i]
			keep++
		}
	}
	removed := len(sl) - keep
	if removed > 0 {
		m.totalEdges -= removed
		*edges = sl[:keep]
	}
}

func (m *MarkovPrefetcher) globalDecayLocked() {
	m.decayPasses++
	// Target 7/8 of MaxTotalEdges so we don't thrash globalDecayLocked on every single edge insert.
	targetEdges := (m.cfg.MaxTotalEdges * 7) / 8

	decayOlderThan := func(minAge uint64) {
		for i := range m.o1Pool {
			if m.opSeq >= m.o1Pool[i].lastOp && (m.opSeq-m.o1Pool[i].lastOp) >= minAge {
				m.decayStateEdgesLocked(&m.o1Pool[i].visits, &m.o1Pool[i].edges)
			}
		}
		for i := range m.o2Pool {
			if m.opSeq >= m.o2Pool[i].lastOp && (m.opSeq-m.o2Pool[i].lastOp) >= minAge {
				m.decayStateEdgesLocked(&m.o2Pool[i].visits, &m.o2Pool[i].edges)
			}
		}
	}

	// Pass 1: Decay stale states inactive >= 16384 ops first so freshly trained 3..4-run
	// app-launch chains are never halved below MinSupport=3.
	decayOlderThan(markovRecentProtectOps)
	if m.totalEdges <= targetEdges {
		return
	}

	// Pass 2: Prune singleton count<=1 noise edges on states outside the active burst
	// (age >= BurstMaxOps) while preserving all reinforced count>=2 edges AND current-burst learning!
	minBurstAge := m.cfg.BurstMaxOps
	if minBurstAge < 64 {
		minBurstAge = 64
	}
	for i := range m.o1Pool {
		if m.opSeq >= m.o1Pool[i].lastOp && (m.opSeq-m.o1Pool[i].lastOp) >= minBurstAge {
			m.pruneWeakEdgesLocked(&m.o1Pool[i].edges, 1)
		}
	}
	for i := range m.o2Pool {
		if m.opSeq >= m.o2Pool[i].lastOp && (m.opSeq-m.o2Pool[i].lastOp) >= minBurstAge {
			m.pruneWeakEdgesLocked(&m.o2Pool[i].edges, 1)
		}
	}
	if m.totalEdges <= targetEdges {
		return
	}

	// Pass 3: Progressively step age threshold down (4096 -> 1024 -> 256 -> minBurstAge), repeating
	// halving on older states so stale churn decays out BEFORE touching the active burst or fresh chains!
	for _, minAge := range []uint64{4096, 1024, 256, minBurstAge} {
		for round := 0; round < 6 && m.totalEdges > targetEdges; round++ {
			before := m.totalEdges
			anyOlder := false
			for i := range m.o1Pool {
				if m.opSeq >= m.o1Pool[i].lastOp && (m.opSeq-m.o1Pool[i].lastOp) >= minAge && len(m.o1Pool[i].edges) > 0 {
					anyOlder = true
					m.decayStateEdgesLocked(&m.o1Pool[i].visits, &m.o1Pool[i].edges)
				}
			}
			for i := range m.o2Pool {
				if m.opSeq >= m.o2Pool[i].lastOp && (m.opSeq-m.o2Pool[i].lastOp) >= minAge && len(m.o2Pool[i].edges) > 0 {
					anyOlder = true
					m.decayStateEdgesLocked(&m.o2Pool[i].visits, &m.o2Pool[i].edges)
				}
			}
			if !anyOlder || (round >= 4 && m.totalEdges == before) {
				break
			}
		}
		if m.totalEdges <= targetEdges {
			return
		}
	}

	// Pass 4 (last resort under extreme tight-cap churn): prune remaining count<=1, then halve if still over hard cap.
	if m.totalEdges > m.cfg.MaxTotalEdges {
		for i := range m.o1Pool {
			m.pruneWeakEdgesLocked(&m.o1Pool[i].edges, 1)
		}
		for i := range m.o2Pool {
			m.pruneWeakEdgesLocked(&m.o2Pool[i].edges, 1)
		}
	}
	if m.totalEdges > m.cfg.MaxTotalEdges {
		decayOlderThan(0)
	}
}

// MarshalBinary encodes learned 1st/2nd-order Markov states (persisting only reinforced
// count >= 2 edges so singleton noise never bloats ml_model.bin across reboots).
func (m *MarkovPrefetcher) MarshalBinary() ([]byte, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	o1Indices := make([]int, 0, len(m.o1Pool))
	o1TotalEdges := 0
	for i := range m.o1Pool {
		if m.o1Pool[i].visits < 2 {
			continue
		}
		cnt := 0
		for _, e := range m.o1Pool[i].edges {
			if e.count >= 2 {
				cnt++
			}
		}
		if cnt > 0 {
			o1Indices = append(o1Indices, i)
			o1TotalEdges += cnt
		}
	}
	o2Indices := make([]int, 0, len(m.o2Pool))
	o2TotalEdges := 0
	for i := range m.o2Pool {
		if m.o2Pool[i].visits < 2 {
			continue
		}
		cnt := 0
		for _, e := range m.o2Pool[i].edges {
			if e.count >= 2 {
				cnt++
			}
		}
		if cnt > 0 {
			o2Indices = append(o2Indices, i)
			o2TotalEdges += cnt
		}
	}

	// Header: version(u32), o1Count(u32), o2Count(u32), reserved(u32) = 16 bytes
	// Each O1 state: key(u64), visits(u16), edgeCount(u16) = 12 bytes + edgeCount * (block u64 + count u16 = 10 bytes)
	// Each O2 state: prev(u64), cur(u64), visits(u16), edgeCount(u16) = 20 bytes + edgeCount * 10 bytes
	size := 16 + len(o1Indices)*12 + o1TotalEdges*10 + len(o2Indices)*20 + o2TotalEdges*10
	buf := make([]byte, size)
	binary.LittleEndian.PutUint32(buf[0:4], markovBinaryVersion)
	binary.LittleEndian.PutUint32(buf[4:8], uint32(len(o1Indices)))
	binary.LittleEndian.PutUint32(buf[8:12], uint32(len(o2Indices)))
	binary.LittleEndian.PutUint32(buf[12:16], 0)

	off := 16
	for _, idx := range o1Indices {
		st := &m.o1Pool[idx]
		cnt := 0
		for _, e := range st.edges {
			if e.count >= 2 {
				cnt++
			}
		}
		binary.LittleEndian.PutUint64(buf[off:off+8], st.key)
		binary.LittleEndian.PutUint16(buf[off+8:off+10], st.visits)
		binary.LittleEndian.PutUint16(buf[off+10:off+12], uint16(cnt))
		off += 12
		for _, e := range st.edges {
			if e.count >= 2 {
				binary.LittleEndian.PutUint64(buf[off:off+8], e.block)
				binary.LittleEndian.PutUint16(buf[off+8:off+10], e.count)
				off += 10
			}
		}
	}
	for _, idx := range o2Indices {
		st := &m.o2Pool[idx]
		cnt := 0
		for _, e := range st.edges {
			if e.count >= 2 {
				cnt++
			}
		}
		binary.LittleEndian.PutUint64(buf[off:off+8], st.key.prev)
		binary.LittleEndian.PutUint64(buf[off+8:off+16], st.key.cur)
		binary.LittleEndian.PutUint16(buf[off+16:off+18], st.visits)
		binary.LittleEndian.PutUint16(buf[off+18:off+20], uint16(cnt))
		off += 20
		for _, e := range st.edges {
			if e.count >= 2 {
				binary.LittleEndian.PutUint64(buf[off:off+8], e.block)
				binary.LittleEndian.PutUint16(buf[off+8:off+10], e.count)
				off += 10
			}
		}
	}
	return buf[:off], nil
}

// UnmarshalBinary replaces the Markov prefetcher's learned transition tables from a persisted payload.
func (m *MarkovPrefetcher) UnmarshalBinary(data []byte) error {
	if len(data) < 16 {
		return errors.New("markov payload truncated")
	}
	ver := binary.LittleEndian.Uint32(data[0:4])
	if ver != markovBinaryVersion {
		return fmt.Errorf("unsupported markov payload version %d", ver)
	}
	o1Count := int(binary.LittleEndian.Uint32(data[4:8]))
	o2Count := int(binary.LittleEndian.Uint32(data[8:12]))

	m.mu.Lock()
	defer m.mu.Unlock()

	if o1Count > m.cfg.MaxOrder1States {
		return fmt.Errorf("markov payload o1 states %d exceeds max %d", o1Count, m.cfg.MaxOrder1States)
	}
	if o2Count > m.cfg.MaxOrder2States {
		return fmt.Errorf("markov payload o2 states %d exceeds max %d", o2Count, m.cfg.MaxOrder2States)
	}

	o1Index := make(map[uint64]int, o1Count)
	o1Pool := make([]order1State, 0, o1Count)
	o2Index := make(map[order2Key]int, o2Count)
	o2Pool := make([]order2State, 0, o2Count)
	totalEdges := 0

	off := 16
	for i := 0; i < o1Count; i++ {
		if off+12 > len(data) {
			return errors.New("markov payload truncated in o1 header")
		}
		key := binary.LittleEndian.Uint64(data[off : off+8])
		visits := binary.LittleEndian.Uint16(data[off+8 : off+10])
		ec := int(binary.LittleEndian.Uint16(data[off+10 : off+12]))
		off += 12
		if _, dup := o1Index[key]; dup {
			return fmt.Errorf("markov payload duplicate o1 key %d", key)
		}
		if visits == 0 || visits == 0xFFFF {
			return fmt.Errorf("markov payload invalid o1 visits %d", visits)
		}
		if ec > m.cfg.MaxSuccessorsPerState || off+ec*10 > len(data) {
			return errors.New("markov payload corrupt in o1 edges")
		}
		if totalEdges+ec > m.cfg.MaxTotalEdges {
			return fmt.Errorf("markov payload total edges %d exceeds max %d", totalEdges+ec, m.cfg.MaxTotalEdges)
		}
		edges := make([]markovEdge, ec)
		for j := 0; j < ec; j++ {
			blk := binary.LittleEndian.Uint64(data[off : off+8])
			cnt := binary.LittleEndian.Uint16(data[off+8 : off+10])
			off += 10
			if cnt == 0 || cnt > visits || blk == key {
				return errors.New("markov payload invalid o1 edge")
			}
			for prev := 0; prev < j; prev++ {
				if edges[prev].block == blk {
					return errors.New("markov payload duplicate o1 edge target")
				}
			}
			edges[j] = markovEdge{block: blk, count: cnt}
		}
		o1Index[key] = len(o1Pool)
		o1Pool = append(o1Pool, order1State{
			key:     key,
			visits:  visits,
			visitID: uint32(visits),
			edges:   edges,
		})
		totalEdges += ec
	}

	for i := 0; i < o2Count; i++ {
		if off+20 > len(data) {
			return errors.New("markov payload truncated in o2 header")
		}
		k := order2Key{
			prev: binary.LittleEndian.Uint64(data[off : off+8]),
			cur:  binary.LittleEndian.Uint64(data[off+8 : off+16]),
		}
		visits := binary.LittleEndian.Uint16(data[off+16 : off+18])
		ec := int(binary.LittleEndian.Uint16(data[off+18 : off+20]))
		off += 20
		if _, dup := o2Index[k]; dup {
			return fmt.Errorf("markov payload duplicate o2 key (%d,%d)", k.prev, k.cur)
		}
		if visits == 0 || visits == 0xFFFF {
			return fmt.Errorf("markov payload invalid o2 visits %d", visits)
		}
		if ec > m.cfg.MaxSuccessorsPerState || off+ec*10 > len(data) {
			return errors.New("markov payload corrupt in o2 edges")
		}
		if totalEdges+ec > m.cfg.MaxTotalEdges {
			return fmt.Errorf("markov payload total edges %d exceeds max %d", totalEdges+ec, m.cfg.MaxTotalEdges)
		}
		edges := make([]markovEdge, ec)
		for j := 0; j < ec; j++ {
			blk := binary.LittleEndian.Uint64(data[off : off+8])
			cnt := binary.LittleEndian.Uint16(data[off+8 : off+10])
			off += 10
			if cnt == 0 || cnt > visits || blk == k.cur {
				return errors.New("markov payload invalid o2 edge")
			}
			for prev := 0; prev < j; prev++ {
				if edges[prev].block == blk {
					return errors.New("markov payload duplicate o2 edge target")
				}
			}
			edges[j] = markovEdge{block: blk, count: cnt}
		}
		o2Index[k] = len(o2Pool)
		o2Pool = append(o2Pool, order2State{
			key:     k,
			visits:  visits,
			visitID: uint32(visits),
			edges:   edges,
		})
		totalEdges += ec
	}

	if off != len(data) {
		return fmt.Errorf("markov payload has %d unexpected trailing bytes", len(data)-off)
	}

	m.o1Index = o1Index
	m.o1Pool = o1Pool
	m.o1Hand = 0
	m.o2Index = o2Index
	m.o2Pool = o2Pool
	m.o2Hand = 0
	m.totalEdges = totalEdges
	// Advance opSeq past markovRecentProtectOps so loaded prior-boot states (lastOp==0)
	// age out before newly trained post-boot app chains if globalDecayLocked ever triggers.
	if m.opSeq < markovRecentProtectOps {
		m.opSeq = markovRecentProtectOps
	}
	m.burst = m.burst[:0]
	m.hasLastRead = false
	m.seqRunLen = 0
	return nil
}

func minInt(a, b int) int {
	if a < b {
		return a
	}
	return b
}

func minUint64(a, b uint64) uint64 {
	if a < b {
		return a
	}
	return b
}
