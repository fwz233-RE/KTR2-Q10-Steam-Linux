<p align="center">
  <img src="docs/images/q10-handheld-steam.jpg" alt="KT-R2 / Q10 running Linux SteamOS GamepadUI" width="760">
</p>

<h1 align="center">KTR2-Q10-Steam-Linux</h1>

<p align="center">
  <strong>Native Linux SteamOS-like Gaming OS for KT-R2 / Q10 Handheld (MediaTek Dimensity 7300 / MT6878 · ARM Mali-G615)</strong>
</p>

<p align="center">
  <a href="README.md">简体中文</a> · <strong>English</strong>
</p>

<p align="center">
  <a href="https://github.com/fwz233-RE/KTR2-Q10-Steam-Linux/releases/latest"><img alt="Latest Release" src="https://img.shields.io/github/v/release/fwz233-RE/KTR2-Q10-Steam-Linux?label=Release&color=2ea44f"></a>
  <img alt="SoC" src="https://img.shields.io/badge/SoC-MediaTek%20MT6878%20(Dimensity%207300)-1f6feb">
  <img alt="GPU" src="https://img.shields.io/badge/GPU-Mali--G615%20(PanVK--kbase)-8957e5">
  <a href="LICENSE"><img alt="License" src="https://img.shields.io/badge/License-GPL--2.0--or--later-lightgrey"></a>
</p>

<p align="center">
  <a href="#1-real-hardware-screenshots">Screenshots</a> ·
  <a href="#2-features--hardware-support-matrix">Hardware Status</a> ·
  <a href="#3-flashing-guide-zero-dependency-one-click-windows-bundle">Flashing Guide</a> ·
  <a href="#4-why-standalone-instead-of-merging-into-armadaos">vs. ArmadaOS</a> ·
  <a href="docs/ARCHITECTURE.md">Architecture (ZH)</a> ·
  <a href="https://github.com/fwz233-RE/KTR2-Q10-Steam-Linux/releases/latest">Download Release</a>
</p>

---

**KTR2-Q10-Steam-Linux** brings a native, console-first SteamOS-like Linux environment to the **KT-R2 / Q10 (6+128 GB Wi-Fi Edition, MediaTek MT6878 / Dimensity 7300, ARM Mali-G615 GPU)** handheld.

By reusing the stock Android 14 GKI `6.1.25` kernel and vendor modules, this project bridges the proprietary `mali_kbase` (`/dev/mali0`, no DRM render node) driver with **PanVK-on-kbase Vulkan 1.3**, a custom **Gamescope direct `/dev/dri/card0` KMS zero-copy backend (`--backend ktr2kms`)**, and **ARM64 Steam + FEX + Proton** PC gaming. It ships as a **zero-dependency Windows one-click flash bundle** that writes only 3 UFS partitions and remains 100% reversible back to stock Android.

> [!WARNING]
> **Strict Device & Partition Warning**: The current Release bundle is **ONLY for the KT-R2 / Q10 6+128 GB Wi-Fi Edition (73 `UFS_LU2` partitions, matching stock `W260413` layout)**. **DO NOT** flash this onto the 8+256 GB (77-partition) revision or any other MediaTek device! Back up your personal Android data before flashing.

---

## 1. Real Hardware Screenshots

> All photos and framebuffer captures below were taken directly on a KT-R2 / Q10 unit (a real hardware demo video `KTR2-Q10-Steam-Demo.mp4` is also available in [Releases](https://github.com/fwz233-RE/KTR2-Q10-Steam-Linux/releases/latest)).

<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/images/q10-handheld-steam.jpg" alt="KT-R2 / Q10 handheld running Steam GamepadUI" width="100%"><br>
      <sub><b>KT-R2 / Q10 handheld running native Steam GamepadUI</b></sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/images/steam-home-ui.png" alt="Steam GamepadUI 1620x1080 capture" width="100%"><br>
      <sub><b>1620×1080 (3:2) landscape Steam library UI (Wi-Fi, battery, gamepad navigation)</b></sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/images/celeste-mangohud.png" alt="Celeste running with real MangoHUD hardware telemetry" width="100%"><br>
      <sub><b>PC game <i>Celeste</i> via FEX + Proton + PanVK with real MangoHUD hardware telemetry</b></sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/images/celeste-gameplay.png" alt="Celeste in-game capture" width="100%"><br>
      <sub><b><i>Celeste</i> in-game capture (runs at a locked 60 FPS after pipeline tuning)</b></sub>
    </td>
  </tr>
</table>

---

## 2. Features & Hardware Support Matrix

| Subsystem | Status | Implementation Details |
|---|---|---|
| **GPU Acceleration (Mali-G615)** | ✅ Working | Mesa 26.3 PanVK-on-kbase (`/dev/mali0`), Vulkan 1.3 + DXVK/Proton hardware rendering |
| **Direct KMS Zero-Copy Display** | ✅ Working | Custom `gamescope-kbase-v6` (`--backend ktr2kms`) + `ktr2-kms-handoff` (`SCM_RIGHTS` unprivileged DRM Master handoff), zero-copy triple-buffered `1080×1620` PanVK DMA-BUF PRIME scanout on `/dev/dri/card0` OVL Plane 37 (GPU 270° rotation, 59.8 Hz hardware VBlank lock, Weston fallback preserved) |
| **PC Gaming (Steam / FEX / Proton)** | ✅ Working | ARM64 Steam client + `Proton-ARM64-Direct` (`dxvk.enablePresentWait = False` pipeline parallelism + `PANVK_WSI_SW_CACHED=1`); *Celeste* measured at **60.1 FPS** with MangoHUD preset 3 enabled |
| **Built-in Gamepad / Hotkeys / Touch** | ✅ Working | Custom `ktr2-inputd` (built-in controller, S3/S4 → Steam/QAM hotkeys, rotated touchscreen with **60 Hz kinetic fling scrolling**) + `ktr2-hotplugd` for Bluetooth/USB gamepads |
| **SteamOS Quick Access Menu (QAM)** | ✅ Working | Custom `ktr2-steamos-manager` D-Bus service wired to brightness, FPS cap, FSR, 3–10W TDP, and GPU clock lock |
| **Hardware Telemetry Overlay (MangoHUD)** | ✅ Working | Custom `libktr2_mango_hw.so` feeding real Mali GPU load/clock/temp/power, CPU clock/temp/power, and battery stats to `mangoapp` (Mali Zink + 4 Hz rate-limited) |
| **Speakers / 3.5mm Jack / Bluetooth Audio** | ✅ Working | PipeWire + ALSA + `ocs72xxx_cf.bin` PA firmware + `ktr2-volumed` (kernel DAPM speaker routing + I2C sysfs mute; fixed kernel UAF reboot from stale `oca72xxx_*` ALSA controls) + Bluetooth 5.4 A2DP |
| **Wi-Fi & Bluetooth** | ✅ Working | MT6878 ConnInfra wireless drivers + NetworkManager + `ktr2-bt-bridge` |
| **Sleep / Wake / Charging** | ✅ Working | `ktr2-powerbuttond` + built-in `/run/ktr2/weston-pm.sock` CRTC0 DPMS suspend/resume + MTK LPM/DCM/SPM deep sleep modules + HL7139/PD charging |
| **Automatic Storage Expansion** | ✅ Working | Read-only 16 GiB ext4 Linux rootfs + first-boot auto-format of remaining ~93 GiB tail into `KTR2-STEAM` game partition + 3 GiB ZRAM + 4 GiB swapfile |

---

## 3. Flashing Guide (Zero-Dependency One-Click Windows Bundle)

### Prerequisites

1. **Verify your model**: **KT-R2 / Q10 6+128 GB Wi-Fi Edition** only (MT6878, 73 UFS partitions).
2. **Back up your data**: Flashing overwrites Android `userdata` (it never touches `super`, `vendor`, `preloader`, `gpt`, `nvram`, `proinfo`, or slot B).
3. **Download the all-in-one bundle**:
   - Go to [**GitHub Releases**](https://github.com/fwz233-RE/KTR2-Q10-Steam-Linux/releases/latest) and download the single archive **`KTR2-Q10-Steam-Linux-20261206-OneClick.7z`** (`1.86 GiB`, no split volumes needed).
   - Extract it with [7-Zip](https://www.7-zip.org/) into a **pure ASCII path** (e.g., `D:\KTR2-Flash`).

> The bundle includes `SPFlashToolV6.exe`, all Qt5/OpenSSL runtime DLLs, MediaTek `DA_BR.bin`, safe `Download Only` settings, the 3-partition scatter XML, all 3 verified partition images, and the native zero-dependency **`KTR2-Q10-OneClick-Flash.exe`**. **No Python, ADB, or WSL is required on a clean Windows 10/11 PC.**

### Method A: One-Click Flasher (Recommended)

1. Double-click **`KTR2-Q10-OneClick-Flash.exe`** in the extracted folder.
2. *(Optional, recommended)* Press **`3`** + Enter to run the built-in Windows CNG SHA-256 verification on all 3 partition images.
3. Press **`1`** + Enter to start the guided 3-partition flash:
   - **Unplug** the USB cable from your Q10 and **power it off completely** (black screen).
   - Press Enter to launch the background SP Flash Tool engine and wait for the green prompt **`[工具已就绪，正在扫描设备]`** (Ready & scanning).
   - **Now** plug the powered-off Q10 into your PC via USB-C. *(If not detected within 10 seconds, unplug, hold `Vol+` or `Vol-`, and plug back in.)*
4. Keep the cable undisturbed while `boot_a` → `init_boot_a` → `userdata` are written (~1–2 minutes total).
5. Once the green **Success** banner appears, unplug USB and hold the Power button to boot into Linux Steam.
6. **First Boot**: The first boot takes **~60–90 seconds** to format the remaining ~93 GiB tail into `KTR2-STEAM` and unpack the ARM64 Steam seed. Do not force power-off during first boot.

### Method B: SP Flash Tool V6 GUI (Manual)

Press **`2`** in `KTR2-Q10-OneClick-Flash.exe` (or open `spflash\SPFlashToolV6.exe` directly):

1. Set `Download-XML` to `spflash\download_agent\flash.xml`.
2. Verify mode is **`Download Only`** *(NEVER use `Format All` or `Firmware Upgrade`)*.
3. Verify storage type is **UFS** and **only 3 partitions** are checked:
   - `boot_a` (`0x29a00000`, 64 MiB)
   - `init_boot_a` (`0x31a00000`, 8 MiB)
   - `userdata` (`0x28d000000`, 3.00 GiB Android sparse)
4. Click **`Download`**, then connect the powered-off Q10 via USB-C.

### USB Driver & Restoring Stock Android

- **MediaTek USB Driver**: Most Windows 10/11 PCs work out of the box with Microsoft's built-in `usbser.sys`. If Device Manager shows a yellow warning icon, press **`4`** in `KTR2-Q10-OneClick-Flash.exe` to open the official MediaTek USB VCOM driver download page.
- **100% Reversible Restore to Android**: Because stock `super`, `vendor`, `vbmeta`, `preloader`, and `nvram` are untouched, flashing stock `W260413`'s `boot.img`, `init_boot.img`, and `userdata.img` back to those 3 partitions (`Download Only`) using [`flash/MT6878-6g128-android-3part-restore-scatter.xml`](flash/MT6878-6g128-android-3part-restore-scatter.xml) restores stock Android completely.

---

## 4. Why Standalone Instead of Merging into ArmadaOS?

This project shares the same console-first ARM64 SteamOS vision as [**ArmadaOS**](https://github.com/armada-os/armada), and we evaluated ArmadaOS's codebase early on. However, merging directly upstream into ArmadaOS is currently blocked by fundamental platform differences:

| Aspect | ArmadaOS (`armada-os/armada`) | KTR2-Q10-Steam-Linux |
|---|---|---|
| **Target SoCs** | Qualcomm Snapdragon (SM8250 / SM8550 / SM8650 / SM8750) | MediaTek Dimensity 7300 (MT6878) |
| **Kernel & Boot** | Single unified mainline **Linux 7.2.x** + ROCKNIX signed ABL + `dracut` | Stock **Android 14 GKI 6.1.25** kernel + 34 vendor/LPM `.ko` modules + custom BusyBox `init_boot_a` |
| **GPU & Display** | Adreno + Mesa Turnip + mainline `drm/msm` + `/dev/dri/renderD128` | Mali-G615 + proprietary `mali_kbase` (`/dev/mali0`, **no DRM render node**) + **PanVK-on-kbase** + custom `gamescope --backend ktr2kms` |
| **OS Base** | Fedora 44 `bootc` / OSTree + `systemd` + KDE Plasma Mobile | Read-only Ubuntu 24.04 ARM64 rootfs + BusyBox init + lightweight C daemons (`libktr2_sysvipc` for Android GKI missing SysV IPC, etc.) |
| **Distribution** | Generic SD-card images + OCI `bootc` OTA | SP Flash Tool V6 3-partition flash preserving Android layout |

**Future collaboration**: If mainline Linux gains full MT6878 display (MTK DRM), Mali Panthor, UFS, and ConnInfra support in the future, a proper device target can join ROCKNIX/ArmadaOS. Until then, standalone maintenance is the cleanest path, and our [`gamescope-kbase-compat-v6.patch`](patches/gamescope-kbase-compat-v6.patch) (render-node-less direct KMS backend) and [`ktr2_sysvipc.c`](src/bootstrap/ktr2_sysvipc.c) remain open for any MediaTek / Mali-kbase / Android-GKI handheld Linux port to reuse.

---

## 5. Repository Layout

```text
KTR2-Q10-Steam-Linux/
├── docs/
│   ├── ARCHITECTURE.md            # Deep dive: MT6878 GKI + PanVK + Direct KMS + ArmadaOS comparison
│   ├── FLASHING-GUIDE.md          # Detailed flashing, driver, and Android restore guide
│   └── images/                    # Real handheld photos & screenshots
├── src/
│   ├── bootstrap/                 # Custom C daemons & shims (init, inputd, steamos-manager, mango_hw, sysvipc, kms_handoff, boostd, powerbuttond, hotplugd, bt_bridge)
│   └── flasher/
│       └── ktr2_oneclick_flash.c  # Source code of zero-dependency Windows one-click flasher (.exe)
├── rootfs-overlay/                # System scripts & configs (ktr2-rcS, ktr2-game-session, ktr2-volumed, PipeWire, NM, Bluetooth)
├── patches/
│   ├── gamescope-kbase-compat-v6.patch  # Full Gamescope Mali-kbase & Direct KMS (--backend ktr2kms) patch
│   └── panvk-kbase-sources.lock         # Upstream PanVK-on-kbase (Mesa 26.3.0-devel) lockfile
├── flash/                         # 6+128 3-partition scatter XMLs & SHA256SUMS
└── tools/                         # Rootfs sync/repack, 8-point package verifier, and flasher build script
```

---

## 6. Credits & License

- Thanks to [**ArmadaOS**](https://github.com/armada-os/armada) and [**ROCKNIX**](https://github.com/ROCKNIX) for pioneering ARM64 handheld Linux/SteamOS architecture and inspiration.
- Thanks to **Valve Gamescope**, **Mesa PanVK / PanVK-on-kbase**, **FEX-Emu**, **Proton**, and **MangoHud**.
- Original source code and scripts in this repository are licensed under **GPL-2.0-or-later** (see [LICENSE](LICENSE)). Third-party components and vendor firmware modules in the release bundle retain their respective licenses.
