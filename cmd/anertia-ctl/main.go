package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"github.com/AotianNeo/Anertia/internal/bench"
	"github.com/AotianNeo/Anertia/internal/ioctl"
	"github.com/AotianNeo/Anertia/internal/ml"
	"github.com/AotianNeo/Anertia/internal/peinject"
	"github.com/AotianNeo/Anertia/internal/tuner"
)

func formatBytes(b uint64) string {
	switch {
	case b >= 1024*1024*1024:
		return fmt.Sprintf("%.2f GiB", float64(b)/(1024*1024*1024))
	case b >= 1024*1024:
		return fmt.Sprintf("%.1f MiB", float64(b)/(1024*1024))
	case b >= 1024:
		return fmt.Sprintf("%.1f KiB", float64(b)/1024)
	default:
		return fmt.Sprintf("%d B", b)
	}
}

func formatFlags(f uint32) string {
	var parts []string
	if (f & ioctl.VolFlagRotational) != 0 {
		parts = append(parts, "HDD")
	} else {
		parts = append(parts, "SSD/NVMe")
	}
	if (f & ioctl.VolFlagCachingActive) != 0 {
		parts = append(parts, "ACTIVE")
	} else {
		parts = append(parts, "PASS-THROUGH")
	}
	if (f & ioctl.VolFlagDeferWrite) != 0 {
		parts = append(parts, "DEFER-WRITE")
	}
	if (f & ioctl.VolFlagCowLogAttached) != 0 {
		parts = append(parts, "SEQ-COW-LOG")
	}
	if (f & ioctl.VolFlagCowPinned) != 0 {
		parts = append(parts, "COW-PINNED")
	}
	if (f & ioctl.VolFlagPaused) != 0 {
		parts = append(parts, "PAUSED")
	}
	if (f & ioctl.VolFlagLowMemShrink) != 0 {
		parts = append(parts, "LOW-MEM-SHRUNK")
	}
	if (f & ioctl.VolFlagHasPaging) != 0 {
		parts = append(parts, "PAGING-SAFE")
	}
	if (f & ioctl.VolFlagSystemBoot) != 0 {
		parts = append(parts, "SYSTEM_BOOT")
	}
	if (f & ioctl.VolFlagSystemDisk) != 0 {
		parts = append(parts, "SYSTEM_DISK")
	}
	if (f & ioctl.VolFlagEarlyCowUnavailable) != 0 {
		parts = append(parts, "EARLY_COW_UNAVAILABLE")
	}
	if (f & ioctl.VolFlagEarlyCowReplayed) != 0 {
		parts = append(parts, "EARLY_COW_REPLAYED")
	}
	if (f & ioctl.VolFlagEarlyHotPackLoaded) != 0 {
		parts = append(parts, "EARLY_HOTPACK_LOADED")
	}
	if (f & ioctl.VolFlagPowerBatteryOK) != 0 {
		parts = append(parts, "POWER_BATTERY_OK")
	}
	if (f & ioctl.VolFlagPowerSafeDesktop) != 0 {
		parts = append(parts, "POWER_SAFE_DESKTOP")
	}
	if (f & ioctl.VolFlagPowerLowBatteryWT) != 0 {
		parts = append(parts, "POWER_LOW_BATTERY_WT")
	}
	if (f & ioctl.VolFlagMLEnabled) != 0 {
		parts = append(parts, "ML-ACTIVE")
	}
	return strings.Join(parts, " | ")
}

func formatMLSummaryLine(st ioctl.MLStats) string {
	state := "OFF (Pure ARC)"
	if st.MLEnabled != 0 {
		state = "ON"
	}
	verStr := "v0/builtin"
	if st.ModelVersion > 0 {
		verStr = fmt.Sprintf("v%d", st.ModelVersion)
	}
	prefPct := 0.0
	if st.PrefetchIssued > 0 {
		prefPct = 100.0 * float64(st.PrefetchHits) / float64(st.PrefetchIssued)
	}
	cbSuffix := ""
	if st.CircuitBreakerLvl > 0 {
		cbSuffix = fmt.Sprintf(" [CB-L%d]", st.CircuitBreakerLvl)
	}
	return fmt.Sprintf("%s (%s)%s | admit=%d, bypass=%d (false=%d), evict_rescues=%d | prefetch=%d (hits=%d, %.1f%%)",
		state, verStr, cbSuffix, st.Admitted, st.Bypassed, st.ShadowFalseBypass,
		st.EvictRescues, st.PrefetchIssued, st.PrefetchHits, prefPct)
}

func usage() {
	fmt.Println(`Anertia v1.3.0 — Zero-Inertia Kernel Storage Phase-Transition Engine for Windows 7 SP1 / 8.1 / 10 / 11 & WinPE

Usage:
  anertia-ctl status [--json]                       Show RAM budget, hit rate, CoW, HotPack, ML & power-tier stats
  anertia-ctl ml-status [--drive C:] [--json]       Show detailed ML GBDT, circuit-breaker & Markov prefetch stats
  anertia-ctl ml-toggle --enable | --disable [--reset-default] [--drive C:]
                                                    Toggle kernel ML data-plane live (ON vs Pure ARC A/B testing)
  anertia-ctl outer-status [--drive C:] [--json]    Inspect physical outer-track LBA/LCN placement & cluster locks
  anertia-ctl verify-lock [--drive C:] [--json]     Verify MARK_HANDLE_PROTECT_CLUSTERS & exclusive CoW file lock
  anertia-ctl bench [--drive C:] [--threads 16] [--size-mb 256] [--ops 16000]
                                                    Run unbuffered (FILE_FLAG_NO_BUFFERING) A/B benchmark & torture
  anertia-ctl flush [--destage]                     Flush all dirty writes in LBA elevator order
  anertia-ctl pause | resume [--drive D:]           Pause or resume one cached volume or all by default
  anertia-ctl policy [--drive D:] [--max-mb <N|0>] [--defer-ms <N>] [--strict-flush 0|1]
  anertia-ctl policy --max-mb <N|0> --persist       Save global L1 target (0=auto)
  anertia-ctl policy --strict-flush 0|1 --persist  Set pinned CoW flush path (0=journal, 1=home)
  anertia-ctl policy --power-mode auto|aggressive|safe-desktop
                                                    Set the global power policy
  anertia-ctl power-sim --tier real|battery-ok|safe-desktop|low-battery
                                                    Simulate battery/UPS/low-battery power tiers live
  anertia-ctl cow-enable [--drive C:] [--size-mb 0] [--force-outer] [--format]
                                                    Attach a new or verified clean pinned journal on the system drive
  anertia-ctl cow-rebind --drive C: --previous-serial 0x... [--confirm-layout-change]
                                                    Retire a stale boot map after checking the clean journal
  anertia-ctl cow-disable [--drive C:]              Destage & detach L2 Sequential CoW Write-Log
  anertia-ctl hotpack-save [--drive C:] [--size-mb 0] [--force-outer]
                                                    Save HotPack hints in 1..4 extents for boot prefetch
  anertia-ctl hotpack-load [--drive C:]             Prefetch live volume data using HotPack hints
  anertia-ctl tune                                  Apply safe Win10/Win11 HDD background-I/O relief
  anertia-ctl inject [--target C:] [--pkg-dir .] [--power-mode auto|aggressive|safe-desktop]
                                                    WinPE offline injection right after WIM apply!
  anertia-ctl uninject [--target C:] [--force]      WinPE offline rollback
  anertia-ctl install-live [--pkg-dir .] [--power-mode auto|aggressive|safe-desktop]
                                                    Install into live Windows 10/11 (Admin)
  anertia-ctl uninstall-live [--force]              Remove from live Windows (Admin)
  --force is for boot recovery only. It retains files and removes service and filter registrations.
  Bypassing journal recovery can lose pending writes. Preserve the volume before continuing.`)
}

func cmdStatus(args []string) int {
	fs := flag.NewFlagSet("status", flag.ExitOnError)
	asJSON := fs.Bool("json", false, "output JSON")
	_ = fs.Parse(args)

	c, err := ioctl.Open()
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	defer c.Close()

	gs, err := c.GetGlobalStatus()
	if err != nil {
		fmt.Fprintf(os.Stderr, "error querying global status: %v\n", err)
		return 1
	}
	if err := ioctl.CheckDriverABI(gs); err != nil {
		fmt.Fprintln(os.Stderr, err)
		return 1
	}
	vols, err := c.ListVolumes()
	if err != nil {
		fmt.Fprintf(os.Stderr, "error listing volumes: %v\n", err)
		return 1
	}

	outerByVol := make(map[uint32]tuner.DriveOuterStatus)
	mlByVol := make(map[uint32]ioctl.MLStats)
	ioByVol := make(map[uint32]ioctl.IOStats)
	for _, v := range vols {
		if (v.Flags & ioctl.VolFlagCachingActive) == 0 {
			continue
		}
		if dl := tuner.FindDriveForVolume(v); dl != "" {
			if st, serr := tuner.InspectDriveOuterStatus(c, dl); serr == nil {
				outerByVol[v.VolumeID] = st
			}
		}
		if gs.GlobalFlags&ioctl.GlobalIOStats != 0 {
			if stats, err := c.GetIOStats(v.VolumeID); err == nil {
				ioByVol[v.VolumeID] = stats
			}
		}
		if mst, merr := c.GetMLStats(v.VolumeID); merr == nil {
			mlByVol[v.VolumeID] = mst
		}
	}

	if *asJSON {
		enc := json.NewEncoder(os.Stdout)
		enc.SetIndent("", "  ")
		_ = enc.Encode(map[string]any{
			"global":       gs,
			"volumes":      vols,
			"outer_tracks": outerByVol,
			"ml_stats":     mlByVol,
			"io_stats":     ioByVol,
		})
		return 0
	}

	fmt.Printf("=== Anertia v%d.%d.%d Zero-Inertia Storage Engine Status ===\n", gs.VersionMajor, gs.VersionMinor, gs.VersionPatch)
	fmt.Printf("System RAM      : %s\n", formatBytes(gs.TotalPhysicalRamBytes))
	if gs.GlobalFlags&ioctl.GlobalLegacyRAM != 0 {
		fmt.Println("Legacy MaxRamMB is a per-volume limit. Use policy --max-mb N --persist to select a shared pool.")
	}
	fmt.Printf("Elastic Cache   : %s used / %s budget (Dirty: %s)\n",
		formatBytes(gs.TotalCacheUsedBytes), formatBytes(gs.TotalCacheBudgetBytes), formatBytes(gs.TotalDirtyBytes))
	fmt.Printf("Volumes         : %d detected (%d active HDD accelerated) | Low-Mem Shrinks: %d\n\n",
		gs.VolumeCount, gs.ActiveHddVolumes, gs.LowMemoryEvents)

	for _, v := range vols {
		totalReads := v.ReadHits + v.ReadMisses + v.ReadPartialHits
		hitPct := 0.0
		if totalReads > 0 {
			hitPct = 100.0 * float64(v.ReadHits) / float64(totalReads)
		}
		driveLabel := ""
		if st, ok := outerByVol[v.VolumeID]; ok && st.DriveLetter != "" {
			driveLabel = " (" + st.DriveLetter + ")"
		}
		fmt.Printf("[Vol #%d%s | Disk %d Part %d | %s] %s\n",
			v.VolumeID, driveLabel, v.DiskNumber, v.PartitionNumber, formatBytes(v.VolumeBytes), formatFlags(v.Flags))
		if (v.Flags & ioctl.VolFlagCachingActive) != 0 {
			fmt.Printf("  L1 RAM        : used %s / target %s | Dirty: %s | Defer: %d ms\n",
				formatBytes(v.CacheUsedBytes), formatBytes(v.CacheBudgetBytes),
				formatBytes(v.DirtyBytes), v.DeferWriteMs)
			if v.Flags&ioctl.VolFlagCowLogAttached != 0 {
				if v.Flags&ioctl.VolFlagHonorAppFlush != 0 {
					fmt.Println("  App flush     : strict home write")
				} else {
					fmt.Println("  App flush     : CoW journal and device flush")
				}
			}
			fmt.Printf("  Reads         : %.1f%% hit (hits=%d, partial=%d, misses=%d, boot_trace=%d)\n",
				hitPct, v.ReadHits, v.ReadPartialHits, v.ReadMisses, v.BootTraceCount)
			fmt.Printf("  Writes        : absorbed=%d, coalesced=%d, elevator_flushes=%d (%d blks), bypass=%d, paging=%d\n",
				v.WriteAbsorbed, v.WriteCoalesced, v.ElevatorFlushes, v.ElevatorBlocksFlushed,
				v.WriteAroundBypass, v.PagingBypassWrites)
			if v.CowSegmentsWritten > 0 || (v.Flags&ioctl.VolFlagCowLogAttached) != 0 {
				fmt.Printf("  L2 Seq CoW    : segments=%d, logged=%d, destaged=%d, read_hits=%d\n",
					v.CowSegmentsWritten, v.CowBlocksLogged, v.CowBlocksDestaged, v.CowReadHits)
			}
			if io, ok := ioByVol[v.VolumeID]; ok {
				fmt.Printf("  Read requests : inline_hits=%d, inline_bypasses=%d, worker=%d, scan_bypasses=%d\n",
					io.InlineHits, io.InlineBypasses, io.WorkerReads, io.ScanBypasses)
				fmt.Printf("  I/O paths     : packet_allocations=%d, packet_reuses=%d, range_waits=%d\n",
					io.PacketAllocations, io.PacketReuses, io.RangeWaits)
			}
			if mst, ok := mlByVol[v.VolumeID]; ok {
				fmt.Printf("  ML Engine     : %s\n", formatMLSummaryLine(mst))
			}
			if st, ok := outerByVol[v.VolumeID]; ok {
				if st.CowPresent {
					fmt.Printf("  Outer CoW     : %s\n", ioctl.FormatOuterTrackSummary(st.CowMetrics))
				}
				if st.HotPackPresent {
					fmt.Printf("  Outer HotPack : %s\n", ioctl.FormatOuterTrackSummary(st.HotPackMetrics))
				}
			}
		}
	}
	return 0
}

func cmdOuterStatus(args []string) int {
	fs := flag.NewFlagSet("outer-status", flag.ExitOnError)
	drive := fs.String("drive", "C:", "target HDD drive letter")
	asJSON := fs.Bool("json", false, "output JSON")
	_ = fs.Parse(args)

	c, _ := ioctl.Open()
	if c != nil {
		defer c.Close()
	}

	st, err := tuner.InspectDriveOuterStatus(c, *drive)
	if err != nil {
		fmt.Fprintf(os.Stderr, "outer-status error: %v\n", err)
		return 1
	}

	if *asJSON {
		enc := json.NewEncoder(os.Stdout)
		enc.SetIndent("", "  ")
		_ = enc.Encode(st)
		return 0
	}

	fmt.Printf("=== Anertia Outer-Platter Placement & Cluster Pinning (%s) ===\n", st.DriveLetter)
	if st.VolumeFound {
		fmt.Printf("Kernel Volume   : Vol #%d (%s)\n", st.VolumeID, formatFlags(st.VolumeFlags))
	}
	if st.CowPresent {
		fmt.Printf("CoW Journal     : %s (%s)\n", st.CowMetrics.FilePath, formatBytes(st.CowMetrics.FileBytes))
		fmt.Printf("  Placement     : %s\n", ioctl.FormatOuterTrackSummary(st.CowMetrics))
		fmt.Printf("  Kernel Pinned : %v | User Cluster Lock: %v\n", st.CowPinned, st.CowMetrics.ClusterProtected)
	} else {
		fmt.Printf("CoW Journal     : not allocated yet\n")
	}
	if st.HotPackPresent {
		fmt.Printf("HotPack File    : %s (%s)\n", st.HotPackMetrics.FilePath, formatBytes(st.HotPackMetrics.FileBytes))
		fmt.Printf("  Placement     : %s\n", ioctl.FormatOuterTrackSummary(st.HotPackMetrics))
		fmt.Printf("  Cluster Lock  : %v\n", st.HotPackMetrics.ClusterProtected)
	} else {
		fmt.Printf("HotPack File    : not allocated yet\n")
	}
	return 0
}

func cmdVerifyLock(args []string) int {
	fs := flag.NewFlagSet("verify-lock", flag.ExitOnError)
	drive := fs.String("drive", "C:", "target HDD drive letter")
	asJSON := fs.Bool("json", false, "output JSON")
	_ = fs.Parse(args)

	rep, err := tuner.VerifyDriveCowLock(*drive)
	if err != nil {
		fmt.Fprintf(os.Stderr, "verify-lock error: %v\n", err)
		return 1
	}

	if *asJSON {
		enc := json.NewEncoder(os.Stdout)
		enc.SetIndent("", "  ")
		_ = enc.Encode(rep)
		if rep.Verified() {
			return 0
		}
		return 1
	}

	fmt.Printf("=== Anertia Hard Cluster Lock Diagnostic (%s) ===\n", rep.FilePath)
	if rep.Metrics.ExtentCount > 0 {
		fmt.Printf("Outer Placement         : %s\n", ioctl.FormatOuterTrackSummary(rep.Metrics))
	}
	fmt.Printf("1. External Read Open   : blocked=%v (%s)\n", rep.ExclusiveOpenBlocked, rep.ExclusiveOpenErr)
	fmt.Printf("2. External Write/Del   : blocked=%v (%s)\n", rep.WriteDeleteBlocked, rep.WriteDeleteErr)
	if rep.MoveFileAttempted {
		fmt.Printf("3. Defrag FSCTL_MOVE    : blocked=%v (%s)\n", rep.MoveFileBlocked, rep.MoveFileErr)
	} else {
		fmt.Printf("3. Defrag FSCTL_MOVE    : skipped (metadata open unavailable or non-NTFS)\n")
	}
	fmt.Printf("4. Kernel COW-PINNED    : %v\n", rep.KernelCowPinned)

	if rep.Verified() {
		fmt.Println("[LOCK_VERIFIED] CoW clusters are exclusively locked and immovable against external open/delete/defrag!")
		return 0
	}
	fmt.Fprintln(os.Stderr, "[LOCK_NOT_ACTIVE] CoW backing file is not exclusively cluster-locked (is AnertiaSvc running?)")
	return 1
}

func cmdMLStatus(args []string) int {
	fs := flag.NewFlagSet("ml-status", flag.ExitOnError)
	drive := fs.String("drive", "", "filter to target drive letter (e.g. C:)")
	volFlag := fs.Int("volume", -1, "filter to specific volume ID")
	asJSON := fs.Bool("json", false, "output JSON")
	_ = fs.Parse(args)

	c, err := ioctl.Open()
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	defer c.Close()

	type volMLReport struct {
		VolumeID         uint32        `json:"volume_id"`
		Drive            string        `json:"drive,omitempty"`
		DiskNumber       uint32        `json:"disk_number"`
		PartitionNumber  uint32        `json:"partition_number"`
		PersistedPath    string        `json:"persisted_path"`
		PersistedPresent bool          `json:"persisted_present"`
		PersistedBytes   int64         `json:"persisted_bytes"`
		Stats            ioctl.MLStats `json:"stats"`
	}

	osDrive := os.Getenv("SystemDrive")
	if osDrive == "" {
		osDrive = "C:"
	}
	dataDir := tuner.DataDirForDrive(osDrive)

	allVols, _ := c.ListVolumes()
	volByID := make(map[uint32]ioctl.VolumeInfo, len(allVols))
	for _, v := range allVols {
		volByID[v.VolumeID] = v
	}
	var osVolID uint32
	hasOSVol := false
	if osVol, _, oerr := tuner.MatchVolumeForDrive(c, osDrive); oerr == nil && (osVol.Flags&ioctl.VolFlagCachingActive) != 0 {
		osVolID = osVol.VolumeID
		hasOSVol = true
	}

	makeReport := func(v ioctl.VolumeInfo, dl string, st ioctl.MLStats) volMLReport {
		isPrimary := (hasOSVol && v.VolumeID == osVolID) || (!hasOSVol && (v.Flags&ioctl.VolFlagSystemBoot) != 0)
		sp := ml.ModelStorePathForVolume(dataDir, v, isPrimary)
		var sz int64
		present := false
		if fi, serr := os.Stat(sp); serr == nil {
			present = true
			sz = fi.Size()
		}
		return volMLReport{
			VolumeID:         v.VolumeID,
			Drive:            dl,
			DiskNumber:       v.DiskNumber,
			PartitionNumber:  v.PartitionNumber,
			PersistedPath:    sp,
			PersistedPresent: present,
			PersistedBytes:   sz,
			Stats:            st,
		}
	}

	var reports []volMLReport
	if *drive != "" {
		vol, _, err := tuner.MatchVolumeForDrive(c, *drive)
		if err != nil {
			fmt.Fprintf(os.Stderr, "ml-status error matching %s: %v\n", *drive, err)
			return 1
		}
		st, err := c.GetMLStats(vol.VolumeID)
		if err != nil {
			fmt.Fprintf(os.Stderr, "ml-status error querying vol #%d: %v\n", vol.VolumeID, err)
			return 1
		}
		reports = append(reports, makeReport(vol, *drive, st))
	} else if *volFlag >= 0 {
		vid := uint32(*volFlag)
		st, err := c.GetMLStats(vid)
		if err != nil {
			fmt.Fprintf(os.Stderr, "ml-status error querying vol #%d: %v\n", vid, err)
			return 1
		}
		v, ok := volByID[vid]
		if !ok {
			v = ioctl.VolumeInfo{VolumeID: vid}
		}
		dl := tuner.FindDriveForVolume(v)
		reports = append(reports, makeReport(v, dl, st))
	} else {
		vols, err := c.ListVolumes()
		if err != nil {
			fmt.Fprintf(os.Stderr, "error listing volumes: %v\n", err)
			return 1
		}
		for _, v := range vols {
			if (v.Flags & ioctl.VolFlagCachingActive) == 0 {
				continue
			}
			st, merr := c.GetMLStats(v.VolumeID)
			if merr != nil {
				continue
			}
			dl := tuner.FindDriveForVolume(v)
			reports = append(reports, makeReport(v, dl, st))
		}
	}

	storePath := filepath.Join(dataDir, ml.ModelStoreFileName)
	var storeSize int64
	var storePresent bool
	if len(reports) == 1 {
		storePath = reports[0].PersistedPath
		storePresent = reports[0].PersistedPresent
		storeSize = reports[0].PersistedBytes
	} else if fi, serr := os.Stat(storePath); serr == nil {
		storePresent = true
		storeSize = fi.Size()
	}

	if *asJSON {
		enc := json.NewEncoder(os.Stdout)
		enc.SetIndent("", "  ")
		_ = enc.Encode(map[string]any{
			"volumes":           reports,
			"persisted_path":    storePath,
			"persisted_present": storePresent,
			"persisted_bytes":   storeSize,
		})
		return 0
	}

	fmt.Println("=== Anertia ML Control-Plane / Integer Data-Plane Status ===")
	if len(reports) == 0 {
		if storePresent {
			fmt.Printf("Persisted Model : %s (%s)\n", storePath, formatBytes(uint64(storeSize)))
		} else {
			fmt.Printf("Persisted Model : %s (not saved yet; built-in default active)\n", storePath)
		}
		fmt.Println("No active accelerated HDD volumes found.")
		return 0
	}

	for _, r := range reports {
		st := r.Stats
		label := fmt.Sprintf("Vol #%d", r.VolumeID)
		if r.Drive != "" {
			label += " (" + r.Drive + ")"
		}
		stateStr := "DISABLED (Pure ARC)"
		if st.MLEnabled != 0 {
			stateStr = "ENABLED (ML GBDT + Markov)"
		}
		modelSrc := "built-in default"
		if st.ModelVersion > 0 {
			modelSrc = "user-mode LRB trained"
		}
		totalGate := st.Admitted + st.Bypassed
		bypassPct := 0.0
		if totalGate > 0 {
			bypassPct = 100.0 * float64(st.Bypassed) / float64(totalGate)
		}
		falseBypassPct := 0.0
		if st.Bypassed > 0 {
			falseBypassPct = 100.0 * float64(st.ShadowFalseBypass) / float64(st.Bypassed)
		}
		prefHitPct := 0.0
		if st.PrefetchIssued > 0 {
			prefHitPct = 100.0 * float64(st.PrefetchHits) / float64(st.PrefetchIssued)
		}

		fmt.Printf("\n[%s] %s\n", label, stateStr)
		if r.PersistedPresent {
			fmt.Printf("  Persisted Model : %s (%s)\n", r.PersistedPath, formatBytes(uint64(r.PersistedBytes)))
		} else {
			fmt.Printf("  Persisted Model : %s (not saved yet; built-in default active)\n", r.PersistedPath)
		}
		fmt.Printf("  Model           : version=%d (%s, active=%v) | effective_admit_thr=%d | circuit_breaker_lvl=%d\n",
			st.ModelVersion, modelSrc, st.ModelActive != 0, st.EffectiveAdmitThr, st.CircuitBreakerLvl)
		fmt.Printf("  Admission Gate  : admitted=%d, bypassed=%d (%.1f%%) | shadow_false_bypass=%d (%.2f%%)\n",
			st.Admitted, st.Bypassed, bypassPct, st.ShadowFalseBypass, falseBypassPct)
		fmt.Printf("  Eviction Rescue : evict_rescues=%d | total_inferences=%d\n",
			st.EvictRescues, st.TotalInferences)
		fmt.Printf("  Markov Prefetch : prefetch_issued=%d, prefetch_hits=%d (%.1f%%)\n",
			st.PrefetchIssued, st.PrefetchHits, prefHitPct)
		fmt.Printf("  Trace Ring      : trace_dropped=%d\n", st.TraceDropped)
	}
	return 0
}

func cmdMLToggle(args []string) int {
	fs := flag.NewFlagSet("ml-toggle", flag.ExitOnError)
	enable := fs.Bool("enable", false, "enable kernel ML data-plane (GBDT + Markov)")
	disable := fs.Bool("disable", false, "disable kernel ML data-plane (Pure ARC A/B mode)")
	resetDef := fs.Bool("reset-default", false, "restore built-in default kernel GBDT model")
	drive := fs.String("drive", "", "target drive letter (default: all active HDD volumes)")
	volFlag := fs.Int("volume", -1, "target specific volume ID")
	_ = fs.Parse(args)

	if !*enable && !*disable && fs.NArg() > 0 {
		switch strings.ToLower(strings.TrimSpace(fs.Arg(0))) {
		case "enable", "on", "1", "true":
			*enable = true
		case "disable", "off", "0", "false":
			*disable = true
		}
	}

	if *enable && *disable {
		fmt.Fprintln(os.Stderr, "error: cannot specify both --enable and --disable")
		return 1
	}
	if !*enable && !*disable && !*resetDef {
		fmt.Fprintln(os.Stderr, "usage: anertia-ctl ml-toggle --enable | --disable [--reset-default] [--drive C:]")
		return 1
	}

	c, err := ioctl.Open()
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	defer c.Close()

	targetVol := uint32(ioctl.AllVolumesID)
	if *drive != "" {
		vol, _, err := tuner.MatchVolumeForDrive(c, *drive)
		if err != nil {
			fmt.Fprintf(os.Stderr, "error matching %s: %v\n", *drive, err)
			return 1
		}
		targetVol = vol.VolumeID
	} else if *volFlag >= 0 {
		targetVol = uint32(*volFlag)
	}

	var req ioctl.MLSetModelRequest
	req.VolumeID = targetVol
	if *enable {
		req.SetMask |= ioctl.MLSetEnabled
		req.MLEnabled = 1
	} else if *disable {
		req.SetMask |= ioctl.MLSetEnabled
		req.MLEnabled = 0
	}
	if *resetDef {
		req.SetMask |= ioctl.MLResetDefault
	}

	if err := c.SetMLModel(req); err != nil {
		fmt.Fprintf(os.Stderr, "ml-toggle failed: %v\n", err)
		return 1
	}

	scope := "all active HDD volumes"
	if targetVol != ioctl.AllVolumesID {
		scope = fmt.Sprintf("volume #%d", targetVol)
	}
	if *enable {
		fmt.Printf("Anertia ML engine ENABLED on %s (GBDT admission/eviction + Markov prefetch active).\n", scope)
	} else if *disable {
		fmt.Printf("Anertia ML engine DISABLED on %s (Pure ARC baseline mode active).\n", scope)
	}
	if *resetDef {
		fmt.Printf("Restored built-in default kernel GBDT model on %s.\n", scope)
	}
	return 0
}

func main() {
	if len(os.Args) < 2 {
		usage()
		os.Exit(0)
	}
	sub := strings.ToLower(os.Args[1])
	args := os.Args[2:]

	switch sub {
	case "status", "stats":
		os.Exit(cmdStatus(args))

	case "ml-status", "ml-stats":
		os.Exit(cmdMLStatus(args))

	case "ml-toggle":
		os.Exit(cmdMLToggle(args))

	case "outer-status":
		os.Exit(cmdOuterStatus(args))

	case "verify-lock":
		os.Exit(cmdVerifyLock(args))

	case "bench", "benchmark":
		fs := flag.NewFlagSet("bench", flag.ExitOnError)
		drive := fs.String("drive", "C:", "target cached drive letter")
		threads := fs.Int("threads", bench.DefaultThreads, "concurrent unbuffered worker threads")
		sizeMB := fs.Int("size-mb", bench.DefaultSizeMB, "benchmark file size in MiB (>= 16)")
		ops := fs.Int("ops", bench.DefaultOps, "total random 4 KiB I/O operations per phase")
		syncOps := fs.Int("sync-ops", bench.DefaultSyncOps, "1-thread sync 4 KiB + FlushFileBuffers commits per phase")
		keepFile := fs.Bool("keep-file", false, "do not delete temporary benchmark file on exit")
		asJSON := fs.Bool("json", false, "output JSON report")
		_ = fs.Parse(args)

		c, err := ioctl.Open()
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		defer c.Close()

		var prog func(string)
		if !*asJSON {
			prog = func(msg string) { fmt.Println(msg) }
		}
		rep, err := bench.Run(c, bench.Config{
			Drive:    *drive,
			Threads:  *threads,
			SizeMB:   *sizeMB,
			Ops:      *ops,
			SyncOps:  *syncOps,
			KeepFile: *keepFile,
		}, prog)
		if *asJSON {
			enc := json.NewEncoder(os.Stdout)
			enc.SetIndent("", "  ")
			_ = enc.Encode(rep)
		} else if rep.Drive != "" {
			fmt.Println()
			fmt.Print(bench.FormatReportTable(rep))
		}
		if err != nil {
			fmt.Fprintf(os.Stderr, "bench failed: %v\n", err)
			os.Exit(1)
		}

	case "flush":
		fs := flag.NewFlagSet("flush", flag.ExitOnError)
		destage := fs.Bool("destage", true, "also destage L2 CoW log to home LBAs")
		_ = fs.Parse(args)
		c, err := ioctl.Open()
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		defer c.Close()
		if err := c.FlushVolume(ioctl.AllVolumesID, *destage); err != nil {
			fmt.Fprintf(os.Stderr, "flush error: %v\n", err)
			os.Exit(1)
		}
		fmt.Println("All active HDD volumes flushed cleanly in LBA elevator order.")

	case "pause", "resume", "policy", "budget":
		if err := runPolicy(sub, args); err != nil {
			if err == flag.ErrHelp {
				return
			}
			fmt.Fprintf(os.Stderr, "%s failed: %v\n", sub, err)
			os.Exit(1)
		}

	case "power-sim":
		fs := flag.NewFlagSet("power-sim", flag.ExitOnError)
		tierStr := fs.String("tier", "", "simulated power tier: real | battery-ok | safe-desktop | low-battery")
		_ = fs.Parse(args)
		rawTier := strings.TrimSpace(*tierStr)
		if rawTier == "" && fs.NArg() > 0 {
			rawTier = fs.Arg(0)
		}
		if rawTier == "" {
			fmt.Fprintln(os.Stderr, "usage: anertia-ctl power-sim --tier real|battery-ok|safe-desktop|low-battery")
			os.Exit(1)
		}
		tier, err := peinject.ParseSimulatePowerTier(rawTier)
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		if err := peinject.SetSimulatePowerTier(tier); err != nil {
			fmt.Fprintf(os.Stderr, "power-sim failed: %v\n", err)
			os.Exit(1)
		}
		fmt.Printf("Set SimulatePowerTier = %d: %s\n", tier, peinject.FormatSimulatePowerTier(tier))

	case "cow-enable":
		fs := flag.NewFlagSet("cow-enable", flag.ExitOnError)
		drive := fs.String("drive", "C:", "target HDD drive letter")
		sizeMB := fs.Uint("size-mb", 0, "sequential CoW journal size in MiB (0 = adaptive 256..512 MiB)")
		fresh := fs.Bool("format", false, "rebuild a verified clean or fully blank unarmed journal (pending or unknown data is refused)")
		forceOuter := fs.Bool("force-outer", false, "force FSCTL_MOVE_FILE relocation to outermost LCN even if already 1 contiguous extent")
		_ = fs.Parse(args)
		c, err := ioctl.Open()
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		defer c.Close()
		metrics, pinned, err := tuner.EnableCowForDrive(c, *drive, uint32(*sizeMB), *fresh, *forceOuter)
		if err != nil {
			fmt.Fprintf(os.Stderr, "cow-enable failed: %v\n", err)
			os.Exit(1)
		}
		mode := "service-managed"
		if pinned {
			mode = "service-pinned (MARK_HANDLE_PROTECT_CLUSTERS + AUTO_DETACH_ON_CLOSE)"
		}
		actualMB := metrics.FileBytes / (1024 * 1024)
		fmt.Printf("L2 Sequential CoW Write-Log attached on %s (%s, %d MiB, %s).\n  %s\n",
			*drive, metrics.FilePath, actualMB, mode, ioctl.FormatOuterTrackSummary(metrics))

	case "cow-rebind":
		if err := runCowRebind(args); err != nil {
			fmt.Fprintf(os.Stderr, "cow-rebind failed: %v\n", err)
			os.Exit(1)
		}

	case "cow-disable":
		fs := flag.NewFlagSet("cow-disable", flag.ExitOnError)
		drive := fs.String("drive", "C:", "target HDD drive letter")
		_ = fs.Parse(args)
		c, err := ioctl.Open()
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		defer c.Close()
		vol, _, err := tuner.MatchVolumeForDrive(c, *drive)
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		if err := c.DetachCowLog(vol.VolumeID, true); err != nil {
			fmt.Fprintf(os.Stderr, "cow-disable failed: %v\n", err)
			os.Exit(1)
		}
		// The driver disarms boot replay only after detaching the actual boot volume.
		fmt.Printf("Destaged and detached L2 Sequential CoW Write-Log on %s.\n", *drive)

	case "hotpack-save":
		fs := flag.NewFlagSet("hotpack-save", flag.ExitOnError)
		drive := fs.String("drive", "C:", "target HDD drive letter")
		sizeMB := fs.Uint("size-mb", 0, "HotPack index size in MiB (0 = automatic, 8 MiB minimum)")
		forceOuter := fs.Bool("force-outer", false, "force FSCTL_MOVE_FILE relocation to outermost LCN even if already 1 contiguous extent")
		_ = fs.Parse(args)
		c, err := ioctl.Open()
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		defer c.Close()
		resp, metrics, err := tuner.SaveHotPackForDrive(c, *drive, uint32(*sizeMB), *forceOuter)
		if err != nil {
			fmt.Fprintf(os.Stderr, "hotpack-save failed: %v\n", err)
			os.Exit(1)
		}
		fmt.Printf("Saved HotPack on %s (%s): %d block hints (%.1f MiB of source data).\n  %s\n",
			*drive, metrics.FilePath, resp.BlocksProcessed, float64(resp.BlocksProcessed)*16.0/1024.0,
			ioctl.FormatOuterTrackSummary(metrics))

	case "hotpack-load":
		fs := flag.NewFlagSet("hotpack-load", flag.ExitOnError)
		drive := fs.String("drive", "C:", "target HDD drive letter")
		_ = fs.Parse(args)
		c, err := ioctl.Open()
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		defer c.Close()
		resp, err := tuner.LoadHotPackForDrive(c, *drive)
		if err != nil {
			if resp.RejectedOfflineModified != 0 {
				fmt.Printf("HotPack safely discarded: offline volume modification detected (WinPE/dual-boot guard).\n")
				os.Exit(0)
			}
			fmt.Fprintf(os.Stderr, "hotpack-load failed: %v\n", err)
			os.Exit(1)
		}
		fmt.Printf("Prefetched %d current volume blocks (%.1f MiB) into L1 RAM.\n",
			resp.BlocksProcessed, float64(resp.BlocksProcessed)*16.0/1024.0)

	case "tune":
		actions := tuner.ApplyWinHddReliefTweaks()
		for _, a := range actions {
			fmt.Println("  +", a)
		}

	case "inject":
		fs := flag.NewFlagSet("inject", flag.ExitOnError)
		target := fs.String("target", "", "offline Windows drive root (e.g. C:); empty=auto-detect")
		pkgDir := fs.String("pkg-dir", "", "directory containing anertia.sys/.inf/.cer/.exe")
		skipBCD := fs.Bool("skip-bcd", false, "do not patch BCD testsigning")
		skipSvc := fs.Bool("skip-service", false, "only inject kernel driver without companion service")
		forceAll := fs.Bool("force-all-disks", false, "bypass rotational HDD check on system disk (VM testing)")
		nonSys := fs.Bool("cache-non-system-disks", false, "also accelerate secondary physical disks beyond the OS system disk")
		powerMode := fs.String("power-mode", "auto", "power policy mode: auto | aggressive | safe-desktop")
		_ = fs.Parse(args)
		pm, perr := peinject.ParsePowerPolicyMode(*powerMode)
		if perr != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", perr)
			os.Exit(1)
		}
		rep, err := peinject.InjectOffline(peinject.InjectOptions{
			TargetRoot:          *target,
			PackageDir:          *pkgDir,
			SkipBCD:             *skipBCD,
			SkipService:         *skipSvc,
			PowerPolicyMode:     pm,
			ForceAllDisks:       *forceAll,
			CacheNonSystemDisks: *nonSys,
		})
		if err != nil {
			fmt.Fprintf(os.Stderr, "WinPE offline inject failed: %v\n", err)
			os.Exit(1)
		}
		fmt.Printf("=== Anertia WinPE Offline Injection Complete ===\n")
		fmt.Printf("Target Windows  : %s (%s)\n", rep.TargetRoot, rep.ControlSet)
		fmt.Printf("DISM Staged     : %v\n", rep.DismApplied)
		fmt.Printf("UpperFilters    : %v\n", rep.UpperFiltersNow)
		if rep.CertThumbprint != "" {
			fmt.Printf("Trusted Cert    : %s (ROOT + TrustedPublisher)\n", rep.CertThumbprint)
		}
		fmt.Printf("BCD Patched     : %v\n", rep.BCDPathsPatched)
		for _, w := range rep.Warnings {
			fmt.Printf("Note            : %s\n", w)
		}
		fmt.Println("Reboot out of WinPE — Anertia will accelerate C: automatically from first boot (including OOBE)!")

	case "uninject":
		fs := flag.NewFlagSet("uninject", flag.ExitOnError)
		target := fs.String("target", "", "offline Windows drive root (e.g. C:)")
		offSign := fs.Bool("disable-testsigning", false, "also turn off testsigning in BCD")
		force := fs.Bool("force", false, "emergency removal of driver bindings only, preserving files and BCD")
		_ = fs.Parse(args)
		if fs.NArg() != 0 || (*force && *offSign) {
			fs.Usage()
			os.Exit(2)
		}
		if *force {
			fmt.Fprintln(os.Stderr, "WARNING: emergency removal can leave writes unreplayed. Preserve the original volume and journal before booting or writing to it.")
		}
		rep, err := peinject.UninjectOffline(peinject.InjectOptions{
			TargetRoot:      *target,
			DisableTestSign: *offSign,
			ForceRemoval:    *force,
		})
		if err != nil {
			for _, w := range rep.Warnings {
				fmt.Fprintln(os.Stderr, w)
			}
			fmt.Fprintf(os.Stderr, "WinPE uninject failed: %v\n", err)
			os.Exit(1)
		}
		if *force {
			fmt.Printf("Removed filter and service registrations from %s (%s). Files, journal and BCD retained. Journal recovery was not performed.\n", rep.TargetRoot, rep.ControlSet)
		} else {
			fmt.Printf("Removed Anertia cleanly from %s (%s). UpperFilters now: %v\n",
				rep.TargetRoot, rep.ControlSet, rep.UpperFiltersNow)
		}
		if len(rep.BCDPathsPatched) > 0 {
			fmt.Printf("BCD Patched     : %v\n", rep.BCDPathsPatched)
		}
		for _, w := range rep.Warnings {
			fmt.Printf("Note            : %s\n", w)
		}

	case "install-live":
		fs := flag.NewFlagSet("install-live", flag.ExitOnError)
		pkgDir := fs.String("pkg-dir", "", "directory containing anertia.sys/.cer/.exe")
		skipBCD := fs.Bool("skip-bcd", false, "do not patch live BCD testsigning")
		forceAll := fs.Bool("force-all-disks", false, "bypass rotational HDD check on system disk (VM testing)")
		nonSys := fs.Bool("cache-non-system-disks", false, "also accelerate secondary physical disks beyond the OS system disk")
		powerMode := fs.String("power-mode", "auto", "power policy mode: auto | aggressive | safe-desktop")
		_ = fs.Parse(args)
		pm, perr := peinject.ParsePowerPolicyMode(*powerMode)
		if perr != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", perr)
			os.Exit(1)
		}
		// Ensure any prior Phase-0 HotPack is disarmed before live install/upgrade overwrites binaries.
		_ = peinject.DisarmBootPhase0HotPack()
		rep, err := peinject.InstallLive(peinject.InjectOptions{
			PackageDir:          *pkgDir,
			SkipBCD:             *skipBCD,
			PowerPolicyMode:     pm,
			ForceAllDisks:       *forceAll,
			CacheNonSystemDisks: *nonSys,
		})
		if err != nil {
			fmt.Fprintf(os.Stderr, "live install failed: %v\n", err)
			os.Exit(1)
		}
		fmt.Printf("Anertia installed into live Windows (%s). UpperFilters: %v. Reboot to activate!\n",
			rep.TargetRoot, rep.UpperFiltersNow)
		for _, w := range rep.Warnings {
			fmt.Printf("Note: %s\n", w)
		}

	case "uninstall-live":
		fs := flag.NewFlagSet("uninstall-live", flag.ExitOnError)
		offSign := fs.Bool("disable-testsigning", false, "also turn off testsigning in BCD")
		force := fs.Bool("force", false, "emergency removal of driver bindings only, preserving files and BCD")
		_ = fs.Parse(args)
		if fs.NArg() != 0 || (*force && *offSign) {
			fs.Usage()
			os.Exit(2)
		}
		if *force {
			fmt.Fprintln(os.Stderr, "WARNING: emergency removal can leave writes unreplayed. Preserve the original volume and journal before booting or writing to it.")
		}
		rep, err := peinject.UninstallLiveWithOptions(peinject.InjectOptions{DisableTestSign: *offSign, ForceRemoval: *force})
		if err != nil {
			for _, w := range rep.Warnings {
				fmt.Fprintln(os.Stderr, w)
			}
			fmt.Fprintf(os.Stderr, "live uninstall failed: %v\n", err)
			os.Exit(1)
		}
		if *force {
			fmt.Printf("Removed filter and service registrations (%s). Files, journal and BCD retained. Check pending recovery before rebooting.\n", rep.ControlSet)
		} else {
			fmt.Printf("Anertia removed cleanly (%s). UpperFilters now: %v. Reboot to finish unloading driver.\n",
				rep.ControlSet, rep.UpperFiltersNow)
		}
		if len(rep.BCDPathsPatched) > 0 {
			fmt.Printf("BCD Patched: %v\n", rep.BCDPathsPatched)
		}
		for _, w := range rep.Warnings {
			fmt.Printf("Note: %s\n", w)
		}

	default:
		usage()
		os.Exit(1)
	}
}
