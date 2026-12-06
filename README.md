# GBAEmu

面向 macOS 与 Apple Silicon 的高性能 Game Boy Advance 模拟器。核心采用 **C++20** 编写并深度适配 Apple Silicon 异构计算（**ARM64 NEON + Apple Accelerate AMX v2**），界面、渲染与音频前端采用 **Objective-C++、Cocoa、MetalKit 与 AudioQueue** 实现。

![模拟器运行截图](screenshots/screenshot-2026-04-25.png)

## 特性亮点

- **Apple Silicon 异构加速管线**：通过 `src/core/Accel/` 抽象出 `Scalar`、`NEON`、`Accelerate`（官方 AMX 路径）、`AMXDirect`（手写 M1 Max AMX v2 内核）与 `Auto`（AMX+NEON 智能混合）五套后端；默认将 2D 可分离卷积 3× 超分与色彩校准路由至 Accelerate AMX，将像素/音频流式算子路由至 NEON。
- **Event Scheduler 高效核心**：以 Timer 溢出与扫描线事件为边界批量调度 ARM7TDMI，`HALT`（`VBlankIntrWait`）状态整段跳过空转；完整 4096 项 ARM 静态译码表、O(1) 条件码查表、代码页取指缓存与零取模除法 Bus 镜像。
- **完整 PPU 图形特性**：支持 Mode 0~5、Affine 背景（完整 128~1024 px 尺寸与 28-bit 符号扩展）、Affine 精灵（含 Double-Size 旋转缩放与隐藏位处理）、硬件窗口裁剪（`WIN0 / WIN1 / OBJWIN / WINOUT`）与双层 Alpha/Brightness 色彩混合；支持 3× `PixelSharp` / `LCDGrid` / `Lanczos3` 超分及可选 GBA LCD 色彩校准，并保留纯 Metal GPU（`240×160 + CAS`）可热切换管线。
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

# 仅构建并运行 17 项核心单元测试（不依赖 Cocoa / Metal）
make test          # 或 make check

# 运行 5 项核心仿真器微基准（CPU / Timer+APU / HALT / PPU / DMA）
make bench

# 运行 4 后端异构加速对比基准（Scalar / NEON / Accelerate AMX / AMXDirect v2）
make bench-accel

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
| `Engine -> AMX + NEON 智能混合 3x (Auto)` | `⌘1` | **默认模式**：2D 超分与色彩矩阵走 Accelerate AMX，像素/APU 走 NEON |
| `Engine -> 直接 AMX v2 3x (AMXDirect)` | `⌘2` | 切换至手写 Apple Silicon AMX v2 寄存器批处理内核 |
| `Engine -> 纯 NEON 3x (NEON)` | `⌘3` | 仅使用 ARM64 NEON 完成渲染后处理与重采样 |
| `Engine -> 纯 Metal GPU (240x160 + CAS)` | `⌘4` | Metal Compute 渲染原生分辨率 + CAS 锐化（AMX 显示 `IDLE`） |
| `Engine -> 画质: 锐利像素 3x (PixelSharp)` | `⌘5` | **默认画质**：零模糊零振铃的清晰 3× 像素超分 |
| `Engine -> 画质: GBA 点阵微格 3x (LCDGrid)` | `⌘6` | 模拟 GBA 掌机亚像素栅格与行间微影 |
| `Engine -> 画质: 柔和抗锯齿 3x (Lanczos3)` | `⌘7` | 经典 2D Lanczos-3 平滑插值缩放 |
| `Engine -> GBA LCD 色彩校准` | `⌘L` | 开关 3×3 物理 LCD 色彩校准矩阵（默认关闭以保持鲜明原色） |
| `Engine -> 显示顶部性能监视栏` | `⌘I` | 显示 / 隐藏顶部 28pt 硬件实时性能监视栏 |

---

## 顶部硬件监视栏（HUD）指标说明

| 指标 | 采样来源 | 含义说明 |
| --- | --- | --- |
| `FPS` | MetalView 1.0s 滑动显示窗口 | 实际呈现帧率（VSync 锁定 `60.0 FPS` 呈绿色） |
| `CPU` | Mach `task_info` + 仿真耗时统计 | 进程总 CPU 占用率及单帧核心仿真毫秒数 |
| `GPU` | `MTLCommandBuffer` 硬件时间戳 | Metal GPU `GPUEndTime - GPUStartTime` 占空比与耗时 |
| `AMX` | `Core::Accel::PerfStats` 原子计数 | AMX 协处理器占空比与单帧耗时（GPU/NEON 模式为 `IDLE`） |
| `NEON` | `Core::Accel::PerfStats` 原子计数 | ARM64 NEON 向量核占空比 |
| `MEM` | Mach `TASK_BASIC_INFO` | 进程当前物理常驻内存（RSS，MB） |
| 右侧标签 | 当前运行管线 | 如 `AMX+NEON 3x·Sharp`、执行存读档时临时显示 2 秒彩色 Toast |

---

## 实测性能基准（Apple M1 Max）

详细的四阶段优化设计、瓶颈剖析与内核实现细节请参阅 [OPTIMIZATION_PLAN.md](OPTIMIZATION_PLAN.md)。

### 1. 核心仿真微基准（`make bench`）

| 测试场景 | 实测耗时 / 吞吐 | 说明 |
| --- | --- | --- |
| CPU 密集循环（120 帧） | `121.93 ms`（约 **984 FPS**） | 4096 项完整 ARM 译码 + O(1) 条件码 + 代码页快取 |
| Timer + APU 64-tap FIR（120 帧） | `200.98 ms`（约 **597 FPS**） | Event Scheduler 批同步 + 131 kHz 抗混叠重采样 |
| `HALT` 等待中断（240 帧） | `0.94 ms`（约 **255,000 FPS**） | 整段跳过休眠周期，消除无效循环空转 |
| 软件 PPU 完整渲染（900 帧） | `121.56 ms` | NEON 调色板脏缓存 + 窗口/混合/仿射快速路径 |
| DMA3 块传输（32 MB 累计） | `0.54 ms`（**56~76 GB/s**） | 连续递增地址通过 `std::memcpy` 直拷 |

### 2. 异构算子压测（`make bench-accel`）

| 算子 | 对比基准 | 实测表现 |
| --- | --- | --- |
| 2D 可分离卷积 3× RGB 超分（240×160 → 720×480） | `Accelerate AMX` vs `Scalar` / `NEON` | **942.25 GFLOPS**，单帧 `645 μs`（较 Scalar **36.47×**，较 NEON **16.39×**） |
| 2D 可分离卷积 3× RGB 超分 | `AMXDirect v2`（手写直接内核） | **292.03 GFLOPS**，单帧 ~`2.1 ms` |
| APU 6 声道混音 + 64-tap 多相 FIR | `NEON` vs `Scalar` | 单帧仅需 **`8.70 μs`**（加速 **3.49×**） |

### 3. 真实商业 ROM 端到端实测（《恶魔城：晓月圆舞曲》+ 真实 BIOS）

- **无 VSync 限速吞吐**：开启 3× 超分与 64-tap FIR 音频完整管线实测达 **641 FPS**（仅核心 + 软件 PPU + APU 达 **1,701 FPS**）。
- **GUI 实机锁帧**：`60 Hz` VSync 下稳定保持 **`59.9 ~ 60.1 FPS`**（GPU ~`0.09 ms`，AMX ~`0.8 ~ 2.6 ms`），音画长期同步无丢帧爆音。
- **即时存读档速度与一致性**：保存耗时 `1.13 ms`、读取耗时 `0.82 ms`，读档后连续运行 90 帧逐像素对比 **0 / 38,400 像素差异**。

---

## 目录结构

```text
.
├── Makefile                    # 构建、单元测试 (test)、核心压测 (bench) 与加速压测 (bench-accel)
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
│   └── test/                   # TestCPU (17 项核心单元测试)、BenchCore、BenchAccel
├── bios/                       # 本地 16 KiB BIOS 目录（默认 Git 忽略）
└── rom/                        # 本地 ROM 与存档 (.sav / .gbastate) 目录（默认 Git 忽略）
```

---

## 当前已知限制

- 硬件 `MOSAIC` 马赛克特效与极端逐周期 HBlank 中段寄存器改写精度尚未完全覆盖。
- 暂未支持外接手柄（Gamepad）输入映射与可视化快捷键自定义面板。
- 商业 ROM 兼容性测试覆盖范围（特别是部分罕见外设如 RTC 实时时钟）仍在持续扩展中。
