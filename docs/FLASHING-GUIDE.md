# KT-R2 / Q10 完整刷机与恢复指南

> **适用机型**：KT-R2 / Q10 **6+128 Wi-Fi 版**（MediaTek MT6878，73 个 UFS_LU2 分区，对应原厂 `W260413` 布局）。  
> **切勿用于**：8+256 版（77 分区）或其他型号设备！

---

## 一、刷机包内容说明

从 [GitHub Releases](https://github.com/fwz233-RE/KTR2-Q10-Steam-Linux/releases/latest) 下载并解压 `KTR2-Q10-Steam-Linux-20261206-OneClick.7z` 后，目录结构如下：

```text
KTR2-Q10-Steam-Linux-20261206/
├── KTR2-Q10-OneClick-Flash.exe           # 零依赖 Windows x64 原生一键刷机程序
├── README-FLASH.txt                      # 离线刷机速查说明
├── SHA256SUMS.txt                        # 3 个分区镜像官方 SHA-256 校验值
└── spflash/
    ├── SPFlashToolV6.exe (+ DLL / plugins)
    ├── option.ini                        # 已锁定仅启用 Download Only 模式
    ├── download_agent/
    │   ├── DA_BR.bin
    │   ├── flash.xml                     # 指向 3 分区 scatter
    │   └── flash.xsd
    ├── MT6878-6g128-linux-steam-3part-20261206-scatter.xml
    ├── boot_a_q10_6g128_linux_20261206.img       (64 MiB)
    ├── init_boot_a_q10_6g128_linux_20261206.img  (8 MiB)
    └── userdata_q10_6g128_linux_20261206.simg    (3.00 GiB 稀疏 -> 16 GiB ext4)
```

> 若 Release 采用分卷发布（`.7z.001`、`.7z.002`…），请将**所有分卷**下载到同一个文件夹后，右键 `.7z.001` 使用 7-Zip 解压即可自动合并。

---

## 二、安全写入范围（为什么几乎不可能变砖）

本刷机方案严格限定 **Download Only** 模式，且仅写入 UFS LU2 上的 3 个分区：

| 分区名 | UFS_LU2 起始地址 | 大小 | 作用 |
|---|---|---|---|
| `boot_a` | `0x29a00000` | 64 MiB | 启动内核（GKI 6.1.25） |
| `init_boot_a` | `0x31a00000` | 8 MiB | 通用 Linux BusyBox 引导 + 功放固件 |
| `userdata` | `0x28d000000` | 3.00 GiB (展开 16 GiB) | Linux SteamOS 根分区（首次开机自动把尾部 ~93 GiB 格式化为 `KTR2-STEAM` 游戏分区） |

**绝对不会触碰**：`preloader`、GPT 分区表、`nvram`、`proinfo`、`vbmeta`、`super`、`vendor` 或 B 槽。

---

## 三、方法 A：零依赖一键刷入（推荐）

1. 将解压后的 `KTR2-Q10-Steam-Linux-20261206` 文件夹放在**纯英文路径**（例如 `D:\KTR2-Flash`）。
2. 双击 **`KTR2-Q10-OneClick-Flash.exe`**。
3. 建议先输入 **`3`** 回车校验 3 个镜像的 SHA-256 哈希，确认全部 `[通过]`。
4. 输入 **`1`** 回车开始刷机：
   - **先拔掉** Q10 的 USB 线并彻底关机（黑屏）。
   - 按回车启动 `SPFlashToolV6` 后台等待引擎。
   - 待窗口显示绿色 **`[工具已就绪，正在扫描设备]`** 后，将关机黑屏状态的 Q10 用 USB-C 数据线插入电脑。
   - 若 10 秒内未触发连接，请拔线后按住 **音量+** 或 **音量-** 再插入 USB。
5. 进度自动完成 3 个分区写入（约 1~2 分钟，期间请勿拔线）。
6. 看到绿色 **`刷入成功`** 后拔线，长按电源键开机。

---

## 四、方法 B：SP Flash Tool V6 图形界面刷入

1. 在 `KTR2-Q10-OneClick-Flash.exe` 主菜单输入 **`2`**（或直接双击 `spflash\SPFlashToolV6.exe`）。
2. `Download-XML` 选择 `spflash\download_agent\flash.xml`。
3. 核对以下 3 项：
   - 下拉模式为 **`Download Only`**
   - 底部状态栏显示 **`UFS`**
   - 仅勾选 `boot_a`、`init_boot_a`、`userdata` 三个分区
4. 点击顶部 **`Download`** 按钮，然后插入彻底关机状态的 Q10 等待绿色完成弹窗。

---

## 五、首次开机与日常使用提示

- **首次启动等待**：刷机后首次开机会自动对 UFS 尾部剩余约 93 GiB 空间执行格式化（卷标 `KTR2-STEAM`），并解压 ARM64 Steam 种子包，耗时约 **60~90 秒**，期间请勿断电。
- **按键映射**：
  - `S3` / 左侧功能键：Steam 主菜单
  - `S4` / 右侧功能键：Steam 快捷菜单（QAM：亮度、帧率限制、TDP、GPU 锁频、性能监控浮层）
  - 电源键短按：休眠/唤醒；长按：关机
- **触屏滑动**：支持 60Hz 惯性滑动，直接手指上下/左右滑动即可浏览 Steam 游戏库。

---

## 六、无损刷回原厂 Android

如果以后想恢复出厂 Android 系统，只需准备原厂 `W260413` 固件包中的 3 个文件：
- `boot.img` → 改名为 `boot_a_restore_W260413.img`
- `init_boot.img` → 改名为 `init_boot_a_restore_W260413.img`
- `userdata.img` → 改名为 `userdata_factory_seed_W260413.img`

将以上 3 个文件与仓库中的 [`flash/MT6878-6g128-android-3part-restore-scatter.xml`](../flash/MT6878-6g128-android-3part-restore-scatter.xml) 放进 `spflash/`，将 `spflash/download_agent/flash.xml` 中的 `<scatter>` 改为 `../MT6878-6g128-android-3part-restore-scatter.xml`，再打开 `SPFlashToolV6.exe` 以 **`Download Only`** 写回这 3 个分区即可 100% 恢复原厂 Android。

---

## 七、常见故障排查

| 现象 | 原因与解决方法 |
|---|---|
| 一直停在「等待扫描设备」 | ① 确认先启动工具再插线；② 拔线后按住音量+或音量-再插；③ 换主板后置 USB 口或更换数据线；④ Windows 设备管理器若有黄色感叹号，在刷机工具按 `4` 安装联发科 USB VCOM 驱动。 |
| 提示路径错误或无法打开 XML | 文件夹路径包含中文或过深，将整个目录移动到 `D:\KTR2-Flash` 后重试。 |
| 刷机日志排查 | 每次一键刷机都会在 `logs\flash-YYYYMMDD-HHMMSS\QT_FLASH_TOOL_V6.log` 保存完整日志，提交 Issue 时附上该日志即可快速定位。 |
