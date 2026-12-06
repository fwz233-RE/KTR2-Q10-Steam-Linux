<p align="center">
  <img src="docs/images/q10-handheld-steam.jpg" alt="KT-R2 / Q10 running Linux SteamOS GamepadUI" width="760">
</p>

<h1 align="center">KTR2-Q10-Steam-Linux</h1>

<p align="center">
  <strong>Native Linux SteamOS-like Gaming OS for KT-R2 / Q10 Handheld (MediaTek Dimensity 7300 / MT6878 · ARM Mali-G615)</strong>
</p>

<p align="center">
  <strong>简体中文</strong> · <a href="README_EN.md">English</a>
</p>

<p align="center">
  <a href="https://github.com/fwz233-RE/KTR2-Q10-Steam-Linux/releases/latest"><img alt="Latest Release" src="https://img.shields.io/github/v/release/fwz233-RE/KTR2-Q10-Steam-Linux?label=Release&color=2ea44f"></a>
  <img alt="SoC" src="https://img.shields.io/badge/SoC-MediaTek%20MT6878%20(Dimensity%207300)-1f6feb">
  <img alt="GPU" src="https://img.shields.io/badge/GPU-Mali--G615%20(PanVK--kbase)-8957e5">
  <a href="LICENSE"><img alt="License" src="https://img.shields.io/badge/License-GPL--2.0--or--later-lightgrey"></a>
</p>

<p align="center">
  <a href="#一实机截图展示">实机截图</a> ·
  <a href="#二核心特性与硬件支持状态">硬件支持</a> ·
  <a href="#三刷机教程零环境依赖一键刷入">刷机教程</a> ·
  <a href="#四为什么独立维护而非合入-armadaos">与 ArmadaOS 对比</a> ·
  <a href="docs/ARCHITECTURE.md">系统架构</a> ·
  <a href="https://github.com/fwz233-RE/KTR2-Q10-Steam-Linux/releases/latest">下载一键刷机包</a>
</p>

---

**KTR2-Q10-Steam-Linux** 是面向 **KT-R2 / Q10（6+128 Wi-Fi 版，联发科 MT6878 / 天玑 7300，ARM Mali-G615 GPU）** 掌机的原生 Linux SteamOS 风格系统移植项目。

本项目复用原厂 Android 14 GKI `6.1.25` 内核与硬件模块，在无 DRM render node 的闭源 `mali_kbase` 驱动上完整打通了 **PanVK-on-kbase Vulkan 硬件加速 + Gamescope 直出 `/dev/dri/card0` KMS 零拷贝合成 + ARM64 Steam / FEX / Proton PC 游戏运行链路**，并提供**零环境依赖的 Windows 一键刷机整合包**，仅写入 3 个分区即可体验，且可随时无损刷回原厂 Android。

> [!WARNING]
> **机型与分区强警告**：当前 Release 刷机包**仅适用于 KT-R2 / Q10 6+128 Wi-Fi 版（73 个 UFS_LU2 分区，对应原厂 W260413 分区表）**。**严禁**刷入 8+256（77 分区）或其他 MTK 设备！刷机前请务必备份原 Android 个人数据。

---

## 一、实机截图展示

> 以下均为 KT-R2 / Q10 实机实拍与帧缓冲真实截屏（含实机演示视频可在 [Releases](https://github.com/fwz233-RE/KTR2-Q10-Steam-Linux/releases/latest) 中查看）。

<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/images/q10-handheld-steam.jpg" alt="Q10 实机手持运行 Steam GamepadUI" width="100%"><br>
      <sub><b>KT-R2 / Q10 实机运行 Steam 大屏模式 (GamepadUI)</b></sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/images/steam-home-ui.png" alt="Steam GamepadUI 1620x1080 实机截屏" width="100%"><br>
      <sub><b>1620×1080 (3:2) 原生横屏 Steam 游戏库界面（含 Wi-Fi / 电量 / 手柄导航）</b></sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/images/celeste-mangohud.png" alt="《蔚蓝》实机运行 + MangoHUD 真实硬件遥测" width="100%"><br>
      <sub><b>PC 游戏《蔚蓝 (Celeste)》经 FEX + Proton + PanVK 实机运行与 MangoHUD 真实遥测</b></sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/images/celeste-gameplay.png" alt="《蔚蓝》关卡内实机运行" width="100%"><br>
      <sub><b>《蔚蓝》关卡内实机画面（优化后已支持 60 FPS 稳帧运行）</b></sub>
    </td>
  </tr>
</table>

---

## 二、核心特性与硬件支持状态

| 模块 | 状态 | 实现说明 |
|---|---|---|
| **GPU 硬件加速 (Mali-G615)** | ✅ 正常 | 基于 Mesa 26.3 PanVK-on-kbase (`/dev/mali0`)，支持 Vulkan 1.3、DXVK/Proton PC 游戏硬件渲染 |
| **显示直出与零拷贝合成** | ✅ 正常 | 自研 `gamescope-kbase-v6` (`--backend ktr2kms`) + `ktr2-kms-handoff`（`SCM_RIGHTS` 零提权交接 DRM Master），直接经 `/dev/dri/card0` 原子翻页 + PanVK DMA-BUF PRIME 零拷贝三缓冲扫描输出（硬件 270° 旋转、59.8Hz VBlank 锁相），并保留 Weston 兜底 |
| **PC 游戏运行 (Steam / FEX / Proton)** | ✅ 正常 | ARM64 Steam 客户端 + `Proton-ARM64-Direct`（启用 `dxvk.enablePresentWait = False` 流水线并行 + `PANVK_WSI_SW_CACHED=1`），实测《蔚蓝》开启 3 级性能监控稳跑 **60.1 FPS** |
| **原生手柄 / 快捷键 / 触控** | ✅ 正常 | 自研 `ktr2-inputd`（内置手柄、S3/S4 映射 Steam/QAM 键、触屏横屏旋转映射与 **60Hz 指数衰减惯性滑动**）+ `ktr2-hotplugd` 蓝牙/USB 手柄热插拔 |
| **SteamOS 快捷菜单 (QAM)** | ✅ 正常 | 自研 `ktr2-steamos-manager` 原生对接亮度、帧率限制、FSR、3~10W TDP、GPU 锁频与系统信息 |
| **性能监控浮层 (MangoHUD)** | ✅ 正常 | 自研 `libktr2_mango_hw.so` 提供真实 Mali GPU 负载/频率/温度/功耗、CPU 频率/温度/功耗与电池电量，Zink 硬件渲染 + 4Hz 限频低占用 |
| **扬声器 / 耳机 / 蓝牙音频** | ✅ 正常 | PipeWire + ALSA + `ocs72xxx_cf.bin` 功放固件 + `ktr2-volumed`（内核 DAPM 自动切换双扬声器/3.5mm 耳机，已根治功放解绑悬空 ALSA 控件导致的内核 UAF 重启）+ 蓝牙 5.4 A2DP |
| **Wi-Fi / 蓝牙** | ✅ 正常 | MT6878 ConnInfra 无线驱动 + NetworkManager + `ktr2-bt-bridge` |
| **休眠唤醒 / 充电管理** | ✅ 正常 | `ktr2-powerbuttond` 短按亮灭屏/休眠 + 内建 `/run/ktr2/weston-pm.sock` CRTC0 DPMS 同步控制 + LPM/DCM/SPM 深度省电模块 + HL7139/PD 充电驱动 |
| **自动存储扩展** | ✅ 正常 | 只读 16 GiB ext4 系统根分区 + 首次开机自动格式化尾部剩余 ~93 GiB 为 `KTR2-STEAM` 游戏数据盘 + 3 GiB ZRAM + 4 GiB swapfile |

---

## 三、刷机教程（零环境依赖，一键刷入）

### 准备工作

1. **确认设备型号**：仅限 **KT-R2 / Q10 6+128 Wi-Fi 版**（MT6878，73 个 UFS 分区）。
2. **备份数据**：刷机会覆盖原 Android 的 `userdata` 分区（不会动 `super` / `vendor` / `nvram` / `proinfo` / B 槽），请提前备份 Android 里的个人资料。
3. **下载一键刷机整合包**：
   - 前往 [**GitHub Releases 页面**](https://github.com/fwz233-RE/KTR2-Q10-Steam-Linux/releases/latest) 下载 `KTR2-Q10-Steam-Linux-20261206-OneClick.7z`（如为分卷包 `.7z.001` / `.7z.002`，需将全部分卷下载至同一目录）。
   - 使用 [7-Zip](https://www.7-zip.org/) 将压缩包解压到一个**纯英文路径**（例如 `D:\KTR2-Flash`）。

> 本整合包已内置 `SPFlashToolV6.exe`、全部 Qt5/OpenSSL 依赖库、联发科 `DA_BR.bin`、3 分区安全配置文件与原生零依赖一键刷机程序 `KTR2-Q10-OneClick-Flash.exe`，**一台刚装好系统的干净 Windows 10/11 电脑无需安装 Python / ADB / WSL 即可直接刷机**。

### 方法 A：零依赖一键刷机（推荐）

1. 双击运行解压目录中的 **`KTR2-Q10-OneClick-Flash.exe`**。
2. （建议）首次刷机先输入 **`3`** 回车，内置 SHA-256 校验器会自动验证 3 个镜像文件完好无损。
3. 输入 **`1`** 回车，进入一键刷入向导：
   - **先拔掉** Q10 的 USB 数据线，并将 Q10 **彻底关机（黑屏状态）**。
   - 按回车键启动刷机引擎，等待窗口弹出绿色提示 **`[工具已就绪，正在扫描设备]`**。
   - **此时**用 USB-C 数据线将关机状态的 Q10 插入电脑（若 10 秒内无反应，请拔线后按住 `音量+` 或 `音量-` 再插线）。
4. 保持数据线连接不要触碰，等待进度走完 `boot_a` → `init_boot_a` → `userdata`（总耗时约 1~2 分钟）。
5. 看到绿色 **`刷入成功`** 提示后拔掉数据线，长按电源键开机。
6. **首次开机说明**：系统会自动格式化尾部 ~93 GiB 空间为 `KTR2-STEAM` 游戏库分区并解压 ARM64 Steam 运行时，耗时约 **60~90 秒**，请耐心等待直至进入 Steam 登录界面，期间切勿强制断电。

### 方法 B：SP Flash Tool V6 图形界面手动刷机

如果你习惯手动核对分区，可以在 `KTR2-Q10-OneClick-Flash.exe` 主菜单输入 **`2`**（或直接运行 `spflash\SPFlashToolV6.exe`）：

1. 在 `Download-XML` 栏选择 `spflash\download_agent\flash.xml`。
2. 核对下载模式为 **`Download Only`**（严禁使用 `Format All` 或 `Firmware Upgrade`）。
3. 核对底部存储类型为 **UFS**，且分区列表**仅勾选 3 个分区**：
   - `boot_a` (`0x29a00000`, 64 MiB)
   - `init_boot_a` (`0x31a00000`, 8 MiB)
   - `userdata` (`0x28d000000`, 3.00 GiB 稀疏镜像)
4. 点击 **`Download`**，再将彻底关机状态的 Q10 接入电脑等待绿勾完成。

### 驱动与刷回原厂 Android

- **联发科 USB 驱动**：绝大多数 Windows 10/11 已自带 `usbser.sys` 免驱识别；若设备管理器出现黄色感叹号 / 无法握手，可在 `KTR2-Q10-OneClick-Flash.exe` 菜单按 **`4`** 打开官方驱动页安装 MediaTek USB VCOM 驱动。
- **随时无损刷回 Android**：因为本刷机包**完全没有改动**原厂 `super`、`vendor`、`vbmeta`、`preloader` 与 `nvram`，只要用原厂 `W260413` 固件里的 `boot.img`、`init_boot.img`、`userdata.img` 配合本仓库的 [`MT6878-6g128-android-3part-restore-scatter.xml`](flash/MT6878-6g128-android-3part-restore-scatter.xml) 执行 `Download Only` 写回 3 个分区即可完整恢复原厂 Android。详细步骤见 [docs/FLASHING-GUIDE.md](docs/FLASHING-GUIDE.md)。

---

## 四、为什么独立维护而非合入 ArmadaOS？

本项目在设计理念上与优秀的 ARM64 掌机发行版 [**ArmadaOS**](https://github.com/armada-os/armada)（SteamOS-like Linux for ARM handhelds）非常相似，我们也在移植初期深度调研过 ArmadaOS 源码并尝试过主线内核适配，但经实测确认**现阶段无法直接合入 ArmadaOS 上游**，必须独立维护：

| 对比维度 | ArmadaOS (`armada-os/armada`) | KTR2-Q10-Steam-Linux (本项目) |
|---|---|---|
| **目标 SoC 架构** | 高通骁龙（SM8250 / SM8550 / SM8650 / SM8750） | 联发科天玑 7300（MT6878） |
| **内核与引导链** | 单一统一主线 **Linux 7.2.x** + ROCKNIX 签名 ABL + `dracut` | 复用原厂 **Android 14 GKI 6.1.25** 内核 + 34 个原厂/省电 `.ko` + 自研 BusyBox `init_boot_a` |
| **GPU 与显示栈** | Adreno + Mesa Turnip + 标准 `drm/msm` + `/dev/dri/renderD128` | ARM Mali-G615 + 闭源 `mali_kbase` (`/dev/mali0`, **无 DRM render node**) + **PanVK-on-kbase** + 自研 `gamescope --backend ktr2kms` |
| **系统底座** | Fedora 44 `bootc` / OSTree + `systemd` + KDE Plasma Mobile | 轻量只读 Ubuntu 24.04 ARM64 rootfs + BusyBox init + 一整套自研轻量 C 守护进程（`libktr2_sysvipc` 补齐 Android GKI 缺失的 SysV IPC 等） |
| **刷写与分发** | SD 卡通用镜像 + OCI `bootc` OTA | SP Flash Tool V6 安全 3 分区写入（保留原厂 Android 分区布局） |

**未来协同方向**：如果未来 Linux 主线内核补齐了 MT6878 的显示（MTK DRM）、Mali Panthor、UFS 与 ConnInfra 驱动，本设备的板级配置将可以顺理成章接入 ROCKNIX / ArmadaOS 生态；在此之前，本项目的 [`gamescope-kbase-compat-v6.patch`](patches/gamescope-kbase-compat-v6.patch)（无 render node 直出 KMS 后端）与 [`ktr2_sysvipc.c`](src/bootstrap/ktr2_sysvipc.c) 等核心组件可作为其他联发科 / Mali-kbase / Android-GKI 掌机移植项目的独立参考。更详细的技术解析见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。

---

## 五、仓库目录结构

```text
KTR2-Q10-Steam-Linux/
├── docs/
│   ├── ARCHITECTURE.md            # 系统架构、直出 KMS 与 ArmadaOS 对比详解
│   ├── FLASHING-GUIDE.md          # 完整刷机、驱动与原厂 Android 恢复指南
│   └── images/                    # 实机照片与截屏素材
├── src/
│   ├── bootstrap/                 # 全部自研 C 守护进程与兼容层源码
│   │   ├── init.c                 # init_boot_a 通用早期引导与模块装载器
│   │   ├── ktr2_kms_handoff.c     # SCM_RIGHTS 零提权 DRM Master & PM socket 交接器
│   │   ├── ktr2_inputd.c          # 手柄快捷键 + 触屏旋转与 60Hz 惯性滑动守护进程
│   │   ├── ktr2_steamos_manager.c # SteamOS QAM 快捷菜单 D-Bus 后端 (TDP/亮度/FSR/锁频)
│   │   ├── ktr2_mango_hw.c        # MangoHUD 真实 Mali/CPU/电池遥测注入库
│   │   ├── ktr2_sysvipc.c         # 适配 Android GKI 的用户态 SysV IPC + 环境调度垫片
│   │   ├── ktr2_boostd.c          # 4x Cortex-A78 大核调度与 X11 焦点提频守护进程
│   │   ├── ktr2_powerbuttond.c    # 电源键亮灭屏 / 深度休眠管理
│   │   ├── ktr2_hotplugd.c        # 动态蓝牙/USB/uinput 手柄热插拔
│   │   ├── ktr2_bt_bridge.c       # 蓝牙 HCI 桥接服务
│   │   └── ktr2_weston_pm.c       # Weston 兜底模式 DPMS 休眠插件
│   └── flasher/
│       └── ktr2_oneclick_flash.c  # 零依赖 Windows 原生一键刷机工具源码
├── rootfs-overlay/                # rootfs 文本配置与系统脚本 (ktr2-rcS, ktr2-game-session, ktr2-volumed 等)
├── patches/
│   ├── gamescope-kbase-compat-v6.patch  # Gamescope Mali-kbase & 直出 card0 KMS 完整补丁
│   └── panvk-kbase-sources.lock         # 上游 PanVK-on-kbase (Mesa 26.3.0-devel) 版本锁文件
├── flash/                         # 6+128 3 分区 scatter 与校验文件
└── tools/                         # 镜像同步打包、8 项自动校验与刷机工具编译脚本
```

---

## 六、致谢与许可证

- 致谢 [**ArmadaOS**](https://github.com/armada-os/armada) 与 [**ROCKNIX**](https://github.com/ROCKNIX) 提供了 ARM64 SteamOS 掌机系统的架构灵感与宝贵参考。
- 致谢 **Valve Gamescope**、**Mesa PanVK / PanVK-on-kbase**、**FEX-Emu**、**Proton** 与 **MangoHud** 开源社区。
- 本仓库自研源码与脚本采用 **GPL-2.0-or-later** 协议开源（见 [LICENSE](LICENSE)）；刷机整合包中所含第三方组件与原厂固件模块各自遵循其原有许可。
