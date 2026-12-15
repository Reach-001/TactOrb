# TactOrb

**TactOrb** 是基于 **ESP32-S3-Touch-AMOLED-1.43C**（466×466 圆形 AMOLED + 8MB Flash / 8MB OPI PSRAM）与定制圆形扩展底板（`ESP32_S3圆形扩展底板 V1.0`）构建的圆形触觉 AI 交互终端固件与硬件工程仓库。

## 硬件平台与子系统状态（2026-12-15）

主控开发板：**Waveshare `ESP32-S3-Touch-AMOLED-1.43C`（电池版）** + **定制圆形扩展底板 V1.0**

| 子系统 | 核心器件 / 接口 | I2C 地址 / 说明 | 状态 |
| :--- | :--- | :--- | :---: |
| 显示屏 | `CO5300` 1.43" 466×466 圆形 AMOLED | 原生 `spi_transaction_ext_t` 80MHz QSPI DMA，支持乒乓直通流式刷新与后处理光晕混合，实测 60–62 FPS | ✅ 已验证 |
| 电容触摸 | `CST820` | `0x15`（Core 0 异步中断读取，无阻塞） | ✅ 已验证 |
| 音频编解码 | `ES8311` + `ES7210` 双麦 | `0x18` / `0x40`（48kHz 零爆音会话、3:1 抽取上行、Opus 下行、开机三音与木鱼/骰子/棘轮采样音效） | ✅ 已验证 |
| 电源与按键 | `ETA6098` + ADC 电量 + `TP4054` + `BOOT` | `GPIO4` / `GPIO7` / `GPIO5` / `GPIO0`（低电预充与深睡防重启保护；BOOT 单击/双击/长按 2.5s 监督） | ✅ 已验证 |
| IO 扩展器 | `PI4IOE5V6408` | `0x44`（NFC 射频开关/使能、AW86927 复位、P7 `CHRG#` 磁吸充电底座检测） | ✅ 已验证 |
| 6 轴 IMU | `LSM6DSV16X` | `0x6A`（坐标对齐、NVS 零偏校准、ZUPT 温漂追踪、振动消隐、硬件背面双击检测、翻转/抬腕/摇晃识别） | ✅ 已验证 |
| 三模 NFC | `PN7160` + 双 `PE42421` + 双 `CUID` COB | `0x28`（CARD 1 / CARD 2 无源门禁卡、ACTIVE 主动读卡、Type 4 Tag NDEF 卡模拟、防竞态断电恢复） | ✅ 已验证 |
| 线性马达 LRA | `AW86927FCR` + iPhone 16 Pro 9Ω LRA | `0x5A`（F0 自校准、24kHz SRAM 波形预载、5 档升压 + Safe VBAT Bypass 降级与故障保护） | ✅ 已验证 |
| 小智 AI & MCP | `esp_xiaozhi` + `mcp-c-sdk` | WebSocket / OTA 语音对话、10 项硬件 MCP 工具、System Liquid Aura 60FPS 系统级液态光晕叠加层 | ✅ 已接入 |
| Wi-Fi & 校时 | ESP32-S3 Wi-Fi + SNTP | 8 组 NVS 多网络自动漫游、二维码 SoftAP 配网门户（同时支持运行时配置小智服务器 URL） | ✅ 已验证 |
| 裁剪项 | Qvar 侧滑 / 霍尔传感器 / USB-C Host 数字音频 | 按 [V2 规划](docs/FEATURE_PLAN_V2.md) 明确裁剪，不再开发 | ❌ 已砍掉 |

## 产品功能与交互（2026-12-15）

正式固件（`tactorb_fw`）默认进入表盘，沿用 [Soft Orb](docs/ui/SOFT_ORB_UI.md) 圆屏设计语言，核心交互与已实现功能如下：

- **表盘与四向手势**
  - 内置 3 套表盘（`精密刻度` / `经典指针` / `极简大字`），长按表盘进入编辑与平滑放大切换；无操作自动进入 AMOLED AOD，支持抬腕亮屏。
  - **下滑**打开控制中心（顶部 3/5 圆弧屏幕亮度滑轨 + Wi-Fi / 声音双球开关）。
  - **上滑**打开 4 球径向应用中心（`棘轮` / `木鱼` / `骰子` / `设置` + 中心 `小智` 入口）。
  - **右滑**打开 NFC 竖向层叠卡包（`门禁卡 1` / `门禁卡 2` / `碰一碰分享`），支持上下滑动切卡自动生效、离开自动关闭 PN7160 并恢复无源门禁卡。
  - **左滑**打开 M3 Expressive 番茄钟专注（支持惯性滚轮调时、表盘进度胶囊与扣放机身翻转启停）。
- **物理按键与体感交互**
  - **BOOT 单击**：在亮屏表盘直接触发 **System Liquid Aura** 液态光晕唤醒小智 AI（从 6:40 物理键方位扩散，无需切页）；光晕激活时单击退出；子页面单击回主页；AOD 下单击亮屏。
  - **BOOT 双击**：全局盲操切换 `门禁卡 1 ↔ 门禁卡 2`（卡 1 单次重击 / 卡 2 清晰双震），并同步打开卡包。
  - **BOOT 长按 2.5s**：任意界面硬件级安全重启。
  - **IMU 背面双击机身**：任意页面原地从屏幕中心触发 System Liquid Aura 唤醒小智 AI，对话中可双击打断/切换聆听。
- **小智 AI 语音与设备 MCP 控制**
  - 已注册 10 项硬件 MCP 工具，支持语音查询状态、调亮度/音量/主题、切换门禁卡、开启碰一碰分享、启停番茄钟、触发 LRA 震动与掷 3D 骰子。
  - 设置页提供「光晕预览」，支持离线体验液态光晕全流程（唤醒 → 聆听 → 思考 → 回答 → 收敛）。
- **触觉解压玩具**
  - **360° 惯性棘轮转盘**：支持「相机光圈 / 瑞士表冠 / 机械重锁」3 档棘轮手感与音效。
  - **电子木鱼**：高分拟真木鱼/木槌动画、连敲「功德+1」粒子喷泉、采样木鱼音与 LRA 同步反馈。
  - **3D 物理骰子**：支持触控或摇晃机身掷骰，配合桌面采样碰撞音效。
  - **电子宠物**：自然眨眼与抚摸呼噜微震反馈。
- **磁吸桌面底座与隐藏诊断**
  - 接通磁吸充电（`P7 CHRG#` 拉低）自动进入桌面模式（大字时钟 / 伴侣发光眼点击切换 + 底部小智快捷胶囊 + 低电预充防重启保护）。
  - **8 页硬件诊断 UI** 位于「应用中心 → 设置 → 关于设备 → 连续点击版本号 5 次」。

### 当前进展与后续计划

完整裁剪说明与任务清单见 [V2 功能规划](docs/FEATURE_PLAN_V2.md)：

- **已完成**：核心 BSP 与低电/触觉保护、产品表盘与手势框架、小智 AI 语音 + 10 项 MCP + System Liquid Aura 光晕、IMU 背面双击/抬腕/翻转、双 CUID 卡包与盲操、番茄钟、木鱼/3D 骰子/360° 棘轮/基础宠物、P7 磁吸底座、多 Wi-Fi 扫码配网。
- **待完善**：NFC 碰一碰自定义电子名片/Wi-Fi 与标签联动（当前 CE 仍为测试 URI）、甩手切卡、BLE/USB HID 无线创意旋钮、TOTP 动态令牌、3D 视差表盘与重力滚珠迷宫等扩展玩具。

> 下图为早期 Soft Orb 桌面端渲染基线对比（依次为 Orbit Type、应用中心、控制中心和设置，[查看原版](docs/ui/before.png)）：
>
> ![四页圆屏预览](docs/ui/after.png)

## 仓库目录结构

```text
TactOrb/
├── tactorb_fw/                     # 正式 ESP32-S3 1.43" 固件工程（ESP-IDF v6.0.1）
│   ├── main/                       # 应用入口（低电预充保护、双核任务、延迟 Wi-Fi、BOOT 监督）
│   ├── partitions.csv              # 8MB Flash 分区表（factory 6.88MB + model 1MB 预留）
│   └── components/
│       ├── bsp_143c/               # 板级驱动（CO5300/CST820/Audio/AI/Power/IOExp/IMU/NFC/LRA/Wi-Fi）
│       ├── app_ui/                 # 产品 UI（表盘/手势路由/液态光晕 Aura/卡包/番茄钟/玩具/底座/设置）
│       ├── hw_diag_ui/             # 8 页硬件诊断 UI（仪表盘/触摸/音频/显示/I2C&Wi-Fi/IMU/NFC/LRA）
│       ├── esp_xiaozhi/            # 小智 AI 语音对话客户端（WebSocket / OTA / MCP 桥接）
│       └── mcp-c-sdk/              # 设备端 MCP 工具注册与协议引擎
├── components/
│   ├── lvgl/                       # LVGL 8.4.1（由 tactorb_fw 复用）
│   ├── board_es3c28p/              # 早期 2.8" 开发板驱动（圆形模拟器遗留）
│   └── round_sim/                  # 早期 38mm Ø 466×466 圆形屏模拟器核心
├── docs/                           # 产品规划、UI 规范、触觉调优与硬件资料
│   ├── FEATURE_PLAN_V2.md          # 硬件裁剪后的可执行功能规划 V2
│   ├── HAPTIC_LATENCY.md           # LRA 延迟与故障排查记录
│   ├── HARDWARE_AND_FEATURE_SPEC.md
│   ├── PPT_OUTLINE.md
│   ├── ui/                         # Soft Orb UI 规范、内存预算与预览图
│   └── hardware/                   # 外壳与测试焊盘 DXF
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
