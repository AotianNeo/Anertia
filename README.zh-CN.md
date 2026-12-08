<div align="center">

# Anertia

**专为 Windows 10 / Windows 11 打造的开源全自动机械硬盘内核加速驱动——让 16 GB 内存 + 机械硬盘流畅运行，支持 WinPE 释放 WIM 后一键离线注入。**

<p>
  <a href="README.md">English</a> ·
  <strong>简体中文</strong>
</p>

<p>
  <a href="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml"><img src="https://github.com/AotianNeo/Anertia/actions/workflows/ci.yml/badge.svg" alt="CI 状态" /></a>
  <a href="https://github.com/AotianNeo/Anertia/releases/latest"><img src="https://img.shields.io/github/v/release/AotianNeo/Anertia?style=flat-square&color=111827" alt="最新版本" /></a>
  <img src="https://img.shields.io/badge/license-MIT-111827?style=flat-square" alt="MIT 协议" />
  <img src="https://img.shields.io/badge/windows-10%20%2F%2011%20x64-111827?style=flat-square" alt="Windows 10 与 11 x64" />
</p>

</div>

---

## 核心特性

Windows 10/11 在机械硬盘上频繁出现“100% 活动时间假死”，根源不是顺序读写慢，而是 NTFS 日志（`$LogFile`/`$Mft`）、注册表、浏览器 SQLite、Defender 和系统更新产生的海量随机 4K 同步写把 80–120 IOPS 的机械盘彻底打爆。

Anertia 以 **Boot-Start 卷上层过滤驱动（`anertia.sys`）** 驻留在 NTFS 正下方，全程零手动配置：

- **自动识别机械硬盘，SSD 零开销直通** — 内核通过 `StorageDeviceSeekPenaltyProperty` 自动区分机械盘与固态盘，仅加速容量 >= 4 GiB 的机械盘卷，NVMe/SATA 固态盘自动直通零损耗。
- **弹性 ARC 内存池（针对 16 GB 内存深度调优）** — 区别于 PrimoCache 静态圈死内存的痛点，16 GB 机器自动在 **512 MiB–4.5 GiB** 之间弹性伸缩；一旦游戏或浏览器触发 Windows `\KernelObjects\LowMemoryCondition` 低内存事件，毫秒级释放内存让路，压力解除后自动平滑回涨。
- **无 RMW 扇区位图延迟写 + LBA 电梯算法刷盘** — 16 KiB 缓存块内部以 512 字节扇区位图追踪脏/有效状态，随机 4K 写彻底消除读-改-写（RMW）寻道；重复热点覆写在内存中直接合并，空闲时按 LBA 升序合并成最高 256 KiB 连续大块刷盘，前台读请求随时抢占优先权。
- **L2 顺序 CoW 写日志引擎** — 将零碎随机 4K 写突发打包成带 **CRC32C 校验与序列号**的连续段，单次顺序追加写入硬盘外圈连续区域（约 180 MB/s），空闲时按 LBA 电梯排序异步回写原位，异常断电重启后自动重放已提交段。
- **关机持久化外圈热点读缓存（HotPack `ANERHOT1`）** — 关机/空闲时将内存 `T2` 中最热的 OS 与常用软件块顺序打包写入连续外圈文件，下次冷开机直接以约 200 MB/s 连续流式拉回内存，大幅削减冷启动与首次开软件的随机寻道；内置 NTFS `$Boot`/`$Mft` 离线修改锚点指纹，若进 WinPE 或双系统改过文件则自动作废，绝不读到脏缓存。
- **WinPE 释放 WIM 后即注即用** — 支持标准 `DISM /Image:C:\ /Add-Driver` 与一键离线注入工具，重启进入 OOBE 第一秒直接生效。

## WinPE 离线注入用法（释放完 WIM 直接用）

1. 从 [Releases](https://github.com/AotianNeo/Anertia/releases) 下载并解压 `Anertia-win64-pe.zip` 到 U 盘或 PE 目录。
2. 按常规流程在 WinPE 中向 `C:\` 释放 Win10 / Win11 的 `install.wim` 或 `install.esd`。
3. 双击运行 **`Anertia-PE.cmd`**（或命令行执行 `anertia-ctl.exe inject --target C:`），工具将自动完成：
   - 调用 `DISM /Image:C:\ /Add-Driver /ForceUnsigned` 并向离线 `SYSTEM` 注册表安全追加 Boot-Start `Anertia` 与 `Volume` `UpperFilters`（完整保留 `volsnap` 等系统过滤驱动）
   - 注册后台服务 `AnertiaSvc`（开机自动流式加载 HotPack 与挂载 CoW 日志，关机自动封包刷新）
   - 将测试签名证书 `AnertiaTest.cer` 直接写入离线 `SOFTWARE` 注册表（`ROOT` 与 `TrustedPublisher`）
   - 自动定位 UEFI ESP 分区或传统 MBR 的 BCD 并开启 `testsigning on`
4. 重启退出 WinPE 即可（社区测试签名版需在 BIOS 关闭 **Secure Boot**）。

如需在 WinPE 一键回滚移除，运行 **`Anertia-PE-Remove.cmd`** 即可无痕还原。

## 实机 Windows 10 / 11 用法

以管理员身份运行 **`Anertia-Install.cmd`** 并重启，之后随时可查看状态或按需微调：

```cmd
anertia-ctl status
anertia-ctl cow-enable --drive C: --size-mb 256
anertia-ctl hotpack-save --drive C: --size-mb 256
anertia-ctl flush --destage
anertia-ctl policy --max-mb 4096 --defer-ms 15000
```

## 开源协议

基于 [MIT License](LICENSE) 开源。Copyright (c) 2026 AotianNeo.
