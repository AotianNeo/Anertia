package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"strings"

	"github.com/AotianNeo/Anertia/internal/ioctl"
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
	if (f & ioctl.VolFlagPaused) != 0 {
		parts = append(parts, "PAUSED")
	}
	if (f & ioctl.VolFlagLowMemShrink) != 0 {
		parts = append(parts, "LOW-MEM-SHRUNK")
	}
	if (f & ioctl.VolFlagHasPaging) != 0 {
		parts = append(parts, "PAGING-SAFE")
	}
	return strings.Join(parts, " | ")
}

func usage() {
	fmt.Println(`Anertia v1.0.0 — Automatic Mechanical HDD Accelerator for Windows 10 & Windows 11

Usage:
  anertia-ctl status [--json]                       Show RAM budget, hit rate, CoW & HotPack stats
  anertia-ctl flush [--destage]                     Flush all dirty writes in LBA elevator order
  anertia-ctl pause | resume                        Pause or resume caching cleanly
  anertia-ctl policy --max-mb <N|0> --defer-ms <N>  Adjust elastic RAM cap or defer-write latency
  anertia-ctl cow-enable [--drive C:] [--size-mb 256]   Attach L2 Sequential CoW Write-Log
  anertia-ctl cow-disable [--drive C:]                  Destage & detach L2 Sequential CoW Write-Log
  anertia-ctl hotpack-save [--drive C:] [--size-mb 256] Seal outer-track HotPack for fast cold boot
  anertia-ctl hotpack-load [--drive C:]                 Stream HotPack into L1 RAM (verifies offline guard)
  anertia-ctl tune                                  Apply safe Win10/Win11 HDD background-I/O relief
  anertia-ctl inject [--target C:] [--pkg-dir .]    WinPE offline injection right after WIM apply!
  anertia-ctl uninject [--target C:]                WinPE offline clean rollback
  anertia-ctl install-live [--pkg-dir .]            Install into live Windows 10/11 (Admin)
  anertia-ctl uninstall-live                        Remove from live Windows 10/11 (Admin)`)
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
	vols, err := c.ListVolumes()
	if err != nil {
		fmt.Fprintf(os.Stderr, "error listing volumes: %v\n", err)
		return 1
	}

	if *asJSON {
		enc := json.NewEncoder(os.Stdout)
		enc.SetIndent("", "  ")
		_ = enc.Encode(map[string]any{"global": gs, "volumes": vols})
		return 0
	}

	fmt.Printf("=== Anertia v%d.%d.%d Kernel Accelerator Status ===\n", gs.VersionMajor, gs.VersionMinor, gs.VersionPatch)
	fmt.Printf("System RAM      : %s\n", formatBytes(gs.TotalPhysicalRamBytes))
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
		fmt.Printf("[Vol #%d | Disk %d Part %d | %s] %s\n",
			v.VolumeID, v.DiskNumber, v.PartitionNumber, formatBytes(v.VolumeBytes), formatFlags(v.Flags))
		if (v.Flags & ioctl.VolFlagCachingActive) != 0 {
			fmt.Printf("  L1 RAM        : %s / %s (Min %d MiB .. Max %d MiB) | Dirty: %s | Defer: %d ms\n",
				formatBytes(v.CacheUsedBytes), formatBytes(v.CacheBudgetBytes),
				v.MinRamMB, v.MaxRamMB, formatBytes(v.DirtyBytes), v.DeferWriteMs)
			fmt.Printf("  Reads         : %.1f%% hit (hits=%d, partial=%d, misses=%d, boot_trace=%d)\n",
				hitPct, v.ReadHits, v.ReadPartialHits, v.ReadMisses, v.BootTraceCount)
			fmt.Printf("  Writes        : absorbed=%d, coalesced=%d, elevator_flushes=%d (%d blks), bypass=%d, paging=%d\n",
				v.WriteAbsorbed, v.WriteCoalesced, v.ElevatorFlushes, v.ElevatorBlocksFlushed,
				v.WriteAroundBypass, v.PagingBypassWrites)
			if v.CowSegmentsWritten > 0 || (v.Flags&ioctl.VolFlagCowLogAttached) != 0 {
				fmt.Printf("  L2 Seq CoW    : segments=%d, logged=%d, destaged=%d, read_hits=%d\n",
					v.CowSegmentsWritten, v.CowBlocksLogged, v.CowBlocksDestaged, v.CowReadHits)
			}
		}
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

	case "pause", "resume":
		c, err := ioctl.Open()
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		defer c.Close()
		req := ioctl.PolicyRequest{VolumeID: ioctl.AllVolumesID, SetMask: ioctl.PolicySetPaused}
		if sub == "pause" {
			req.Paused = 1
		}
		if err := c.SetPolicy(req); err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		fmt.Printf("Anertia %sd.\n", sub)

	case "policy", "budget":
		fs := flag.NewFlagSet("policy", flag.ExitOnError)
		maxMB := fs.Int("max-mb", -1, "max elastic RAM MB (0=auto)")
		deferMs := fs.Int("defer-ms", -1, "defer-write latency ms (0=write-through)")
		strict := fs.Int("strict-flush", -1, "1=honor every app flush immediately, 0=smart coalescing")
		_ = fs.Parse(args)
		c, err := ioctl.Open()
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		defer c.Close()
		req := ioctl.PolicyRequest{VolumeID: ioctl.AllVolumesID}
		if *maxMB >= 0 {
			req.SetMask |= ioctl.PolicySetMaxRam
			req.MaxRamMB = uint32(*maxMB)
		}
		if *deferMs >= 0 {
			req.SetMask |= ioctl.PolicySetDeferMs
			req.DeferWriteMs = uint32(*deferMs)
		}
		if *strict >= 0 {
			req.SetMask |= ioctl.PolicySetHonorAppFlush
			req.HonorAppFlush = uint32(*strict)
		}
		if req.SetMask == 0 {
			fmt.Fprintln(os.Stderr, "specify at least one of --max-mb, --defer-ms, or --strict-flush")
			os.Exit(1)
		}
		if err := c.SetPolicy(req); err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		fmt.Println("Updated Anertia policy.")

	case "cow-enable":
		fs := flag.NewFlagSet("cow-enable", flag.ExitOnError)
		drive := fs.String("drive", "C:", "target HDD drive letter")
		sizeMB := fs.Uint("size-mb", tuner.DefaultCowSizeMB, "sequential CoW journal size in MiB")
		fresh := fs.Bool("format", false, "force fresh CoW superblock")
		_ = fs.Parse(args)
		c, err := ioctl.Open()
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		defer c.Close()
		path, nExt, err := tuner.AttachCowForDrive(c, *drive, uint32(*sizeMB), *fresh)
		if err != nil {
			fmt.Fprintf(os.Stderr, "cow-enable failed: %v\n", err)
			os.Exit(1)
		}
		fmt.Printf("L2 Sequential CoW Write-Log attached on %s (%s, %d MiB, %d extent(s)).\n", *drive, path, *sizeMB, nExt)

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
		fmt.Printf("Destaged and detached L2 Sequential CoW Write-Log on %s.\n", *drive)

	case "hotpack-save":
		fs := flag.NewFlagSet("hotpack-save", flag.ExitOnError)
		drive := fs.String("drive", "C:", "target HDD drive letter")
		sizeMB := fs.Uint("size-mb", tuner.DefaultHotPackSizeMB, "HotPack file size in MiB")
		_ = fs.Parse(args)
		c, err := ioctl.Open()
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		defer c.Close()
		resp, path, err := tuner.SaveHotPackForDrive(c, *drive, uint32(*sizeMB))
		if err != nil {
			fmt.Fprintf(os.Stderr, "hotpack-save failed: %v\n", err)
			os.Exit(1)
		}
		fmt.Printf("Sealed HotPack on %s (%s): %d hot 16 KiB blocks (%.1f MiB) ready for next cold boot.\n",
			*drive, path, resp.BlocksProcessed, float64(resp.BlocksProcessed)*16.0/1024.0)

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
		fmt.Printf("Preloaded %d hot 16 KiB blocks (%.1f MiB) sequentially into L1 RAM T2.\n",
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
		forceAll := fs.Bool("force-all-disks", false, "accelerate even virtual/SSD disks (testing)")
		_ = fs.Parse(args)
		rep, err := peinject.InjectOffline(peinject.InjectOptions{
			TargetRoot:    *target,
			PackageDir:    *pkgDir,
			SkipBCD:       *skipBCD,
			SkipService:   *skipSvc,
			ForceAllDisks: *forceAll,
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
		_ = fs.Parse(args)
		rep, err := peinject.UninjectOffline(peinject.InjectOptions{
			TargetRoot:      *target,
			DisableTestSign: *offSign,
		})
		if err != nil {
			fmt.Fprintf(os.Stderr, "WinPE uninject failed: %v\n", err)
			os.Exit(1)
		}
		fmt.Printf("Removed Anertia cleanly from %s (%s). UpperFilters now: %v\n",
			rep.TargetRoot, rep.ControlSet, rep.UpperFiltersNow)

	case "install-live":
		fs := flag.NewFlagSet("install-live", flag.ExitOnError)
		pkgDir := fs.String("pkg-dir", "", "directory containing anertia.sys/.cer/.exe")
		skipBCD := fs.Bool("skip-bcd", false, "do not patch live BCD testsigning")
		forceAll := fs.Bool("force-all-disks", false, "accelerate even SSD/VM disks (testing)")
		_ = fs.Parse(args)
		rep, err := peinject.InstallLive(peinject.InjectOptions{
			PackageDir:    *pkgDir,
			SkipBCD:       *skipBCD,
			ForceAllDisks: *forceAll,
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
		_ = fs.Parse(args)
		rep, err := peinject.UninstallLive(*offSign)
		if err != nil {
			fmt.Fprintf(os.Stderr, "live uninstall failed: %v\n", err)
			os.Exit(1)
		}
		fmt.Printf("Anertia removed cleanly. UpperFilters now: %v. Reboot to finish unloading driver.\n", rep.UpperFiltersNow)

	default:
		usage()
		os.Exit(1)
	}
}
