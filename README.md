# TactOrb

**TactOrb** 是基于 **ESP32-S3-Touch-AMOLED-1.43C**（466×466 圆形 AMOLED + 8MB Flash / 8MB OPI PSRAM）与定制圆形扩展底板（`ESP32_S3圆形扩展底板 V1.0`）构建的圆形触觉交互终端固件与硬件工程仓库。

## 硬件平台与验证状态

主控开发板：**Waveshare `ESP32-S3-Touch-AMOLED-1.43C`（电池版）** + **定制圆形扩展底板 V1.0**

| 子系统 | 核心器件 / 接口 | I2C 地址 / 说明 | 状态 |
| :--- | :--- | :--- | :--- |
| 显示屏 | `CO5300` 1.43" 466×466 圆形 AMOLED | 原生 `spi_transaction_ext_t` 80MHz QSPI DMA，实测 60–62 FPS | ✅ 已验证 |
| 电容触摸 | `CST820` | `0x15`（Core 0 异步中断读取，无阻塞） | ✅ 已验证 |
| 音频编解码 | `ES8311` + `ES7210` 双麦 | `0x18` / `0x40`（双麦 VU、3s PSRAM 录音回放、开机提示音） | ✅ 已验证 |
| 电源与按键 | ADC 电量采样 + 充电状态 + LED + BOOT | `GPIO4` / `GPIO7` / `GPIO5` / `GPIO0`（短按强制回主页，长按 2.5s 安全重启） | ✅ 已验证 |
| IO 扩展器 | `PI4IOE5V6408` | `0x44`（NFC 射频开关/使能、AW86927 复位、侧键/霍尔/磁吸状态） | ✅ 已验证 |
| 6 轴 IMU | `LSM6DSV16X` | `0x6A`（屏幕坐标逆时针 90° 对齐、NVS 零偏校准、ZUPT 温漂追踪、振动消隐） | ✅ 已验证 |
| 三模 NFC | `PN7160` + 双 `PE42421` + 双 `CUID` COB | `0x28`（CARD 1 / CARD 2 无源刷卡 + ACTIVE 主动读卡，4 匝 42mm 线圈） | ✅ 已验证 |
| 线性马达 LRA | `AW86927FCR` + iPhone 16 Pro 9Ω LRA | `0x5A`（官方初始化序列、24kHz SRAM 波形合成、80–220Hz 调频、5 档升压） | ✅ 已验证 |
| Qvar 侧滑 / AI | `LSM6DSV16X Qvar` / 小智 AI | V2 暂停侧滑，AI 仅有界面原型 | 暂缓 |

## 产品界面进度（2026-12-12）

正式固件默认进入表盘。上滑打开应用中心，下滑打开控制中心，左滑查看今日概览，右滑进入卡包，长按编辑表盘。硬件诊断位于「应用中心 → 设置 → 硬件诊断」。AI 和工具仍处在开发阶段，默认隐藏，可通过 `TACTORB_SHOW_WIP` 展示。功能范围见 [V2 规划](docs/FEATURE_PLAN_V2.md)。

下图依次为 Orbit Type、应用中心、控制中心和设置。使用项目 LVGL 与字库在桌面端渲染，时间、电量、音量和联网状态为模拟输入。[查看同条件下的原版](docs/ui/before.png)

![四页圆屏预览](docs/ui/after.png)

沿用 [Soft Orb](docs/ui/SOFT_ORB_UI.md)，参考 [Apple watchOS 单屏交互](https://developer.apple.com/design/human-interface-guidelines/designing-for-watchos) 和 [Wear OS 圆屏布局与形状状态](https://developer.android.com/design/ui/wear/guides/foundations/quality-tiers)。应用名称与图标共用点击区。控制中心的亮度文字独立于滑条，网络连接和静音同时用文字、颜色及轮廓表示。

## 仓库目录结构

```text
TactOrb/
├── tactorb_fw/                     # 正式 ESP32-S3 1.43" 固件工程（ESP-IDF v6.0.1）
│   ├── main/                       # 应用入口（双核任务调度、硬件初始化、BOOT 看门狗）
│   └── components/
│       ├── bsp_143c/               # 板级驱动（CO5300/CST820/Audio/Power/IOExp/IMU/NFC/AW86927）
│       ├── app_ui/                 # 产品表盘、手势路由、控制中心、卡包、专注与设置
│       └── hw_diag_ui/             # 8 页硬件诊断 UI（仪表盘/触摸/音频/显示/I2C&Wi-Fi/IMU/NFC/LRA）
├── components/
│   ├── lvgl/                       # LVGL 8.4.1（由 tactorb_fw 复用）
│   ├── board_es3c28p/              # 早期 2.8" 开发板驱动（圆形模拟器遗留）
│   └── round_sim/                  # 早期 38mm Ø 466×466 圆形屏模拟器核心
├── docs/                           # 产品方案、硬件规格与 PPT 资料
│   ├── HARDWARE_AND_FEATURE_SPEC.md
│   ├── PPT_OUTLINE.md
│   ├── TactOrb_Proposal.pptx
│   └── hardware/
└── main/                           # 早期 2.8" 圆形屏模拟器示例入口
```

## 编译与烧录（正式固件 `tactorb_fw`）

环境要求：**ESP-IDF v6.0.1**（Target：`esp32s3`）。

```bash
cd tactorb_fw
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

> 若开发板未自动进入下载模式，按住 **BOOT** 键后轻按 **RESET** 键再松开 **BOOT** 键即可。
