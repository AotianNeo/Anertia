<p align="center"><img src="docs/anertia-banner.svg" alt="Anertia Banner" width="100%"></p>

<div align="center">

**面向 Windows 10、Windows 11 与 WinPE（x64 & ARM64）的无惯性态内核存储引擎**

<p>
  <a href="README.md">English</a> ·
  <strong>简体中文</strong>
</p>

<p>
  <a href="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml"><img src="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml/badge.svg" alt="CI 状态" /></a>
  <a href="https://github.com/AotianNeo/Anertia/releases/latest"><img src="https://img.shields.io/github/v/release/AotianNeo/Anertia?style=flat-square&color=141413" alt="最新版本" /></a>
  <img src="https://img.shields.io/badge/license-MIT-141413?style=flat-square" alt="MIT 协议" />
  <img src="https://img.shields.io/badge/windows-10%20%2F%2011%20(x64%20%26%20ARM64)-141413?style=flat-square" alt="Windows 10 与 11 x64 及 ARM64" />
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

- **冷开机极速预热与断电自动自愈** — 开机进入桌面之前即从硬盘外圈连续预加载最高 **1 GiB** 最常用系统与软件数据到内存；即便遭遇意外断电，下次重启也会在系统挂载前自动重放恢复已提交数据。
- **终结机械盘 100% 活动时间假死** — 在内存中直接吸收系统更新、浏览器和杀软产生的零碎 4K 随机写，将写入风暴转化为外圈高速顺序写，并让前台打开应用与交互读取始终优先通行。
- **电池 / UPS / 台式机电源感知保护** — 自动区分笔记本电池、UPS 与无备用电源台式机并动态调节缓存写回策略；笔记本电池电量低于 25% 时立即清空脏数据并切换为直写保护。
- **弹性内存池与系统盘多分区协同** — 16 GB 内存电脑自动在 512 MiB–4.5 GiB 之间动态伸缩，自动加速系统盘同一物理硬盘上的所有分区（`C:`、`D:` 等，固态盘与其它硬盘零开销直通），游戏或浏览器需要内存时毫秒级退让。
- **单文件五语言原生图形界面（实机 & WinPE 通用）** — 零 `.NET`、零 WebView2 依赖，自动适配系统语言并支持在 **简体中文、繁體中文、English、日本語、한국어** 之间瞬时切换，内置跨架构防误装校验。
- **原生支持在线分区扩缩容与容器锁定** — 兼容磁盘管理与 `diskpart` 在线调整分区大小，自动锁定外圈加速容器文件防止碎片化或误删改。

## 7200 转机械硬盘物理仿真模型基准

基于开源 **1 TB 7200 转 SATA 机械盘物理仿真模型**（`make bench-physics`）直接驱动真实 Anertia 引擎测得：

| Windows 11 典型负载 | 裸 7200 转机械盘 | Anertia v1.1.0 | 物理寻道次数 | 加速比 |
|---|---:|---:|---:|---:|
| **冷开机启动**（跨 80 GiB 读取 96 MiB） | `48.48 s` | **`0.88 s`** | `6,144` -> **`4`**（`-99.9%`） | **`55.3x`** |
| **桌面 4K 随机写 + 同步刷盘风暴**（1 万次写 + 500 次刷盘） | `89.10 s` | **`3.37 s`** | `10,000` -> **`0`**（`-100%`） | **`26.4x`** |
| **3:1 重度后台写风暴下的前台交互读** | `155.94 s` | **`6.87 s`** | `16,000` -> **`588`**（`-96.3%`） | **`22.7x`** |
| **大文件扫描后的 4K 工作集随机读** | `127.32 s` | **`35.30 s`** | `19,998` -> **`5,323`**（`-73.4%`） | **`3.6x`** |

在 3:1 重度后台写风暴下，前台 4K 交互读中位延迟从 **`38.96 ms` 降至 `0.001 ms`**（`P99: 46.62 ms -> 11.52 ms`）。

## 快速上手

1. 前往 [Releases](https://github.com/AotianNeo/Anertia/releases) 下载 **`Anertia-Setup-x64.exe`**（ARM64 设备下载 **`Anertia-Setup-arm64.exe`**）。
2. **当前运行的 Windows 10/11**：双击运行安装器，选择电源模式，点击 **安装** 并重启电脑*（社区测试签名版需在主板 UEFI 关闭 Secure Boot）*。
3. **WinPE 离线注入**：在 WinPE 中释放完 Windows 镜像至 `C:\` 后直接双击 **`Anertia-Setup-x64.exe`** —— 自动切换 WinPE 模式、校验架构并一键注入驱动与服务，首次开机即生效。

## 命令行参考

```cmd
anertia-ctl status                                  :: 查看实时命中率、内存占用与当前电源档位
anertia-ctl bench --drive C: --threads 16           :: 运行 16 线程实机 A/B 跑分与落盘完整性校验
anertia-ctl flush --destage                         :: 立即将待写数据全部安全落盘
anertia-ctl policy --max-mb 4096 --power-mode auto  :: 调整内存上限或电源保护模式
anertia-ctl inject --target C:                      :: WinPE 无界面命令行一键离线注入
```

## 从源码构建

```bash
make test && make bench-physics      # C11 核心 ASan/UBSan 测试 + 7200 转物理模型基准
cd cmd && go test -race ./...        # Go 命令行、服务与图形界面单元测试
./scripts/build_mac_native.sh all    # macOS 交叉构建签名 x64 & ARM64 包（Windows 使用 .\driver\build_wdk.ps1）
```

## 开源协议

基于 [MIT License](LICENSE) 开源。Copyright (c) 2026 AotianNeo.
