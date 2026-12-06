#import "MetalView.h"
#include "../core/APU.h"
#include "../core/Accel/AccelBackend.h"
#include "../core/GBA.h"
#include "../core/IORegisters.h"
#import <AudioToolbox/AudioToolbox.h>
#import <MetalKit/MetalKit.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <mach/mach.h>
#import <simd/simd.h>
#include <thread>
#include <vector>

#include "RingBuffer.h"

// 简单顶点结构
typedef struct {
  vector_float2 position;
  vector_float2 textureCoordinate;
} Vertex;

// 片段着色器常量参数（与 Shaders.metal FragmentParams 严格对齐 16B）
struct FragmentParams {
  uint32_t casScale;
  uint32_t lcdColorEnabled;
  uint32_t pad0;
  uint32_t pad1;
};

@implementation MetalView {
  id<MTLCommandQueue> _commandQueue;
  id<MTLRenderPipelineState> _pipelineState;

  // UMA 零拷贝三重直写与双管线缓冲
  std::vector<uint32_t> _softNativeBuf;   // 240x160 软件逐扫描线缓冲
  id<MTLBuffer> _upscaledBuffers[3];      // 720x480 Shared MTLBuffer (UMA 零拷贝)
  id<MTLTexture> _upscaledTextures[3];    // 绑定上述 MTLBuffer 的零拷贝 Shared MTLTexture
  std::atomic<int> _upscaledInFlightCount[3];
  NSUInteger _upscaledBytesPerRow;
  size_t _upscaledPixelStride;
  NSUInteger _readyUpscaledSlot;
  NSUInteger _presentedUpscaledSlot;
  bool _readyFrameIsUpscaled;             // 当前待显示帧是否为混合 3x 超分帧

  id<MTLTexture> _displayTexture;         // Metal Compute 输出纹理 (240x160)

  // Threading
  dispatch_queue_t _emulationQueue;
  dispatch_semaphore_t _frameRequestSem;  // VSync 驱动单帧信号量
  dispatch_semaphore_t _freeUpscaledSem;  // UMA 超分槽位空闲唤醒信号量
  dispatch_semaphore_t _freeGpuSnapSem;   // MetalGPU 快照槽位空闲唤醒信号量
  std::atomic<bool> _running;
  std::atomic<bool> _hasEverProducedFrame;
  bool _tearingDown;

  // Audio（SPSC 绝对无锁环形缓冲）
  AudioQueueRef _audioQueue;
  AudioQueueBufferRef _audioBuffers[3];
  Core::RingBuffer<int16_t> *_audioRingBuffer;

  id<MTLBuffer> _vertexBuffer;

  // GBA Core
  Core::GBA *_gba;
  BOOL _loadedRealROM; // YES = ROM from file (skip test scene), NO = dummy (run
                       // test scene)
  NSLock *_romPathLock;
  NSString *_cachedRomPath;

  NSLock *_displayLock; // 保护待显示帧与缓冲交换
  NSLock *_coreLock;    // 保护 GBA 核心状态
  NSLock *_perfLock;    // 保护 1 秒滑动 FPS 时间戳队列
  id<MTLComputePipelineState> _computePipelineState;
  id<MTLBuffer> _vramBuffers[3];
  id<MTLBuffer> _palBuffers[3];
  id<MTLBuffer> _oamBuffers[3];
  id<MTLBuffer> _scanlineBuffers[3];
  id<MTLBuffer> _oamRowBuffers[3];
  uint32_t _vramSlotDirtyMask[3]; // 每个三重缓冲槽位尚未同步的 4KB VRAM 脏页掩码
  NSUInteger _readyGpuSlot;
  std::atomic<bool> _gpuSnapInFlight[3];
  bool _newFrameReady;
  std::vector<int16_t> _audioCopyBuffer;
  std::atomic<uint16_t> _keyState; // 低有效：0=按下，1=抬起，默认 0x03FF

  // 渲染模式与全硬件性能采样计数
  std::atomic<NSInteger> _renderMode;
  std::atomic<NSInteger> _upscaleFilterMode;
  std::atomic<bool> _lcdColorEnabled;
  std::atomic<uint64_t> _coreTimeNsAccum;
  std::atomic<uint64_t> _postTimeNsAccum;
  std::atomic<uint64_t> _emuTimeNsAccum;
  std::atomic<uint64_t> _emuFrameCountAccum;
  std::atomic<uint64_t> _gpuTimeNsAccum;
  std::atomic<uint64_t> _gpuFrameCountAccum;
  std::chrono::steady_clock::time_point _lastPerfSampleTime;
  std::chrono::steady_clock::time_point _lastPerfLogTime;
  std::deque<std::chrono::steady_clock::time_point> _presentTimestamps;
  Core::Accel::PerfStats _lastAccelStats;
  bool _logPerfEnabled;
}

- (instancetype)initWithFrame:(CGRect)frame {
  if ((self = [super initWithFrame:frame])) {
    self.device = MTLCreateSystemDefaultDevice();
    if (!self.device) {
      NSLog(@"Metal is not supported on this device");
      return nil;
    }

    self.colorPixelFormat = MTLPixelFormatRGBA8Unorm;
    self.paused = NO;
    self.enableSetNeedsDisplay = NO;
    self.preferredFramesPerSecond = 60;
    self.delegate = self;

    _commandQueue = [self.device newCommandQueue];

    _coreLock = [[NSLock alloc] init];
    _perfLock = [[NSLock alloc] init];
    _romPathLock = [[NSLock alloc] init];
    _frameRequestSem = dispatch_semaphore_create(1); // 初值 1，立即预渲染首帧
    _freeUpscaledSem = dispatch_semaphore_create(0);
    _freeGpuSnapSem = dispatch_semaphore_create(0);
    _keyState.store(0x03FFu, std::memory_order_relaxed);
    _renderMode.store(RenderPipelineModeAMXAuto, std::memory_order_relaxed);
    _upscaleFilterMode.store(UpscaleFilterModePixelSharp,
                             std::memory_order_relaxed);
    _lcdColorEnabled.store(false, std::memory_order_relaxed);
    _coreTimeNsAccum.store(0, std::memory_order_relaxed);
    _postTimeNsAccum.store(0, std::memory_order_relaxed);
    _emuTimeNsAccum.store(0, std::memory_order_relaxed);
    _emuFrameCountAccum.store(0, std::memory_order_relaxed);
    _gpuTimeNsAccum.store(0, std::memory_order_relaxed);
    _gpuFrameCountAccum.store(0, std::memory_order_relaxed);
    _hasEverProducedFrame.store(false, std::memory_order_relaxed);
    _lastPerfSampleTime = std::chrono::steady_clock::now();
    _lastPerfLogTime = _lastPerfSampleTime;
    _lastAccelStats = Core::Accel::getPerfStats();
    const char *envLog = std::getenv("GBAEMU_LOG_PERF");
    _logPerfEnabled = (envLog != nullptr && envLog[0] == '1');
    _readyFrameIsUpscaled = true;

    _softNativeBuf.assign(240u * 160u, 0);

    _gba = new Core::GBA();
    // 真实 GUI 实时听音默认启用一阶隔直高通滤波，消除 PWM/FIFO 直流底噪与切换爆音
    _gba->getAPU().setDcBlockerEnabled(true);

    [self buildResources];
    [self buildPipeline];

    // --- 从 rom / bios 目录加载 BIOS 与 ROM ---

    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *execPath = [[NSProcessInfo processInfo] arguments][0];
    NSString *projectRoot = [[execPath stringByDeletingLastPathComponent]
        stringByDeletingLastPathComponent];
    NSString *cwd = [fm currentDirectoryPath];
    NSString *romDir = [projectRoot stringByAppendingPathComponent:@"rom"];
    // 若按可执行文件相对路径找不到 rom，则尝试当前工作目录下的 rom
    if (![fm fileExistsAtPath:romDir] && cwd.length) {
      romDir = [cwd stringByAppendingPathComponent:@"rom"];
    }
    NSString *biosDir = [projectRoot stringByAppendingPathComponent:@"bios"];
    if (![fm fileExistsAtPath:biosDir] && cwd.length) {
      biosDir = [cwd stringByAppendingPathComponent:@"bios"];
    }
    NSString *romPath = [romDir stringByAppendingPathComponent:
                                    @"Castlevania - Aria of Sorrow (USA).gba"];
    NSData *romFileData = [NSData dataWithContentsOfFile:romPath];
    if (!romFileData) {
      NSError *err = nil;
      NSArray<NSString *> *contents = [fm contentsOfDirectoryAtPath:romDir
                                                              error:&err];
      for (NSString *name in contents) {
        if ([name.lowercaseString hasSuffix:@".gba"]) {
          romPath = [romDir stringByAppendingPathComponent:name];
          romFileData = [NSData dataWithContentsOfFile:romPath];
          break;
        }
      }
    }
    if (romFileData) {
      NSLog(@"Loaded ROM from: %@ (%lu bytes)", romPath,
            (unsigned long)romFileData.length);
      // 优先从 bios 目录、其次从 rom 目录加载 16KB BIOS（gba_bios.bin 或 bios.bin）
      NSArray<NSString *> *biosCandidates = @[
        [biosDir stringByAppendingPathComponent:@"gba_bios.bin"],
        [biosDir stringByAppendingPathComponent:@"bios.bin"],
        [romDir stringByAppendingPathComponent:@"gba_bios.bin"],
        [romDir stringByAppendingPathComponent:@"bios.bin"],
      ];
      NSData *biosData = nil;
      NSString *biosPath = nil;
      for (NSString *candidate in biosCandidates) {
        NSData *candidateData = [NSData dataWithContentsOfFile:candidate];
        if (candidateData && candidateData.length == 16384) {
          biosData = candidateData;
          biosPath = candidate;
          break;
        } else if (candidateData && candidateData.length > 0) {
          NSLog(@"Skip BIOS %@: wrong size %lu (expected 16384)", candidate,
                (unsigned long)candidateData.length);
        }
      }
      if (biosData && biosData.length == 16384) {
        std::vector<uint8_t> biosVec(biosData.length);
        memcpy(biosVec.data(), biosData.bytes, biosData.length);
        _gba->loadBIOS(biosVec);
        NSLog(@"Loaded BIOS from: %@ (%lu bytes)", biosPath,
              (unsigned long)biosData.length);
      }
      std::vector<uint8_t> romVec(romFileData.length);
      memcpy(romVec.data(), romFileData.bytes, romFileData.length);
      _gba->loadROM(romVec);
      // 传递 ROM 路径用于推导 .sav 与存档槽位路径
      _gba->setROMPath([romPath UTF8String]);
      [_romPathLock lock];
      _cachedRomPath = [romPath copy];
      [_romPathLock unlock];
      _gba->loadSave();
      _loadedRealROM = YES;
    } else {
      NSLog(@"No ROM found in rom folder, using dummy ROM");
      std::vector<uint8_t> romData = {0x2A, 0x00, 0xA0, 0xE3, 0x0A, 0x10,
                                      0xA0, 0xE3, 0x01, 0x20, 0x80, 0xE0,
                                      0xFE, 0xFF, 0xFF, 0xEA};
      _gba->loadROM(romData);
      _loadedRealROM = NO;
    }

    // --- PPU TEST SCENE SETUP (only when using dummy ROM; skip for real game
    // ROM) ---
    if (!_loadedRealROM) {
      auto &bus = _gba->getBus();
      bus.write16(0x04000000, 0x0100);
      bus.write16(0x04000008, 0x0800);
      bus.write16(0x05000002, 0x001F);
      bus.write16(0x05000004, 0x03E0);
      for (int i = 0; i < 32; i++) {
        bus.write8(0x06000000 + 32 + i, (i % 2 == 0) ? 0x12 : 0x21);
      }
      bus.write16(0x06004000, 0x0001);
      bus.write16(0x06004002, 0x0001);
      bus.write16(0x06004000 + 64, 0x0001);
      for (int i = 0; i < 32; i++) {
        bus.write8(0x02000000 + i, 0x33);
      }
      bus.write32(0x040000D4, 0x02000000);
      bus.write32(0x040000D8, 0x06010040);
      bus.write16(0x040000DC, 0x0008);
      bus.write16(0x040000DE, 0x8400);
      bus.write16(0x05000206, 0x03E0);
      bus.write16(0x04000000, 0x1100);
      bus.write16(0x07000000, 0x001E);
      bus.write16(0x07000002, 0x001E);
      bus.write16(0x07000004, 0x0002);
      bus.write16(0x05000202, 0x7C00);
    }

    _gba->reset();

    // 为 Metal GPU Compute 管线初始化完整的三重共享快照缓冲（无 4KB setBytes 限制与竞态）
    auto &bus = _gba->getBus();
    _gba->getPPU().updateOamRowTable();
    _readyGpuSlot = 0;
    const size_t scanlinesBytes = 160u * sizeof(Core::PPU::ScanlineState);
    const size_t oamRowsBytes = 160u * sizeof(Core::PPU::LineOamList);
    bool allSnapReady = true;
    for (NSUInteger i = 0; i < 3; ++i) {
      _gpuSnapInFlight[i].store(false, std::memory_order_relaxed);
      _vramSlotDirtyMask[i] = 0u;
      _vramBuffers[i] =
          [self.device newBufferWithBytes:(void *)bus.getVRAMPointer()
                                   length:96 * 1024
                                  options:MTLResourceStorageModeShared];
      _palBuffers[i] =
          [self.device newBufferWithBytes:(void *)bus.getPalettePointer()
                                   length:1024
                                  options:MTLResourceStorageModeShared];
      _oamBuffers[i] =
          [self.device newBufferWithBytes:(void *)bus.getOAMPointer()
                                   length:1024
                                  options:MTLResourceStorageModeShared];
      _scanlineBuffers[i] =
          [self.device newBufferWithLength:scanlinesBytes
                                   options:MTLResourceStorageModeShared];
      _oamRowBuffers[i] =
          [self.device newBufferWithBytes:(const void *)_gba->getPPU().getOamRowTablePointer()
                                   length:oamRowsBytes
                                  options:MTLResourceStorageModeShared];
      if (!_vramBuffers[i] || !_palBuffers[i] || !_oamBuffers[i] ||
          !_scanlineBuffers[i] || !_oamRowBuffers[i] ||
          !_upscaledBuffers[i] || !_upscaledTextures[i]) {
        allSnapReady = false;
      }
    }

    // 只有图形和音频资源都初始化成功后才启动仿真循环。
    _running.store(false, std::memory_order_relaxed);
    _tearingDown = false;
    if (_commandQueue && _computePipelineState && _pipelineState &&
        _audioQueue && _audioRingBuffer && allSnapReady) {
      _running.store(true, std::memory_order_release);
      [self startEmulationLoop];
    } else {
      NSLog(@"GBAEmu initialization incomplete; emulation loop not started");
    }
  }
  return self;
}

- (void)dealloc {
  _tearingDown = true;
  _running.store(false, std::memory_order_release);

  // 立即唤醒所有可能等待 VSync / 空闲槽位信号量的仿真线程，确保干净退出
  if (_frameRequestSem) {
    dispatch_semaphore_signal(_frameRequestSem);
  }
  if (_freeUpscaledSem) {
    dispatch_semaphore_signal(_freeUpscaledSem);
  }
  if (_freeGpuSnapSem) {
    dispatch_semaphore_signal(_freeGpuSnapSem);
  }

  // The block keeps only a weak reference and exits after observing
  // _running=false. Wait for it before releasing resources it may access.
  if (_emulationQueue)
    dispatch_sync(_emulationQueue, ^{});

  if (_audioQueue) {
    AudioQueueStop(_audioQueue, true);
    AudioQueueDispose(_audioQueue, true);
    _audioQueue = nullptr;
  }

  [_coreLock lock];
  if (_gba) {
    _gba->saveSave();
    delete _gba;
    _gba = nullptr;
  }
  [_coreLock unlock];

  delete _audioRingBuffer;
  _audioRingBuffer = nullptr;
}

// Audio Constants
const int kSampleRate = 44100;
const int kNumChannels = 2;
const int kBitsPerChannel = 16;

static void HandleOutputBuffer(void *inUserData, AudioQueueRef inAQ,
                               AudioQueueBufferRef inBuffer) {
  (void)inAQ;
  MetalView *self = (__bridge MetalView *)inUserData;
  [self fillAudioBuffer:inBuffer];
}

- (void)fillAudioBuffer:(AudioQueueBufferRef)buffer {
  size_t bytesToCopy = buffer->mAudioDataBytesCapacity;
  size_t samplesToCopy = bytesToCopy / sizeof(int16_t);
  size_t readSamples =
      _audioRingBuffer->pop((int16_t *)buffer->mAudioData, samplesToCopy);
  if (readSamples < samplesToCopy) {
    // 欠载补零以防止爆音
    memset(static_cast<int16_t *>(buffer->mAudioData) + readSamples, 0,
           (samplesToCopy - readSamples) * sizeof(int16_t));
  }
  buffer->mAudioDataByteSize = (UInt32)bytesToCopy;

  if (_audioQueue) {
    OSStatus status = AudioQueueEnqueueBuffer(_audioQueue, buffer, 0, NULL);
    if (status != noErr)
      _running.store(false, std::memory_order_release);
  }
}

- (void)setupAudio {
  AudioStreamBasicDescription format{};
  format.mSampleRate = kSampleRate;
  format.mFormatID = kAudioFormatLinearPCM;
  format.mFormatFlags =
      kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
  format.mFramesPerPacket = 1;
  format.mChannelsPerFrame = kNumChannels;
  format.mBitsPerChannel = kBitsPerChannel;
  format.mBytesPerFrame = (kBitsPerChannel / 8) * kNumChannels;
  format.mBytesPerPacket = format.mBytesPerFrame * format.mFramesPerPacket;

  OSStatus status = AudioQueueNewOutput(
      &format, HandleOutputBuffer, (__bridge void *)self, NULL, NULL, 0,
      &_audioQueue);
  if (status != noErr) {
    NSLog(@"AudioQueueNewOutput failed: %d", (int)status);
    _audioQueue = nullptr;
    return;
  }

  // 创建 3 个各 ~11.6ms 的低延迟音频缓冲（2048 字节 = 1024 int16_t）
  int bufferSize = 2048;
  for (int i = 0; i < 3; i++) {
    status = AudioQueueAllocateBuffer(_audioQueue, bufferSize, &_audioBuffers[i]);
    if (status != noErr) {
      NSLog(@"AudioQueueAllocateBuffer failed: %d", (int)status);
      AudioQueueDispose(_audioQueue, true);
      _audioQueue = nullptr;
      return;
    }
    // Prime with silence
    memset(_audioBuffers[i]->mAudioData, 0, bufferSize);
    _audioBuffers[i]->mAudioDataByteSize = bufferSize;
    status = AudioQueueEnqueueBuffer(_audioQueue, _audioBuffers[i], 0, NULL);
    if (status != noErr) {
      NSLog(@"AudioQueueEnqueueBuffer failed: %d", (int)status);
      AudioQueueDispose(_audioQueue, true);
      _audioQueue = nullptr;
      return;
    }
  }

  status = AudioQueueStart(_audioQueue, NULL);
  if (status != noErr) {
    NSLog(@"AudioQueueStart failed: %d", (int)status);
    AudioQueueDispose(_audioQueue, true);
    _audioQueue = nullptr;
  }
}

- (void)buildResources {
  // 1. 创建全屏四边形顶点
  static const Vertex quadVertices[] = {
      // Pixel positions, Texture coordinates
      {{1.0, -1.0}, {1.0, 1.0}}, {{-1.0, -1.0}, {0.0, 1.0}},
      {{-1.0, 1.0}, {0.0, 0.0}},

      {{1.0, -1.0}, {1.0, 1.0}}, {{-1.0, 1.0}, {0.0, 0.0}},
      {{1.0, 1.0}, {1.0, 0.0}},
  };

  _vertexBuffer = [self.device newBufferWithBytes:quadVertices
                                           length:sizeof(quadVertices)
                                          options:MTLResourceStorageModeShared];

  // Create the single GPU texture
  MTLTextureDescriptor *textureDescriptor = [MTLTextureDescriptor
      texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                   width:240
                                  height:160
                               mipmapped:NO];
  textureDescriptor.usage =
      MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  // Use Shared so Compute Pipeline can write to it on UMA, and we skip CPU
  // copies completely
  textureDescriptor.storageMode = MTLStorageModeShared;

  _displayTexture = [self.device newTextureWithDescriptor:textureDescriptor];

  // 创建 3 个 Apple Silicon UMA 零拷贝直写共享缓冲区并直接包装为 MTLTexture (720x480)
  NSUInteger linearAlign = [self.device
      minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA8Unorm];
  if (linearAlign < 64u)
    linearAlign = 64u;
  _upscaledBytesPerRow =
      ((720u * 4u + linearAlign - 1u) / linearAlign) * linearAlign;
  _upscaledPixelStride = _upscaledBytesPerRow / 4u;
  _readyUpscaledSlot = 0;
  _presentedUpscaledSlot = 0;

  MTLTextureDescriptor *upscaledDesc = [MTLTextureDescriptor
      texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                   width:720
                                  height:480
                               mipmapped:NO];
  upscaledDesc.usage = MTLTextureUsageShaderRead;
  upscaledDesc.storageMode = MTLStorageModeShared;

  for (NSUInteger i = 0; i < 3; ++i) {
    _upscaledInFlightCount[i].store(0, std::memory_order_relaxed);
    _upscaledBuffers[i] =
        [self.device newBufferWithLength:_upscaledBytesPerRow * 480u
                                 options:MTLResourceStorageModeShared];
    if (_upscaledBuffers[i]) {
      _upscaledTextures[i] =
          [_upscaledBuffers[i] newTextureWithDescriptor:upscaledDesc
                                                 offset:0
                                            bytesPerRow:_upscaledBytesPerRow];
    }
  }

  // 将仿真队列优先级提升为 USER_INTERACTIVE，避免大核降频导致帧时间抖动
  dispatch_queue_attr_t queueAttr = dispatch_queue_attr_make_with_qos_class(
      DISPATCH_QUEUE_SERIAL_WITH_AUTORELEASE_POOL, QOS_CLASS_USER_INTERACTIVE,
      0);
  _emulationQueue = dispatch_queue_create("com.gbaemu.core", queueAttr);
  _displayLock = [[NSLock alloc] init];

  _audioRingBuffer = new Core::RingBuffer<int16_t>(32768); // 32K samples buffer
  [self setupAudio];
}

- (void)loadROM:(NSData *)romData {
  if (!romData || romData.length == 0)
    return;
  if (_gba == nullptr)
    return;

  std::vector<uint8_t> data(romData.length);
  memcpy(data.data(), romData.bytes, romData.length);

  [_coreLock lock];
  // 切换 ROM 前保存当前存档
  _gba->saveSave();
  _gba->loadROM(data);
  _gba->reset();
  _gba->getBus().markAllVramDirty();
  [_coreLock unlock];

  if (_audioRingBuffer) {
    _audioRingBuffer->requestClear();
  }
}

- (void)loadROM:(NSData *)romData fromPath:(NSString *)path {
  if (!romData || romData.length == 0)
    return;
  if (_gba == nullptr)
    return;

  std::vector<uint8_t> data(romData.length);
  memcpy(data.data(), romData.bytes, romData.length);

  [_coreLock lock];
  // 切换 ROM 前保存当前存档
  _gba->saveSave();
  _gba->setROMPath([path UTF8String]);
  _gba->loadROM(data);
  // loadROM 内部会自动检测存档类型，但需要在 setROMPath 后调用 loadSave
  _gba->loadSave();
  _gba->reset();
  _gba->getBus().markAllVramDirty();
  [_coreLock unlock];

  [_romPathLock lock];
  _cachedRomPath = [path copy];
  [_romPathLock unlock];

  if (_audioRingBuffer) {
    _audioRingBuffer->requestClear();
  }
}

- (void)saveSave {
  if (_gba == nullptr)
    return;
  [_coreLock lock];
  _gba->saveSave();
  [_coreLock unlock];
}

- (BOOL)saveStateToPath:(NSString *)path errorMessage:(NSString **)errorMsg {
  if (_gba == nullptr || path.length == 0) {
    if (errorMsg)
      *errorMsg = @"模拟器尚未就绪或路径无效";
    return NO;
  }
  std::string err;
  [_coreLock lock];
  bool ok = _gba->saveStateToFile([path UTF8String], &err);
  [_coreLock unlock];
  if (!ok && errorMsg) {
    *errorMsg = [NSString stringWithUTF8String:err.c_str()];
  }
  return ok ? YES : NO;
}

- (BOOL)loadStateFromPath:(NSString *)path errorMessage:(NSString **)errorMsg {
  if (_gba == nullptr || path.length == 0) {
    if (errorMsg)
      *errorMsg = @"模拟器尚未就绪或路径无效";
    return NO;
  }
  std::string err;
  [_coreLock lock];
  bool ok = _gba->loadStateFromFile([path UTF8String], &err);
  if (ok) {
    _gba->getAPU().clearBuffer();
    _gba->getBus().markAllVramDirty();
  }
  [_coreLock unlock];

  if (ok && _audioRingBuffer) {
    // 读档后无锁请求清空音频环形缓冲，防止旧时间点残音串入
    _audioRingBuffer->requestClear();
  }
  if (!ok && errorMsg) {
    *errorMsg = [NSString stringWithUTF8String:err.c_str()];
  }
  return ok ? YES : NO;
}

- (NSString *)cachedStatePathForSlot:(NSInteger)slot {
  int clamped = std::clamp(static_cast<int>(slot), 1, 5);
  std::string romPathStr;
  [_romPathLock lock];
  if (_cachedRomPath.length > 0) {
    romPathStr = [_cachedRomPath UTF8String];
  }
  [_romPathLock unlock];

  std::string suffix = ".slot" + std::to_string(clamped) + ".gbastate";
  std::string outPath;
  if (romPathStr.empty()) {
    outPath = "/tmp/gbaemu_slot" + std::to_string(clamped) + ".gbastate";
  } else {
    size_t dotPos = romPathStr.rfind('.');
    if (dotPos != std::string::npos) {
      outPath = romPathStr.substr(0, dotPos) + suffix;
    } else {
      outPath = romPathStr + suffix;
    }
  }
  return [NSString stringWithUTF8String:outPath.c_str()];
}

- (BOOL)saveStateToSlot:(NSInteger)slot errorMessage:(NSString **)errorMsg {
  if (_gba == nullptr)
    return NO;
  return [self saveStateToPath:[self cachedStatePathForSlot:slot]
                  errorMessage:errorMsg];
}

- (BOOL)loadStateFromSlot:(NSInteger)slot errorMessage:(NSString **)errorMsg {
  if (_gba == nullptr)
    return NO;
  return [self loadStateFromPath:[self cachedStatePathForSlot:slot]
                    errorMessage:errorMsg];
}

- (BOOL)hasStateInSlot:(NSInteger)slot {
  if (_gba == nullptr)
    return NO;
  return [[NSFileManager defaultManager]
      fileExistsAtPath:[self cachedStatePathForSlot:slot]];
}

- (NSString *)slotStatusTitle:(NSInteger)slot {
  if (_gba == nullptr) {
    return [NSString stringWithFormat:@"槽位 %ld  [空]", (long)slot];
  }
  NSString *nsPath = [self cachedStatePathForSlot:slot];
  NSDictionary *attrs =
      [[NSFileManager defaultManager] attributesOfItemAtPath:nsPath error:nil];
  NSDate *modDate = attrs[NSFileModificationDate];
  if (modDate) {
    NSDateFormatter *fmt = [[NSDateFormatter alloc] init];
    [fmt setDateFormat:@"HH:mm:ss"];
    return [NSString stringWithFormat:@"槽位 %ld  [已存 %@]", (long)slot,
                                      [fmt stringFromDate:modDate]];
  }
  return [NSString stringWithFormat:@"槽位 %ld  [空]", (long)slot];
}

- (void)buildPipeline {
  NSError *error = nil;

  // 使用当前可执行文件同目录下或源码目录下的 Shaders.metal
  NSString *execPath = [[NSProcessInfo processInfo] arguments][0];
  NSString *projectRoot = [[execPath stringByDeletingLastPathComponent]
      stringByDeletingLastPathComponent];
  NSString *srcDir =
      [projectRoot stringByAppendingPathComponent:@"src/platform/shaders"];
  NSString *shaderPath =
      [srcDir stringByAppendingPathComponent:@"Shaders.metal"];

  NSFileManager *fm = [NSFileManager defaultManager];
  if (![fm fileExistsAtPath:shaderPath]) {
    NSString *cwd = [fm currentDirectoryPath];
    shaderPath = [cwd
        stringByAppendingPathComponent:@"src/platform/shaders/Shaders.metal"];
  }

  NSString *shaderSource =
      [NSString stringWithContentsOfFile:shaderPath
                                encoding:NSUTF8StringEncoding
                                   error:&error];
  if (!shaderSource) {
    NSLog(@"Could not load Shaders.metal from %@: %@", shaderPath, error);
    return;
  }

  MTLCompileOptions *options = [[MTLCompileOptions alloc] init];
  options.fastMathEnabled = YES;
  id<MTLLibrary> library = [self.device newLibraryWithSource:shaderSource
                                                     options:options
                                                       error:&error];
  if (!library) {
    NSLog(@"Error compiling shaders: %@", error);
    return;
  }

  // View pipeline
  id<MTLFunction> vertexFunction =
      [library newFunctionWithName:@"vertexShader"];
  id<MTLFunction> fragmentFunction =
      [library newFunctionWithName:@"fragmentShader"];

  MTLRenderPipelineDescriptor *pipelineDescriptor =
      [[MTLRenderPipelineDescriptor alloc] init];
  pipelineDescriptor.label = @"GBA Render Pipeline";
  pipelineDescriptor.vertexFunction = vertexFunction;
  pipelineDescriptor.fragmentFunction = fragmentFunction;
  pipelineDescriptor.colorAttachments[0].pixelFormat = self.colorPixelFormat;

  _pipelineState =
      [self.device newRenderPipelineStateWithDescriptor:pipelineDescriptor
                                                  error:&error];
  if (!_pipelineState) {
    NSLog(@"Failed to create pipeline state: %@", error);
  }

  // Compute Pipeline for PPU
  id<MTLFunction> computeFunction =
      [library newFunctionWithName:@"ppg_compute_shader"];
  _computePipelineState =
      [self.device newComputePipelineStateWithFunction:computeFunction
                                                 error:&error];
  if (!_computePipelineState) {
    NSLog(@"Failed to create compute pipeline state: %@", error);
  }
}

- (void)setRenderPipelineMode:(RenderPipelineMode)mode {
  _renderMode.store(mode, std::memory_order_release);
}

- (RenderPipelineMode)renderPipelineMode {
  return static_cast<RenderPipelineMode>(
      _renderMode.load(std::memory_order_acquire));
}

- (void)setUpscaleFilterMode:(UpscaleFilterMode)filter {
  _upscaleFilterMode.store(filter, std::memory_order_release);
}

- (UpscaleFilterMode)upscaleFilterMode {
  return static_cast<UpscaleFilterMode>(
      _upscaleFilterMode.load(std::memory_order_acquire));
}

- (void)setLcdColorCorrectionEnabled:(BOOL)enabled {
  _lcdColorEnabled.store(enabled ? true : false, std::memory_order_release);
}

- (BOOL)lcdColorCorrectionEnabled {
  return _lcdColorEnabled.load(std::memory_order_acquire) ? YES : NO;
}

- (EmulatorPerfSnapshot)samplePerformanceSnapshot {
  EmulatorPerfSnapshot snap{};
  const auto now = std::chrono::steady_clock::now();
  const double dtSec = std::max(
      1e-3, std::chrono::duration<double>(now - _lastPerfSampleTime).count());
  _lastPerfSampleTime = now;

  // 基于 1.0 秒滑动时间戳窗口计算真实呈现 FPS，消除短窗口整帧量化跳变
  double slidingFps = 0.0;
  [_perfLock lock];
  while (!_presentTimestamps.empty() &&
         std::chrono::duration<double>(now - _presentTimestamps.front())
                 .count() > 1.0) {
    _presentTimestamps.pop_front();
  }
  const size_t tsCount = _presentTimestamps.size();
  if (tsCount >= 2) {
    const double spanSec = std::chrono::duration<double>(
                               _presentTimestamps.back() -
                               _presentTimestamps.front())
                               .count();
    if (spanSec >= 0.05) {
      slidingFps = static_cast<double>(tsCount - 1) / spanSec;
    }
  }
  [_perfLock unlock];

  const uint64_t coreNs =
      _coreTimeNsAccum.exchange(0, std::memory_order_relaxed);
  const uint64_t postNs =
      _postTimeNsAccum.exchange(0, std::memory_order_relaxed);
  const uint64_t emuNs =
      _emuTimeNsAccum.exchange(0, std::memory_order_relaxed);
  const uint64_t emuFrames =
      _emuFrameCountAccum.exchange(0, std::memory_order_relaxed);
  const uint64_t gpuNs =
      _gpuTimeNsAccum.exchange(0, std::memory_order_relaxed);
  const uint64_t gpuFrames =
      _gpuFrameCountAccum.exchange(0, std::memory_order_relaxed);

  const Core::Accel::PerfStats curStats = Core::Accel::getPerfStats();
  const uint64_t dAmxNs =
      (curStats.amxTimeNs >= _lastAccelStats.amxTimeNs)
          ? (curStats.amxTimeNs - _lastAccelStats.amxTimeNs)
          : 0;
  const uint64_t dNeonNs =
      (curStats.neonTimeNs >= _lastAccelStats.neonTimeNs)
          ? (curStats.neonTimeNs - _lastAccelStats.neonTimeNs)
          : 0;
  _lastAccelStats = curStats;

  const double dtNs = dtSec * 1e9;
  const uint64_t refFrames = (emuFrames > 0) ? emuFrames : gpuFrames;

  snap.fps = slidingFps;
  snap.coreFrameMs =
      (emuFrames > 0) ? (static_cast<double>(coreNs) / (emuFrames * 1e6)) : 0.0;
  snap.postFrameMs =
      (refFrames > 0) ? (static_cast<double>(postNs) / (refFrames * 1e6)) : 0.0;
  snap.emuFrameMs =
      (emuFrames > 0) ? (static_cast<double>(emuNs) / (emuFrames * 1e6)) : 0.0;
  snap.gpuFrameMs =
      (gpuFrames > 0) ? (static_cast<double>(gpuNs) / (gpuFrames * 1e6)) : 0.0;
  snap.gpuDutyPct =
      std::clamp((static_cast<double>(gpuNs) / dtNs) * 100.0, 0.0, 100.0);
  snap.amxFrameMs =
      (refFrames > 0) ? (static_cast<double>(dAmxNs) / (refFrames * 1e6)) : 0.0;
  snap.amxDutyPct =
      std::clamp((static_cast<double>(dAmxNs) / dtNs) * 100.0, 0.0, 100.0);
  snap.neonFrameMs =
      (refFrames > 0) ? (static_cast<double>(dNeonNs) / (refFrames * 1e6)) : 0.0;
  snap.neonDutyPct =
      std::clamp((static_cast<double>(dNeonNs) / dtNs) * 100.0, 0.0, 100.0);

  // 通过 Mach 内核接口采集当前进程真实 CPU 占用率与物理驻留内存 RSS
  task_t selfTask = mach_task_self();
  mach_task_basic_info_data_t taskInfo{};
  mach_msg_type_number_t taskCount = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(selfTask, MACH_TASK_BASIC_INFO,
                reinterpret_cast<task_info_t>(&taskInfo),
                &taskCount) == KERN_SUCCESS) {
    snap.memoryMB =
        static_cast<double>(taskInfo.resident_size) / (1024.0 * 1024.0);
  }

  thread_act_array_t threadList = nullptr;
  mach_msg_type_number_t threadCount = 0;
  if (task_threads(selfTask, &threadList, &threadCount) == KERN_SUCCESS) {
    double totalCpuPct = 0.0;
    for (mach_msg_type_number_t i = 0; i < threadCount; ++i) {
      thread_basic_info_data_t tInfo{};
      mach_msg_type_number_t tInfoCount = THREAD_BASIC_INFO_COUNT;
      if (thread_info(threadList[i], THREAD_BASIC_INFO,
                      reinterpret_cast<thread_info_t>(&tInfo),
                      &tInfoCount) == KERN_SUCCESS) {
        if ((tInfo.flags & TH_FLAGS_IDLE) == 0) {
          totalCpuPct +=
              (static_cast<double>(tInfo.cpu_usage) / TH_USAGE_SCALE) * 100.0;
        }
      }
      mach_port_deallocate(selfTask, threadList[i]);
    }
    vm_deallocate(selfTask, reinterpret_cast<vm_address_t>(threadList),
                  threadCount * sizeof(thread_t));
    snap.cpuProcessPct = totalCpuPct;
  }

  snap.mode = [self renderPipelineMode];
  snap.filterMode = [self upscaleFilterMode];
  snap.lcdColorEnabled = [self lcdColorCorrectionEnabled];

  if (_logPerfEnabled &&
      std::chrono::duration<double>(now - _lastPerfLogTime).count() >= 0.95) {
    _lastPerfLogTime = now;
    size_t audioFill = _audioRingBuffer ? _audioRingBuffer->size() : 0;
    std::printf("[PERF] FPS=%.1f | Core=%.2fms Post=%.2fms | CPU=%.1f%% "
                "(%.2fms) | GPU=%.1f%% (%.2fms) | AMX=%.1f%% (%.2fms) | "
                "NEON=%.1f%% | MEM=%.0fMB | AudioBuf=%zu\n",
                snap.fps, snap.coreFrameMs, snap.postFrameMs, snap.cpuProcessPct,
                snap.emuFrameMs, snap.gpuDutyPct, snap.gpuFrameMs, snap.amxDutyPct,
                snap.amxFrameMs, snap.neonDutyPct, snap.memoryMB, audioFill);
  }
  return snap;
}

- (void)startEmulationLoop {
  __weak MetalView *weakSelf = self;
  dispatch_async(_emulationQueue, ^{
    @autoreleasepool {
      while (true) {
        MetalView *strongSelf = weakSelf;
        if (!strongSelf || !strongSelf->_running.load(std::memory_order_acquire) ||
            !strongSelf->_gba)
          break;

        // VSync 驱动单帧节拍：每次仅在收到上一帧被渲染线程取走的信号后才推进下一帧
        while (strongSelf->_running.load(std::memory_order_acquire)) {
          if (dispatch_semaphore_wait(
                  strongSelf->_frameRequestSem,
                  dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) == 0) {
            break;
          }
        }
        if (!strongSelf->_running.load(std::memory_order_acquire) ||
            !strongSelf->_gba) {
          break;
        }

        // 无锁采样 SPSC 音频 RingBuffer 水位，计算 APU 动态微调比例（DRC）
        const size_t curAudioFill = strongSelf->_audioRingBuffer->size();

        // 基线 1.00456 (= 60.0 / 59.7275) 精确抵消 GBA 59.73Hz 到 60Hz VSync 差，反馈项稳定锁定水位
        constexpr double kTargetFill = 3072.0;
        constexpr size_t kMaxAudioFill = 10240;
        const double err =
            (static_cast<double>(curAudioFill) - kTargetFill) / 4096.0;
        const double rateRatio =
            std::clamp(1.00456 + err * 0.008, 0.990, 1.012);

        const RenderPipelineMode mode = static_cast<RenderPipelineMode>(
            strongSelf->_renderMode.load(std::memory_order_acquire));
        const UpscaleFilterMode filterMode = static_cast<UpscaleFilterMode>(
            strongSelf->_upscaleFilterMode.load(std::memory_order_acquire));
        const bool lcdOn =
            strongSelf->_lcdColorEnabled.load(std::memory_order_acquire);
        const bool useHybridSoftware = (mode != RenderPipelineModeMetalGPU);

        const auto emuT0 = std::chrono::steady_clock::now();
        uint64_t coreNs = 0;
        uint64_t postNs = 0;
        NSUInteger writeSlot = 0;

        if (useHybridSoftware) {
          // 通过信号量等待未在 GPU 渲染中且非当前展示/待呈现的 UMA 共享槽位
          bool foundFree = false;
          for (int attempt = 0; attempt < 8 && !foundFree; ++attempt) {
            [strongSelf->_displayLock lock];
            const NSUInteger readySlot = strongSelf->_readyUpscaledSlot;
            const NSUInteger presentedSlot = strongSelf->_presentedUpscaledSlot;
            for (NSUInteger s = 0; s < 3; ++s) {
              if (s != readySlot && s != presentedSlot &&
                  strongSelf->_upscaledInFlightCount[s].load(
                      std::memory_order_acquire) == 0) {
                writeSlot = s;
                foundFree = true;
                break;
              }
            }
            [strongSelf->_displayLock unlock];
            if (!foundFree &&
                strongSelf->_running.load(std::memory_order_acquire)) {
              dispatch_semaphore_wait(
                  strongSelf->_freeUpscaledSem,
                  dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC));
            }
          }
          if (!foundFree) {
            [strongSelf->_displayLock lock];
            for (NSUInteger s = 0; s < 3; ++s) {
              if (s != strongSelf->_presentedUpscaledSlot) {
                writeSlot = s;
                break;
              }
            }
            [strongSelf->_displayLock unlock];
          }
        } else {
          // MetalGPU 模式同样在仿真线程挑选空闲快照槽位，渲染线程零等待直用
          bool foundFree = false;
          for (int attempt = 0; attempt < 8 && !foundFree; ++attempt) {
            [strongSelf->_displayLock lock];
            const NSUInteger readyGpu = strongSelf->_readyGpuSlot;
            const bool readyGpuPending =
                strongSelf->_newFrameReady && !strongSelf->_readyFrameIsUpscaled;
            for (NSUInteger s = 0; s < 3; ++s) {
              if (!(readyGpuPending && s == readyGpu) &&
                  !strongSelf->_gpuSnapInFlight[s].load(
                      std::memory_order_acquire)) {
                writeSlot = s;
                foundFree = true;
                break;
              }
            }
            [strongSelf->_displayLock unlock];
            if (!foundFree &&
                strongSelf->_running.load(std::memory_order_acquire)) {
              dispatch_semaphore_wait(
                  strongSelf->_freeGpuSnapSem,
                  dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC));
            }
          }
          if (!foundFree) {
            [strongSelf->_displayLock lock];
            for (NSUInteger s = 0; s < 3; ++s) {
              if (!strongSelf->_gpuSnapInFlight[s].load(
                      std::memory_order_acquire)) {
                writeSlot = s;
                break;
              }
            }
            [strongSelf->_displayLock unlock];
          }
        }

        // 只在仿真与快照输出期间持锁，之后立即释放让渲染线程零锁读取共享状态
        [strongSelf->_coreLock lock];
        uint16_t currentKeys =
            strongSelf->_keyState.load(std::memory_order_acquire);
        strongSelf->_gba->getBus().setKeyInput(currentKeys);
        strongSelf->_gba->getAPU().setDynamicRateRatio(rateRatio);

        if (useHybridSoftware) {
          Core::Accel::Backend targetBackend = Core::Accel::Backend::Auto;
          if (mode == RenderPipelineModeAccelerate)
            targetBackend = Core::Accel::Backend::Accelerate;
          else if (mode == RenderPipelineModeAMXDirect)
            targetBackend = Core::Accel::Backend::AMXDirect;
          else if (mode == RenderPipelineModeNEON)
            targetBackend = Core::Accel::Backend::NEON;
          Core::Accel::setActiveBackend(targetBackend);

          Core::PPU::UpscaleFilter ppuFilter =
              Core::PPU::UpscaleFilter::PixelSharp;
          if (filterMode == UpscaleFilterModeLCDGrid)
            ppuFilter = Core::PPU::UpscaleFilter::LCDGrid;
          else if (filterMode == UpscaleFilterModeLanczos3)
            ppuFilter = Core::PPU::UpscaleFilter::Lanczos3;

          const auto coreT0 = std::chrono::steady_clock::now();
          strongSelf->_gba->stepFrame(strongSelf->_softNativeBuf.data(),
                                      240 * 4);
          const auto coreT1 = std::chrono::steady_clock::now();
          coreNs = static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(coreT1 -
                                                                   coreT0)
                  .count());

          uint32_t *umaDstPtr = static_cast<uint32_t *>(
              strongSelf->_upscaledBuffers[writeSlot].contents);
          const auto postT0 = std::chrono::steady_clock::now();
          strongSelf->_gba->getPPU().postProcessAndUpscale(
              strongSelf->_softNativeBuf.data(), 240, umaDstPtr, 720, 480,
              strongSelf->_upscaledPixelStride, lcdOn, ppuFilter);
          const auto postT1 = std::chrono::steady_clock::now();
          postNs = static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(postT1 -
                                                                   postT0)
                  .count());
        } else {
          // Metal GPU 模式下仅 APU 走 NEON，AMX 保持真实空闲；仿真后立即在同线程完成增量快照同步
          Core::Accel::setActiveBackend(Core::Accel::Backend::NEON);
          const auto coreT0 = std::chrono::steady_clock::now();
          strongSelf->_gba->stepFrame(nullptr, 1024);
          const auto coreT1 = std::chrono::steady_clock::now();
          coreNs = static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(coreT1 -
                                                                   coreT0)
                  .count());

          const auto snapT0 = std::chrono::steady_clock::now();
          auto &bus = strongSelf->_gba->getBus();
          auto &ppu = strongSelf->_gba->getPPU();
          ppu.updateOamRowTable();

          // 将本帧被修改的 4KB VRAM 页掩码合并到全部 3 个缓冲槽位，然后仅对 writeSlot 做增量页拷贝
          const uint32_t frameDirtyMask = bus.consumeVramDirtyPages();
          for (int s = 0; s < 3; ++s) {
            strongSelf->_vramSlotDirtyMask[s] |= frameDirtyMask;
          }
          const uint32_t slotMask = strongSelf->_vramSlotDirtyMask[writeSlot];
          if (slotMask != 0u) {
            const uint8_t *vramSrc = bus.getVRAMPointer();
            uint8_t *vramDst = static_cast<uint8_t *>(
                strongSelf->_vramBuffers[writeSlot].contents);
            if (slotMask == 0x00FFFFFFu) {
              std::memcpy(vramDst, vramSrc, 96u * 1024u);
            } else {
              uint32_t rem = slotMask;
              while (rem != 0u) {
                const int page = __builtin_ctz(rem);
                rem &= (rem - 1u);
                const size_t offset = static_cast<size_t>(page) * 4096u;
                std::memcpy(vramDst + offset, vramSrc + offset, 4096u);
              }
            }
            strongSelf->_vramSlotDirtyMask[writeSlot] = 0u;
          }

          std::memcpy(strongSelf->_palBuffers[writeSlot].contents,
                      bus.getPalettePointer(), 1024u);
          std::memcpy(strongSelf->_oamBuffers[writeSlot].contents,
                      bus.getOAMPointer(), 1024u);
          std::memcpy(strongSelf->_scanlineBuffers[writeSlot].contents,
                      ppu.getScanlineStatesPointer(),
                      160u * sizeof(Core::PPU::ScanlineState));
          std::memcpy(strongSelf->_oamRowBuffers[writeSlot].contents,
                      ppu.getOamRowTablePointer(),
                      160u * sizeof(Core::PPU::LineOamList));
          const auto snapT1 = std::chrono::steady_clock::now();
          postNs = static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(snapT1 -
                                                                   snapT0)
                  .count());
        }

        // 快速拷贝 audio 数据出来，然后立刻释放 coreLock
        auto &audioOut = strongSelf->_gba->getAPU().getBuffer();
        strongSelf->_audioCopyBuffer.assign(audioOut.begin(), audioOut.end());
        strongSelf->_gba->getAPU().clearBuffer();
        [strongSelf->_coreLock unlock];

        const auto emuT1 = std::chrono::steady_clock::now();
        const uint64_t emuNs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(emuT1 - emuT0)
                .count());
        strongSelf->_coreTimeNsAccum.fetch_add(coreNs,
                                               std::memory_order_relaxed);
        strongSelf->_postTimeNsAccum.fetch_add(postNs,
                                               std::memory_order_relaxed);
        strongSelf->_emuTimeNsAccum.fetch_add(emuNs,
                                              std::memory_order_relaxed);
        strongSelf->_emuFrameCountAccum.fetch_add(1, std::memory_order_relaxed);

        // 完全无锁写入 SPSC 音频 RingBuffer，解除 43Hz 音频回调函数对 60FPS 主循环的限速阻塞
        if (!strongSelf->_audioCopyBuffer.empty()) {
          if (strongSelf->_audioRingBuffer->size() <= kMaxAudioFill) {
            strongSelf->_audioRingBuffer->push(
                strongSelf->_audioCopyBuffer.data(),
                strongSelf->_audioCopyBuffer.size());
          }
        }

        // 切换待显示槽位并通知渲染线程
        [strongSelf->_displayLock lock];
        if (useHybridSoftware) {
          strongSelf->_readyUpscaledSlot = writeSlot;
          strongSelf->_readyFrameIsUpscaled = true;
        } else {
          strongSelf->_readyGpuSlot = writeSlot;
          strongSelf->_readyFrameIsUpscaled = false;
        }
        strongSelf->_newFrameReady = true;
        strongSelf->_hasEverProducedFrame.store(true, std::memory_order_release);
        [strongSelf->_displayLock unlock];
      }
    }
  });
}

// Logic is now in background thread
- (void)updateGameLogic {
  static int scrollX = 0;
  static int scrollY = 0;
  static int scrollFrame = 0;
  scrollFrame++;
  if (scrollFrame % 2 == 0) { // Every 2 frames
    scrollX = (scrollX + 1) & 0x1FF;
    scrollY = (scrollY + 1) & 0x1FF;
    [_coreLock lock];
    if (_gba && !_tearingDown) {
      _gba->getBus().write16(0x04000000 + 0x10, scrollX);
      _gba->getBus().write16(0x04000000 + 0x12, scrollY);
    }
    [_coreLock unlock];
  }
}

- (void)drawInMTKView:(MTKView *)view {
  if (!_displayTexture || !_upscaledTextures[0] || !_upscaledTextures[1] ||
      !_upscaledTextures[2] || !_computePipelineState || !_vramBuffers[0] ||
      !_vramBuffers[1] || !_vramBuffers[2])
    return;

  bool consumedNewFrame = false;
  bool useUpscaled = false;
  NSUInteger upscaledSlotToPresent = 0;
  NSUInteger vramIndex = 0;
  [self->_displayLock lock];
  if (self->_newFrameReady) {
    consumedNewFrame = true;
    useUpscaled = self->_readyFrameIsUpscaled;
    self->_newFrameReady = false;
    if (useUpscaled) {
      upscaledSlotToPresent = self->_readyUpscaledSlot;
      self->_presentedUpscaledSlot = upscaledSlotToPresent;
      _upscaledInFlightCount[upscaledSlotToPresent].fetch_add(
          1, std::memory_order_acquire);
    } else {
      vramIndex = self->_readyGpuSlot;
      _gpuSnapInFlight[vramIndex].store(true, std::memory_order_release);
    }
  } else {
    useUpscaled = self->_readyFrameIsUpscaled;
    upscaledSlotToPresent = self->_presentedUpscaledSlot;
    if (useUpscaled) {
      _upscaledInFlightCount[upscaledSlotToPresent].fetch_add(
          1, std::memory_order_acquire);
    }
  }
  [self->_displayLock unlock];

  if (!consumedNewFrame && !_hasEverProducedFrame.load(std::memory_order_acquire))
    return; // 首帧尚未生成前暂不绘制

  const bool needComputeThisFrame = (consumedNewFrame && !useUpscaled);

  // UMA 零拷贝混合模式下已完成呈现槽位认领，唤醒后台仿真下一帧与可能等待空闲超分槽位的等待者
  if (useUpscaled && consumedNewFrame) {
    dispatch_semaphore_signal(_frameRequestSem);
    dispatch_semaphore_signal(_freeUpscaledSem);
  }

  id<MTLCommandBuffer> commandBuffer = [_commandQueue commandBuffer];
  if (!commandBuffer) {
    if (useUpscaled) {
      if (_upscaledInFlightCount[upscaledSlotToPresent].fetch_sub(
              1, std::memory_order_release) == 1) {
        dispatch_semaphore_signal(_freeUpscaledSem);
      }
    }
    if (needComputeThisFrame) {
      _gpuSnapInFlight[vramIndex].store(false, std::memory_order_release);
      dispatch_semaphore_signal(_freeGpuSnapSem);
      dispatch_semaphore_signal(_frameRequestSem);
    }
    return;
  }
  const bool trackUpscaledSlot = useUpscaled;
  const NSUInteger capturedUpscaledSlot = upscaledSlotToPresent;
  [commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> completedBuffer) {
    // 累加 Metal 硬件真实 GPU 渲染耗时（秒 -> 纳秒）
    CFTimeInterval gpuStart = completedBuffer.GPUStartTime;
    CFTimeInterval gpuEnd = completedBuffer.GPUEndTime;
    if (gpuEnd > gpuStart && (gpuEnd - gpuStart) < 1.0) {
      uint64_t gpuNs = static_cast<uint64_t>((gpuEnd - gpuStart) * 1e9);
      self->_gpuTimeNsAccum.fetch_add(gpuNs, std::memory_order_relaxed);
      self->_gpuFrameCountAccum.fetch_add(1, std::memory_order_relaxed);
    }
    if (trackUpscaledSlot) {
      if (self->_upscaledInFlightCount[capturedUpscaledSlot].fetch_sub(
              1, std::memory_order_release) == 1) {
        dispatch_semaphore_signal(self->_freeUpscaledSem);
      }
    }
    if (needComputeThisFrame) {
      self->_gpuSnapInFlight[vramIndex].store(false,
                                              std::memory_order_release);
      dispatch_semaphore_signal(self->_freeGpuSnapSem);
    }
  }];
  commandBuffer.label = @"GBA Render Command";

  if (needComputeThisFrame) {
    // Metal GPU PPU Compute Shader 路径（直接绑定仿真线程已完成同步的三重共享快照，零锁零 memcpy）
    id<MTLComputeCommandEncoder> computeEncoder =
        [commandBuffer computeCommandEncoder];
    [computeEncoder setComputePipelineState:_computePipelineState];
    [computeEncoder setTexture:_displayTexture atIndex:0];

    [computeEncoder setBuffer:_vramBuffers[vramIndex] offset:0 atIndex:0];
    [computeEncoder setBuffer:_palBuffers[vramIndex] offset:0 atIndex:1];
    [computeEncoder setBuffer:_oamBuffers[vramIndex] offset:0 atIndex:2];
    [computeEncoder setBuffer:_scanlineBuffers[vramIndex] offset:0 atIndex:3];
    [computeEncoder setBuffer:_oamRowBuffers[vramIndex] offset:0 atIndex:4];

    MTLSize threadsPerGrid = MTLSizeMake(240, 160, 1);
    MTLSize threadsPerThreadgroup = MTLSizeMake(16, 16, 1);
    [computeEncoder dispatchThreads:threadsPerGrid
              threadsPerThreadgroup:threadsPerThreadgroup];
    [computeEncoder endEncoding];

    // GPU 已编码使用本帧快照（由 _gpuSnapInFlight 保护至执行结束），立即放行仿真下一帧
    dispatch_semaphore_signal(_frameRequestSem);
  }

  // 上屏呈现通道（黑色清屏 + 严格 3:2 居中视口；UMA 模式关闭 CAS 与 Shader LCD，MetalGPU 模式按需开启）
  MTLRenderPassDescriptor *renderPassDescriptor =
      view.currentRenderPassDescriptor;
  if (renderPassDescriptor != nil) {
    renderPassDescriptor.colorAttachments[0].loadAction = MTLLoadActionClear;
    renderPassDescriptor.colorAttachments[0].clearColor =
        MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLRenderCommandEncoder> renderEncoder =
        [commandBuffer renderCommandEncoderWithDescriptor:renderPassDescriptor];
    renderEncoder.label = @"Screen Rectangle Pass";

    const double drawW = static_cast<double>(self.drawableSize.width);
    const double drawH = static_cast<double>(self.drawableSize.height);
    double vpX = 0.0, vpY = 0.0, vpW = drawW, vpH = drawH;
    if (drawW > 0.0 && drawH > 0.0) {
      constexpr double kTargetAspect = 240.0 / 160.0;
      const double curAspect = drawW / drawH;
      if (curAspect > kTargetAspect) {
        vpW = drawH * kTargetAspect;
        vpX = (drawW - vpW) * 0.5;
      } else if (curAspect < kTargetAspect) {
        vpH = drawW / kTargetAspect;
        vpY = (drawH - vpH) * 0.5;
      }
    }
    [renderEncoder
        setViewport:(MTLViewport){vpX, vpY, vpW, vpH, 0.0, 1.0}];

    [renderEncoder setRenderPipelineState:_pipelineState];
    [renderEncoder setVertexBuffer:_vertexBuffer offset:0 atIndex:0];
    [renderEncoder
        setFragmentTexture:(useUpscaled ? _upscaledTextures[upscaledSlotToPresent]
                                        : _displayTexture)
                   atIndex:0];
    FragmentParams fragParams{};
    fragParams.casScale = useUpscaled ? 16u : 0u;
    fragParams.lcdColorEnabled =
        (!useUpscaled && _lcdColorEnabled.load(std::memory_order_acquire))
            ? 1u
            : 0u;
    [renderEncoder setFragmentBytes:&fragParams
                             length:sizeof(fragParams)
                            atIndex:1];

    [renderEncoder drawPrimitives:MTLPrimitiveTypeTriangle
                      vertexStart:0
                      vertexCount:6];

    [renderEncoder endEncoding];
    [commandBuffer presentDrawable:view.currentDrawable];
    if (consumedNewFrame) {
      const auto nowTs = std::chrono::steady_clock::now();
      [_perfLock lock];
      _presentTimestamps.push_back(nowTs);
      while (!_presentTimestamps.empty() &&
             std::chrono::duration<double>(nowTs - _presentTimestamps.front())
                     .count() > 1.2) {
        _presentTimestamps.pop_front();
      }
      [_perfLock unlock];
    }
  }
  [commandBuffer commit];
}

- (void)mtkView:(MTKView *)view drawableSizeWillChange:(CGSize)size {
  // Handle resize
}

- (BOOL)acceptsFirstResponder {
  return YES;
}

- (BOOL)becomeFirstResponder {
  return YES;
}

- (BOOL)resignFirstResponder {
  _keyState.store(0x03FFu, std::memory_order_release);
  return YES;
}

- (void)mouseDown:(NSEvent *)event {
  (void)event;
  [self.window makeFirstResponder:self];
}

- (void)keyDown:(NSEvent *)event {
  [self handleKeyEvent:event pressed:YES];
}

- (void)keyUp:(NSEvent *)event {
  [self handleKeyEvent:event pressed:NO];
}

- (void)handleKeyEvent:(NSEvent *)event pressed:(BOOL)pressed {
  uint16_t mask = 0;
  switch (event.keyCode) {
  case 0x06:
    mask = Core::IO::KEY_A;
    break; // Z -> A
  case 0x07:
    mask = Core::IO::KEY_B;
    break; // X -> B
  case 0x7B:
    mask = Core::IO::KEY_LEFT;
    break; // Left Arrow
  case 0x7C:
    mask = Core::IO::KEY_RIGHT;
    break; // Right Arrow
  case 0x7D:
    mask = Core::IO::KEY_DOWN;
    break; // Down Arrow
  case 0x7E:
    mask = Core::IO::KEY_UP;
    break; // Up Arrow
  case 0x24:
  case 0x4C:
    mask = Core::IO::KEY_START;
    break; // Return / Keypad Enter -> Start
  case 0x33:
    mask = Core::IO::KEY_SELECT;
    break; // Backspace -> Select
  case 0x00:
    mask = Core::IO::KEY_L;
    break; // A -> L
  case 0x01:
    mask = Core::IO::KEY_R;
    break; // S -> R
  default:
    return;
  }

  // 直接原子更新按键状态，避免向被仿真死循环占用的串行队列异步派发导致永久饥饿
  if (pressed) {
    uint16_t inv = static_cast<uint16_t>(~mask);
    _keyState.fetch_and(inv, std::memory_order_release);
  } else {
    _keyState.fetch_or(mask, std::memory_order_release);
  }
}

@end
