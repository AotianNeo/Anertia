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
		defer logFile.Close()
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
		activeVolID   uint32
		cowAttached   bool
		mlCtrl        *ml.Controller
		mlStopCh      chan struct{}
		mlWG          sync.WaitGroup
	)

	stopML := func() {
		if mlStopCh != nil {
			close(mlStopCh)
			mlStopCh = nil
			mlWG.Wait()
		}
	}

	// Deterministic LIFO-safe teardown:
	// Stop ML goroutine FIRST, then detach CoW in kernel, THEN close lockedCow & lockedHotPack, THEN close client.
	// Sudden taskkill /F triggers kernel IRP_MJ_CLEANUP on client -> destages & detaches CoW before releasing PFILE_OBJECT!
	defer func() {
		stopML()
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
			if lockedHotPack != nil {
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
			// experience zero container-creation disk contention; shutdown prepares on demand if stopped earlier.
			log.Printf("Deferring new HotPack container preparation by 45s to keep first cold boot contention-free")
			go func() {
				timer := time.NewTimer(45 * time.Second)
				defer timer.Stop()
				select {
				case <-stopCh:
					return
				case <-timer.C:
					initAndPinHotPack("post-boot-idle")
				}
			}()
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

		// 2d. Launch pure-Go ML Control-Plane goroutine (0 impact during first 30s of boot;
		// drains trace ring every 500ms, drives Markov elevator prefetch, retrains Q10 GBDT every 60s).
		mlStorePath := filepath.Join(tuner.DataDirForDrive(osDrive), ml.ModelStoreFileName)
		mlCtrl = ml.NewController(client, ml.DefaultControllerConfig(vol.VolumeID, mlStorePath))
		mlStopCh = make(chan struct{})
		mlWG.Add(1)
		go func(ctrl *ml.Controller, ch <-chan struct{}) {
			defer mlWG.Done()
			ctrl.Run(ch)
		}(mlCtrl, mlStopCh)
	}

	// 3. Periodic checkpoint every 30 min (persists ML model & boot trace only; HotPack is sealed
	//    and armed EXCLUSIVELY on clean shutdown to prevent stale mid-session MFT replay!)
	ticker := time.NewTicker(30 * time.Minute)
	defer ticker.Stop()

	checkpoint := func(reason string) {
		if mlCtrl != nil {
			_ = mlCtrl.SaveCheckpoint(reason)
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
			stopML()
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
