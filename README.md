<p align="center"><img src="docs/anertia-banner.svg" alt="Anertia Banner" width="100%"></p>

<div align="center">

**Zero-Inertia Kernel Storage Engine for Windows 7 SP1, Windows 8.1, Windows 10, Windows 11 & WinPE (x64 & ARM64)**

<p>
  <strong>English</strong> ·
  <a href="README.zh-CN.md">简体中文</a>
</p>

<p>
  <a href="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml"><img src="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml/badge.svg" alt="CI" /></a>
  <a href="https://github.com/AotianNeo/Anertia/releases/latest"><img src="https://img.shields.io/github/v/release/AotianNeo/Anertia?style=flat-square&color=141413" alt="Latest Release" /></a>
  <img src="https://img.shields.io/badge/license-MIT-141413?style=flat-square" alt="MIT License" />
  <img src="https://img.shields.io/badge/windows-7%20SP1%20%2F%208.1%20%2F%2010%20%2F%2011%20(x64%20%26%20ARM64)-141413?style=flat-square" alt="Windows 7 SP1, 8.1, 10 and 11 x64 and ARM64" />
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

- **ML-Guided Cache Admission, Eviction & Cold-Launch Prefetch** — Pairs an online user-mode learner (Belady-MIN GBDT trainer + Markov app-launch graph) with a zero-floating-point O(1) kernel scorer (`10.4 ns/op`) that blocks one-shot scan pollution and pre-warms scattered cold app launches in ascending LBA order.
- **Sub-30s Cold Boot & Crash-Safe HotPack** — Streams up to **1 GiB** of your hottest Windows and 4 KiB NTFS/registry blocks into RAM before the desktop starts, with single-use consume-on-load + shutdown finalization and automatic pre-mount CoW recovery after sudden power loss.
- **End 100% Disk Freezes Under Heavy Writes** — Absorbs scattered 4K writes from Windows Update, browsers, and antivirus in RAM, turns write bursts into sequential CoW writes with 64-block batched elevator destaging, and lets foreground reads cut straight to the front.
- **Automatic Laptop, UPS & Desktop Power Protection** — Adapts write-buffering windows automatically to AC, battery, or UPS status, flushing immediately and switching to instant write-through if laptop battery drops below 25%.
- **Elastic Memory That Yields to Games & Apps** — Scales dynamically on the OS hard drive (all partitions `C:`, `D:`, ...) while leaving SSDs and secondary drives untouched, and releases RAM within milliseconds under memory pressure.
- **One-File Multi-Language Direct2D GUI (Win7 SP1 – Win11 & WinPE)** — Standalone zero-UCRT executable (`msvcrt.dll` on x64) with zero `.NET` or WebView2 dependencies, 200% HiDPI crisp DirectWrite text with automatic Win7 software fallback, 5-language instant switching (**English, Simplified Chinese, Traditional Chinese, Japanese, Korean**), and built-in cross-architecture guard.

## Live 7200-RPM HDD Benchmark (Windows 10 x64, QEMU-AEHD Physical Platter Sim)

Measured on live **Windows 10 x64** (`8 GiB` RAM, real NTFS + WDM `anertia.sys`, `rotation_rate=7200` + real 7200-RPM seek/rotation/ZBR/flush physics):

| Real 7200-RPM HDD Workload | Raw HDD / Pure ARC | Anertia v1.2.2 (ML Active) | Physical Seeks / Notes | Speedup |
|---|---:|---:|---|---:|
| **Cold Boot to Desktop + Services** | `110.99 s` *(Raw HDD)* | **`28.05 s`** | `13,593` -> **`1,351`** (`-90.1%`, `81.2%` boot hit) | **`3.96x`** |
| **300 MiB Cold Scan + 64 MiB Hot System32** | `13.12 s` *(Pure ARC)* | **`8.55 s`** | `1,144` -> **`818`** (`-28.5%`, `0.36%` false bypass) | **`1.54x`** |
| **40-File Scattered Cold App Launch** *(tail 39 files)* | `1,493 ms` *(Pure ARC)* | **`182 ms`** | Disk reads `-67.1%`, Markov prefetch **`96.8%`** hit | **`8.20x`** |
| **16-Thread Warm Random 4K Read** *(unbuffered)* | `670 IOPS` *(Raw HDD)* | **`124,882 IOPS`** | Zero cold regression (`Q16 4K: 1.01x`) | **`186.5x`** |
| **16-Thread Random 4K Write** *(unbuffered)* | `572 IOPS` *(Raw HDD)* | **`42,484 IOPS`** | 32,768-slot on-platter SHA-256: **`0` mismatches** | **`74.3x`** |
| **4T WAL Flush Storm + Foreground 60 DLLs** | `15.18 s` *(Raw HDD)* | **`6.61 s`** | Foreground `10.00 s` -> **`4.74 s`** (`2.11x`) | **`2.30x`** |

Offline 7200-RPM ML vs Pure ARC falsification suite (`make bench-ml`): Defender Scan+Hot **`+48.2%` (`1.93x`)**, Repeated App Launches **`+52.7%` (`2.12x`)**, Multi-Phase Shift **`+67.6%` (`3.09x`)**, Adversarial Random/Shift **`-0.00%` (`1.00x`, zero regression)**.

Live **Windows 7 SP1 x64** (`6.1.7601`, KB4474419) 7200-RPM PlatterSim verification with the same unified x64 binary: cold boot **`97.19 s` -> `63.57 s` (`-34.6%`, seeks `-48.9%`)**, pure-cold 256 MiB 128K seq read **`1.43x`**, System32 **`6.98x` / `84.33x`**, rand 4K **`13.63x`**, mixed 70R/30W **`10.16x`**, **`0`** BSODs, **`0`** integrity mismatches.

## Quick Start

1. Download **`Anertia-Setup-x64.exe`** (or **`Anertia-Setup-arm64.exe`** for Windows on ARM) from [Releases](https://github.com/AotianNeo/Anertia/releases).
2. **Live Windows 7 SP1 / 8.1 / 10 / 11**: Double-click the installer, choose your power profile, click **Install**, and reboot *(Windows 7 SP1 requires SHA-2 update KB4474419; community test-signed builds require UEFI Secure Boot disabled)*.
3. **WinPE Offline Injection**: Right after applying your Windows image to `C:\` in WinPE, run **`Anertia-Setup-x64.exe`** — it auto-selects WinPE mode, verifies target architecture, injects the boot driver and service, and accelerates Windows from first boot.

## CLI Reference

```cmd
anertia-ctl status                                  :: Live cache hit rate, ML stats, memory & power tier
anertia-ctl ml-status                               :: Detailed GBDT model, circuit-breaker & Markov prefetch stats
anertia-ctl ml-toggle --enable | --disable          :: Live toggle between ML Active and Pure ARC (A/B testing)
anertia-ctl bench --drive C: --threads 16           :: Live unbuffered A/B benchmark & SHA-256 integrity test
anertia-ctl flush --destage                         :: Flush pending writes to disk immediately
anertia-ctl policy --max-mb 4096 --power-mode auto  :: Adjust memory cap or power profile
anertia-ctl inject --target C:                      :: Headless WinPE offline system injection
```

## Build from Source

```bash
make test test-ml bench-ml           # C11 ASan/UBSan + ML zero-FP audit + 7200-RPM ML vs ARC suite
cd cmd && go test -race ./...        # Go CLI, ML trainer/prefetcher, service & GUI unit tests
./scripts/build_mac_native.sh all    # Cross-build signed x64 & ARM64 packages on macOS (or .\driver\build_wdk.ps1 on Windows)
```

## License

MIT License — Copyright (c) 2026 AotianNeo. See [LICENSE](LICENSE).
