package main

import (
	"flag"
	"fmt"
	"log"
	"os"
	"path/filepath"
	"time"

	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/tuner"
)

func runServiceLoop(stopCh <-chan struct{}) {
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
	defer client.Close()

	// 2. Discover active HDD OS volume (typically C:)
	osDrive := os.Getenv("SystemDrive")
	if osDrive == "" {
		osDrive = "C:"
	}

	if vol, _, err := tuner.MatchVolumeForDrive(client, osDrive); err == nil && (vol.Flags&ioctl.VolFlagCachingActive) != 0 {
		// 2a. Attach & auto-recover L2 Sequential CoW Write-Log (crash recovery runs automatically in kernel!)
		if cowPath, nExt, cerr := tuner.AttachCowForDrive(client, osDrive, tuner.DefaultCowSizeMB, false); cerr == nil {
			log.Printf("Attached L2 Sequential CoW Write-Log on %s (%s, %d extent(s))", osDrive, cowPath, nExt)
		} else {
			log.Printf("CoW log attach note on %s: %v", osDrive, cerr)
		}

		// 2b. Stream Persistent Outer-Track HotPack sequentially at ~200 MB/s into L1 RAM T2!
		if resp, herr := tuner.LoadHotPackForDrive(client, osDrive); herr == nil && resp.BlocksProcessed > 0 {
			log.Printf("Cold-boot HotPack preloaded %d hot 16 KiB blocks (%.1f MiB) into RAM T2",
				resp.BlocksProcessed, float64(resp.BlocksProcessed)*16.0/1024.0)
		} else {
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
			if blks, terr := client.GetBootTrace(vol.VolumeID, ioctl.MaxPrefetchBlocks); terr == nil && len(blks) > 0 {
				tracePath := filepath.Join(tuner.DataDirForDrive(osDrive), fmt.Sprintf("boot_trace_v%d.bin", vol.VolumeID))
				_ = tuner.SaveBootTraceFile(tracePath, blks)
			}
			if resp, _, herr := tuner.SaveHotPackForDrive(client, osDrive, tuner.DefaultHotPackSizeMB); herr == nil {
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

func main() {
	fg := flag.Bool("foreground", false, "run in foreground console mode (debug)")
	flag.Parse()

	if *fg {
		stopCh := make(chan struct{})
		runServiceLoop(stopCh)
		return
	}

	if err := runAsWindowsService("AnertiaSvc", runServiceLoop); err != nil {
		// Fallback to foreground if started directly from command prompt
		stopCh := make(chan struct{})
		runServiceLoop(stopCh)
	}
}
