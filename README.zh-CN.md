<p align="center"><img src="docs/anertia-banner.svg" alt="Anertia Banner" width="100%"></p>

<div align="center">

**面向 Windows 10、Windows 11 与 WinPE（x64 & ARM64）的无惯性态内核存储相变引擎**

<p>
  <a href="README.md">English</a> ·
  <strong>简体中文</strong>
</p>

<p>
  <a href="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml"><img src="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml/badge.svg" alt="CI 状态" /></a>
  <a href="https://github.com/AotianNeo/Anertia/releases/latest"><img src="https://img.shields.io/github/v/release/AotianNeo/Anertia?style=flat-square&color=141413" alt="最新版本 v1.1.0" /></a>
  <img src="https://img.shields.io/badge/license-MIT-141413?style=flat-square" alt="MIT 协议" />
  <img src="https://img.shields.io/badge/windows-10%20%2F%2011%20(x64%20%26%20ARM64)-141413?style=flat-square" alt="Windows 10 与 11 x64 及 ARM64" />
  <img src="https://img.shields.io/badge/WinPE-单文件原生图形安装器-FF4F00?style=flat-square" alt="WinPE 单文件原生图形安装器" />
</p>

</div>

---

## 为什么叫 Anertia？（物理哲学 × 先锋工业设计）

- **词源与超前理念**：由古希腊语否定前缀 **`an-`（无、消解）** + **`inertia`（牛顿力学质量惯性）** 铸造而成，发音 `/əˈnɜːrʃə/`。
- 在一台现代电脑里，CPU、DRAM 与总线早已进入纳秒级纯电子态，唯独**机械硬盘**是整台机器里最后一件被**经典力学质量惯性（Inertia）**束缚的工业遗物——每分钟 7200 转铝镁盘片的角动量，以及音圈电机每次跨磁道都要对抗 `F = ma` 加减速的机械迟滞。
- 我们拒绝再用 `xxxCache`、`xxxTurbo`、`xxxBoost` 这类老派优化软件的俗套命名。**`Anertia` 的定义不是“给硬盘打补丁”，而是在操作系统内核与物理磁头之间完成一次相变——彻底抹除旋转与寻道的机械惯性，让铁盘进入「无惯性态（Zero-Inertia State）」。**

---

## 界面与实测预览

### 1. 单文件原生 Win32 图形安装器 —— 实机运行系统模式
![Anertia Native GUI — Live System Mode](docs/screenshots/anertia-gui-live.png)

### 2. 单文件原生 WinPE 图形安装器 —— 离线 WIM 系统注入模式
![Anertia Native GUI — WinPE Offline Injection Mode](docs/screenshots/anertia-gui-winpe.png)

### 3. 内核实时遥测与 16 线程 `FILE_FLAG_NO_BUFFERING` A/B 基准测试
![Anertia Kernel Telemetry & 16-Thread A/B Benchmark](docs/screenshots/anertia-cli-bench.png)

---

## 核心架构特性（`v1.1.0`）

Windows 10 与 Windows 11 在 7200 转机械硬盘上频繁陷入“**100% 活动时间假死**”，根源并非机械盘外圈顺序吞吐不足（可达 185–200 MB/s），而是 NTFS 日志（`$LogFile` / `$Mft`）、系统注册表、浏览器 SQLite WAL、Windows Defender 与系统更新同时向仅有 **80–120 IOPS** 的物理主轴倾泻成千上万次零碎的 4 KiB 同步随机写，迫使前台交互读取在漫长的磁头跨道寻道后排队。

Anertia（`v1.1.0`）以 **WDM Boot-Start 卷上层过滤驱动（`anertia.sys`）** 直接驻留在 `ntfs.sys` 正下方，配合外圈物理簇锁定服务（`AnertiaSvc`）与零依赖单文件图形安装器（`Anertia-Setup-x64.exe` / `Anertia-Setup-arm64.exe`），全程自动化运行：

- **单文件自包含 Win32 / WinPE 原生图形安装器（`Anertia-Setup-{x64,arm64}.exe`）** — 纯 Go（`CGO_ENABLED=0`）直接基于底层 Win32 GDI 构建瑞士极简主义高分屏界面，**零 `.NET`、零 WebView2、零 VC++ 运行库依赖**。既可在正常运行的 Windows 10/11 桌面一键安装与监控，也可在精简 `X:\Windows` **WinPE** 中直接双击启动，自动识别 WinPE 离线注入模式并读取目标系统 `ntoskrnl.exe` PE 机器头（`0x8664` x64 vs `0xAA64` ARM64）拦截跨架构误操作。
- **Boot-Start Phase-0 预挂载 CoW 断电重放与极早冷启动预热** — 将系统卷 NTFS 序列号与锁定的外圈物理 LBA 区间持久化在 `HKLM\SYSTEM\CurrentControlSet\Services\Anertia\Parameters`。开机 `IRP_MN_START_DEVICE` 阶段（**在 `ntfs.sys` 挂载 `C:` 之前！**），`anertia.sys` 同步将异常断电前已提交的 `ANERCOW1` / `ANERSEG1` 写日志段 100% 原位重放落盘（`EARLY_COW_REPLAYED`），并提前 `services.exe` 约 10 秒以 ~200 MB/s 连续流式拉回最高 **1 GiB** 的 `ANERHOT1` HotPack 热点块进入内存 `T2`（`EARLY_HOTPACK_LOADED`）。
- **电池 / UPS 电源感知三级自适应引擎** — 内核每 2 秒轮询 `ZwPowerInformation(SystemBatteryState)`，动态匹配供电安全边界：
  - **笔记本插电 / UPS 在线 / 电量 >= 25%（`POWER_BATTERY_OK`）**：启用 `15,000 ms` 延迟写合并，充分吸收高频 4 KiB 热点覆写；
  - **无 UPS 台式机（`POWER_SAFE_DESKTOP`）**：自动收敛至 `3,000 ms` 短窗口延迟写，并将应用同步 `FlushFileBuffers` 直接顺序追加提交至外圈 CoW 日志落盘；
  - **电池低电量告警 < 25%（`POWER_LOW_BATTERY_WT`）**：**立即执行全卷紧急同步刷盘至 `0 B` 脏数据**，并强制切换为 `0 ms` 直写模式（Write-Through），直至恢复插电或电量回升 >= 30%。
- **系统物理盘多分区协同 + 同主轴磁头仲裁器 + 在线无损扩缩容** — 自动加速系统启动盘同一物理主轴上的所有 `>= 4 GiB` 单盘分区（`C:`、`D:` 等），非系统物理盘与 NVMe/SATA 固态盘保持零开销直通；跨分区动态均衡 **512 MiB–4.5 GiB** 弹性 ARC 内存池（收到 `\KernelObjects\LowMemoryCondition` 毫秒级退让内存）；同主轴任意分区出现前台读请求时立即跨分区抢占后台刷盘，串行化后台 LBA 电梯扫描；原生支持在线 `diskpart extend` / `shrink` / `format`。
- **外圈连续物理簇强锁定（`MARK_HANDLE_PROTECT_CLUSTERS`）与 `IRP_MJ_CLEANUP` 防杀保护** — 根据系统内存与剩余容量自适应分配最高 **1 GiB `anertia_hotpack.bin` + 512 MiB `anertia_cow.bin`**；碎片化时通过 `FSCTL_GET_VOLUME_BITMAP` + `FSCTL_MOVE_FILE` 自动向 LCN 0 最外圈归并，以 `dwShareMode = 0` + `FSCTL_MARK_HANDLE(MARK_HANDLE_PROTECT_CLUSTERS)` 钉死物理簇（`COW-PINNED`）；即使 `anertia-svc.exe` 被 `taskkill /F` 强行终止，内核也在 `IRP_MJ_CLEANUP` 中同步回写并安全卸载 CoW 日志，绝不蓝屏或丢数据。

---

## 1 TB 7200 转 SATA 机械盘物理仿真 A/B 基准对比（`v1.1.0`）

由 `core/tests/bench_hdd_physics.c`（`make bench-physics`）直接驱动 Anertia C11 ARC + CoW + HotPack 核心引擎，在标定的 **1 TiB 7200-RPM CMR SATA 机械硬盘物理模型**（`4.17 ms` 平均旋转延迟、`2.0 + 11.0 * sqrt(|dLBA|/max)` ms 寻道曲线、`195 -> 95 MB/s` ZBR 外内圈传输率、`6.0 ms` `FLUSH CACHE` 主轴刷盘屏障）下实测：

| Windows 11 典型工作负载轨迹 | 裸 7200 转机械盘 | Anertia v1.1.0 | 物理磁头寻道次数 | 等效 IOPS | 加速比 |
|---|---:|---:|---:|---:|---:|
| **1. Win11 冷开机启动**（跨 `80 GiB` 读取 `6,144 x 16 KiB = 96 MiB`） | `48.48 s` | **`0.88 s`** | `6,144` -> **`4`**（`-99.9%`） | `127` -> **`7,006 IOPS`** | **`55.3x`** |
| **2. 桌面随机 4K 写 + 同步 FLUSH 风暴**（`10k` 次 4K 写 + `500` 次刷盘） | `89.10 s` | **`3.37 s`** | `10,000` -> **`0`**（`-100.0%`） | `112` -> **`2,966 IOPS`** | **`26.4x`** |
| **3. 3:1 重度后台写风暴下的前台 4K 读**（`4k` 读 + `12k` 写） | `155.94 s` | **`6.87 s`** | `16,000` -> **`588`**（`-96.3%`） | `103` -> **`2,331 IOPS`** | **`22.7x`** |
| **4. 512 MiB 大文件扫描后的 Zipf 16 GiB 工作集随机 4K 读**（`20k` 次） | `127.32 s` | **`35.30 s`** | `19,998` -> **`5,323`**（`-73.4%`） | `157` -> **`567 IOPS`** | **`3.6x`** |

- **3:1 重度后台写+刷盘风暴下的前台交互 4 KiB 读尾延迟（轨迹 3）**：
  - 裸 7200 转机械盘：`P50 = 38.96 ms` | `P99 = 46.62 ms`
  - Anertia `v1.1.0`（ARC + CoW + 跨分区读抢占）：**`P50 = 0.0010 ms`（快 `38,956` 倍）** | **`P99 = 11.52 ms`（快 `4.0` 倍）**

你也可以直接在实机 Windows 10/11 上运行内置的 **16 线程 `FILE_FLAG_NO_BUFFERING` 绕过系统页缓存内核直通 vs 加速 A/B 跑分 + 256 MiB 落盘 SHA-256 完整性拷机测试**：

```cmd
anertia-ctl bench --drive C: --threads 16 --size-mb 256
```

---

## 快速上手（单文件图形安装器 —— 实机与 WinPE 通用）

前往 [Releases](https://github.com/AotianNeo/Anertia/releases) 下载对应架构的单文件图形安装器：

- **`Anertia-Setup-x64.exe`** — Windows 10（1809–22H2）与 Windows 11（21H2–26H1）**x64 / AMD64**（实机系统 & x64 WinPE）
- **`Anertia-Setup-arm64.exe`** — Windows 11 **ARM64**（实机系统 & ARM64 WinPE）

### 场景一：当前运行 Windows 10 / 11 一键安装
1. 双击运行 **`Anertia-Setup-x64.exe`**（或 `Anertia-Setup-arm64.exe`），自动提权并进入 **当前运行系统安装/管理模式**。
2. 选择电源策略（默认推荐 **自动感知电池/UPS 自适应模式**），点击一键安装。
3. 重启系统即可进入无惯性态加速（社区测试签名版需在主板 UEFI 中关闭 **Secure Boot**）。

### 场景二：WinPE 释放 WIM/ESD 后一键离线系统注入
1. 在 WinPE 中按常规流程将 Windows 10/11 镜像释放至目标系统盘（如 `C:\`）。
2. 双击运行 **`Anertia-Setup-x64.exe`**（或使用 `Anertia-v1.1.0-win-x64.zip` 中的 `anertia-ctl.exe inject --target C:`）。
3. 程序自动识别 WinPE 环境并切换至 **WinPE 离线系统注入模式**，自动扫描已释放的 Windows 系统卷、校验 `ntoskrnl.exe` 架构匹配性，并一步完成：
   - 调用 `DISM /Add-Driver /ForceUnsigned` 及离线 `SYSTEM` 注册表注入 Boot-Start `anertia.sys` 与 `Volume` `UpperFilters`（完整保留 `volsnap`、`fvevol` 等系统原生驱动）
   - 注册开机自启服务 `AnertiaSvc`（`anertia-svc.exe`，自动自适应分配最高 1 GiB HotPack 与外圈锁定 CoW 日志）
   - 向离线 `SOFTWARE` 注册表直接注入 `AnertiaTest.cer` 根证书与受信任发布者证书，并开启 UEFI/Legacy BCD `testsigning on`
4. 重启退出 WinPE，从首次进入 OOBE 第一秒起即处于无惯性态加速。

---

## 命令行遥测与管理工具（`anertia-ctl`）

```cmd
:: 查看实时命中率、ARC T1/T2 分布、Phase-0 恢复/预热标志、当前电源档位与外圈物理簇位置
anertia-ctl status

:: 查看 CoW 写日志与 HotPack 容器的精确物理 LBA/LCN 起始偏移、连续片段数与外圈百分比
anertia-ctl outer-status --drive C:

:: 验证 MARK_HANDLE_PROTECT_CLUSTERS 物理簇强锁定（阻止外部读写、删除与碎片整理移动）
anertia-ctl verify-lock --drive C:

:: 运行 16 线程 FILE_FLAG_NO_BUFFERING 内核直通 vs 加速 A/B 跑分 + 256 MiB 落盘 SHA-256 校验拷机
anertia-ctl bench --drive C: --threads 16 --size-mb 256

:: 启用或扩容外圈连续 CoW 写日志（--force-outer 强制迁移至最靠近 LCN 0 的外圈空闲连续区）
anertia-ctl cow-enable --drive C: --size-mb 512 --force-outer

:: 手动将内存 T2 最热块顺序封包至外圈 ANERHOT1 HotPack 文件
anertia-ctl hotpack-save --drive C: --size-mb 1024

:: 立即将内存脏块刷盘并将 CoW 写日志全部按电梯序回写原位
anertia-ctl flush --destage

:: 动态配置内存上限、延迟写窗口、电源策略或模拟电源档位切换
anertia-ctl policy --max-mb 4096 --defer-ms 15000 --power-mode auto
anertia-ctl power-sim --tier real
```

---

## 从源码构建与验证

- **C11 核心引擎 ASan/UBSan 50,000 次对抗拷机测试与 7200 转机械盘物理基准（Linux / macOS）**：
  ```bash
  make test
  make bench-physics
  ```
- **Go 竞态单元测试与双架构静态检查**：
  ```bash
  cd cmd && go test -race -count=1 ./...
  ```
- **Windows 官方 WDK 双架构驱动构建（`x64` & `ARM64`，Visual Studio Build Tools + Go 1.22+）**：
  ```powershell
  nuget install Microsoft.Windows.WDK.x64 -OutputDirectory packages -NonInteractive
  nuget install Microsoft.Windows.WDK.arm64 -OutputDirectory packages -NonInteractive
  nuget install Microsoft.Windows.SDK.CPP.x64 -OutputDirectory packages -NonInteractive
  nuget install Microsoft.Windows.SDK.CPP.arm64 -OutputDirectory packages -NonInteractive

  .\driver\build_wdk.ps1 -Arch x64   -OutDir dist\package-x64   -DriverVersion 1.1.0.0
  .\driver\build_wdk.ps1 -Arch arm64 -OutDir dist\package-arm64 -DriverVersion 1.1.0.0
  ```
- **macOS 原生亚秒级交叉编译与打包签名（`clang-cl` + `lld-link` + `osslsigncode` + 单文件 GUI 安装器）**：
  ```bash
  ./scripts/build_mac_native.sh all
  ```

## 开源协议

基于 [MIT License](LICENSE) 开源。Copyright (c) 2026 AotianNeo.
