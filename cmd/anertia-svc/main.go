package main

import (
	"flag"
	"fmt"
	"io"
	"log"
	"os"
	"os/signal"
	"path/filepath"
	"syscall"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/tuner"
)

func setupServiceLogger(osDrive string, foreground bool) *os.File {
	logDir := tuner.DataDirForDrive(osDrive)
	if err := os.MkdirAll(logDir, 0o755); err != nil {
		return nil
	}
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
		activeVolID   uint32
		cowAttached   bool
	)

	// Deterministic LIFO-safe teardown:
	// Normal stop detaches CoW in kernel FIRST, THEN closes lockedCow & lockedHotPack, THEN closes client.
	// Sudden taskkill /F triggers kernel IRP_MJ_CLEANUP on client -> destages & detaches CoW before releasing PFILE_OBJECT!
	defer func() {
		if cowAttached {
			if err := client.DetachCowLog(activeVolID, true); err != nil {
				log.Printf("CoW detach on shutdown note (vol #%d): %v", activeVolID, err)
			} else {
				log.Printf("Destaged and detached L2 Sequential CoW Write-Log on %s (vol #%d)", osDrive, activeVolID)
			}
			cowAttached = false
		}
		if lockedCow != nil {
			_ = lockedCow.Close()
			lockedCow = nil
		}
		if lockedHotPack != nil {
			_ = lockedHotPack.Close()
			lockedHotPack = nil
		}
		_ = client.Close()
	}()

	// 2. Discover active HDD OS volume (typically C:)
	if vol, _, err := tuner.MatchVolumeForDrive(client, osDrive); err == nil && (vol.Flags&ioctl.VolFlagCachingActive) != 0 {
		activeVolID = vol.VolumeID

		// 2a. Relocate to outermost platter LCN, hard-pin clusters (dwShareMode=0 + MARK_HANDLE_PROTECT_CLUSTERS),
		// and attach L2 Sequential CoW Write-Log with AUTO_DETACH_ON_CLOSE + BackingFileHandle!
		if lc, cerr := tuner.AttachLockedCowForDrive(client, osDrive, 0, false, true); cerr == nil {
			lockedCow = lc
			cowAttached = true
			log.Printf("Attached & pinned L2 Sequential CoW Write-Log on %s (%s) — %s",
				osDrive, lc.Path, ioctl.FormatOuterTrackSummary(lc.Metrics))
		} else {
			log.Printf("CoW log attach note on %s: %v", osDrive, cerr)
		}

		// 2b. Relocate & hard-pin anertia_hotpack.bin on outermost platter LCN (preserving any sealed HotPack!),
		// then stream cold-boot HotPack sequentially at ~200 MB/s into L1 RAM T2!
		hadHotPack := false
		if lhp, existed, lerr := tuner.PrepareAndLockHotPackForDrive(osDrive, tuner.DefaultHotPackSizeMB); lerr == nil {
			lockedHotPack = lhp
			hadHotPack = existed
			log.Printf("Pinned outer-track HotPack container on %s (%s) — %s",
				osDrive, lhp.Path, ioctl.FormatOuterTrackSummary(lhp.Metrics))
		} else {
			log.Printf("HotPack lock note on %s: %v", osDrive, lerr)
		}

		loadedHotPack := false
		if hadHotPack {
			if resp, herr := tuner.LoadHotPackLocked(client, osDrive, lockedHotPack); herr == nil && resp.BlocksProcessed > 0 {
				loadedHotPack = true
				log.Printf("Cold-boot HotPack preloaded %d hot 16 KiB blocks (%.1f MiB) into RAM T2",
					resp.BlocksProcessed, float64(resp.BlocksProcessed)*16.0/1024.0)
			}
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

	// 3. Periodic checkpoint every 30 min (seals HotPack & boot trace so sudden power loss keeps fresh warm set)
	ticker := time.NewTicker(30 * time.Minute)
	defer ticker.Stop()

	checkpoint := func(reason string) {
		if vol, _, err := tuner.MatchVolumeForDrive(client, osDrive); err == nil && (vol.Flags&ioctl.VolFlagCachingActive) != 0 {
			activeVolID = vol.VolumeID
			if blks, terr := client.GetBootTrace(vol.VolumeID, ioctl.MaxPrefetchBlocks); terr == nil && len(blks) > 0 {
				tracePath := filepath.Join(tuner.DataDirForDrive(osDrive), fmt.Sprintf("boot_trace_v%d.bin", vol.VolumeID))
				_ = tuner.SaveBootTraceFile(tracePath, blks)
			}
			if resp, herr := tuner.SaveHotPackLocked(client, osDrive, lockedHotPack); herr == nil {
				log.Printf("HotPack checkpoint (%s): sealed %d blocks (%.1f MiB)",
					reason, resp.BlocksProcessed, float64(resp.BlocksProcessed)*16.0/1024.0)
			}
		}
		_ = client.FlushVolume(ioctl.AllVolumesID, true)
	}

	for {
		select {
		case <-stopCh:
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
