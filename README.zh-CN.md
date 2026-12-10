<p align="center"><img src="docs/anertia-banner.svg" alt="Anertia Banner" width="100%"></p>

<div align="center">

**面向 Windows 7 SP1、Windows 8.1、Windows 10、Windows 11 与 WinPE（x64 & ARM64）的无惯性态内核存储引擎**

<p>
  <a href="README.md">English</a> ·
  <strong>简体中文</strong>
</p>

<p>
  <a href="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml"><img src="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml/badge.svg" alt="CI 状态" /></a>
  <a href="https://github.com/AotianNeo/Anertia/releases/latest"><img src="https://img.shields.io/github/v/release/AotianNeo/Anertia?style=flat-square&color=141413" alt="最新版本" /></a>
  <img src="https://img.shields.io/badge/license-MIT-141413?style=flat-square" alt="MIT 协议" />
  <img src="https://img.shields.io/badge/windows-7%20SP1%20%2F%208.1%20%2F%2010%20%2F%2011%20(x64%20%26%20ARM64)-141413?style=flat-square" alt="Windows 7 SP1 / 8.1 / 10 / 11 x64 及 ARM64" />
  <img src="https://img.shields.io/badge/WinPE-单文件原生图形界面-FF4F00?style=flat-square" alt="WinPE 单文件原生图形界面" />
</p>

</div>

---

## 为什么叫 Anertia？（物理哲学 × 先锋工业设计）

- **词源与超前理念**：由古希腊语否定前缀 **`an-`（无、消解）** + **`inertia`（牛顿力学质量惯性）** 铸造而成，发音 `/əˈnɜːrʃə/`。
- 在一台现代电脑里，CPU、DRAM 与总线早已进入纳秒级纯电子态，唯独**机械硬盘**是整台机器里最后一件被**经典力学质量惯性（Inertia）**束缚的工业遗物——每分钟 7200 转铝镁盘片的角动量，以及音圈电机每次跨磁道都要对抗 `F = ma` 加减速的机械迟滞。
- 我们拒绝再用 `xxxCache`、`xxxTurbo`、`xxxBoost` 这类老派优化软件的俗套命名。**`Anertia` 的定义不是“给硬盘打补丁”，而是在操作系统内核与物理磁头之间完成一次相变——彻底抹除旋转与寻道的机械惯性，让铁盘进入「无惯性态（Zero-Inertia State）」。**

---

## 界面与实测预览

<div align="center">
<table>
  <tr>
    <td align="center" valign="top" width="33%">
      <img src="docs/screenshots/anertia-gui-live.png" alt="Anertia 原生图形安装器 — 实机系统模式" />
      <br />
      <strong>实机系统模式</strong>
      <br />
      <sub>一键安装、实时状态监控与五语切换</sub>
    </td>
    <td align="center" valign="top" width="33%">
      <img src="docs/screenshots/anertia-gui-winpe.png" alt="Anertia 原生图形安装器 — WinPE 离线注入模式" />
      <br />
      <strong>WinPE 离线注入</strong>
      <br />
      <sub>自动识别释放的系统卷并校验架构</sub>
    </td>
    <td align="center" valign="top" width="33%">
      <img src="docs/screenshots/anertia-cli-bench.png" alt="Anertia 内核遥测与 16 线程 A/B 基准测试" />
      <br />
      <strong>实时遥测与 A/B 跑分</strong>
      <br />
      <sub>命中率统计与 16 线程落盘完整性校验</sub>
    </td>
  </tr>
</table>
</div>

## 核心特性

- **机器学习缓存引擎（用户态学习 + 内核态零浮点 O(1) 推理）** — 伴随服务在线训练 Belady-MIN 定点 GBDT 与马尔可夫冷启动关联图，内核热路径以纯整数推理（`10.4 ns/op`）拦截杀软/备份扫盘污染，并按 LBA 电梯序预读分散的冷应用启动链，自带防退化自愈熔断器。
- **30 秒级冷开机预热与断电/升级强一致** — 开机进入桌面之前即顺序流式预加载最高 **1 GiB** 热数据（完整涵盖 4 KiB NTFS/注册表半满块），配合加载即作废（Consume-on-Load）、关机终态签发与断电前挂载自愈，杜绝旧元数据回放。
- **终结机械盘 100% 活动时间假死** — 在内存中吸收系统更新、浏览器和杀软产生的零碎 4K 随机写，转化为顺序 CoW 日志并以 64 块批量电梯序回刷，前台读取始终优先插队。
- **电池 / UPS / 台式机电源感知保护** — 自动区分笔记本电池、UPS 与台式机动态调节写缓冲策略，电池电量低于 25% 时立即清空脏块并切换直写保护。
- **弹性内存池与系统盘多分区协同** — 自动加速系统盘同一物理硬盘上的所有分区（`C:`、`D:` 等，固态盘与其它硬盘零开销直通），内存紧张时毫秒级退让给游戏与浏览器。
- **单文件五语言 Direct2D 原生图形界面（Win7 SP1 – Win11 & WinPE 通用）** — x64 版采用零 UCRT 依赖（`msvcrt.dll`）、零 `.NET`、零 WebView2 独立单文件，200% HiDPI 锐利 DirectWrite 排版并内置 Win7 软渲染回退，支持 **简体中文、繁體中文、English、日本語、한국어** 瞬时切换与跨架构防误装校验。

## 真实 7200 转机械盘实机 A/B 实测（Windows 10 x64，QEMU-AEHD 物理盘片仿真）

在真实 **Windows 10 x64**（8 GB 内存，真实 NTFS + WDM `anertia.sys`，`rotation_rate=7200` + 真实 7200 转寻道/旋转/ZBR/刷盘物理引擎）下直接实测：

| 真实 7200 转机械盘场景 | 裸盘 / 纯 ARC 基线 | Anertia v1.2.2（ML 开启） | 物理寻道与实测说明 | 实测提速 |
|---|---:|---:|---|---:|
| **冷开机到桌面与服务就绪** | `110.99 s` *（原版裸盘）* | **`28.05 s`** | 寻道 `13,593` -> **`1,351`**（`-90.1%`，开机命中 `81.2%`） | **`3.96x`** |
| **300 MiB 冷扫盘 + 64 MiB 热 System32 并发** | `13.12 s` *（纯 ARC）* | **`8.55 s`** | 寻道 `1,144` -> **`818`**（`-28.5%`，误旁路仅 `0.36%`） | **`1.54x`** |
| **40 文件分散冷应用启动** *（尾部 39 文件）* | `1,493 ms` *（纯 ARC）* | **`182 ms`** | 磁盘读 `-67.1%`，马尔可夫预取精准率 **`96.8%`** | **`8.20x`** |
| **16 线程热态随机 4K 读** *（无缓冲）* | `670 IOPS` *（裸盘）* | **`124,882 IOPS`** | 冷态零退化（`Q16 4K: 1.01x`） | **`186.5x`** |
| **16 线程随机 4K 写** *（无缓冲）* | `572 IOPS` *（裸盘）* | **`42,484 IOPS`** | 32,768 槽位裸盘 SHA-256：**`0` 字节偏差** | **`74.3x`** |
| **4 线程 WAL 强刷风暴 + 前台读 60 个 DLL** | `15.18 s` *（裸盘）* | **`6.61 s`** | 前台耗时 `10.00 s` -> **`4.74 s`**（`2.11x`） | **`2.30x`** |

离线 7200 转 ML vs 纯 ARC 证伪压测（`make bench-ml`）：杀软大扫盘 + 热区 **`+48.2%`（`1.93x`）**、15 应用冷启 **`+52.7%`（`2.12x`）**、多阶段漂移 **`+67.6%`（`3.09x`）**、纯随机对抗 **`-0.00%`（`1.00x`，零退化）**。

同一套统一 x64 二进制在真实 **Windows 7 SP1 x64**（`6.1.7601`，KB4474419）7200 转物理盘片仿真下实测通过：冷开机 **`97.19 s` -> `63.57 s`（`-34.6%`，寻道 `-48.9%`）**、纯冷 256 MiB 128K 顺序读 **`1.43x`**、System32 **`6.98x` / `84.33x`**、随机 4K **`13.63x`**、70R/30W 混合 **`10.16x`**，**`0`** 蓝屏、**`0`** 完整性偏差。

## 快速上手

1. 前往 [Releases](https://github.com/AotianNeo/Anertia/releases) 下载 **`Anertia-Setup-x64.exe`**（ARM64 设备下载 **`Anertia-Setup-arm64.exe`**）。
2. **当前运行的 Windows 7 SP1 / 8.1 / 10 / 11**：双击运行安装器，选择电源模式，点击 **安装** 并重启电脑*（Windows 7 SP1 需已安装 SHA-2 补丁 KB4474419；社区测试签名版需在主板 UEFI 关闭 Secure Boot）*。
3. **WinPE 离线注入**：在 WinPE 中释放完 Windows 镜像至 `C:\` 后直接双击 **`Anertia-Setup-x64.exe`** —— 自动切换 WinPE 模式、校验架构并一键注入驱动与服务，首次开机即生效。

## 命令行参考

```cmd
anertia-ctl status                                  :: 查看实时命中率、ML 状态、内存占用与当前电源档位
anertia-ctl ml-status                               :: 查看 GBDT 模型版本、熔断器与马尔可夫预取命中统计
anertia-ctl ml-toggle --enable | --disable          :: 实时开关内核 ML 数据面（便于实盘 A/B 对比）
anertia-ctl bench --drive C: --threads 16           :: 运行 16 线程实机 A/B 跑分与 SHA-256 落盘完整性校验
anertia-ctl flush --destage                         :: 立即将待写数据全部安全落盘
anertia-ctl policy --max-mb 4096 --power-mode auto  :: 调整内存上限或电源保护模式
anertia-ctl inject --target C:                      :: WinPE 无界面命令行一键离线注入
```

## 从源码构建

```bash
make test test-ml bench-ml           # C11 ASan/UBSan 测试 + 零浮点审计 + 7200 转 ML vs ARC 基准
cd cmd && go test -race ./...        # Go 命令行、ML 训练/预取器、服务与图形界面单元测试
./scripts/build_mac_native.sh all    # macOS 交叉构建签名 x64 & ARM64 包（Windows 使用 .\driver\build_wdk.ps1）
```

## 开源协议

基于 [MIT License](LICENSE) 开源。Copyright (c) 2026 AotianNeo.
