# 从零重建开发环境与编译指南 (Build & Reproduction Guide)

本文档说明如何在全新 Linux / WSL2 环境中，仅凭本仓库与 GitHub Release 中的基础刷机包，完整复现守护进程编译、Gamescope 直出 KMS 编译、PanVK 驱动构建与稀疏刷机包重打包。

---

## 1. 快速二次开发（基于 Release 刷机包修改守护进程与系统配置）

无需从零重新制作 Ubuntu 24.04 ARM64 根文件系统或重新收集内核模块与 Steam 种子：

1. 安装交叉编译与稀疏镜像工具（Ubuntu / WSL2）：
   ```bash
   sudo apt-get update
   sudo apt-get install -y gcc-aarch64-linux-gnu qemu-user-static \
       android-sdk-libsparse-utils e2fsprogs python3 mingw-w64 p7zip-full
   ```
2. 从 GitHub Releases 下载 `KTR2-Q10-Steam-Linux-20261206-OneClick.7z`，解压提取其中的 `userdata_q10_6g128_linux_20261206.simg`、`boot_a_q10_6g128_linux_20261206.img` 与 `init_boot_a_q10_6g128_linux_20261206.img`。
3. 展开 16 GiB ext4 根分区：
   ```bash
   simg2img userdata_q10_6g128_linux_20261206.simg rootfs.ext4
   ```
4. 编译自研守护进程：
   - Early initramfs (`init.c`) 与自测：参考 `tools/compile-bootstrap.sh`（静态编译 ARM64 + QEMU 自测）。
   - 用户态守护进程与 `LD_PRELOAD` 垫片（`src/bootstrap/ktr2_*.c`、`ktr2_drm_scanout.c`）：使用 `aarch64-linux-gnu-gcc` 编译为动态/静态二进制或共享库（`libktr2_sysvipc.so`、`libktr2_mango_hw.so`、`ktr2-weston-pm.so`）。
5. 使用 `tools/sync_and_repack_q10.sh` 与 `tools/repack_q10_6g128_sparse.py`（根据本机克隆目录调整脚本顶部 `REPO` / `ROOT` 路径变量）同步覆盖层并重新生成 Android 稀疏镜像，再用 `tools/verify_q10_6g128_package.py` 校验。

---

## 2. 从零编译 `gamescope-kbase-v6`（直出 KMS 后端）

- **上游源码仓库**：`https://github.com/OpenGamingCollective/gamescope.git`
- **锁定 Tag / Commit**：`3.17.0-ogc1`（`4246b87f49d6116d5f863131dcc401fc52840644`，含递归子模块）
- **核心补丁**：`patches/gamescope-kbase-compat-v6.patch`
- **构建脚本**：
  - `tools/build_gamescope_noble_deps.sh`：在隔离前缀 `/opt/ktr2/gamescope-runtime` 中构建私有新版图形依赖（锁定 `vulkan-headers`、`wayland`、`wayland-protocols`、`libdrm`、`pixman`、`libxkbcommon` 的精确 commit）。
  - `tools/build_gamescope_noble_arm64.sh`：在 `ubuntu:24.04` ARM64 Docker 容器（配合 `tonistiigi/binfmt` QEMU binfmt）内安装全部构建依赖、应用补丁并以 `-march=armv8.2-a+fp16+dotprod -mtune=cortex-a78` 编译 `gamescope`。

---

## 3. 从零编译 PanVK-on-kbase 驱动（及可选 Mesa 26.3 Zink）

- **PanVK-on-kbase 补丁集仓库**：`https://github.com/zenithblue-oss/panvk-kbase-android.git`（锁定 commit `cf70e02`）
- **上游 Mesa 锁定版本**：见 `patches/panvk-kbase-sources.lock`
  - 仓库：`https://gitlab.freedesktop.org/mesa/mesa.git`
  - Commit：`5a07217f034b3e50d8c7c7794f97a2df1742613b`（`Mesa 26.3.0-devel`）
- 如未来计划将 Steam GamepadUI 的 `GL Composer` 从 `llvmpipe` 迁移到 Mali-G615 GPU，可在同源 Mesa `26.3.0-devel` 树上开启 Gallium `zink` + GLX 编译隔离版 `zink_dri.so` 放入 `/opt/ktr2/panvk/lib/dri`。

---

## 4. 编译 Windows 零依赖一键刷机程序

```bash
bash tools/build_flasher.sh
```

输出为静态链接的 `KTR2-Q10-OneClick-Flash.exe`（仅依赖 Windows 系统自带 `bcrypt.dll` 做 SHA-256 校验与 Win32 API）。
