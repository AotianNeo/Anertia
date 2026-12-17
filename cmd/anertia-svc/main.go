package main

import (
	"errors"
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
		SetMask:       ioctl.PolicySetDeferMs | ioctl.PolicySetHonorAppFlush | ioctl.PolicyCowFallback,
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

// Called only after the private state directory has been verified. Never
// truncate a prior log or follow a link when reopening it after a restart.
func openServiceLog(dir string) (*os.File, error) {
	path := filepath.Join(dir, "anertia-svc.log")
	flags := os.O_WRONLY | os.O_APPEND
	f, err := os.OpenFile(path, flags|os.O_CREATE|os.O_EXCL, 0o600)
	if !errors.Is(err, os.ErrExist) {
		return f, err
	}
	info, err := os.Lstat(path)
	if err != nil {
		return nil, err
	}
	if !info.Mode().IsRegular() {
		return nil, fmt.Errorf("service log must be a regular file")
	}
	if err := ioctl.LockdownStateFile(path); err != nil {
		return nil, err
	}
	return os.OpenFile(path, flags, 0)
}

func setupServiceLogger(dir string, foreground bool) *os.File {
	f, err := openServiceLog(dir)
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
	dataDir := tuner.DataDirForDrive(osDrive)
	dirErr := ioctl.EnsurePrivateStateDir(dataDir)
	if dirErr != nil {
		log.Printf("Private state directory unavailable: %v", dirErr)
	} else if logFile := setupServiceLogger(dataDir, foreground); logFile != nil {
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

	if gs, err := client.GetGlobalStatus(); err != nil || gs.ABIVersion != ioctl.ABIVersion {
		log.Printf("Driver ABI check failed (got %d, need %d, error %v). Upgrade the driver and restart Windows.", gs.ABIVersion, ioctl.ABIVersion, err)
		_ = client.Close()
		return
	}

	if dirErr != nil {
		// Leave all existing files and boot records untouched. Even when the
		// machine requests aggressive caching, do not defer unjournaled writes.
		if vol, _, err := tuner.MatchVolumeForDrive(client, osDrive); err == nil && vol.Flags&ioctl.VolFlagCachingActive != 0 {
			if err := client.SetPolicy(cowAttachFailurePolicyRequest(vol.VolumeID)); err != nil {
				log.Printf("Unable to enforce write-through on %s: %v", osDrive, err)
			}
		}
		_ = client.Close()
		return
	}

	var (
		lockedCow    *ioctl.LockedClusterFile
		activeSerial uint64
		hpRunner     deferredHotPackRunner
		activeVolID  uint32
		hasOSVol     bool
		cowAttached  bool
		mlCtrls      []*ml.Controller
		mlStopCh     chan struct{}
		mlWG         sync.WaitGroup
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
	// the CoW file and finally the client.
	// Sudden taskkill /F triggers kernel IRP_MJ_CLEANUP on client -> destages & detaches CoW before releasing PFILE_OBJECT!
	defer func() {
		stopBackgroundWorkers()
		if cowAttached {
			if err := client.DetachCowLog(activeVolID, true); err != nil {
				log.Printf("CoW detach on shutdown note (vol #%d): %v", activeVolID, err)
			} else {
				// Successful detach disarms the matching map in the kernel.
				log.Printf("Destaged and detached L2 Sequential CoW Write-Log on %s (vol #%d)", osDrive, activeVolID)
			}
			cowAttached = false
		}
		if lockedCow != nil {
			_ = lockedCow.Close()
			lockedCow = nil
		}
		_ = client.Close()
	}()

	// 2. Discover active HDD OS volume (typically C:)
	if vol, d, err := tuner.MatchNTFSVolumeForDrive(client, osDrive); err == nil && (vol.Flags&ioctl.VolFlagCachingActive) != 0 {
		activeVolID = vol.VolumeID
		activeSerial = d.NtfsSerialNumber
		hasOSVol = true
		if vol.Flags&ioctl.VolFlagEarlyCowUnavailable != 0 {
			log.Printf("WARNING: early CoW recovery was unavailable on %s. Only an existing journal verified clean by the driver can be attached.", osDrive)
		}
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
			if err := client.SetPolicy(cowAttachFailurePolicyRequest(vol.VolumeID)); err != nil {
				log.Printf("Could not enforce strict write-through on %s: %v", osDrive, err)
			}
		}

		// Phase-0 and user-mode loads both use the index as read hints only.
		// A missing or unusable index falls back to the existing boot trace.
		loadedHotPack := vol.Flags&ioctl.VolFlagEarlyHotPackLoaded != 0
		hpPath := filepath.Join(tuner.DataDirForDrive(osDrive), tuner.HotPackFileName)
		st, statErr := os.Stat(hpPath)
		ready := statErr == nil && st.Size() >= int64(tuner.MinBackingSizeMB)<<20 && st.Size()%4096 == 0
		if loadedHotPack {
			log.Printf("Kernel Phase-0 accepted the HotPack index for prefetch")
		} else if ready {
			resp, err := tuner.LoadHotPackForDrive(client, osDrive)
			if err != nil {
				log.Printf("HotPack load on %s: %v", osDrive, err)
			} else if resp.BlocksProcessed > 0 {
				loadedHotPack = true
				log.Printf("HotPack prefetched %d current volume blocks on %s", resp.BlocksProcessed, osDrive)
			}
		} else if statErr != nil && !os.IsNotExist(statErr) {
			log.Printf("HotPack stat on %s: %v", osDrive, statErr)
		}
		if vol.Flags&ioctl.VolFlagSystemBoot != 0 {
			if err := peinject.DisarmBootPhase0HotPackForVolume(vol.VolumeBytes, d.NtfsSerialNumber); err != nil {
				log.Printf("HotPack boot map disarm on %s: %v", osDrive, err)
			}
		}

		// Allow explicit CLI loads/saves while the service is idle. Each
		// transfer pins and verifies its own fresh mapping. Never retain an
		// unprotected physical offset between preparation and shutdown.
		if !ready || !loadedHotPack {
			hpRunner.Start(45*time.Second, stopCh, func() {
				if hpRunner.IsStopping() {
					return
				}
				// Rebuild an old fragmented layout only when its current map
				// cannot be used for a 1..4 extent read. A concurrent CLI
				// save may already have repaired or created the container.
				if hp, err := ioctl.OpenAndLockFileClusters(osDrive, hpPath); err == nil {
					_, mapErr := tuner.HotPackIndexExtents(vol, d, hp)
					usable := mapErr == nil
					_ = hp.Close()
					if usable {
						return
					}
				}
				hp, _, err := tuner.PrepareAndLockHotPackForDrive(client, osDrive, 0)
				if err != nil {
					log.Printf("HotPack preparation on %s: %v", osDrive, err)
					return
				}
				log.Printf("Prepared HotPack index on %s, %d extent(s)", osDrive, len(hp.Metrics.Extents))
				if err := hp.Close(); err != nil {
					log.Printf("HotPack close: %v", err)
				}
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
		if _, merr := os.Lstat(marker); os.IsNotExist(merr) {
			actions := tuner.ApplyWinHddReliefTweaks()
			log.Printf("Applied Win10/11 HDD relief tweaks: %v", actions)
			f, err := os.OpenFile(marker, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
			if err == nil {
				_, err = f.WriteString("ok\n")
				err = errors.Join(err, f.Close())
			}
			if err != nil {
				log.Printf("Could not record tuning result: %v", err)
			}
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
		vol, d, matchErr := tuner.MatchNTFSVolumeForDrive(client, osDrive)
		if hasOSVol && matchErr == nil && vol.VolumeID == activeVolID && d.NtfsSerialNumber == activeSerial && vol.Flags&ioctl.VolFlagCachingActive != 0 {
			if blks, terr := client.GetBootTrace(vol.VolumeID, ioctl.MaxPrefetchBlocks); terr == nil && len(blks) > 0 {
				tracePath := filepath.Join(tuner.DataDirForDrive(osDrive), fmt.Sprintf("boot_trace_v%d.bin", vol.VolumeID))
				if err := tuner.SaveBootTraceFile(tracePath, blks); err != nil {
					log.Printf("Boot trace checkpoint: %v", err)
				}
			}
			if shouldSealHotPackOnCheckpoint(reason) {
				// Reuse an already prepared file without doing a bitmap scan
				// during shutdown. Re-pin after any intervening CLI operation.
				hpPath := filepath.Join(tuner.DataDirForDrive(osDrive), tuner.HotPackFileName)
				hp, err := ioctl.OpenAndLockFileClusters(osDrive, hpPath)
				if errors.Is(err, os.ErrNotExist) {
					hp, _, err = tuner.PrepareAndLockHotPackForDrive(client, osDrive, 0)
				}
				if err != nil {
					log.Printf("HotPack lock on %s: %v", osDrive, err)
				} else {
					resp, saveErr := tuner.SaveHotPackLocked(client, osDrive, hp)
					if saveErr != nil {
						log.Printf("HotPack checkpoint on %s: %v", osDrive, saveErr)
					} else {
						log.Printf("HotPack checkpoint on %s: %d hints (file has %d extent(s))", osDrive, resp.BlocksProcessed, len(hp.Metrics.Extents))
					}
					if err := hp.Close(); err != nil {
						log.Printf("HotPack close: %v", err)
					}
				}
			}
		} else if hasOSVol {
			log.Printf("Skipping boot checkpoint because %s no longer matches the startup volume (query error %v)", osDrive, matchErr)
		}
		if err := client.FlushVolume(ioctl.AllVolumesID, true); err != nil {
			log.Printf("Cache flush (%s): %v", reason, err)
		}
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
