# KTR2-Q10-Steam-Linux 系统架构解析

本文档说明 KT-R2 / Q10（MediaTek MT6878 / Dimensity 7300 + ARM Mali-G615）在原厂 Android 14 GKI `6.1.25` 内核上运行原生 Linux Steam 游戏模式的完整软件栈，以及与 ArmadaOS 的架构差异。

---

## 1. 整体启动与渲染链路

```mermaid
flowchart LR
    A["boot_a (Stock GKI 6.1.25)"] --> B["init_boot_a (Custom BusyBox init.c)"]
    B --> C["Load 34 MT6878 .ko + ocs72xxx_cf.bin"]
    C --> D["Switch-root to 16 GiB RO ext4 (userdata)"]
    D --> E["ktr2-rcS + Core Daemons"]
    E --> F["ktr2-kms-handoff (root SCM_RIGHTS)"]
    F --> G["gamescope-kbase-v6 (--backend ktr2kms, UID 1000)"]
    G --> H["MT6878 /dev/dri/card0 OVL Plane 37 (Zero-Copy DMA-BUF PRIME)"]
    I["Steam GamepadUI / FEX + Proton + DXVK"] --> J["Mali-G615 PanVK-on-kbase (/dev/mali0)"]
    J --> G
```

---

## 2. 关键工程突破

### 2.1 无 DRM Render Node 下的 Gamescope 直出 KMS（方案 2A）

联发科闭源 `mali_kbase` (`/dev/mali0`) 不暴露标准 Linux DRM render node (`/dev/dri/renderD128`)，因此上游 `gamescope` 原生 DRM 后端无法启动。

我们通过两个组件打通了**无 Weston 嵌套、零拷贝硬件翻页**的直出链路：

1. **`patches/gamescope-kbase-compat-v6.patch` (`CKtr2KmsBackend`)**：
   - 新增 `--backend ktr2kms`，绕过对 `drmProps.hasRender`、`libseat` 与 `libinput` 的硬依赖。
   - 利用 PanVK `vkGetMemoryFdKHR` 分配 3 槽 `1080×1620` 线性 DMA-BUF（`rowPitch=4352`、`DRM_FORMAT_MOD_LINEAR`），直接通过 `drmPrimeFDToHandle` + `drmModeAddFB2WithModifiers` 导入 MT6878 `mediatek-drm` 驱动并原子提交至 OVL Plane 37。
   - 按硬件 DSI-1 刷新率（`59795 mHz`）锁相硬件 VBlank，GPU 端完成 270° 旋转，彻底移除原先 Weston + `pixman` CPU 整帧拷贝。
   - 内建监听 `/run/ktr2/weston-pm.sock`，原生支持 `ktr2-powerbuttond` 的同步 CRTC0 DPMS 亮灭屏与深度休眠。
   - 同时保留客户端游戏的完整 AFBC 纹理支持，并保留首次解包或连续异常时自动回退 Weston 的安全兜底。
2. **`src/bootstrap/ktr2_kms_handoff.c`**：
   - 由 root 瞬间打开 `/dev/dri/card0`（持有 DRM Master）并绑定 `/run/ktr2/weston-pm.sock` (`0600`)，通过 Unix Domain Socket `SCM_RIGHTS` 一次性安全转交给非特权 UID 1000 的 `gamescope` 进程后立即退出，避免以 root 运行图形合成器或开放设备节点权限。

### 2.2 Android GKI 6.1 内核适配与用户态守护进程

Android GKI 6.1 内核关闭了 `CONFIG_SYSVIPC`，且硬件控制接口与标准桌面 Linux 存在较大差异。本项目通过一套轻量级自研 C 守护进程补齐完整掌机体验：

- **`ktr2_sysvipc.c` (`libktr2_sysvipc.so`)**：以 `LD_PRELOAD` 实现完整用户态 SysV 共享内存/信号量/消息队列（让 X11 MIT-SHM、Chromium/Steam 正常运作），并负责 Chromium GPU 进程 ANGLE-Vulkan 注入与大核亲和性调度。
- **`ktr2_inputd.c`**：读取 `synaptics_dsx` 触摸屏与 `KT Controller` 原生输入设备，负责竖屏→横屏 270° 触控坐标映射、60Hz 指数衰减惯性滑动（Kinetic Fling）以及 S3/S4 物理键到 Steam 菜单/QAM 的虚拟热键映射。
- **`ktr2_steamos_manager.c`**：实现 Valve SteamOS Manager D-Bus 接口，无缝对接 Steam 快捷菜单中的亮度调节、3~10W TDP 功率墙、GPU 锁频、帧率限制与 FSR 开关。
- **`ktr2_mango_hw.c` (`libktr2_mango_hw.so`)**：采集 `/proc/mtk_mali/gpu_utilization`、CPU 频率温度与电池功耗，构造虚拟 sysfs 喂给 `mangoapp`（走 Mali Zink 渲染 + 4Hz 限频 + 隐藏时零重绘）。
- **`ktr2_boostd.c`**：按 X11 焦点与游戏状态动态调度 4 颗 Cortex-A78 大核与频率策略。
- **`ktr2_volumed` & `ktr2-rcS` 功放 UAF 防护**：修正 `ocs72xxx_cf.bin` 功放固件加载检测逻辑避免重复解绑重绑，移除对已释放 ALSA `oca72xxx_*` 悬空控件的轮询写入，改由内核 DAPM 自动切换扬声器并在耳机插入/休眠时走实时 I2C sysfs 关断功放。

### 2.3 游戏帧率与流水线优化

- **`Proton-ARM64-Direct`**：设置 `DXVK_CONFIG="dxvk.enablePresentWait = False; dxgi.maxFrameLatency = 3"`，解除 DXVK 与 Gamescope 之间的串行互等。
- **`PANVK_WSI_SW_CACHED=1`**：在 Q10 `1080×1620` 上实测将 SW WSI 路径吞吐从 `157 FPS` 提升至 `322 FPS`（单帧回读耗时减半）。

---

## 3. 与 ArmadaOS 集成可行性评估

[ArmadaOS](https://github.com/armada-os/armada) 是基于 Fedora 44 `bootc` + ROCKNIX 主线内核打造的 ARM64 掌机 SteamOS 发行版。我们核对了其构建链（`Containerfile`、`packages/kernel`、`packages/mesa`、`abl/`），总结核心差异如下：

1. **内核硬门槛**：ArmadaOS 要求所有设备共用同一个上游主线内核（当前为 Linux 7.2.6）+ 高通 ROCKNIX ABL 引导，依赖主线 `drm/msm` 与设备树；而 MT6878 在主线 Linux 7.x 尚无可用显示、Mali GPU、Wi-Fi 与充放电驱动，必须依赖原厂 GKI 6.1.25 内核与闭源模块。
2. **图形栈硬门槛**：ArmadaOS 绑定高通 Adreno + Turnip + 标准 DRM render node；MT6878 的闭源 `mali_kbase` 无 render node，必须使用 PanVK-on-kbase 与定制版 `gamescope-kbase-v6`。
3. **结论**：现阶段在独立仓库维护是最务实的工程路线；待未来 MT6878 主线内核驱动成熟后，再考虑将板级支持提交至 ROCKNIX / ArmadaOS。
