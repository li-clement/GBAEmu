# GBAEmu 架构审计与 Apple Silicon (M1 Max AMX v2) 优化方案

## 1. 目标硬件与环境约束

- **主机硬件**：Apple Silicon（Apple M1 Max，8 性能核 + 2 能效核，arm64 统一内存架构 UMA）。
- **编译器与工具链**：macOS / Apple Clang (`-std=c++20`)、Cocoa、Metal、MetalKit、AudioToolbox、Accelerate Framework。
- **AMX 协处理器指令集边界**：
  - M1 Max 配备 **AMX v2**（每个 CPU 簇共享，包含 8×64B `X`、8×64B `Y` 与 64×64B `Z` 矩阵累加寄存器文件，支持 `FMA32`、`FMA16`、`MAC16`、`VECINT`、`VECFP` 等）。
  - M1 Max **不支持** M2（AMX v3）新增的 `GENLUT` 查表指令，因此本方案严格限制使用 AMX v2 指令集，散点查表与位解包任务交由 NEON 或标量查表完成。

---

## 2. 现状架构瓶颈与代码缺陷审计

### 2.1 核心性能瓶颈（按耗时权重排序）

1. **主循环与外设同步过密（头号瓶颈）**
   - [GBA.cpp:104-114](file:///Users/lee/code/gbaemu/src/core/GBA.cpp#L104-L114) 每执行 1 条 CPU 指令就调用 `updateTimers`、`apu->step`、`checkDMA`、`checkInterrupts`。
   - [GBA.cpp:500-503](file:///Users/lee/code/gbaemu/src/core/GBA.cpp#L500-L503) 中 `updateTimers` 每条指令循环 4 个 Timer 并调用 `bus->read16(0x04000102 + i*4)`，而 [Bus.cpp:148-149](file:///Users/lee/code/gbaemu/src/core/Bus.cpp#L148-L149) 对 IO 页的 `read16` 又拆分为 2 次 `read8`——相当于每条指令仅检查 4 个空闲 Timer 就要执行 8 次完整的 `Bus::read8` 链。
   - [CPU.cpp:56-57](file:///Users/lee/code/gbaemu/src/core/CPU.cpp#L56-L57) 在 `halted`（`VBlankIntrWait` / `IntrWait`）状态下每次仅返回 1 周期，导致等待中断期间空转上万次迭代。

2. **CPU 解释器热路径开销过大**
   - [CPU.cpp:59-85](file:///Users/lee/code/gbaemu/src/core/CPU.cpp#L59-L85) 在无条件热路径上每条指令都写入 `static TraceEntry traceBuf[200]` 并执行 `% 200` 取模与地址区间判断。
   - [CPU.cpp:97-100](file:///Users/lee/code/gbaemu/src/core/CPU.cpp#L97-L100) 与 [CPU.cpp:178-180](file:///Users/lee/code/gbaemu/src/core/CPU.cpp#L178-L180) 对 ARM 条件码连续判断了两次。
   - [CPU.cpp:318-337](file:///Users/lee/code/gbaemu/src/core/CPU.cpp#L318-L337) 的 `armTable[4096]` 仅覆盖了 SWI / Branch / LDM / LDR，将高频的 Data Processing、BX、Multiply、Halfword 全部留为 `nullptr`，迫使每条 ALU 指令落入 [CPU.cpp:192-313](file:///Users/lee/code/gbaemu/src/core/CPU.cpp#L192-L313) 的长串位掩码 `if` 链。
   - 成员函数指针数组 `(this->*handler)(opcode)` 在 ARM64 下占 16 字节且不利于内联与分支预测；顺序取指未做代码页指针缓存。

3. **Bus 内存访问与编译配置问题**
   - [Bus.cpp:153](file:///Users/lee/code/gbaemu/src/core/Bus.cpp#L153)、[Bus.cpp:208](file:///Users/lee/code/gbaemu/src/core/Bus.cpp#L208)、[Bus.cpp:321](file:///Users/lee/code/gbaemu/src/core/Bus.cpp#L321)、[Bus.cpp:370](file:///Users/lee/code/gbaemu/src/core/Bus.cpp#L370) 对 VRAM 镜像采用 `% 0x18000` 除法取模；`read8` / `write8` 未走 `memory_map`，且对 WRAM 使用 `% 0x40000`、`% 0x8000`。
   - [Makefile:3-7](file:///Users/lee/code/gbaemu/Makefile#L3-L7) 仅在链接阶段的 `LDFLAGS` 传递了 `-flto`，编译 `.o` 时未启用 LTO，导致跨翻译单元内联失效。

4. **PPU / Metal 渲染架构割裂与瓶颈**
   - [MetalView.mm:529](file:///Users/lee/code/gbaemu/src/platform/MetalView.mm#L529) 调用 `stepFrame(nullptr, 1024)`，GUI 模式跳过软件 PPU，帧末统一快照送入 `ppg_compute_shader`，导致全部 **HBlank 逐扫描线特效**（视差滚动、Mode 7 透视、调色板渐变、水波纹）失效。
   - [Shaders.metal:296-389](file:///Users/lee/code/gbaemu/src/platform/shaders/Shaders.metal#L296-L389) 每像素线程遍历全部 128 个 OAM（单帧约 491 万次检查），缺乏按行/按块剔除。
   - 软件路径 [PPU.cpp:60-516](file:///Users/lee/code/gbaemu/src/core/PPU.cpp#L60-L516) 缺乏 512 项调色板 RGBA 缓存，且缺少 GBA 硬件色彩混合（`BLDCNT` / `BLDALPHA` / `BLDY`）和 LCD 色彩校准。

5. **APU 音频质量与缓冲开销**
   - [APU.cpp:35-46](file:///Users/lee/code/gbaemu/src/core/APU.cpp#L35-L46) 每条指令步进并以零阶保持（Drop-sample）直接降采样至 44.1 kHz，无抗混叠低通滤波，高频方波与 DirectSound 混叠严重；[MetalView.mm:533](file:///Users/lee/code/gbaemu/src/platform/MetalView.mm#L533) 每帧动态构造 `std::vector`。

### 2.2 审计发现的 6 处代码缺陷

| 位置 | 缺陷描述 | 修复策略 |
| --- | --- | --- |
| [Bus.cpp:67-91](file:///Users/lee/code/gbaemu/src/core/Bus.cpp#L67-L91) | `memory_map[0x0E]` 未初始化，`read16`/`read32` 中 `case 0x0E` 成为死代码 | 在慢路径显式分发 `0x0E`（SRAM/Flash），保持 8/16/32 位镜像读取语义 |
| [PPU.cpp:206](file:///Users/lee/code/gbaemu/src/core/PPU.cpp#L206) | Affine BG 尺寸写成 `16 << sizeCode`，实际应为 `128 << sizeCode` | 修正为 `128 << sizeCode`（128/256/512/1024 px）并修正 28-bit refX/refY 符号扩展 |
| [PPU.cpp:169-181](file:///Users/lee/code/gbaemu/src/core/PPU.cpp#L169-L181) | Mode 5 循环 `x = 40; x < 160` 混用源/目标偏移，跳过前 40 列像素 | 分离源坐标 `srcX ∈ [0, 160)` 与目标坐标 `buffer[40 + srcX]`，保留 NEON 路径 |
| [Shaders.metal:379](file:///Users/lee/code/gbaemu/src/platform/shaders/Shaders.metal#L379) | 8bpp OBJ 的 VRAM 偏移使用 `tileIndex * 64`，GBA 硬件按 32B 步进寻址 | 修复为 `(tileIndex & 0x3FF) * 32` |
| [Shaders.metal:72-73](file:///Users/lee/code/gbaemu/src/platform/shaders/Shaders.metal#L72-L73) | `casScale == 0` 时 `sharp = 0.0h` 导致 `lobe = 0`，默认 CAS 锐化失效 | 修改为 `half sharp = exp2(-half(casScale));` 并限制 `lobe` 下限防止过锐 |
| [GBA.cpp:126-149](file:///Users/lee/code/gbaemu/src/core/GBA.cpp#L126-L149) 与 [GBA.h:72](file:///Users/lee/code/gbaemu/src/core/GBA.h#L72) | `DMA::count` 为 `uint16_t` 导致 Sound DMA `count -= 4` 无符号下溢；HBlank/VBlank DMA 前未确保 latch | 将 `count` 升级为 `uint32_t`，完善 `onDMAWrite` 与 HBlank/VBlank 触发 latch 逻辑 |

---

## 3. 异构分工原则

为了避免无效卸载与格式转换开销，本方案将各计算单元严格对齐其硬件优势：

- **标量 CPU + Event Scheduler**：负责 ARM7TDMI 指令模拟、总线访问与事件时间片批调度。
- **ARM64 NEON**：负责像素位解包（4bpp→8bpp）、调色板 RGB555→RGBA8888 批量展开与按行精灵裁剪。
- **Apple M1 Max AMX v2**：集中处理具备稠密矩阵乘、外积、二维卷积与长抽头 FIR 特征的 4 大内核。
- **Metal GPU**：负责最终屏幕呈现、CAS/缩放输出，并保留可切换的纯 GPU PPU 路径（修复并优化 OAM 行级裁剪）。

---

## 4. 四阶段实施路线

### 阶段 1：核心仿真器减负与缺陷修复（当前实施阶段）

1. **构建系统与基准套件**：
   - `Makefile` 全面开启 `-std=c++20 -O3 -flto=thin -mcpu=native` 并在链接阶段开启 `-flto=thin`。
   - 新增 `src/test/BenchCore.cpp` 与 `make bench` 目标，覆盖 CPU 密集循环、Timer+APU、HALT 等待、软件 PPU 渲染、DMA 吞吐 5 项微基准。
2. **Bus 内存热路径重构**：
   - `Bus.h` 内联快速页访问（EWRAM / IWRAM / Palette / VRAM / OAM / ROM），采用 `std::memcpy` 替代逐字节拼接。
   - 用位掩码与条件减法（`mirrorVRAM`）彻底消灭所有 `% 0x18000` / `% 0x40000` / `% 0x8000` 取模除法。
   - 引入 `paletteDirty_` 脏标记、`getFastCodePage` 代码页缓存接口与 `getDMAPointer` 连续块加速接口。
   - 保留并修复 IO（APU/Timer/DMA/IRQ）与 EEPROM/SRAM (`0x0E`) 慢路径。
3. **CPU 解释器加速**：
   - 将热路径 `traceBuf[200]` 隔离至 `#ifdef GBA_DEBUG_TRACE`。
   - 用 `kCondTable[16][16]` O(1) 查表替代 `checkCondition` 分支树，消除重复检查。
   - 将 `armTable[4096]` 升级为完整 12-bit 索引 `((opcode >> 16) & 0xFF0) | ((opcode >> 4) & 0x00F)` 静态函数指针表，全面覆盖 Data Processing / Multiply / Halfword / MRS / MSR / BX / LoadStore / BlockTransfer / Branch / SWI。
   - 新增代码页缓存（`fetch16` / `fetch32`）与 `CPU::runCycles(int budget)` 批执行入口。
4. **GBA Event Scheduler 与外设批同步**：
   - 以“下一个 Timer 溢出或扫描线终点”为事件边界批量执行 CPU 指令，`halted` 时直接跳过整个事件区间。
   - Timer 状态全部缓存至 `GBA::timers[]`，仅在写入 `0x100..0x10F` 时同步；读取 `TMxCNT_L` 时按需即时结算。
   - APU 按批积累周期、在需要采样或写寄存器前 `syncAPU()`；IRQ 改为事件驱动 `irqPending_`。
   - DMA 升级 `count` 为 `uint32_t`，连续递增块通过 `std::memcpy` 直拷。
5. **软件 PPU 阶段 1 优化与 Metal/Audio 清理**：
   - 新增 512 项 `palCache32_`（通过 NEON 8 像素向量化批量更新），移除每 60 帧的 `printf`。
   - 修复 Mode 5、Affine BG 尺寸与 `Shaders.metal` 的 8bpp OBJ / CAS 缺陷，复用 `MetalView.mm` 音频拷贝缓冲区。

---

### 阶段 2：统一 AMX 加速后端抽象层（`src/core/Accel/`）

构建支持多后端可切换、可逐像素/逐采样校验的加速库：

```
src/core/Accel/
├── AccelBackend.h       // 统一算子接口 + 后端枚举 (Scalar / NEON / Accelerate / AMXDirect)
├── AMXIntrinsics.h      // Apple Silicon AMX v2 最小指令宏封装（SET/CLR/LDX/LDY/STZ/FMA32/FMA16/MAC16/VECINT）
├── AccelScalar.cpp      // 位精确参考实现（测试真值基准）
├── AccelNEON.cpp        // ARM64 NEON 向量化实现（回退与对照组）
├── AccelAccelerate.cpp  // Apple Accelerate Framework（cblas / vDSP / vImage）官方 AMX 路径
└── AccelAMX.cpp         // 直接 AMX v2 零调度开销批处理内核（M1 Max 极限性能路径）
```

> **安全边界**：`AMXDirect` 内核遵循短事务原则（`AMX_SET()` -> 纯计算批处理 -> `AMX_CLR()`），不在持有 AMX 状态期间进行锁操作、内存分配或系统调用。

---

### 阶段 3：4 大 M1 Max AMX 核心算子落地

1. **内核 A：PPU 仿射网格坐标批量外积生成（支持 HBlank 逐行 Mode 7）**
   - 主循环每条扫描线记录轻量 `ScanlineState`（约 64B，包含 `DISPCNT`、`HOFS/VOFS`、仿射矩阵参数与 `BLDCNT/BLDALPHA/BLDY`）。
   - 将连续 16 条扫描线 × 16 像素块组织为秩-1 外积：$Z_x = PA \otimes x^T + \text{refX} \otimes \mathbf{1}^T$，利用 AMX `FMA32`/`MAC16` 每次同时生成 256 个仿射采样坐标，再批量执行纹理读取。

2. **内核 B：PPU 帧级像素合成、Alpha Blending 与 GBA LCD 色彩矩阵校正**
   - 扫描线前端输出 `TopLayer`、`BottomLayer` 与每像素特效掩码（Blend / BrightInc / BrightDec）。
   - 帧级由 AMX `MAC16`/`VECINT` 或 `FMA16` 批量完成 `(Top * EVA + Bottom * EVB) >> 4` 与亮度饱和混合。
   - 将整帧 `38,400 × 4` 像素矩阵与 `4 × 4` GBA LCD 色彩校准矩阵执行 AMX GEMM，完成物理屏幕色彩曲线还原。

3. **内核 C：AMX 2D 可分离卷积画面超分与滤波（Lanczos-3 / Bicubic / LCD 亚像素网格）**
   - 将原生 `240×160` 到窗口分辨率（如 `720×480`、`960×640`）的 2D 可分离卷积分解为两次稠密 GEMM：$Y = W_V \cdot I \cdot W_H^T$，在 M1 Max AMX FP16/FP32 GEMM 上实现亚毫秒级高质量画面缩放，并与 CPU 模拟流水重叠。

4. **内核 D：APU 批量事件合成 + AMX 多相抗混叠 FIR 重采样与混音**
   - 改为帧内轻量事件队列 + 内部高采样率（如 131,072 Hz）SoA 声道合成（覆盖 PSG 4 声道 + DirectSound A/B）。
   - 混音矩阵乘 `[N × 6] × [6 × 2]` 与 32-tap / 64-tap 多相窗口 Sinc FIR 降采样（Toeplitz/分段矩阵乘）交由 AMX `FMA32`（或 Accelerate `vDSP`）执行，彻底消除方波与 PCM 混叠失真。

---

### 阶段 4：双渲染管线整合、正确性验证与微基准压测（已落地）

1. **双管线协同与 Apple Silicon UMA 零拷贝升级**：
   - **混合 AMX-PPU 管线（UMA 零拷贝三重直写）**：扫描线前端 + 帧级 AMX 合成/色彩/超分直接写入 `MTLResourceStorageModeShared` 三重对齐共享缓冲包装的 `MTLTexture`，彻底消除 `replaceRegion:` 拷贝（240 帧仅 `0.01 ms`，节省 `79.1 MB/s` @60FPS 带宽）。
   - **优化后的 GPU Metal 管线**：在 `Bus` 增加 `oamDirty_` 脏标记并在 `PPU` 预构建 `LineOamList[160]` 每行活跃 OAM 索引表（软件 PPU 与 Metal GPU 共用），配合完整逐行 80B `ScanlineState[160]` 与双层 `BLDCNT/BLDALPHA/BLDY` 混合三重共享快照缓冲；实机验证将 OAM 遍历从 `128` 降至均值 **`3.20 / 128`**（裁剪 `97.5%`），与软件 PPU **`38,400 / 38,400`** 像素零误差一致，硬件 Compute 仅耗时 **`0.0311 ms`**。
   - **菜单与 HUD 升级**：支持 5 后端热切换（`Auto` / `Accelerate` / `AMXDirect` / `NEON` / `MetalGPU`，`⌘1~⌘5`）及顶部详细帧耗时分布开关（`⌘D` 直观展示 `Core / Post / GPU / AMX / NEON` 毫秒分布）。
2. **全维度校验与综合压测报告（`BenchReport.mm` / `make bench-report`）**：
   - `TestCPU` 扩充至 **19 项单元测试**，验证 `Scalar` / `NEON` / `Accelerate` / `AMXDirect` / `Auto` 五后端在原生像素（0 差异）、LCD+3× 超分（最大通道差 `<= 1`）及 APU 64-tap FIR 音频（`<= 1 LSB`）上的端到端一致性。
   - 完整 5 后端端到端（CPU + 分层/OAM行裁剪 PPU + LCD 3×3 + 3× 超分 + 64-tap FIR）120 帧实测对比：`Scalar 38.5 FPS` → `NEON 75.1 FPS (1.95×)` → `AMXDirect 179.8 FPS (4.67×)` → `Accelerate 365.8 FPS (9.50×)` → **`Auto(AMX+NEON) 368.9 FPS (9.59×)`**；2D 可分离卷积 3× 超分峰值 **`946.04 GFLOPS`**（`Accelerate AMX`）。

---

### 阶段 5A：稀疏超分直出、FastMem 页表、模板特化 CPU 与硬件精度全补齐（已落地）

1. **PPU 后处理与超分稀疏直出重构**：
   - **消除 99% 无效稠密 GEMM**：针对 `PixelSharp`、`LCDGrid` 整数倍放大新增 `upscalePixelSharpInt` 与 `upscaleLcdGridInt`（256 项字节查表 + 整行 `memcpy`）；针对 `Lanczos3` 新增 6-tap 带状分离卷积 `upscaleBandedLanczos3`（有效乘加次数缩减 ~38×）。
   - **流式原生 RGBA LCD 3×3 色彩校准**：新增 `applyLcdColorMatrixRGBA` 直接在 `[0..255]` 域用 NEON 8 像素并发完成矩阵变换与打包，彻底免除 SoA 拆包/回包往返。
   - **AMX / Accelerate 路径三通道合批**：将 R/G/B 水平拼接为 `[160 × 720]`，由 3 次垂直小 GEMM 合并为 1 次大 GEMM。
2. **CPU 解释器微架构加速与 Bus FastMem 页表**：
   - `Bus` 替换为 `fastReadPtr_[16]` / `fastWritePtr_[16]` 单次查表快路径；ROM 按 2 的幂次（最小 16KB）动态分配并设置 `romMask_` 与失效回调 `CPU::invalidateCodeCache()`。
   - `CPU` 引入 `busRaw_` 裸指针、扩展细粒度 `thumbTable[1024]`（`opcode >> 6`）与 C++20 编译期模板特化 `opDataProcessingT<I, Op, S>` / `opLoadStoreT<I, P, U, B, W, L>` / Thumb `Format 1~9`，并分离 `runArmLoop` / `runThumbLoop` 紧密内循环，消除分支与标志位计算分支。
3. **7 项硬件精度修复与两阶段扫描线时序**：
   - 补齐全部 ARM 指令周期计数 `lastCycles_`；修复 `SBC`/`RSC` `0xFFFFFFFF` 借位溢出及 Thumb 移位/逻辑指令误清 `V`/`C` 标志位。
   - 新增 ARM `SWP`/`SWPB` 原子交换指令与非对齐 `LDR`/`LDRH`/`LDRSH` 旋转语义。
   - `GBA` 升级为 `HDraw(960) + HBlank(272)` 两阶段扫描线推进，支持 HBlank IRQ (`0x0002`) 与 DMA `dstAdj == 3`（Increment & Reload）。
   - 修复 `VBlankIntrWait`/`IntrWait` 按 `intrWaitMask_` 精确等待（SaveState 升级至 v2 并兼容 v1），补齐 `Halt` / `DivArm` / `Sqrt` / `BgAffineSet` / `ObjAffineSet` / `BitUnPack` / `LZ77UnCompVram` / `RLUnComp` 等 HLE BIOS SWI。
4. **阶段 5A 实测验证（`TestCPU` 24 项全过，Apple M1 Max）**：
   - **`BenchCore`**：ARM CPU 密集循环从 `88.03 ms` 降至 **`42.40 ms`**（`Bench 1` 总计 `74.79 ms` / **`1,604.5 FPS`**），CPU+Timer+APU 混合仿真从 `189.96 ms` (`631.7 FPS`) 跃升至 **`77.16 ms`**（**`1,555.1 FPS`，2.46× 提速**）。
   - **`BenchReport Part 1/2`（120 帧完整端到端）**：ARM CPU 密集从 `178.90 ms` (`670.8 FPS`) 降至 **`77.92 ms` (`1,540.0 FPS`)**；`Auto(AMX+NEON)` 的 `Post (ms)` 从 `106.21 ms` 暴降至 **`7.06 ms`（15.0× 提速）**，`Core (ms)` 从 `224.47 ms` 降至 **`116.59 ms`（1.93× 提速）**，总耗时 **`123.65 ms`（等效 `970.5 FPS`，较阶段 4 `362.9 FPS` 再提速 2.67×）**；GPU vs 软件 PPU 维持 **`38,400 / 38,400` 零误差**（Compute `0.0340 ms`）。

---

### 阶段 5B：全栈微架构深度优化、无锁并发架构与硬件精度补齐（已落地）

1. **软件 PPU 深度优化与 `Bus` 4KB 脏页位图（`Bus.h/cpp`、`PPU.h/cpp`）**：
   - **4KB VRAM 脏页追踪**：在 `Bus` 维护 `vramDirtyPages_`（24 个 4KB 页对应 96KB VRAM，由内联写与 DMA 同步置位）及仿射参考点脏标记 `bgAffineRefDirty_`。
   - **对象属性单行预解码与 4bpp 零跳过**：新增 128 项栈友好的 `DecodedObj` 缓存免除每像素重复解包 OAM；`renderBackgroundLayer` / `renderBackgroundLayerLayered` 引入 4bpp 32-bit 读取与全零透明 tile 行整段跳过。
   - **混合快路径与硬件行为补齐**：`!needBlending && anyWinEnabled` 时跳过 `resolveScanlineBlending` 并新增整型快路径；补齐 `DISPCNT` bit7 Forced Blank（纯白输出）与 Mode 2/3~5 扫描线内部仿射基准逐行步进及寄存器写入重载。
2. **APU 零拷贝混音、立体声耦合 NEON FIR 与硬件音色补齐（`APU.h/cpp`、`SaveState.h`、`GBA.cpp`）**：
   - **零拷贝与耦合采样**：`Auto/NEON/Scalar` 后端启用零拷贝就地混音直接写入 `mixedHistL_/R_`，重采样改为 `uint8_t` 相位索引 `phaseIndices_`（每样本仅查一次 64-tap 系数同时卷积 L/R，NEON 四向量 `vqmovn` + `vst2_s16` 交织输出）；新增 PSG 全空闲段批量快路径。
   - **硬件特性与可选隔直**：补齐 Channel 1 硬件 Sweep 周期步进与 `> 2047` 自动停机、Channel 3 双 Bank 64 步 Wave RAM 切换（CPU 始终访问 `playBank ^ 1`）、Ch1/2/4 DAC 禁用检查与可选一阶高通 DC Blocker（GUI 开启、单测默认关闭）；SaveState 升级至 **v3** 并向后兼容加载 **v1/v2** 存档。
3. **AMX 与 NEON 算子微内核优化（`AMXIntrinsics.h`、`AccelAMX.cpp`、`AccelNEON.cpp`）**：
   - **拆分 MEM/ALU clobber**：仅在 `ld`/`st` 保留 `"memory"` clobber，去除 `amx_fma32`/`amx_mac16`/`amx_fma16` 的 `"memory"` clobber 消除内循环寄存器溢出。
   - **4 路 K 展开与小规模路由**：`amxGemmFP32` 主循环按 K 4 路展开用满 `X[0..7]/Y[0..7]`，配合 NEON 4×4 `packPanelA32` 块转置；小规模 `rows < 16` / `count < 4096` 自动低开销回退 NEON；`neonGenerateAffineGrid` 升级至 16 列四路展开。
4. **无锁并发、增量 GPU 同步与 Shader 升级（`RingBuffer.h`、`Shaders.metal`、`MetalView.mm`、`Main.mm`、`Makefile`）**：
   - **SPSC 无锁音频与 2 的幂次缓冲**：`RingBuffer` 容量对齐至 2 的幂次（`& mask_` 替换 `%`），新增无锁 `requestClear()`，彻底移除 `MetalView` 的 `_audioLock`。
   - **线程模型与增量快照**：`_emulationQueue` 提升至 `QOS_CLASS_USER_INTERACTIVE`；信号量（`_freeUpscaledSem`/`_freeGpuSnapSem`）替代 `200us` 轮询等待；`_cachedRomPath` 免除 UI 菜单读取 `_coreLock` 阻塞；`MetalGPU` 快照与按 `_vramSlotDirtyMask[3]` 4KB 增量 VRAM 拷贝迁入仿真线程，渲染线程做到 **零 `_coreLock`、零 `memcpy`**。
   - **Shader / 显示与 PGO**：`FragmentParams` 支持 CAS 禁用时跳过 4 邻域采样并内置 GPU 侧 3×3 GBA LCD 色彩校准（解锁 `MetalGPU` 模式 LCD 菜单），`ppg_compute_shader` 支持 Forced Blank，渲染通道强制严格 3:2 居中黑边视口；`Makefile` 新增三阶段 `make pgo` 目标。
5. **阶段 5B 实测验证（`TestCPU` 28 项全过，Apple M1 Max，`make pgo` 验证通过）**：
   - **`TestCPU`**：新增 Forced Blank + 4KB VRAM 脏页 + 仿射步进、APU Sweep/双Bank/DAC/DC Blocker、`RingBuffer` 2 次幂+无锁清空、AMXDirect 4 路 GEMM 精度共 4 项单测，总计 **28 / 28 全部通过（`All Tests Passed!`）**，0 新增编译警告。
   - **`BenchCore [Bench 4]` 软件 PPU（900 帧）**：从阶段 5A 的 `90.66 ms`（`Mode0=60.15 ms, Mode2=23.10 ms, Mode3=7.41 ms`）降至 **`55.22 ms`**（`Mode0=30.51 ms [1.97×], Mode2=19.25 ms, Mode3=5.46 ms`，整体 **1.64× 提速**）；`Bench 1` 达 `76.08 ms`（`1,577.3 FPS`），`Bench 5` DMA3 达 **`72.07 GB/s`**。
   - **`BenchAccel`**：Bench A `Auto(AMX+NEON)` 仿射网格降至 **`7.64 us`**（`NEON 8.20 us`，较阶段 5A `11.70 us` 大幅提速）；Bench D `Auto(AMX+NEON)` 峰值达 **`955.00 GFLOPS`**、`AMXDirect` 提升至 **`278.61 GFLOPS`**（最高测得 **`317.40 GFLOPS`**）；Bench E `Auto`/`AMXDirect` FIR 混音+重采样降至 **`8.47 us`**。
   - **`BenchReport Part 2/3`（120 帧完整端到端）**：`Auto(AMX+NEON)` `Core` 降至 **`109.93 ms`**，`Post` **`7.00 ms`**，总计 **`116.93 ms`（等效 `1,026.3 FPS`）**，`NEON` 达 **`116.52 ms`（`1,029.9 FPS`）**，`AMXDirect Core` 从 `248.16 ms` 降至 **`186.11 ms`**；GPU vs 软件 PPU 维持 **`38,400 / 38,400` 像素零误差**（Compute **`0.0396 ms`**）。
