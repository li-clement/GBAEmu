#import <MetalKit/MetalKit.h>

@class CheatEntryModel;

// 渲染与硬件加速管线模式
typedef NS_ENUM(NSInteger, RenderPipelineMode) {
  RenderPipelineModeAMXAuto = 0,    // 默认：混合软件 PPU + Auto(Accelerate AMX 3x + NEON)
  RenderPipelineModeAccelerate = 1, // 混合软件 PPU + 纯 Accelerate AMX 3x
  RenderPipelineModeAMXDirect = 2,  // 混合软件 PPU + 直接 AMX v2 3x
  RenderPipelineModeNEON = 3,       // 混合软件 PPU + 纯 NEON 3x
  RenderPipelineModeMetalGPU = 4,   // 纯 Metal Compute Shader GPU PPU (OAM裁剪+HBlank+双层混合+CAS)
};

// 混合 PPU 2D 可分离卷积缩放滤镜模式
typedef NS_ENUM(NSInteger, UpscaleFilterMode) {
  UpscaleFilterModePixelSharp = 0, // 默认：锐利像素 3x（零模糊，与纯 Metal 同等锐利）
  UpscaleFilterModeLCDGrid = 1,    // 锐利 GBA 点阵微格 3x
  UpscaleFilterModeLanczos3 = 2,   // Lanczos-3 柔和抗锯齿 3x
};

// 实时硬件与性能采样快照
typedef struct {
  double fps;           // 实际屏幕呈现帧率
  double cpuProcessPct; // 进程真实 CPU 占用率（%，多核累计，与活动监视器同源）
  double emuFrameMs;    // 单帧仿真+PPU+APU+后处理总平均耗时（ms）
  double coreFrameMs;   // 单帧纯核心仿真（CPU/Bus/Timer/扫描线/APU）耗时（ms）
  double postFrameMs;   // 单帧后处理/3x超分或 Metal 快照准备耗时（ms）
  double gpuDutyPct;    // Metal GPU 硬件真实执行时间占空比（%）
  double gpuFrameMs;    // 单帧 Metal GPU 硬件平均耗时（ms）
  double amxDutyPct;    // AMX 协处理器真实执行时间占空比（%）
  double amxFrameMs;    // 单帧 AMX 平均耗时（ms）
  double neonDutyPct;   // NEON 向量单元真实执行时间占空比（%）
  double neonFrameMs;   // 单帧 NEON 平均耗时（ms）
  double memoryMB;      // 进程物理驻留内存 RSS（MB）
  RenderPipelineMode mode;
  UpscaleFilterMode filterMode;
  BOOL lcdColorEnabled;
  uint32_t activeCheatCount;
  BOOL cheatsEnabled;
} EmulatorPerfSnapshot;

@interface MetalView : MTKView <MTKViewDelegate>
@property(nonatomic, copy) void (^onROMLoaded)(NSString *romPath);
- (void)loadROM:(NSData *)romData;
- (void)loadROM:(NSData *)romData fromPath:(NSString *)path;
- (BOOL)isGameLoaded;
- (NSString *)currentROMPath;
- (NSString *)currentROMTitle;
- (NSString *)currentROMGameCode;
- (uint32_t)currentROMFingerprint;
- (void)setCheatsEnabled:(BOOL)enabled;
- (BOOL)cheatsEnabled;
- (NSUInteger)enabledCheatCount;
- (NSUInteger)totalCheatCount;
- (void)applyCheatEntries:(NSArray<CheatEntryModel *> *)entries
                  enabled:(BOOL)enabled;
- (BOOL)selectBiosDirectory:(NSString *)dirPath errorMessage:(NSString **)errorMsg;
- (BOOL)hasLoadedBIOS;
- (NSString *)loadedBiosPath;
- (NSString *)savedBiosDirectory;
- (void)saveSave; // 将存档写入 .sav 文件
- (void)shutdown; // 幂等停止仿真线程与音频输出并落盘存档

// 即时存档与读档（槽位 1..5 或任意路径）
- (BOOL)saveStateToSlot:(NSInteger)slot errorMessage:(NSString **)errorMsg;
- (BOOL)loadStateFromSlot:(NSInteger)slot errorMessage:(NSString **)errorMsg;
- (BOOL)saveStateToPath:(NSString *)path errorMessage:(NSString **)errorMsg;
- (BOOL)loadStateFromPath:(NSString *)path errorMessage:(NSString **)errorMsg;
- (BOOL)hasStateInSlot:(NSInteger)slot;
- (NSString *)slotStatusTitle:(NSInteger)slot;

- (void)setRenderPipelineMode:(RenderPipelineMode)mode;
- (RenderPipelineMode)renderPipelineMode;
- (void)setUpscaleFilterMode:(UpscaleFilterMode)filter;
- (UpscaleFilterMode)upscaleFilterMode;
- (void)setLcdColorCorrectionEnabled:(BOOL)enabled;
- (BOOL)lcdColorCorrectionEnabled;
- (EmulatorPerfSnapshot)samplePerformanceSnapshot;
@end
