# TactOrb

**TactOrb** 是一款基于 **ESP32-S3-Touch-AMOLED-1.43C**（466×466 圆形 AMOLED · 8MB Flash · 8MB OPI PSRAM）与定制圆形扩展底板（`ESP32_S3圆形扩展底板 V1.0`）打造的**掌心圆形触觉 AI 交互终端**——将 60FPS 圆屏交互、iPhone 拆机线性马达（LRA）、三模 NFC 卡包、小智语音 AI（含 10 项硬件 MCP 控制）与桌面磁吸伴侣融为一体。

![TactOrb 核心四屏预览：精密刻度表盘、应用中心、控制中心、设置](docs/ui/after.png)

> 以上及下文全部圆屏画面均由本项目真实 **LVGL 8.4.1** 固件代码、中文字库与液态光晕引擎在桌面端原像素（466×466）直接渲染输出（时间、电量、Wi-Fi 与 AI 对话文本为演示输入；[查看早期 UI 基线对比](docs/ui/before.png)）。

---

## 界面与核心体验一览

### 1. 三款原生圆屏表盘与编辑切换

沿用 [Soft Orb](docs/ui/SOFT_ORB_UI.md) 圆屏视觉体系，内置 **精密刻度**、**经典指针**、**极简大字** 三套原生表盘。长按表盘进入编辑预览，左右滑切换并支持平滑放大展开过渡；闲置自动进入低功耗 AMOLED 常亮（AOD），支持 **抬腕自动亮屏**。

![三款原生表盘与编辑预览：精密刻度、经典指针、极简大字](docs/ui/watchfaces.png)

- **上排（表盘编辑）**：长按表盘进入，左右滑动切换三款表盘，轻点预览即刻应用并持久化至 NVS。
- **下排（全屏实景）**：`精密刻度`（60 刻度高亮当前分针 + 底部电量弧）、`经典指针`（经典 12/60 刻度双针表盘）、`极简大字`（双行特大字号 + 整圈电量环）。

---

### 2. 小智 AI 语音助手 · System Liquid Aura 液态光晕 & 设备 MCP

集成 **小智 AI**（WebSocket / OTA + 48kHz 零爆音双麦语音会话、TactOrb 桌面伴侣人格与防代码朗读加固、聆听 6 秒连续静默自动退出）与自研 **System Liquid Aura** 系统级液态光晕引擎——唤醒 AI **无需切换离开当前页面**，光晕以 60FPS 直接叠加并折射在实时表盘之上：

![小智 AI System Liquid Aura 液态光晕四态：唤醒波纹、正在聆听、思考中、回答中](docs/ui/ai_aura.png)

- **① 唤醒波纹**：在亮屏表盘单击 **BOOT** 键从 6:40 物理按键方位触发 2D 距离场波纹与光学透镜折射（或 **IMU 背面双击机身** 在任意页面从屏幕中心扩散），同步释放 LRA 触觉脉冲。
- **② 正在聆听**：屏幕边缘柔和流光随双麦实时音量包络律动，底部浮现简洁状态与语音识别字幕。
- **③ 思考中**：流光加速平滑流转，静候云端推理与设备 MCP 工具调用。
- **④ 回答中**：随 TTS 语音输出能量高频律动，支持随时背面双击或轻点底部字幕打断并开启新一轮对话。
- **离线光晕预览**：无网络时也可在「设置 → 光晕预览」中体验完整四态流光演示。

固件已通过 `mcp-c-sdk` 注册 **10 项硬件 MCP 工具**，可直接用自然语言控制整机外设：

| 类别 | MCP 工具名 | 功能说明 |
| :--- | :--- | :--- |
| 设备控制 | `self.device.get_status` / `set_brightness` / `set_volume` / `set_theme` | 查询电量/网络/专注状态，语音调节屏幕亮度、扬声器音量与亮暗主题 |
| NFC 卡包 | `self.nfc.switch_card` / `self.nfc.start_share` | 语音切换门禁卡 1/2（配合不同震感确认）或开启碰一碰分享 |
| 高效专注 | `self.focus.start` / `self.focus.stop` | 语音设定任意分钟数启动或结束番茄钟专注 |
| 触觉与趣味 | `self.fun.play_haptic` / `self.fun.roll_dice` | 语音触发指定 LRA 触觉效果，或直接切页掷出 3D 物理骰子 |

---

### 3. 日常高频场景：NFC 卡包 · 番茄钟专注 · 磁吸底座 · 扫码配网

![日常场景六屏预览：NFC卡包、番茄钟设定、番茄钟计时中、磁吸桌面时钟、磁吸伴侣发光眼、扫码配网](docs/ui/daily_scenes.png)

- **NFC 竖向层叠卡包（左上）**：右滑表盘即达，收纳 `门禁卡 1`、`门禁卡 2`（双无源 CUID，断电可用）与 `碰一碰分享`（PN7160 Type 4 Tag NDEF 卡模拟）。上下滑动直接生效无需二次确认，退出或离开分享卡时自动关闭 PN7160 并恢复上次使用的无源门禁卡。
- **Material 3 Expressive 番茄钟（中上 / 右上）**：左滑表盘即达，4×4 超采样贴边异形拱门按钮 + 48kHz 拟真棘轮滚轮调时；支持 **将设备屏幕朝下扣放翻转机身** 自动启停计时，并在返回表盘后保留专注进度胶囊。
- **磁吸桌面底座模式（左下 / 中下）**：吸附充电（`P7 CHRG#` 拉低）自动唤醒并伴随 LRA 吸合震感，轻点屏幕可在 **StandBy 大字桌面时钟** 与 **温暖伴侣发光眼** 之间切换，底部常驻「小智」语音快捷胶囊；拔电离座后自动返回主表盘。
- **二维码 SoftAP 配网门户（右下）**：内置 `qrcodegen` 实时生成高对比度扫码卡片（支持一键切换热点码 `TactOrb-Setup` 与配网页码 `192.168.4.1`）；支持记忆最多 **8 组 Wi-Fi** 自动漫游，并可在手机配网页直接修改小智 AI 服务器地址。

---

### 4. 触觉解压玩具（9Ω LRA + 48kHz 拟真声效耦合）

上滑表盘打开 **Material 3 Expressive 四象限贴边圆角扇形应用中心**（4×4 超采样抗锯齿扇形遮罩 + 向心按压反馈，直达棘轮 / 木鱼 / 骰子 / 设置），充分释放 iPhone 16 Pro 9Ω 线性马达与扬声器的声震同步手感：

![触觉解压玩具四屏预览：360度惯性棘轮、电子木鱼、3D物理骰子、电子宠物](docs/ui/toys.png)

- **360° 惯性棘轮转盘**：手指沿外圈旋转拨动并带惯性滑行与磁吸归位，轻点中心圆盘切换 `相机光圈（24 齿）` / `瑞士表冠（60 齿）` / `机械重锁（12 齿）` 三种截然不同的刻度阻尼与声震反馈。
- **电子木鱼**：高分抗锯齿木鱼与独立木槌联动回弹动画、暖琥珀扩散声波环、16 路对角「功德+1」喷泉粒子，敲击同步触发真实木鱼采样音与干脆 LRA 打击感。
- **3D 物理骰子**：圆润陶瓷质感立体骰子，支持点击或 **摇晃机身** 物理抛掷，落面伴随真实桌面碰撞采样音效。
- **电子宠物**：柔和圆球伴侣，常态自然眨眼，轻抚即刻进入眯眼腮红「呼噜中」状态并输出轻柔节律微震。

---

## 全局交互与手势速查

| 触发方式 | 所在上下文 | 对应动作 |
| :--- | :--- | :--- |
| **下滑 / 上滑 / 右滑 / 左滑** | 主表盘 | 控制中心 / MD3E 四象限应用中心 / NFC 卡包 / 番茄钟专注 |
| **长按表盘** | 主表盘 | 进入表盘编辑预览（左右滑切换，轻点放大应用） |
| **BOOT 单击** | 亮屏表盘 / 光晕中 / 子页面 / AOD | 唤起小智液态光晕 / 即时收敛退出光晕 / 返回主页 / 即时亮屏（AOD 与光晕态零延迟响应） |
| **BOOT 双击** | 全局（260ms 窗口） | 切换 `门禁卡 1 ↔ 门禁卡 2`（卡 1 单震 / 卡 2 双震）并打开卡包 |
| **BOOT 长按 2.5s** | 全局任意页面 | 硬件级安全重启 |
| **IMU 背面双击机身** | 任意页面（非配网/防误触保护） | 原地从屏幕中心触发 System Liquid Aura 唤醒或打断小智 AI |
| **抬腕 / 翻转扣放 / 摇晃** | AOD / 专注模式 / 骰子页 | 自动亮屏 / 启停番茄钟 / 摇晃掷出 3D 物理骰子 |
| **连续点击版本号 5 次** | 应用中心 → 设置 → 关于设备 | 进入 8 页 **硬件诊断 UI**（仪表盘/触摸/音频/显示/I2C&Wi-Fi/IMU/NFC/LRA） |

---

## 工程与系统架构亮点

- **60FPS 零撕裂渲染与液态光晕合成**：`CO5300` 80MHz 原生 QSPI 双槽 DMA 驱动 + `GPIO8` TE 垂直同步，光晕引擎采用 60×60 距离场网格 + Internal SRAM 零 PSRAM 查表 DDA 屏幕混合 + 乒乓分带直通流式刷新（[app_ui_aura.c](tactorb_fw/components/app_ui/src/app_ui_aura.c)、[bsp_display.c](tactorb_fw/components/bsp_143c/src/bsp_display.c)），避免 LVGL 全屏重绘掉帧。
- **48kHz 原生零爆音语音会话**：全系统锁定 48kHz I2S 时钟与 TX/RX 互斥保护，小智语音上行在软件端做 3:1 抗混叠抽取至 16kHz、下行采用 `END_OF_TTS` 哨兵精准排空 48kHz Opus 解码流（[bsp_audio.c](tactorb_fw/components/bsp_143c/src/bsp_audio.c)、[bsp_ai.c](tactorb_fw/components/bsp_143c/src/bsp_ai.c)），切入/退出与打断零 Pop 爆音。
- **Apple Taptic 风格触觉调校与安全保护**：AW86927 上电自动 BEMF $F_0$ 谐振校准、24kHz SRAM 波形预载与 3 档力度预设、Safe VBAT Bypass 低压降级、RL/SYSINT 故障自检与自动恢复（详见 [HAPTIC_LATENCY.md](docs/HAPTIC_LATENCY.md)）。
- **低电与供电稳定性护栏**：开机低电预充保护页与深度睡眠（含 CO5300 `DISPOFF/SLPIN` 硬件关屏与 BOOT RTC 上拉防误醒）、有效 ADC 样本抗射频干扰电压采样、欢迎音与震动结束后异步错峰启动 Wi-Fi RF 射频、以及 NVS 同值跳过写入机制防止 SPI Flash Cache 关闭引发动画卡顿。

---

## 硬件平台与子系统状态

主控开发板：**Waveshare `ESP32-S3-Touch-AMOLED-1.43C`（电池版）** + **定制圆形扩展底板 V1.0**

| 子系统 | 核心器件 / 接口 | I2C 地址 / 说明 | 状态 |
| :--- | :--- | :--- | :---: |
| 显示屏 | `CO5300` 1.43" 466×466 圆形 AMOLED | 80MHz QSPI DMA + 乒乓流式刷新 + 后处理光晕混合，实测 60–62 FPS | ✅ 已验证 |
| 电容触摸 | `CST820` | `0x15`（Core 0 异步中断读取，无阻塞） | ✅ 已验证 |
| 音频编解码 | `ES8311` + `ES7210` 双麦 | `0x18` / `0x40`（48kHz 零爆音语音会话、开机三音与拟真交互采样音） | ✅ 已验证 |
| 电源与按键 | `ETA6098` + ADC 电量 + `TP4054` + `BOOT` | `GPIO4` / `GPIO7` / `GPIO5` / `GPIO0`（低电预充/深睡保护 + BOOT 三态监督） | ✅ 已验证 |
| IO 扩展器 | `PI4IOE5V6408` | `0x44`（NFC 射频开关/使能、AW86927 复位、P7 `CHRG#` 磁吸底座检测） | ✅ 已验证 |
| 6 轴 IMU | `LSM6DSV16X` | `0x6A`（坐标对齐、NVS 零偏校准、ZUPT 温漂追踪、振动消隐、背面双击/翻转/抬腕/摇晃） | ✅ 已验证 |
| 三模 NFC | `PN7160` + 双 `PE42421` + 双 `CUID` COB | `0x28`（CARD 1/2 无源门禁卡、ACTIVE 读卡、Type 4 Tag NDEF 卡模拟） | ✅ 已验证 |
| 线性马达 LRA | `AW86927FCR` + iPhone 16 Pro 9Ω LRA | `0x5A`（F0 自校准、24kHz SRAM 波形、6.0–6.5V 升压 + Safe VBAT Bypass） | ✅ 已验证 |
| 小智 AI & MCP | `esp_xiaozhi` + `mcp-c-sdk` | WebSocket / OTA 语音对话 + 10 项硬件 MCP 工具 + System Liquid Aura | ✅ 已接入 |
| Wi-Fi & 校时 | ESP32-S3 Wi-Fi + SNTP | 8 组 NVS 多网络漫游 + 二维码 SoftAP 配网门户（含运行时 AI URL 配置） | ✅ 已验证 |
| 裁剪项 | Qvar 侧滑 / 霍尔传感器 / USB-C Host 数字音频 | 按 [V2 功能规划](docs/FEATURE_PLAN_V2.md) 明确裁剪，不再开发 | ❌ 已砍掉 |

### 后续开发计划

完整任务范围与优先级见 [V2 功能规划](docs/FEATURE_PLAN_V2.md)：

- **NFC 玩法扩展**：碰一碰分享由当前测试 URI 升级为配网门户可配置的电子名片 / Wi-Fi 分享；增加甩手切卡与工位标签触发番茄钟。
- **生产力外设**：基于现有 360° 棘轮交互接入 BLE / USB HID 无线创意旋钮（音量/切歌/PPT 翻页/一键静音）与 TOTP 动态令牌。
- **体验扩充**：重力滚珠迷宫、宠物摇晃晕眩动画、3D 视差表盘，以及按需评估离线语音唤醒词（`partitions.csv` 已预留 `1 MB` `model` 分区）。

---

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
│   ├── ui/                         # Soft Orb UI 规范、内存预算与全套实机渲染预览图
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
