package main

import (
	"flag"
	"fmt"
	"io"
	"log"
	"os"
	"os/signal"
	"path/filepath"
	"sync"
	"syscall"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/ml"
	"github.com/AotianNeo/Anertia/internal/peinject"
	"github.com/AotianNeo/Anertia/internal/tuner"
)

// cowAttachFailurePolicyRequest builds the strict 0 ms Write-Through fallback policy applied
// whenever cluster-pinned CoW attach fails on startup.
func cowAttachFailurePolicyRequest(volID uint32) ioctl.PolicyRequest {
	return ioctl.PolicyRequest{
		VolumeID:      volID,
		SetMask:       ioctl.PolicySetDeferMs | ioctl.PolicySetHonorAppFlush,
		DeferWriteMs:  0,
		HonorAppFlush: 1,
	}
}

// shouldSealHotPackOnCheckpoint enforces that Phase-0 Boot HotPack is ONLY sealed & armed
// on clean service shutdown — NEVER during periodic mid-session checkpoints while Windows
// keeps mutating NTFS MFT/files.
func shouldSealHotPackOnCheckpoint(reason string) bool {
	return reason == "shutdown"
}

type mlVolumePlan struct {
	VolumeID  uint32
	StorePath string
}

// buildActiveMLVolumePlans returns one controller plan with a distinct persisted store path
// for every active cached volume (covering split C:+D: HDDs and SSD-C: + HDD-D: systems).
func buildActiveMLVolumePlans(vols []ioctl.VolumeInfo, dataDir string, osVolID uint32, hasOSVol bool) []mlVolumePlan {
	seenVol := make(map[uint32]bool, len(vols))
	seenPath := make(map[string]bool, len(vols))
	plans := make([]mlVolumePlan, 0, len(vols))
	primaryClaimed := false

	for _, v := range vols {
		if (v.Flags & ioctl.VolFlagCachingActive) == 0 {
			continue
		}
		if seenVol[v.VolumeID] {
			continue
		}
		seenVol[v.VolumeID] = true

		isPrimary := false
		if !primaryClaimed {
			if hasOSVol && v.VolumeID == osVolID {
				isPrimary = true
				primaryClaimed = true
			} else if !hasOSVol && (v.Flags&ioctl.VolFlagSystemBoot) != 0 {
				isPrimary = true
				primaryClaimed = true
			}
		}

		storePath := ml.ModelStorePathForVolume(dataDir, v, isPrimary)
		if seenPath[storePath] {
			storePath = filepath.Join(dataDir, fmt.Sprintf("ml_model_v%d.bin", v.VolumeID))
		}
		seenPath[storePath] = true
		plans = append(plans, mlVolumePlan{
			VolumeID:  v.VolumeID,
			StorePath: storePath,
		})
	}
	return plans
}

// deferredHotPackRunner tracks the optional delayed HotPack preparation goroutine cleanly
// so shutdown can cancel and wait for it before closing handles or client IOCTL connections.
type deferredHotPackRunner struct {
	mu       sync.Mutex
	stopping bool
	cancelCh chan struct{}
	wg       sync.WaitGroup
}

func (r *deferredHotPackRunner) Start(delay time.Duration, stopCh <-chan struct{}, fn func()) {
	r.mu.Lock()
	if r.stopping {
		r.mu.Unlock()
		return
	}
	cancelCh := make(chan struct{})
	r.cancelCh = cancelCh
	r.wg.Add(1)
	r.mu.Unlock()

	go func() {
		defer r.wg.Done()
		timer := time.NewTimer(delay)
		defer timer.Stop()
		select {
		case <-stopCh:
			return
		case <-cancelCh:
			return
		case <-timer.C:
			r.mu.Lock()
			if r.stopping {
				r.mu.Unlock()
				return
			}
			r.mu.Unlock()
			fn()
		}
	}()
}

func (r *deferredHotPackRunner) StopAndWait() {
	r.mu.Lock()
	r.stopping = true
	if r.cancelCh != nil {
		close(r.cancelCh)
		r.cancelCh = nil
	}
	r.mu.Unlock()
	r.wg.Wait()
}

func (r *deferredHotPackRunner) IsStopping() bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.stopping
}

func setupServiceLogger(osDrive string, foreground bool) *os.File {
	logDir := tuner.DataDirForDrive(osDrive)
	if err := os.MkdirAll(logDir, 0o700); err != nil {
		return nil
	}
	_ = ioctl.LockdownPathSystemAdminOnly(logDir)
	logPath := filepath.Join(logDir, "anertia-svc.log")
	f, err := os.OpenFile(logPath, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		return nil
	}
	if foreground {
		log.SetOutput(io.MultiWriter(os.Stderr, f))
	} else {
		log.SetOutput(f)
	}
	return f
}

func runServiceLoop(stopCh <-chan struct{}, foreground bool) {
	osDrive := os.Getenv("SystemDrive")
	if osDrive == "" {
		osDrive = "C:"
	}
	if logFile := setupServiceLogger(osDrive, foreground); logFile != nil {
		defer func() {
			if foreground {
				log.SetOutput(os.Stderr)
			} else {
				log.SetOutput(io.Discard)
			}
			_ = logFile.Close()
		}()
	}

	// 1. Wait briefly for Anertia kernel device to appear after boot
	var client *ioctl.Client
	for i := 0; i < 15; i++ {
		c, err := ioctl.Open()
		if err == nil {
			client = c
			break
		}
		select {
		case <-stopCh:
			return
		case <-time.After(time.Second):
		}
	}
	if client == nil {
		log.Println("Anertia kernel driver not active; exiting service cleanly.")
		return
	}

	var (
		lockedCow     *ioctl.LockedClusterFile
		lockedHotPack *ioctl.LockedClusterFile
		hpMu          sync.Mutex
		hpRunner      deferredHotPackRunner
		activeVolID   uint32
		hasOSVol      bool
		cowAttached   bool
		mlCtrls       []*ml.Controller
		mlStopCh      chan struct{}
		mlWG          sync.WaitGroup
	)

	stopBackgroundWorkers := func() {
		hpRunner.StopAndWait()
		if mlStopCh != nil {
			close(mlStopCh)
			mlStopCh = nil
			mlWG.Wait()
		}
	}

	// Deterministic LIFO-safe teardown:
	// Join deferred HotPack & ALL ML goroutines FIRST, then detach CoW in kernel, THEN close
	// lockedCow & lockedHotPack, THEN close client (outer defer detaches log before closing logFile).
	// Sudden taskkill /F triggers kernel IRP_MJ_CLEANUP on client -> destages & detaches CoW before releasing PFILE_OBJECT!
	defer func() {
		stopBackgroundWorkers()
		if cowAttached {
			if err := client.DetachCowLog(activeVolID, true); err != nil {
				log.Printf("CoW detach on shutdown note (vol #%d): %v", activeVolID, err)
			} else {
				_ = peinject.DisarmBootPhase0Cow()
				log.Printf("Destaged and detached L2 Sequential CoW Write-Log on %s (vol #%d)", osDrive, activeVolID)
			}
			cowAttached = false
		}
		if lockedCow != nil {
			_ = lockedCow.Close()
			lockedCow = nil
		}
		hpMu.Lock()
		if lockedHotPack != nil {
			_ = lockedHotPack.Close()
			lockedHotPack = nil
		}
		hpMu.Unlock()
		_ = client.Close()
	}()

	// 2. Discover active HDD OS volume (typically C:)
	if vol, _, err := tuner.MatchVolumeForDrive(client, osDrive); err == nil && (vol.Flags&ioctl.VolFlagCachingActive) != 0 {
		activeVolID = vol.VolumeID
		hasOSVol = true
		if (vol.Flags & ioctl.VolFlagEarlyCowReplayed) != 0 {
			log.Printf("Kernel Boot-Start Phase-0 replayed & healed pre-crash CoW journal before NTFS mount!")
		}

		// 2a. Relocate to outermost platter LCN, hard-pin clusters (dwShareMode=0 + MARK_HANDLE_PROTECT_CLUSTERS),
		// and attach L2 Sequential CoW Write-Log with AUTO_DETACH_ON_CLOSE + BackingFileHandle!
		// P0 safety: if pinned CoW attach fails, immediately enforce 0 ms Write-Through + strict flush!
		if lc, cerr := tuner.AttachLockedCowForDrive(client, osDrive, 0, false, true); cerr == nil {
			lockedCow = lc
			cowAttached = true
			log.Printf("Attached & pinned L2 Sequential CoW Write-Log on %s (%s) — %s",
				osDrive, lc.Path, ioctl.FormatOuterTrackSummary(lc.Metrics))
		} else {
			log.Printf("CoW cluster-pinned attach failed on %s (%v); enforcing 0 ms Write-Through + strict flush!", osDrive, cerr)
			_ = client.SetPolicy(cowAttachFailurePolicyRequest(vol.VolumeID))
		}

		// 2b. Check whether Boot-Start Phase-0 already preloaded HotPack in kernel ~10s before services.exe;
		// otherwise stream any existing sealed cold-boot HotPack into L1 RAM T2 BEFORE adaptive container upgrade!
		// Always disarm BootHotPackArmed in registry immediately after boot so a crash, power loss,
		// Stop-Service, or live upgrade can never replay a stale mid-session HotPack on next boot.
		loadedHotPack := false
		if (vol.Flags & ioctl.VolFlagEarlyHotPackLoaded) != 0 {
			loadedHotPack = true
			log.Printf("Kernel Boot-Start Phase-0 already preloaded HotPack into RAM T2 (skipping duplicate user-mode load)")
		} else {
			hpPath := filepath.Join(tuner.DataDirForDrive(osDrive), tuner.HotPackFileName)
			if st, serr := os.Stat(hpPath); serr == nil && st.Size() >= int64(tuner.MinBackingSizeMB)*1024*1024 {
				if resp, herr := tuner.LoadHotPackForDrive(client, osDrive); herr == nil && resp.BlocksProcessed > 0 {
					loadedHotPack = true
					log.Printf("Cold-boot HotPack preloaded %d hot 16 KiB blocks (%.1f MiB) into RAM T2",
						resp.BlocksProcessed, float64(resp.BlocksProcessed)*16.0/1024.0)
				}
			}
		}
		_ = peinject.DisarmBootPhase0HotPack()

		hpPath := filepath.Join(tuner.DataDirForDrive(osDrive), tuner.HotPackFileName)
		hpTargetBytes := int64(tuner.AutoHotPackSizeMB(client, osDrive)) * 1024 * 1024
		hpExistsReady := false
		if st, serr := os.Stat(hpPath); serr == nil && st.Size() >= hpTargetBytes && (st.Size()%4096) == 0 {
			hpExistsReady = true
		}

		initAndPinHotPack := func(trigger string) {
			hpMu.Lock()
			defer hpMu.Unlock()
			if hpRunner.IsStopping() || lockedHotPack != nil {
				return
			}
			// Only prepare & cluster-pin the HotPack backing container mid-session;
			// sealing & arming BootHotPackArmed=1 happens EXCLUSIVELY on clean shutdown!
			if lhp, _, lerr := tuner.PrepareAndLockHotPackForDrive(client, osDrive, 0); lerr == nil {
				lockedHotPack = lhp
				log.Printf("Pinned HotPack container (%s) on %s (%s, %.0f MiB) — %s",
					trigger, osDrive, lhp.Path, float64(lhp.Metrics.FileBytes)/(1024.0*1024.0),
					ioctl.FormatOuterTrackSummary(lhp.Metrics))
			} else {
				log.Printf("HotPack lock note (%s) on %s: %v", trigger, osDrive, lerr)
			}
		}

		if hpExistsReady {
			// Existing container: zero allocation/copy I/O, pin clusters immediately (< 2 ms).
			initAndPinHotPack("startup")
		} else {
			// First-ever boot (or container upgrade): defer allocation/pinning by 45s so Windows boot reads
			// experience zero container-creation disk contention; tracked via hpRunner so shutdown joins cleanly.
			log.Printf("Deferring new HotPack container preparation by 45s to keep first cold boot contention-free")
			hpRunner.Start(45*time.Second, stopCh, func() {
				initAndPinHotPack("post-boot-idle")
			})
		}
		if !loadedHotPack {
			// Fallback: replay saved boot hotset LBA trace if HotPack isn't sealed yet
			tracePath := filepath.Join(tuner.DataDirForDrive(osDrive), fmt.Sprintf("boot_trace_v%d.bin", vol.VolumeID))
			if blks, terr := tuner.LoadBootTraceFile(tracePath); terr == nil && len(blks) > 0 {
				if perr := client.PrefetchBlocks(vol.VolumeID, blks); perr == nil {
					log.Printf("Replayed %d boot-trace blocks sequentially into RAM", len(blks))
				}
			}
		}

		// 2c. Apply one-time non-destructive Windows 10/11 HDD relief tweaks
		marker := filepath.Join(tuner.DataDirForDrive(osDrive), ".tuned_v1")
		if _, merr := os.Stat(marker); os.IsNotExist(merr) {
			actions := tuner.ApplyWinHddReliefTweaks()
			log.Printf("Applied Win10/11 HDD relief tweaks: %v", actions)
			_ = os.MkdirAll(filepath.Dir(marker), 0o755)
			_ = os.WriteFile(marker, []byte("ok\n"), 0o600)
		}
	}

	// 2d. Launch pure-Go ML Control-Plane goroutines for EVERY active cached HDD volume
	// (covers C:+D: multi-partition OS HDDs AND SSD-C: + HDD-D: secondary-disk systems!).
	if vols, verr := client.ListVolumes(); verr == nil {
		plans := buildActiveMLVolumePlans(vols, tuner.DataDirForDrive(osDrive), activeVolID, hasOSVol)
		if len(plans) > 0 {
			mlStopCh = make(chan struct{})
			for _, plan := range plans {
				ctrl := ml.NewController(client, ml.DefaultControllerConfig(plan.VolumeID, plan.StorePath))
				mlCtrls = append(mlCtrls, ctrl)
				mlWG.Add(1)
				go func(c *ml.Controller, ch <-chan struct{}) {
					defer mlWG.Done()
					c.Run(ch)
				}(ctrl, mlStopCh)
				log.Printf("Started ML control-plane controller for vol #%d (store=%s)", plan.VolumeID, plan.StorePath)
			}
		}
	}

	// 3. Periodic checkpoint every 30 min (persists ML models & boot trace only; HotPack is sealed
	//    and armed EXCLUSIVELY on clean shutdown to prevent stale mid-session MFT replay!)
	ticker := time.NewTicker(30 * time.Minute)
	defer ticker.Stop()

	checkpoint := func(reason string) {
		for _, ctrl := range mlCtrls {
			_ = ctrl.SaveCheckpoint(reason)
		}
		if vol, _, err := tuner.MatchVolumeForDrive(client, osDrive); err == nil && (vol.Flags&ioctl.VolFlagCachingActive) != 0 {
			activeVolID = vol.VolumeID
			if blks, terr := client.GetBootTrace(vol.VolumeID, ioctl.MaxPrefetchBlocks); terr == nil && len(blks) > 0 {
				tracePath := filepath.Join(tuner.DataDirForDrive(osDrive), fmt.Sprintf("boot_trace_v%d.bin", vol.VolumeID))
				_ = tuner.SaveBootTraceFile(tracePath, blks)
			}
			if shouldSealHotPackOnCheckpoint(reason) {
				hpMu.Lock()
				if lockedHotPack == nil {
					if lhp, _, lerr := tuner.PrepareAndLockHotPackForDrive(client, osDrive, 0); lerr == nil {
						lockedHotPack = lhp
						log.Printf("Pinned HotPack container (%s) on %s (%s, %.0f MiB) — %s",
							reason, osDrive, lhp.Path, float64(lhp.Metrics.FileBytes)/(1024.0*1024.0),
							ioctl.FormatOuterTrackSummary(lhp.Metrics))
					}
				}
				lhpCur := lockedHotPack
				hpMu.Unlock()
				if resp, herr := tuner.SaveHotPackLocked(client, osDrive, lhpCur); herr == nil {
					log.Printf("HotPack checkpoint (%s): sealed %d blocks (%.1f MiB)",
						reason, resp.BlocksProcessed, float64(resp.BlocksProcessed)*16.0/1024.0)
				}
			}
		}
		_ = client.FlushVolume(ioctl.AllVolumesID, true)
	}

	for {
		select {
		case <-stopCh:
			stopBackgroundWorkers()
			checkpoint("shutdown")
			return
		case <-ticker.C:
			checkpoint("periodic")
		}
	}
}

func runForegroundWithSignals() {
	stopCh := make(chan struct{})
	sigCh := make(chan os.Signal, 1)
	signal.Notify(sigCh, os.Interrupt, syscall.SIGTERM)
	go func() {
		<-sigCh
		close(stopCh)
	}()
	runServiceLoop(stopCh, true)
}

func main() {
	fg := flag.Bool("foreground", false, "run in foreground console mode (debug)")
	flag.Parse()

	if *fg {
		runForegroundWithSignals()
		return
	}

	if err := runAsWindowsService(tuner.ServiceName, func(stopCh <-chan struct{}) {
		runServiceLoop(stopCh, false)
	}); err != nil {
		// Fallback to foreground if started directly from command prompt
		runForegroundWithSignals()
	}
}
