<div align="center">

# Anertia

**Open-source, fully automatic mechanical HDD kernel accelerator for Windows 10 & Windows 11 — engineered to make 16 GB RAM + HDD feel snappy, with one-step WinPE offline injection.**

<p>
  <strong>English</strong> ·
  <a href="README.zh-CN.md">简体中文</a>
</p>

<p>
  <a href="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml"><img src="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml/badge.svg" alt="CI" /></a>
  <a href="https://github.com/AotianNeo/Anertia/releases/latest"><img src="https://img.shields.io/github/v/release/AotianNeo/Anertia?style=flat-square&color=111827" alt="Latest Release" /></a>
  <img src="https://img.shields.io/badge/license-MIT-111827?style=flat-square" alt="MIT License" />
  <img src="https://img.shields.io/badge/windows-10%20%2F%2011%20x64-111827?style=flat-square" alt="Windows 10 and 11 x64" />
</p>

</div>

---

## Why Anertia

Windows 10 and Windows 11 grind mechanical HDDs to a halt (`100% Active Time`) not because sequential platter speed is slow, but because NTFS metadata (`$LogFile`/`$Mft`), Registry hives, SQLite WAL flushes, Defender, and Windows Update fire thousands of random 4K synchronous writes at an 80–120 IOPS drive.

Anertia solves this at the **Boot-Start Storage Volume Upper Filter** layer (`anertia.sys`) with zero manual tuning:

- **Zero-Config HDD Auto-Detection** — Automatically detects rotational HDDs via `StorageDeviceSeekPenaltyProperty` and accelerates volumes >= 4 GiB. NVMe/SATA SSDs stay on pure zero-overhead pass-through.
- **Elastic ARC RAM Pool (16 GB RAM Optimized)** — Unlike static RAM caches that starve 16 GB PCs, Anertia dynamically sizes between **512 MiB and 4.5 GiB** on 16 GB systems and reacts to Windows `\KernelObjects\LowMemoryCondition` in milliseconds to give RAM back to games and browsers.
- **Zero-RMW Defer-Write + LBA Elevator Sweeper** — Tracks dirty/valid state at 512-byte sector granularity inside 16 KiB blocks (eliminating Read-Modify-Write penalties on 4K writes), absorbs repeated hot overwrites in RAM, and flushes dirty runs in ascending LBA elevator order during idle while immediately yielding to foreground reads.
- **L2 Sequential Copy-on-Write (CoW) Write-Log** — Packs bursts of scattered 4K random writes into CRC32C-verified contiguous segments written sequentially to a pre-allocated outer-track region, turning random seek storms into ~180 MB/s sequential appends with automatic crash replay on reboot.
- **Persistent Outer-Track HotPack Read Cache (`ANERHOT1`)** — Packs the hottest `T2` OS and application blocks sequentially on shutdown and streams them back into RAM at ~200 MB/s on the next cold boot. Includes an NTFS `$Boot`/`$Mft` offline-modification fingerprint so offline WinPE or dual-boot edits never serve stale data.
- **WinPE Offline Injection Right After Applying WIM** — Inject directly after `dism /Apply-Image` so Windows 10/11 boots accelerated from second zero, including OOBE.

## WinPE Quick Start (Right After Applying WIM)

1. Extract `Anertia-win64-pe.zip` from [Releases](https://github.com/AotianNeo/Anertia/releases) onto your USB drive or WinPE workspace.
2. Apply your Windows 10/11 `.wim` or `.esd` image to `C:\` as usual.
3. Run **`Anertia-PE.cmd`** (or `anertia-ctl.exe inject --target C:`). It automatically:
   - Stages the driver via `DISM /Image:C:\ /Add-Driver /ForceUnsigned` and registers Boot-Start `Anertia` + `Volume` `UpperFilters` in offline `SYSTEM`
   - Installs `AnertiaSvc` (auto-loads HotPack & CoW log on boot and seals HotPack on shutdown)
   - Installs `AnertiaTest.cer` into offline `SOFTWARE` (`ROOT` & `TrustedPublisher`)
   - Locates your UEFI ESP or Legacy BCD and enables `testsigning on`
4. Reboot out of WinPE (ensure **Secure Boot** is disabled for test-signed community builds).

To roll back cleanly from WinPE at any time, run **`Anertia-PE-Remove.cmd`**.

## Live Windows 10 / 11 Usage

Run **`Anertia-Install.cmd`** as Administrator and reboot, then inspect or tune anytime:

```cmd
anertia-ctl status
anertia-ctl cow-enable --drive C: --size-mb 256
anertia-ctl hotpack-save --drive C: --size-mb 256
anertia-ctl flush --destage
anertia-ctl policy --max-mb 4096 --defer-ms 15000
```

## Architecture & Safety Guarantees

- **Strict `PASSIVE_LEVEL` Per-Volume Worker**: All disk I/O and cache work executes at `PASSIVE_LEVEL` (`NonPagedPoolNx`), with foreground reads strictly preempting background flushes and writes.
- **Paging / Hibernation / Shutdown Safe**: Properly handles `IRP_MN_DEVICE_USAGE_NOTIFICATION`, processes `IRP_PAGING_IO` writes with zero memory allocation (deadlock-free), and flushes synchronously on `IRP_MJ_SHUTDOWN`, sleep/hibernate (`IRP_MJ_POWER`), `FSCTL_LOCK_VOLUME`, and `FSCTL_DISMOUNT_VOLUME`.
- **Portable Core Verified with ASan/UBSan**: The C11 ARC + CoW + HotPack core compiles both into `anertia.sys` and into a standalone fuzz & 7200 RPM HDD benchmark suite (`core/tests/test_anertia.c`).

## Build from Source

- **Core C11 Tests (Linux / macOS)**:
  ```bash
  clang -std=c11 -Wall -Wextra -Wconversion -Werror -O2 -fsanitize=address,undefined \
    core/cache_core.c core/cow_log.c core/hotpack.c core/tests/test_anertia.c -o /tmp/test_anertia
  /tmp/test_anertia
  ```
- **Windows x64 Kernel Driver & Tools (Windows + Visual Studio Build Tools + Go 1.22+)**:
  ```powershell
  nuget install Microsoft.Windows.WDK.x64 -OutputDirectory packages
  nuget install Microsoft.Windows.SDK.CPP.x64 -OutputDirectory packages
  .\driver\build_wdk.ps1 -OutDir dist\package
  ```

## License

MIT License — Copyright (c) 2026 AotianNeo. See [LICENSE](LICENSE).
