# GBAEmu

面向 macOS 与 Apple Silicon 的高性能 Game Boy Advance 模拟器。核心采用 **C++20** 编写并深度适配 Apple Silicon 异构计算（**ARM64 NEON + Apple Accelerate AMX v2**），界面、渲染与音频前端采用 **Objective-C++、Cocoa、MetalKit 与 AudioQueue** 实现。

![模拟器运行截图](screenshots/screenshot-2026-04-25.png)

## 特性亮点

- **Apple Silicon 异构加速与 UMA 零拷贝**：通过 `src/core/Accel/` 抽象出 `Scalar`、`NEON`、`Accelerate`（官方 AMX 路径）、`AMXDirect`（手写 M1 Max AMX v2 内核）与 `Auto`（AMX+NEON 智能混合）五套后端；混合模式将 3× 超分结果通过 `MTLResourceStorageModeShared` 三重直写纹理零拷贝呈现，消除每帧 `replaceRegion:` 纹理传输开销。
- **Event Scheduler 高效核心**：以 Timer 溢出与扫描线事件为边界批量调度 ARM7TDMI，`HALT`（`VBlankIntrWait`）状态整段跳过空转；完整 4096 项 ARM 静态译码表、O(1) 条件码查表、代码页取指缓存、零取模除法 Bus 镜像，以及 `paletteDirty_` / `oamDirty_` 按需缓存刷新。
- **完整双层 PPU 与 GPU 协同管线**：支持 Mode 0~5、Affine 背景/精灵（含 Double-Size 旋转缩放）、硬件窗口（`WIN0 / WIN1 / OBJWIN / WINOUT`）、双层 Alpha/Brightness 混合与 `LineOamList[160]` 每行活跃精灵预裁剪；可热切换 3× `PixelSharp` / `LCDGrid` / `Lanczos3` 与纯 Metal GPU PPU（原生接入 HBlank 逐行 `ScanlineState`、OAM 行表裁剪与双层混合 + CAS 锐化）。
- **高保真低延迟音频与 60 FPS 稳帧**：PSG 1~4（Sweep/Envelope/Length/Wave RAM/LFSR Noise/512 Hz 帧序列器）+ DirectSound A/B，以 131,072 Hz 内部采样并经 NEON 加速的 256 相位 64-tap Blackman Windowed-Sinc 多相抗混叠 FIR 降采样至 44.1 kHz；60 Hz VSync 单帧信号量流水线 + 2048 B 低延迟 AudioQueue + 动态重采样微调（DRC，基准比 1.00456 精确桥接 GBA 59.73 Hz 与 60 Hz 屏幕刷新）。
- **即时存读档（Save States）与电池存档**：支持 5 个槽位即时存读档（`⌘S` / `⌘R`）及任意 `.gbastate` 文件另存/读取（`⇧⌘S` / `⇧⌘R`），自带 ROM 指纹与全负载 FNV-1a 校验和、原子重命名防损坏，并兼容 SRAM / Flash（64K/128K）/ EEPROM `.sav` 持久化。
- **顶部实时硬件监视栏（HUD）**：在游戏画面上方提供 28pt 独立暗色监视条，实时采样展示 FPS、Mach 进程 CPU%、Metal GPU 时间戳占空比、AMX / NEON 耗时占空比与物理内存占用（RSS），以及 2 秒存读档 Toast 轻提示。

---

## 环境要求

- **操作系统**：macOS（强烈推荐 Apple Silicon M1/M2/M3/M4 系列）
- **工具链**：Xcode 或 Command Line Tools（包含 `clang++`、GNU Make，以及 `Cocoa`、`Metal`、`MetalKit`、`AudioToolbox`、`Accelerate` 框架）

> 版权说明：商业 ROM、GBA BIOS（`.bin`）、电池存档（`.sav`）与即时存档（`.gbastate`）均**不随本仓库分发**，请使用你合法拥有的文件。`rom/`、`bios/`、`*.gba`、`*.bin`、`*.sav`、`*.gbastate` 均已在 `.gitignore` 中默认忽略。

---

## 构建、测试与压测

```bash
# 构建完整图形应用（开启 -std=c++20 -O3 -flto=thin -mcpu=native）
make

# 仅构建并运行 19 项核心单元测试（不依赖 Cocoa / Metal）
make test          # 或 make check

# 运行 5 项核心仿真器微基准（CPU / Timer+APU / HALT / PPU / DMA）
make bench

# 运行 5 后端异构加速算子对比基准（Scalar / NEON / Accelerate / AMXDirect / Auto）
make bench-accel

# 运行阶段 4 综合压测报告（端到端 5 后端对比 + Metal GPU 一致性校验 + UMA 零拷贝对比）
make bench-report

# 构建并直接启动应用
make run

# 清理编译产物与二进制目录
make clean
```

构建完成后主程序位于 `bin/GBAEmu`。

---

## 运行与文件加载规则

### 启动应用

```bash
# 1. 自动扫描并加载 rom/ 目录中的游戏 ROM
./bin/GBAEmu

# 2. 通过启动脚本启动（自动定位项目根目录）
./run_game.sh

# 3. 通过命令行直接指定 ROM 路径
./bin/GBAEmu /path/to/game.gba

# 4. 启动并每秒在终端打印实时性能日志与音频 RingBuffer/DRC 状态
GBAEMU_LOG_PERF=1 ./bin/GBAEmu
```

### ROM / BIOS / 存档路径说明

- **ROM 加载方式**：可通过命令行参数指定、运行后通过菜单 `File -> Open ROM...`（`⌘O`）选择，或在启动时自动读取 `rom/` 目录下的首个 `.gba` 文件。
- **可选 BIOS 自动查找顺序**（须为标准 16 KiB / 16,384 字节文件）：
  1. `bios/gba_bios.bin`
  2. `bios/bios.bin`
  3. `rom/gba_bios.bin`
  4. `rom/bios.bin`
  未提供有效 BIOS 时自动使用内建 HLE BIOS 启动路径。
- **持久化存档与即时存档**：
  - 电池存档保存于同目录同名 `.sav` 文件，在退出应用或切换 ROM 时自动写入。
  - 快速即时存档按槽位保存为同目录 `<ROM名>.slot1.gbastate` ~ `<ROM名>.slot5.gbastate`；另存功能可将快照写入任意指定 `.gbastate` 文件。

---

## 键盘控制与菜单快捷键

### 游戏按键映射

按键事件在 `MetalView` 中直接更新无锁原子位掩码（`std::atomic<uint16_t>`），不经过阻塞队列，确保零延迟响应。

| GBA 按键 | 键盘映射 |
| --- | --- |
| 十字方向键 | `Up` / `Down` / `Left` / `Right` |
| A | `Z` |
| B | `X` |
| L | `A` |
| R | `S` |
| Start | `Enter`（含小键盘 Enter） |
| Select | `Backspace` |

### 菜单与热切换快捷键

| 菜单路径 | 快捷键 | 功能说明 |
| --- | --- | --- |
| `File -> Open ROM...` | `⌘O` | 打开并热切换 `.gba` / `.bin` ROM |
| `App -> Quit` | `⌘Q` | 保存电池存档并安全退出 |
| `State -> 快速即时存档` | `⌘S` | 保存当前状态到当前选中槽位（1~5） |
| `State -> 快速即时读档` | `⌘R` | 从当前选中槽位恢复即时状态 |
| `State -> 存档槽位 -> 槽位 1~5` | — | 切换快速槽位，并展示各槽位状态与时间戳 |
| `State -> 另存即时存档到文件...` | `⇧⌘S` | 导出自定义 `.gbastate` 文件 |
| `State -> 从文件读取即时存档...` | `⇧⌘R` | 从 `.gbastate` 文件恢复快照（校验 ROM 指纹与 CRC） |
| `Engine -> AMX + NEON 智能混合 3x (Auto)` | `⌘1` | **默认模式**：2D 超分与色彩矩阵走 Accelerate AMX，像素/APU 走 NEON，UMA 零拷贝呈现 |
| `Engine -> 纯 Accelerate AMX 3x (Accelerate)` | `⌘2` | 全算子由 Apple Accelerate BLAS / vDSP 执行 3× 缩放与色彩处理 |
| `Engine -> 直接 AMX v2 3x (AMXDirect)` | `⌘3` | 切换至手写 Apple Silicon AMX v2 寄存器批处理内核 |
| `Engine -> 纯 NEON 3x (NEON)` | `⌘4` | 仅使用 ARM64 NEON 完成渲染后处理与重采样 |
| `Engine -> 纯 Metal GPU (OAM裁剪+HBlank+CAS)` | `⌘5` | Metal Compute（逐行 ScanlineState + OAM 行表 + 双层混合）+ CAS 锐化 |
| `Engine -> 画质: 锐利像素 3x (PixelSharp)` | `⌘6` | **默认画质**：零模糊零振铃的清晰 3× 像素超分 |
| `Engine -> 画质: GBA 点阵微格 3x (LCDGrid)` | `⌘7` | 模拟 GBA 掌机亚像素栅格与行间微影 |
| `Engine -> 画质: 柔和抗锯齿 3x (Lanczos3)` | `⌘8` | 经典 2D Lanczos-3 平滑插值缩放 |
| `Engine -> GBA LCD 色彩校准` | `⌘L` | 开关 3×3 物理 LCD 色彩校准矩阵（默认关闭以保持鲜明原色） |
| `Engine -> 显示顶部性能监视栏` | `⌘I` | 显示 / 隐藏顶部 28pt 硬件实时性能监视栏 |
| `Engine -> 显示详细帧耗时分布` | `⌘D` | 切换展示逐帧 `Core / Post / GPU / AMX / NEON` 毫秒分布 |

---

## 顶部硬件监视栏（HUD）指标说明

| 指标 | 采样来源 | 含义说明 |
| --- | --- | --- |
| `FPS` | MetalView 1.0s 滑动显示窗口 | 实际呈现帧率（VSync 锁定 `60.0 FPS` 呈绿色） |
| `CPU` | Mach `task_info` + 仿真耗时统计 | 进程总 CPU 占用率及单帧核心仿真毫秒数 |
| `Core / Post` | 串行仿真阶段精准计时（`⌘D` 展开） | `Core`（CPU/Bus/扫描线/APU）与 `Post`（3× 超分或 GPU 快照）单帧毫秒对比 |
| `GPU` | `MTLCommandBuffer` 硬件时间戳 | Metal GPU `GPUEndTime - GPUStartTime` 占空比与耗时 |
| `AMX` | `Core::Accel::PerfStats` 原子计数 | AMX 协处理器占空比与单帧耗时（GPU/NEON 模式为 `IDLE`） |
| `NEON` | `Core::Accel::PerfStats` 原子计数 | ARM64 NEON 向量核占空比与耗时 |
| `MEM` | Mach `TASK_BASIC_INFO` | 进程当前物理常驻内存（RSS，MB） |
| 右侧标签 | 当前运行管线 | 如 `AMX+NEON 3x·Sharp`、执行存读档时临时显示 2 秒彩色 Toast |

---

## 实测性能基准（Apple M1 Max）

详细的四阶段优化设计、瓶颈剖析与内核实现细节请参阅 [OPTIMIZATION_PLAN.md](OPTIMIZATION_PLAN.md)。

### 1. 核心仿真微基准（`make bench`）

| 测试场景 | 实测耗时 / 吞吐 | 说明 |
| --- | --- | --- |
| CPU 密集循环（120 帧） | `127.44 ms`（**941.6 FPS**） | 4096 项完整 ARM 译码 + O(1) 条件码 + 代码页快取 |
| Timer + APU 64-tap FIR（120 帧） | `190.99 ms`（**628.3 FPS**） | Event Scheduler 批同步 + 131 kHz 抗混叠重采样 |
| `HALT` 等待中断（240 帧） | `0.92 ms`（**260,292 FPS**） | 整段跳过休眠周期，消除无效循环空转 |
| 软件 PPU 完整渲染（900 帧） | `92.60 ms` | NEON 调色板缓存 + OAM 行预裁剪 + 窗口/混合快速路径 |
| DMA3 块传输（32 MB 累计） | `0.41 ms`（**74.91 GB/s**） | 连续递增地址通过 `std::memcpy` 直拷 |

### 2. 异构算子压测（`make bench-accel`）

| 算子 | 对比基准 | 实测表现 |
| --- | --- | --- |
| 2D 可分离卷积 3× RGB 超分（240×160 → 720×480） | `Accelerate AMX` / `Auto` vs `Scalar` / `NEON` | **946.04 GFLOPS**（单帧 `642.95 μs`，较 Scalar **36.23×**，较 NEON **16.20×**） |
| 2D 可分离卷积 3× RGB 超分 | `AMXDirect v2`（手写直接内核） | **277.36 GFLOPS**（单帧 `2193.01 μs`，较 Scalar **10.62×**） |
| APU 6 声道混音 + 64-tap 多相 FIR | `NEON` / `Auto` vs `Scalar` | 单帧仅需 **`8.57 μs`**（加速 **3.54×**） |

### 3. 阶段 4 双管线综合压测与校验（`make bench-report`）

| 评估维度 | 实测结果 |
| --- | --- |
| 5 后端端到端完整帧（120 帧：CPU + 混合/OAM 裁剪 PPU + LCD + 3× 超分 + FIR） | `Scalar 38.5 FPS` → `NEON 75.1 FPS (1.95×)` → `AMXDirect 179.8 FPS (4.67×)` → `Accelerate 365.8 FPS (9.50×)` → **`Auto(AMX+NEON) 368.9 FPS (9.59×)`** |
| Metal GPU PPU OAM 行裁剪（32 活跃精灵场景） | 每像素均值仅检查 **`3.20 / 128`**（裁剪 **`97.5%`** 无关 OAM） |
| Metal GPU PPU vs 软件 PPU 像素一致性 | **`38,400 / 38,400`** 像素 **0 误差**完全一致（含 HBlank 滚动、`WIN0` 与 Alpha Blend） |
| Metal GPU Compute 单帧硬件耗时 | **`0.0311 ms`**（端到端含提交等待 `0.2814 ms`） |
| UMA 零拷贝三重直写纹理 vs `replaceRegion:`（720×480, 240 帧） | 准备耗时从 `13.07 ms` 降至 **`0.01 ms`**（消除 `79.1 MB/s` @60FPS CPU 拷贝） |

### 4. 真实商业 ROM 实机运行（《恶魔城：晓月圆舞曲》+ 真实 BIOS）

- **GUI 实机锁帧（UMA 零拷贝混合管线）**：`60 Hz` VSync 下稳定锁定 **`60.0 ~ 60.1 FPS`**（`Core 0.38~1.30 ms`、`Post 1.07~1.44 ms`、`GPU 0.09~0.10 ms`、`AMX 0.89~1.39 ms`），音画长期同步无丢帧爆音。
- **即时存读档速度与一致性**：保存耗时 `1.13 ms`、读取耗时 `0.82 ms`，读档后连续运行 90 帧逐像素对比 **0 / 38,400 像素差异**。

---

## 目录结构

```text
.
├── Makefile                    # 构建、单元测试 (test)、微基准 (bench / bench-accel) 与综合报告 (bench-report)
├── OPTIMIZATION_PLAN.md        # 架构审计与 Apple Silicon M1 Max AMX v2 四阶段优化方案
├── README.md                   # 项目文档
├── run_game.sh                 # 快速启动脚本
├── screenshots/                # 运行截图
├── src/
│   ├── core/                   # 模拟器核心（CPU / Bus / PPU / APU / GBA / Backup / Timing）
│   │   ├── Accel/              # AMX v2 / Accelerate / NEON / Scalar 异构加速抽象层与性能统计
│   │   └── SaveState.h         # 24B 文件头 + ROM 指纹与 FNV-1a 校验即时存档序列器
│   ├── platform/               # macOS 前端（Main / HUD / Menu / MetalView / AudioQueue）
│   │   └── shaders/            # Metal Compute PPU 与 Render CAS Shaders
│   └── test/                   # TestCPU (19 项单元测试)、BenchCore、BenchAccel、BenchReport
├── bios/                       # 本地 16 KiB BIOS 目录（默认 Git 忽略）
└── rom/                        # 本地 ROM 与存档 (.sav / .gbastate) 目录（默认 Git 忽略）
```

---

## 当前已知限制

- 硬件 `MOSAIC` 马赛克特效与极端逐周期 HBlank 中段寄存器改写精度尚未完全覆盖。
- 暂未支持外接手柄（Gamepad）输入映射与可视化快捷键自定义面板。
- 商业 ROM 兼容性测试覆盖范围（特别是部分罕见外设如 RTC 实时时钟）仍在持续扩展中。
