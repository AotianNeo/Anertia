<p align="center"><img src="docs/anertia-banner.svg" alt="Anertia Banner" width="100%"></p>

<div align="center">

**Zero-Inertia Kernel Storage Engine for Windows 10, Windows 11 & WinPE (x64 & ARM64)**

<p>
  <strong>English</strong> ·
  <a href="README.zh-CN.md">简体中文</a>
</p>

<p>
  <a href="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml"><img src="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml/badge.svg" alt="CI" /></a>
  <a href="https://github.com/AotianNeo/Anertia/releases/latest"><img src="https://img.shields.io/github/v/release/AotianNeo/Anertia?style=flat-square&color=141413" alt="Latest Release" /></a>
  <img src="https://img.shields.io/badge/license-MIT-141413?style=flat-square" alt="MIT License" />
  <img src="https://img.shields.io/badge/windows-10%20%2F%2011%20(x64%20%26%20ARM64)-141413?style=flat-square" alt="Windows 10 and 11 x64 and ARM64" />
  <img src="https://img.shields.io/badge/WinPE-Native%20GUI-FF4F00?style=flat-square" alt="WinPE Native GUI" />
</p>

</div>

---

## Why Anertia? (Physics Philosophy × Avant-Garde Industrial Design)

- **Etymology**: Coined from Ancient Greek **`an-` ("without, dissolution of")** + **`inertia` ("Newtonian mass inertia")**, pronounced `/əˈnɜːrʃə/`.
- Inside a modern PC, the CPU, DRAM, and buses all operate in a nanosecond electronic regime. Only the **mechanical hard drive** remains bound by **classical Newtonian mass inertia** — spinning platters and a physical head fighting `F = m·a` acceleration on every track seek.
- Rather than recycling dated `xxxCache` or `xxxTurbo` utility names, **`Anertia` executes a storage phase transition between the OS kernel and physical platters — dissolving rotational and seek inertia so a mechanical HDD behaves in a Zero-Inertia State.**

---

## Screenshots

<div align="center">
<table>
  <tr>
    <td align="center" valign="top" width="33%">
      <img src="docs/screenshots/anertia-gui-live.png" alt="Anertia Native GUI — Live System Mode" />
      <br />
      <strong>Live Windows Mode</strong>
      <br />
      <sub>One-click install, live health &amp; 5-language UI</sub>
    </td>
    <td align="center" valign="top" width="33%">
      <img src="docs/screenshots/anertia-gui-winpe.png" alt="Anertia Native GUI — WinPE Offline Injection Mode" />
      <br />
      <strong>WinPE Offline Injection</strong>
      <br />
      <sub>Auto-detects applied Windows images &amp; arch</sub>
    </td>
    <td align="center" valign="top" width="33%">
      <img src="docs/screenshots/anertia-cli-bench.png" alt="Anertia Kernel Telemetry & 16-Thread A/B Benchmark" />
      <br />
      <strong>Telemetry &amp; A/B Bench</strong>
      <br />
      <sub>Live hit rates &amp; 16-thread integrity check</sub>
    </td>
  </tr>
</table>
</div>

## Features

- **Instant Cold Boot & Early Crash Recovery** — Streams up to **1 GiB** of your most-used Windows and app blocks into RAM during early boot before the desktop loads, and automatically heals interrupted writes on restart after a sudden power loss.
- **End 100% Disk Freezes Under Heavy Writes** — Absorbs scattered 4K writes from Windows Update, browsers, and antivirus in RAM, turns write bursts into smooth outer-track sequential writes, and lets interactive foreground reads cut straight to the front of the line.
- **Automatic Laptop, UPS & Desktop Power Protection** — Detects whether your PC has a battery or UPS and automatically selects safe write-buffering windows — flushing everything immediately and switching to instant write-through if laptop battery drops below 25%.
- **Elastic Memory That Yields to Games & Apps** — Uses 512 MiB to 4.5 GiB dynamically on a 16 GB PC, shares memory across all partitions (`C:`, `D:`, ...) on the OS hard drive while leaving SSDs and secondary drives untouched, and releases RAM within milliseconds when memory gets tight.
- **One-File Multi-Language GUI for Live Windows & WinPE** — Single standalone executable with zero `.NET` or WebView2 dependencies, automatic locale detection + instant switching across **English, Simplified Chinese, Traditional Chinese, Japanese, and Korean**, and built-in cross-architecture guard.
- **Live Partition Resize & Container Safety** — Stays fully compatible with live Disk Management / `diskpart` partition resizing and locks cache files on disk against fragmentation or accidental edits.

## Calibrated 7200-RPM HDD Physics Model Benchmark

Measured by running the real Anertia engine against our open-source **1 TB 7200-RPM SATA HDD physics model** (`make bench-physics`):

| Windows 11 Workload | Raw 7200-RPM HDD | Anertia v1.1.1 | Platter Seeks | Speedup |
|---|---:|---:|---:|---:|
| **Cold Boot** (96 MiB scattered across 80 GiB) | `48.48 s` | **`0.88 s`** | `6,144` -> **`4`** (`-99.9%`) | **`55.3x`** |
| **Desktop 4K Write + Sync Storm** (10k writes + 500 flushes) | `89.10 s` | **`3.37 s`** | `10,000` -> **`0`** (`-100%`) | **`26.4x`** |
| **Interactive Read under 3:1 Write Storm** | `155.94 s` | **`6.87 s`** | `16,000` -> **`588`** (`-96.3%`) | **`22.7x`** |
| **Working-Set 4K Random Read** (post-512 MiB scan) | `127.32 s` | **`35.30 s`** | `19,998` -> **`5,323`** (`-73.4%`) | **`3.6x`** |

Under heavy 3:1 write load, interactive 4K read median latency drops from **`38.96 ms` to `0.001 ms`** (`P99: 46.62 ms -> 11.52 ms`).

## Quick Start

1. Download **`Anertia-Setup-x64.exe`** (or **`Anertia-Setup-arm64.exe`** for Windows on ARM) from [Releases](https://github.com/AotianNeo/Anertia/releases).
2. **Live Windows 10/11**: Double-click the installer, choose your power profile, click **Install**, and reboot *(community test-signed builds require UEFI Secure Boot disabled)*.
3. **WinPE Offline Injection**: Right after applying your Windows image to `C:\` in WinPE, run **`Anertia-Setup-x64.exe`** — it auto-selects WinPE mode, verifies target architecture, injects the boot driver and service, and accelerates Windows from first boot.

## CLI Reference

```cmd
anertia-ctl status                                  :: Live cache hit rate, memory & power tier
anertia-ctl bench --drive C: --threads 16           :: Live unbuffered A/B benchmark & integrity test
anertia-ctl flush --destage                         :: Flush pending writes to disk immediately
anertia-ctl policy --max-mb 4096 --power-mode auto  :: Adjust memory cap or power profile
anertia-ctl inject --target C:                      :: Headless WinPE offline system injection
```

## Build from Source

```bash
make test && make bench-physics      # C11 core ASan/UBSan suite + 7200-RPM physics model
cd cmd && go test -race ./...        # Go CLI, service & GUI unit tests
./scripts/build_mac_native.sh all    # Cross-build signed x64 & ARM64 packages on macOS (or .\driver\build_wdk.ps1 on Windows)
```

## License

MIT License — Copyright (c) 2026 AotianNeo. See [LICENSE](LICENSE).
