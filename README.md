<p align="center"><img src="docs/anertia-banner.svg" alt="Anertia Banner" width="100%"></p>

<div align="center">

**Zero-Inertia Kernel Storage Phase-Transition Engine for Windows 10, Windows 11 & WinPE (x64 & ARM64)**

<p>
  <strong>English</strong> ·
  <a href="README.zh-CN.md">简体中文</a>
</p>

<p>
  <a href="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml"><img src="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml/badge.svg" alt="CI" /></a>
  <a href="https://github.com/AotianNeo/Anertia/releases/latest"><img src="https://img.shields.io/github/v/release/AotianNeo/Anertia?style=flat-square&color=141413" alt="Latest Release v1.1.0" /></a>
  <img src="https://img.shields.io/badge/license-MIT-141413?style=flat-square" alt="MIT License" />
  <img src="https://img.shields.io/badge/windows-10%20%2F%2011%20(x64%20%26%20ARM64)-141413?style=flat-square" alt="Windows 10 and 11 x64 and ARM64" />
  <img src="https://img.shields.io/badge/WinPE-Single--File%20Native%20GUI-FF4F00?style=flat-square" alt="WinPE Single-File Native GUI" />
</p>

</div>

---

## Why Anertia? (Physics Philosophy × Avant-Garde Industrial Design)

- **Etymology & First-Principles Philosophy**: Coined from the Ancient Greek privative prefix **`an-` ("without, dissolution of")** + **`inertia` ("Newtonian mass inertia")**, pronounced `/əˈnɜːrʃə/`.
- Inside a modern computer, the CPU, DRAM, and PCIe fabric operate in a nanosecond pure-electronic regime. The **mechanical hard drive** is the final industrial relic inside the chassis still bound by **classical Newtonian mass inertia** — the angular momentum of 7200-RPM aluminum-magnesium platters and the mechanical hysteresis of a voice-coil actuator fighting `F = m·a` acceleration and deceleration across every track seek.
- We deliberately reject dated 1990s utility cliches like `xxxCache`, `xxxTurbo`, or `xxxBoost`. **`Anertia` is not a superficial software patch — it executes a storage phase transition directly between the Windows NT kernel and the physical actuator head, dissolving rotational and seek inertia so mechanical platters enter a continuous Zero-Inertia State.**

---

## Visual Tour

### 1. Single-File Native Win32 GUI — Live Windows 10 / 11 Mode
![Anertia Native GUI — Live System Mode](docs/screenshots/anertia-gui-live.png)

### 2. Single-File Native WinPE GUI — Offline WIM System Injection Mode
![Anertia Native GUI — WinPE Offline Injection Mode](docs/screenshots/anertia-gui-winpe.png)

### 3. Kernel Telemetry & 16-Thread `FILE_FLAG_NO_BUFFERING` A/B Benchmark
![Anertia Kernel Telemetry & 16-Thread A/B Benchmark](docs/screenshots/anertia-cli-bench.png)

---

## Core Architecture (`v1.1.0`)

Windows 10 and Windows 11 push mechanical 7200-RPM HDDs into `100% Active Time` stalls not because outer-track sequential transfer is slow (~185–200 MB/s), but because NTFS journal commits (`$LogFile` / `$Mft`), Registry hives, browser SQLite WAL flushes, Windows Defender, and Windows Update bombard an 80–120 IOPS spindle with thousands of scattered 4 KiB synchronous writes while interactive foreground reads stall behind head movement.

Anertia (`v1.1.0`) operates directly beneath `ntfs.sys` as a **WDM Boot-Start Storage Volume Upper Filter (`anertia.sys`)** paired with an outer-track cluster-pinning service (`AnertiaSvc`) and a zero-dependency single-file GUI installer (`Anertia-Setup-x64.exe` / `Anertia-Setup-arm64.exe`):

- **Single-File Self-Contained Win32 & WinPE GUI (`Anertia-Setup-{x64,arm64}.exe`)** — Pure-Go (`CGO_ENABLED=0`) native Win32 GDI executable with **zero** `.NET`, WebView2, or VC++ runtime dependencies. Runs identically on Live Windows 10/11 and minimal `X:\Windows` **WinPE**, automatically detecting WinPE offline-injection mode and inspecting `<Drive>:\Windows\System32\ntoskrnl.exe` PE Machine headers (`0x8664` x64 vs `0xAA64` ARM64) to block cross-architecture mismatches.
- **Boot-Start Phase-0 Pre-NTFS CoW Crash Replay & Early HotPack Preload** — Persists NTFS VBR serial identity and locked outer-track physical LBA extents under `HKLM\SYSTEM\CurrentControlSet\Services\Anertia\Parameters`. During `IRP_MN_START_DEVICE` (**synchronously before `ntfs.sys` mounts `C:`**), `anertia.sys` replays any uncommitted pre-crash `ANERCOW1` / `ANERSEG1` journal segments back to home LBAs (`EARLY_COW_REPLAYED`) and begins streaming up to **1 GiB** of `ANERHOT1` HotPack blocks into L1 RAM `T2` **~10 seconds before `services.exe` starts** (`EARLY_HOTPACK_LOADED`).
- **3-Tier Battery / UPS Power-Aware Adaptive Engine** — Kernel watcher polls `ZwPowerInformation(SystemBatteryState)` every 2 seconds:
  - **AC / UPS / Battery >= 25% (`POWER_BATTERY_OK`)**: `15,000 ms` defer-write coalescing for maximum 4 KiB overwrite absorption.
  - **Unbacked Desktop (`POWER_SAFE_DESKTOP`)**: `3,000 ms` bounded defer-write window while committing synchronous `FlushFileBuffers` barriers sequentially into the outer-track CoW journal.
  - **Low Battery < 25% on DC (`POWER_LOW_BATTERY_WT`)**: Executes an **immediate synchronous dirty flush to `0 B`** across all volumes and enforces `0 ms` Write-Through until AC power returns or charge recovers >= 30%.
- **Elastic ARC RAM Pool (16 GB RAM Tuned)** — Scales dynamically between **512 MiB and 4.5 GiB** on 16 GB systems, automatically rebalances across all active partitions on the system boot spindle, and yields RAM within milliseconds when Windows signals `\KernelObjects\LowMemoryCondition`.
- **Zero-RMW 512B Sector Bitmaps + Per-Spindle Actuator Coordinator** — Eliminates Read-Modify-Write seeks on sub-block 4 KiB writes inside 16 KiB cache lines, preempts background sweeps across **all** sibling partitions (`C:`, `D:`, ...) whenever any partition on the physical spindle has a foreground read waiting, and serializes background LBA elevator sweeps per spindle.
- **Outermost-Track Contiguous Containers + `MARK_HANDLE_PROTECT_CLUSTERS` Pinning** — Adaptively sizes `anertia_hotpack.bin` (up to **`1024 MiB`**) and `anertia_cow.bin` (up to **`512 MiB`**), consolidates fragmented extents toward LCN 0 (`FSCTL_GET_VOLUME_BITMAP` + `FSCTL_MOVE_FILE`), pins physical clusters exclusively via `dwShareMode = 0` + `FSCTL_MARK_HANDLE(MARK_HANDLE_PROTECT_CLUSTERS)` (`COW-PINNED`), and guarantees synchronous `IRP_MJ_CLEANUP` kernel destage/detach if `anertia-svc.exe` terminates unexpectedly.
- **Live Runtime Partition Resize & Dismount Safety** — Handles online `diskpart extend`, `shrink`, `FSCTL_LOCK_VOLUME`, `FSCTL_DISMOUNT_VOLUME`, and `IOCTL_VOLUME_OFFLINE` live without rebooting or serving stale blocks.

---

## Calibrated 1 TB 7200-RPM SATA HDD Physics Benchmark (`v1.1.0`)

Measured by `core/tests/bench_hdd_physics.c` (`make bench-physics`) driving the production Anertia C11 ARC + CoW + HotPack core over a calibrated **1 TiB 7200-RPM CMR SATA HDD** physics model (`4.17 ms` avg rotational latency, `2.0 + 11.0 * sqrt(|dLBA|/max)` ms seek curve, `195 -> 95 MB/s` ZBR outer-to-inner transfer rate, `6.0 ms` `FLUSH CACHE` spindle barrier):

| Windows 11 Workload Trace | Raw 7200-RPM HDD | Anertia v1.1.0 | Platter Seeks (Raw -> Anertia) | Effective IOPS | Speedup |
|---|---:|---:|---:|---:|---:|
| **1. Win11 Cold Boot** (`6,144 x 16 KiB = 96 MiB` across `80 GiB`) | `48.48 s` | **`0.88 s`** | `6,144` -> **`4`** (`-99.9%`) | `127` -> **`7,006 IOPS`** | **`55.3x`** |
| **2. Desktop 4K Write + Sync FLUSH Storm** (`10k` 4K writes + `500` flushes) | `89.10 s` | **`3.37 s`** | `10,000` -> **`0`** (`-100.0%`) | `112` -> **`2,966 IOPS`** | **`26.4x`** |
| **3. Foreground 4K Read under 3:1 Write Storm** (`4k` reads + `12k` writes) | `155.94 s` | **`6.87 s`** | `16,000` -> **`588`** (`-96.3%`) | `103` -> **`2,331 IOPS`** | **`22.7x`** |
| **4. Working-Set Zipfian 4K Random Read** (`20k` ops across `16 GiB` post-`512 MiB` scan) | `127.32 s` | **`35.30 s`** | `19,998` -> **`5,323`** (`-73.4%`) | `157` -> **`567 IOPS`** | **`3.6x`** |

- **Interactive Foreground 4 KiB Read Tail Latency under 3:1 Heavy Write + Flush Storm (Trace 3)**:
  - Raw 7200-RPM HDD: `P50 = 38.96 ms` | `P99 = 46.62 ms`
  - Anertia `v1.1.0` (ARC + CoW + Cross-Partition Read Preemption): **`P50 = 0.0010 ms` (`38,956x` faster)** | **`P99 = 11.52 ms` (`4.0x` faster)**

Verify directly on any live Windows 10/11 volume using the built-in 16-thread unbuffered (`FILE_FLAG_NO_BUFFERING`, bypassing NTFS page cache) A/B benchmark and 256 MiB on-platter SHA-256 torture suite:

```cmd
anertia-ctl bench --drive C: --threads 16 --size-mb 256
```

---

## Quick Start (Single-File GUI — Live Windows & WinPE)

Download the standalone GUI installer for your architecture from [Releases](https://github.com/AotianNeo/Anertia/releases):

- **`Anertia-Setup-x64.exe`** — Windows 10 (1809–22H2) & Windows 11 (21H2–26H1) **x64 / AMD64** (Live OS & WinPE x64)
- **`Anertia-Setup-arm64.exe`** — Windows 11 **ARM64** (Live OS & WinPE ARM64)

### Option A: Live Windows 10 / 11 One-Click Install
1. Launch **`Anertia-Setup-x64.exe`** (or `Anertia-Setup-arm64.exe`). It auto-elevates to Administrator and opens in **Live System Install / Manage Mode**.
2. Select your Power Policy (**Auto Battery/UPS Adaptive [Recommended]**, **Aggressive 15s**, or **Safe Desktop 3s**) and click **Install / Update Anertia**.
3. Reboot Windows (disable **Secure Boot** in UEFI firmware when running community test-signed builds).

### Option B: WinPE Offline System Injection (Right After Applying WIM/ESD)
1. Apply your Windows 10/11 `install.wim` or `install.esd` image to `C:\` inside WinPE.
2. Run **`Anertia-Setup-x64.exe`** (or `anertia-ctl.exe inject --target C:` from `Anertia-v1.1.0-win-x64.zip`).
3. Inside WinPE, the installer automatically switches to **WinPE Offline System Injection Mode**, detects the applied Windows installation (`C:`), validates `ntoskrnl.exe` architecture compatibility, and injects:
   - Boot-Start `anertia.sys` (`DISM /Add-Driver /ForceUnsigned` + offline `SYSTEM` hive `Services\Anertia` & `Volume` Class `UpperFilters`, preserving `volsnap`, `fvevol`, etc.)
   - Auto-start `AnertiaSvc` (`anertia-svc.exe`) for adaptive HotPack & outer-track CoW cluster locking
   - `AnertiaTest.cer` into offline `SOFTWARE` (`ROOT` & `TrustedPublisher`) + UEFI/Legacy BCD `testsigning on`
4. Reboot out of WinPE — Windows boots in Zero-Inertia mode from second zero, including OOBE.

---

## CLI Telemetry & Control (`anertia-ctl`)

```cmd
:: Live hit rate, ARC T1/T2 split, Phase-0 replay/preload flags, power tier & outer-zone LCNs
anertia-ctl status

:: Inspect physical LBA / LCN placement and outer-platter percentage of CoW & HotPack containers
anertia-ctl outer-status --drive C:

:: Verify exclusive MARK_HANDLE_PROTECT_CLUSTERS lock blocks external opens, deletes & defrag moves
anertia-ctl verify-lock --drive C:

:: Run 16-thread FILE_FLAG_NO_BUFFERING A/B kernel benchmark + 256 MiB on-platter SHA-256 torture test
anertia-ctl bench --drive C: --threads 16 --size-mb 256

:: Enable/resize outer-track CoW write-log (--force-outer relocates toward LCN 0 if placed mid-disk)
anertia-ctl cow-enable --drive C: --size-mb 512 --force-outer

:: Seal hottest T2 blocks sequentially into outer-track ANERHOT1 HotPack
anertia-ctl hotpack-save --drive C: --size-mb 1024

:: Flush dirty RAM blocks and destage CoW write-log back to home LBAs
anertia-ctl flush --destage

:: Configure RAM budget, defer-write window, power mode, or live power-tier simulation
anertia-ctl policy --max-mb 4096 --defer-ms 15000 --power-mode auto
anertia-ctl power-sim --tier real
```

---

## Build & Verify from Source

- **C11 Core ASan/UBSan 50,000-Op Torture Suite & 7200-RPM Physics Benchmark (Linux / macOS)**:
  ```bash
  make test
  make bench-physics
  ```
- **Go Race Suite & Cross-Architecture Static Analysis**:
  ```bash
  cd cmd && go test -race -count=1 ./...
  ```
- **Official Microsoft WDK Dual-Architecture Build (`x64` & `ARM64`, Visual Studio Build Tools + Go 1.22+)**:
  ```powershell
  nuget install Microsoft.Windows.WDK.x64 -OutputDirectory packages -NonInteractive
  nuget install Microsoft.Windows.WDK.arm64 -OutputDirectory packages -NonInteractive
  nuget install Microsoft.Windows.SDK.CPP.x64 -OutputDirectory packages -NonInteractive
  nuget install Microsoft.Windows.SDK.CPP.arm64 -OutputDirectory packages -NonInteractive

  .\driver\build_wdk.ps1 -Arch x64   -OutDir dist\package-x64   -DriverVersion 1.1.0.0
  .\driver\build_wdk.ps1 -Arch arm64 -OutDir dist\package-arm64 -DriverVersion 1.1.0.0
  ```
- **Sub-Second Native macOS Cross-Compiler & Signer (`clang-cl` + `lld-link` + `osslsigncode` + Single-File GUI)**:
  ```bash
  ./scripts/build_mac_native.sh all
  ```

## License

MIT License — Copyright (c) 2026 AotianNeo. See [LICENSE](LICENSE).
