# LVGL 内存占用评估（TactOrb 466×466 圆形屏）

> **评估日期**：2026-12-11  
> **依据**：`tactorb_fw/components/bsp_143c/src/bsp_display.c`、`tactorb_fw/sdkconfig.defaults`、`tactorb_fw/main/main.c`  
> **结论**：当前 LVGL 配置已经很省内存，新产品 UI（比诊断 UI 更简洁）完全装得下，瓶颈不在 LVGL，而在“全屏大图不要放内部 RAM”和“中文字体要裁剪”。

---

## 一、固定开销（显示驱动层）

| 项目 | 数值 | 说明 |
| :--- | :--- | :--- |
| 屏幕 | 466 × 466，RGB565（2 字节/像素） | 全屏一帧 = 466×466×2 = **434,312 字节 ≈ 424 KB** |
| 绘制缓冲 | 32 行 × 466 像素 × 2 字节 = **29,824 字节/个** | 分带局部刷新，不是全屏帧缓冲 |
| 双缓冲 | 2 × 29,824 = **59,648 字节 ≈ 58 KB** | ping-pong，`MALLOC_CAP_DMA \| MALLOC_CAP_INTERNAL`，强制内部 SRAM |
| LVGL 任务栈 | **16 KB** | Core 1，优先级 6 |
| LVGL tick | 2 ms | `esp_timer` 周期回调 |

**关键点**：用的是 32 行分带缓冲，不是全屏帧缓冲。如果改成全屏双缓冲要 848 KB，内部 RAM 根本放不下。当前 58 KB 的选择是对的，**新 UI 保持 32 行不变**。

---

## 二、LVGL 堆配置（sdkconfig.defaults）

- `CONFIG_LV_MEM_CUSTOM=y`：LVGL 不用自己的 TLSF 内存池，直接走系统 `malloc`。没有固定的 `LV_MEM_SIZE` 上限，分配走 ESP 堆。
- `CONFIG_SPIRAM_USE_MALLOC=y` + `ALWAYSINTERNAL=16384`：≤16 KB 的小分配进内部 SRAM（快），>16 KB 的大分配进 PSRAM。
- `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=65536`：保留 64 KB 内部 SRAM 给关键分配。
- `CONFIG_LV_COLOR_DEPTH_16=y` + `COLOR_16_SWAP=y`：RGB565 大端，直接送 QSPI DMA，零 CPU 字节交换。
- `CONFIG_LV_SHADOW_CACHE_SIZE=0`：阴影缓存已关（省内存）；`CIRCLE_CACHE_SIZE=8`。
- 字体：Montserrat 14 / 16 / 18 / 20 / 24 / 32 / 48（7 档），默认 18。字体在 Flash 里是常量，不占 RAM（字形按需渲染）。
- `PERF_MONITOR=n`、`MEM_MONITOR=n`：性能/内存监视器已关。

**含义**：LVGL 的小对象（控件、样式，每个约 100–300 字节）进内部 SRAM（快）；大对象（大图、大缓冲）自动进 PSRAM。这个分流是合理的，新 UI 不需要改。

---

## 三、当前用量估算（8 页诊断 UI，实测 60–62 FPS）

| 项目 | 估算 | 位置 |
| :--- | :--- | :--- |
| 绘制双缓冲 | ~58 KB | 内部 SRAM（DMA） |
| LVGL 任务栈 | 16 KB | 内部 SRAM |
| 控件/样式/文本（8 页 × 约 30 个控件） | 约 25–50 KB | 内部 SRAM（小对象） |
| 动画/定时器 | < 5 KB | 内部 SRAM |
| **LVGL 合计（内部 SRAM）** | **约 100–130 KB** | — |
| 音频缓冲（参考） | 约 192 KB | PSRAM |
| PSRAM 总量 | 8 MB OPI @ 80MHz | 已初始化，主循环打印确认 |

ESP32-S3 内部 SRAM 约 320 KB，系统/Wi-Fi/蓝牙占用后堆上可用约 200–250 KB。LVGL 占约 100–130 KB，**在预算内，但不算宽裕**。好消息是 8 页诊断 UI（比产品 UI 复杂得多）已经实测跑到 60–62 FPS，说明这套预算是经过验证的。

---

## 四、新产品 UI 的内存预算与红线

新 UI 会比诊断 UI 简洁（每屏控件更少、层级更浅），预计 LVGL 内部占用**低于**现在，完全装得下。但有三条红线：

### 红线 1：全屏大图不要放内部 RAM
- 一张 466×466 RGB565 全屏图 = 424 KB，内部 RAM 放不下。
- 做法：图片放 Flash（编译进固件的常量）或 PSRAM；LVGL 直接从 Flash/PSRAM 取，不要先拷到内部 RAM。
- 优先用矢量/纯色/渐变 + 少量图标，少用全屏位图。图标建议用小尺寸（≤96×96），走 Flash。

### 红线 2：中文字体要裁剪
- Montserrat 只有拉丁字母。产品 UI 要显示中文，必须加中文字体。
- 完整中文字体是 MB 级，放 Flash 可以，但**不要全量加载到 RAM**。
- 做法：按实际用到的汉字裁剪子集字体（只含 UI 文案里出现的字），或用 LVGL 的字体压缩/按需加载。

### 红线 3：动画不要用逐帧位图
- LVGL 动画是改属性（位置/透明度/缩放），很便宜，60 FPS 没问题。
- 不要用“逐帧切图”做动画（每帧一张大图会爆内存和 Flash）。

---

## 五、可用空间与可选优化

- **PSRAM 8 MB**：目前只用了音频约 192 KB，剩余约 7.8 MB。大图、图片缓存、动画资源可以放 PSRAM。
- **1 MB SPIFFS model 分区**：`partitions.csv` 里预留给未来 AI 模型的 1 MB。AI 已暂缓，这个分区**可以临时放 UI 图片资源**，但建议保留给 AI（以后 AI 回来要用），UI 图片优先放 Flash 常量或 PSRAM。
- **绘制缓冲**：保持 32 行不变。如果以后觉得刷新有撕裂，再评估加到 48/64 行（每加 16 行约 +15 KB 内部 RAM）。
- **控件数量**：每屏控制在 30 个控件以内，页面切换时复用/销毁，不要 8 页全常驻（诊断 UI 是常驻的，产品 UI 应按需创建）。

---

## 六、结论

- LVGL 内存现状健康，分带缓冲 + 自定义 malloc + PSRAM 分流的设计是对的。
- 新产品 UI 内存够用，不需要改驱动层配置。
- 唯一要注意的是三条红线：大图放 Flash/PSRAM、中文字体裁剪、动画用属性不要逐帧图。
- 建议在新 UI 落地后跑一次 `heap_caps_get_free_size` + LVGL `lv_mem_monitor`（临时打开）实测，确认余量。
