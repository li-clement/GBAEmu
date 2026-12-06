#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "../core/APU.h"
#include "../core/Accel/AccelBackend.h"
#include "../core/Bus.h"
#include "../core/GBA.h"
#include "../core/IORegisters.h"
#include "../core/PPU.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

using namespace Core;

namespace {

double elapsedMs(std::chrono::steady_clock::time_point t0,
                 std::chrono::steady_clock::time_point t1) {
  return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

void writeU32(std::vector<uint8_t> &buf, size_t offset, uint32_t val) {
  buf[offset + 0] = static_cast<uint8_t>(val & 0xFFu);
  buf[offset + 1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
  buf[offset + 2] = static_cast<uint8_t>((val >> 16) & 0xFFu);
  buf[offset + 3] = static_cast<uint8_t>((val >> 24) & 0xFFu);
}

volatile uint64_t gReportSink = 0;

// 构建综合测试场景的 ROM 与 32 精灵/多层混合/窗口显存环境
std::vector<uint8_t> createWorkloadROM() {
  std::vector<uint8_t> rom(64 * 1024, 0);
  // ARM 循环执行 ALU + IWRAM 读写 + Jump
  writeU32(rom, 0x00, 0xE3A00403u); // MOV R0, #0x03000000
  writeU32(rom, 0x04, 0xE3A01001u); // MOV R1, #1
  writeU32(rom, 0x08, 0xE3A02000u); // MOV R2, #0
  writeU32(rom, 0x0C, 0xE0822001u); // ADD R2, R2, R1
  writeU32(rom, 0x10, 0xE2222055u); // EOR R2, R2, #0x55
  writeU32(rom, 0x14, 0xE5802000u); // STR R2, [R0]
  writeU32(rom, 0x18, 0xE5903000u); // LDR R3, [R0]
  writeU32(rom, 0x1C, 0xE2811001u); // ADD R1, R1, #1
  writeU32(rom, 0x20, 0xEAFFFFF9u); // B 0x0800000C
  return rom;
}

void populateRichPPUAndAPU(GBA &gba) {
  auto &bus = gba.getBus();
  // 配置调色板
  for (int i = 0; i < 256; ++i) {
    uint16_t bgCol = static_cast<uint16_t>(((i * 3) & 0x1F) |
                                           (((i * 5) & 0x1F) << 5) |
                                           (((i * 7) & 0x1F) << 10));
    uint16_t objCol = static_cast<uint16_t>(bgCol ^ 0x3DEFu);
    bus.write16(0x05000000 + i * 2, bgCol);
    bus.write16(0x05000200 + i * 2, objCol);
  }
  // 写入 Tile 与 Tilemap（BG0 + BG1）
  for (uint32_t off = 0; off < 0x18000; off += 4) {
    bus.write32(0x06000000 + off, 0x21436587u + off);
  }
  for (int sbb = 24; sbb < 26; ++sbb) {
    for (int i = 0; i < 1024; ++i) {
      bus.write16(0x06000000 + sbb * 2048 + i * 2,
                  static_cast<uint16_t>((i & 0x1F) + 1));
    }
  }
  // Mode 0 + BG0/BG1 + OBJ + WIN0 + 1D
  bus.write16(0x04000000, 0x3340u);
  bus.write16(0x04000008, (24 << 8) | 1);
  bus.write16(0x0400000A, (25 << 8) | 2);
  bus.write16(0x04000040, 0x10D0u); // WIN0H [16, 208)
  bus.write16(0x04000044, 0x0898u); // WIN0V [8, 152)
  bus.write16(0x04000048, 0x003Fu); // WININ all + color effect
  bus.write16(0x0400004A, 0x001Fu); // WINOUT no color effect
  bus.write16(0x04000050, 0x0351u); // BLDCNT: BG0+OBJ vs BG0+BG1 Alpha
  bus.write16(0x04000052, 0x060Au); // EVA=10, EVB=6

  // 配置 32 个活跃 16x16 精灵（含半透明精灵）与 96 个隐藏精灵
  for (int s = 0; s < 128; ++s) {
    if (s < 32) {
      uint16_t gfx = (s % 4 == 0) ? (1u << 10) : 0u;
      uint16_t attr0 = static_cast<uint16_t>(((s * 4) & 0xFFu) | gfx);
      uint16_t attr1 = static_cast<uint16_t>(((s * 6) % 210) | (1u << 14));
      uint16_t attr2 = static_cast<uint16_t>(((s + 1) & 0x1Fu) | ((s & 1) << 10));
      bus.write16(0x07000000 + s * 8 + 0, attr0);
      bus.write16(0x07000000 + s * 8 + 2, attr1);
      bus.write16(0x07000000 + s * 8 + 4, attr2);
    } else {
      bus.write16(0x07000000 + s * 8 + 0, 0x0200u);
    }
  }

  // 启动 PSG Square 1 + DirectSound + Timer0
  bus.write16(0x04000084, 0x0080u);
  bus.write16(0x04000082, 0x0B0Eu);
  bus.write16(0x04000062, 0xF080u);
  bus.write16(0x04000064, 0x8400u);
  bus.write16(0x04000100, 0xFC00u);
  bus.write16(0x04000102, 0x0080u);
}

void runPart1CoreBench() {
  std::printf("\n=============================================================="
              "========\n");
  std::printf("[Part 1] 核心演进微基准 (Baseline 优化档案记录 vs 当前阶段 4 实测)\n");
  std::printf("=============================================================="
              "========\n");

  // 1. CPU 密集 (60 ARM 帧)
  auto rom = createWorkloadROM();
  GBA gbaCpu;
  gbaCpu.loadROM(rom);
  gbaCpu.reset();
  for (int i = 0; i < 4; ++i) {
    gbaCpu.stepFrame(nullptr, 0);
    gbaCpu.getAPU().clearBuffer();
  }
  auto t0 = std::chrono::steady_clock::now();
  for (int f = 0; f < 120; ++f) {
    gbaCpu.stepFrame(nullptr, 0);
    gbaCpu.getAPU().clearBuffer();
  }
  auto t1 = std::chrono::steady_clock::now();
  double cpuMs = elapsedMs(t0, t1);
  double cpuFps = 120.0 / (cpuMs / 1000.0);
  gReportSink += gbaCpu.getCPU().getRegister(2);

  // 2. DMA3 32MB
  auto &bus = gbaCpu.getBus();
  for (int i = 0; i < 10; ++i) {
    bus.write32(0x040000D4, 0x08001000);
    bus.write32(0x040000D8, 0x06000000);
    bus.write16(0x040000DC, 4096);
    bus.write16(0x040000DE, 0x8400);
    gbaCpu.step();
  }
  auto d0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 2000; ++i) {
    bus.write32(0x040000D4, 0x08001000);
    bus.write32(0x040000D8, 0x06000000);
    bus.write16(0x040000DC, 4096);
    bus.write16(0x040000DE, 0x8400);
    gbaCpu.step();
  }
  auto d1 = std::chrono::steady_clock::now();
  double dmaMs = elapsedMs(d0, d1);
  double dmaGbps =
      ((2000.0 * 4096.0 * 4.0) / (1024.0 * 1024.0 * 1024.0)) / (dmaMs / 1000.0);

  std::printf("  %-26s | %-18s | %-20s\n", "项目", "历史 Baseline 参考",
              "阶段 4 实测表现");
  std::printf("  ---------------------------+--------------------+------------"
              "----------\n");
  std::printf("  %-26s | %-18s | %6.2f ms (%6.1f FPS)\n", "ARM CPU 密集 (120帧)",
              "~1000 ms (~120 FPS)", cpuMs, cpuFps);
  std::printf("  %-26s | %-18s | %6.2f ms (%6.2f GB/s)\n",
              "DMA3 块传输 (32 MB)", "~25.4 ms (~1.23 GB/s)", dmaMs, dmaGbps);
}

void runPart2AllBackendsEndToEnd() {
  std::printf("\n=============================================================="
              "========\n");
  std::printf("[Part 2] 5 后端端到端完整帧管线对比 (CPU + OAM行裁剪/混合 PPU + "
              "LCD 3x3 + 3x超分 + 64-tap FIR, 120 帧)\n");
  std::printf("=============================================================="
              "========\n");

  using namespace Core::Accel;
  auto rom = createWorkloadROM();
  GBA gba;
  gba.loadROM(rom);
  gba.reset();
  populateRichPPUAndAPU(gba);

  std::vector<uint32_t> nativeBuf(240u * 160u, 0);
  void *alignedOut = nullptr;
  posix_memalign(&alignedOut, 128, 720u * 480u * sizeof(uint32_t));
  uint32_t *upscaledBuf = static_cast<uint32_t *>(alignedOut);

  const Backend list[] = {Backend::Scalar, Backend::NEON, Backend::Accelerate,
                          Backend::AMXDirect, Backend::Auto};

  double scalarTotalMs = 0.0;
  std::printf("  %-14s | %-10s | %-10s | %-10s | %-9s | %-8s\n", "后端",
              "Core (ms)", "Post (ms)", "Total (ms)", "等效 FPS", "vs Scalar");
  std::printf("  ---------------+------------+------------+------------+-----"
              "------+---------\n");

  constexpr int kFrames = 120;
  for (Backend b : list) {
    if (!isBackendAvailable(b))
      continue;
    setActiveBackend(b);

    // 预热
    for (int w = 0; w < 5; ++w) {
      gba.getBus().write32(0x040000A0, 0x11223344u);
      gba.stepFrame(nativeBuf.data(), 240 * 4);
      gba.getAPU().clearBuffer();
      gba.getPPU().postProcessAndUpscale(nativeBuf.data(), 240, upscaledBuf,
                                         720, 480, 720, true,
                                         PPU::UpscaleFilter::PixelSharp);
    }

    double coreMs = 0.0;
    double postMs = 0.0;
    for (int f = 0; f < kFrames; ++f) {
      for (int w = 0; w < 4; ++w)
        gba.getBus().write32(0x040000A0, 0x10203040u + static_cast<uint32_t>(f));

      auto c0 = std::chrono::steady_clock::now();
      gba.stepFrame(nativeBuf.data(), 240 * 4);
      gReportSink += gba.getAPU().getBuffer().size();
      gba.getAPU().clearBuffer();
      auto c1 = std::chrono::steady_clock::now();

      gba.getPPU().postProcessAndUpscale(nativeBuf.data(), 240, upscaledBuf,
                                         720, 480, 720, true,
                                         PPU::UpscaleFilter::PixelSharp);
      auto c2 = std::chrono::steady_clock::now();

      coreMs += elapsedMs(c0, c1);
      postMs += elapsedMs(c1, c2);
    }
    double totalMs = coreMs + postMs;
    if (b == Backend::Scalar)
      scalarTotalMs = totalMs;
    double fps = static_cast<double>(kFrames) / (totalMs / 1000.0);
    std::printf("  %-14s | %10.2f | %10.2f | %10.2f | %9.1f | %6.2fx\n",
                backendName(b), coreMs, postMs, totalMs, fps,
                scalarTotalMs / totalMs);
    gReportSink += upscaledBuf[0] ^ upscaledBuf[720 * 240];
  }

  std::free(alignedOut);
  setActiveBackend(getDefaultBackend());
}

void runPart3And4MetalGPUAndUMAZeroCopy() {
  id<MTLDevice> device = MTLCreateSystemDefaultDevice();
  if (!device) {
    std::printf("\n[Part 3/4] 未检测到 Metal 设备，跳过 GPU/UMA 实测。\n");
    return;
  }

  NSString *shaderPath = @"src/platform/shaders/Shaders.metal";
  NSError *err = nil;
  NSString *shaderSrc = [NSString stringWithContentsOfFile:shaderPath
                                                  encoding:NSUTF8StringEncoding
                                                     error:&err];
  if (!shaderSrc) {
    std::printf("\n[Part 3/4] 无法读取 %s: %s\n", [shaderPath UTF8String],
                [[err localizedDescription] UTF8String]);
    return;
  }

  MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
  id<MTLLibrary> lib = [device newLibraryWithSource:shaderSrc
                                            options:opts
                                              error:&err];
  id<MTLFunction> fn = [lib newFunctionWithName:@"ppg_compute_shader"];
  id<MTLComputePipelineState> cps =
      [device newComputePipelineStateWithFunction:fn error:&err];
  id<MTLCommandQueue> queue = [device newCommandQueue];
  if (!cps || !queue) {
    std::printf("\n[Part 3/4] Metal Compute 管线创建失败: %s\n",
                [[err localizedDescription] UTF8String]);
    return;
  }

  // --- Part 3: Metal GPU PPU 一致性与性能测试 ---
  std::printf("\n=============================================================="
              "========\n");
  std::printf("[Part 3] Metal GPU Compute PPU (OAM 行裁剪 + HBlank 逐行 + "
              "双层混合) 验证与性能\n");
  std::printf("=============================================================="
              "========\n");

  auto bus = std::make_shared<Bus>();
  PPU ppu(bus);

  // 初始化完整混合/窗口/HBlank 滚动/32精灵场景
  bus->write16(0x05000000, 0x0000u);
  bus->write16(0x05000002, 0x7C00u);
  bus->write16(0x05000004, 0x03E0u);
  for (int i = 1; i < 16; ++i) {
    bus->write16(0x05000200 + i * 2,
                 static_cast<uint16_t>((i * 2) | ((i * 3) << 5) | ((31 - i) << 10)));
  }
  for (int r = 0; r < 8; ++r) {
    bus->write32(0x06000020 + r * 4, 0x11111111u);
    bus->write32(0x06000040 + r * 4, 0x22222222u);
    bus->write32(0x06010020 + r * 4, 0x12345678u);
    bus->write32(0x06010040 + r * 4, 0x87654321u);
  }
  for (int i = 0; i < 32 * 32; ++i) {
    bus->write16(0x06000000 + 16 * 2048 + i * 2, (i & 1) ? 1u : 0u);
    bus->write16(0x06000000 + 17 * 2048 + i * 2, 2u);
  }
  bus->write16(0x04000000, 0x3340u); // Mode 0 + BG0 + BG1 + OBJ + WIN0 + 1D
  bus->write16(0x04000008, (16 << 8) | 1);
  bus->write16(0x0400000A, (17 << 8) | 2);
  bus->write16(0x04000040, 0x14DCu); // WIN0H [20, 220)
  bus->write16(0x04000044, 0x0A96u); // WIN0V [10, 150)
  bus->write16(0x04000048, 0x003Fu);
  bus->write16(0x0400004A, 0x001Fu);
  bus->write16(0x04000050, 0x0351u); // Alpha blend
  bus->write16(0x04000052, 0x060Au);

  for (int i = 0; i < 128; ++i) {
    if (i < 32) {
      uint16_t gfx = (i % 5 == 0) ? (1u << 10) : 0u;
      bus->write16(0x07000000 + i * 8 + 0,
                   static_cast<uint16_t>(((i * 4) & 0xFFu) | gfx));
      bus->write16(0x07000000 + i * 8 + 2,
                   static_cast<uint16_t>(((i * 6) % 210) | (1u << 14)));
      bus->write16(0x07000000 + i * 8 + 4,
                   static_cast<uint16_t>((i & 1) + 1));
    } else {
      bus->write16(0x07000000 + i * 8 + 0, 0x0200u);
    }
  }

  // 逐行模拟 HBlank 波浪滚动特效，同步采集 ScanlineState 与渲染软件参照帧
  std::vector<uint32_t> softRef(240u * 160u, 0);
  for (int y = 0; y < 160; ++y) {
    uint16_t wave = static_cast<uint16_t>(y & 0xFFu);
    bus->writeIO16Direct(IO::BG0HOFS, wave);
    ppu.captureScanlineState(y);
    ppu.renderScanline(y, softRef.data() + static_cast<size_t>(y) * 240u);
  }
  ppu.updateOamRowTable();

  const PPU::LineOamList *rows = ppu.getOamRowTablePointer();
  double avgOamChecks = 0.0;
  for (int y = 0; y < 160; ++y)
    avgOamChecks += rows[y].count;
  avgOamChecks /= 160.0;

  id<MTLBuffer> vramBuf =
      [device newBufferWithBytes:bus->getVRAMPointer()
                          length:96 * 1024
                         options:MTLResourceStorageModeShared];
  id<MTLBuffer> palBuf =
      [device newBufferWithBytes:bus->getPalettePointer()
                          length:1024
                         options:MTLResourceStorageModeShared];
  id<MTLBuffer> oamBuf =
      [device newBufferWithBytes:bus->getOAMPointer()
                          length:1024
                         options:MTLResourceStorageModeShared];
  id<MTLBuffer> scanBuf =
      [device newBufferWithBytes:ppu.getScanlineStatesPointer()
                          length:160u * sizeof(PPU::ScanlineState)
                         options:MTLResourceStorageModeShared];
  id<MTLBuffer> rowBuf =
      [device newBufferWithBytes:ppu.getOamRowTablePointer()
                          length:160u * sizeof(PPU::LineOamList)
                         options:MTLResourceStorageModeShared];

  MTLTextureDescriptor *desc240 = [MTLTextureDescriptor
      texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                   width:240
                                  height:160
                               mipmapped:NO];
  desc240.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  desc240.storageMode = MTLStorageModeShared;
  id<MTLTexture> gpuOutTex = [device newTextureWithDescriptor:desc240];

  auto runGpuOnce = [&]() -> double {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:cps];
    [ce setTexture:gpuOutTex atIndex:0];
    [ce setBuffer:vramBuf offset:0 atIndex:0];
    [ce setBuffer:palBuf offset:0 atIndex:1];
    [ce setBuffer:oamBuf offset:0 atIndex:2];
    [ce setBuffer:scanBuf offset:0 atIndex:3];
    [ce setBuffer:rowBuf offset:0 atIndex:4];
    [ce dispatchThreads:MTLSizeMake(240, 160, 1)
        threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [ce endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    return (cb.GPUEndTime - cb.GPUStartTime) * 1000.0;
  };

  // 预热 + 验证像素一致性
  for (int w = 0; w < 5; ++w)
    runGpuOnce();

  std::vector<uint32_t> gpuPixels(240u * 160u, 0);
  [gpuOutTex getBytes:gpuPixels.data()
          bytesPerRow:240 * 4
           fromRegion:MTLRegionMake2D(0, 0, 240, 160)
          mipmapLevel:0];

  int exactDiff = 0;
  int maxChanDiff = 0;
  for (size_t i = 0; i < gpuPixels.size(); ++i) {
    if (gpuPixels[i] != softRef[i]) {
      ++exactDiff;
      for (int s : {0, 8, 16}) {
        int a = static_cast<int>((gpuPixels[i] >> s) & 0xFFu);
        int b = static_cast<int>((softRef[i] >> s) & 0xFFu);
        maxChanDiff = std::max(maxChanDiff, std::abs(a - b));
      }
    }
  }

  constexpr int kGpuFrames = 120;
  double gpuMsSum = 0.0;
  auto gWall0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kGpuFrames; ++i)
    gpuMsSum += runGpuOnce();
  double gWallMs = elapsedMs(gWall0, std::chrono::steady_clock::now());

  std::printf("  设备: %s\n", [device.name UTF8String]);
  std::printf("  OAM 行预裁剪平均检查次数: %.2f / 128 (裁剪掉 %.1f%% 无关 OAM)\n",
              avgOamChecks, (1.0 - avgOamChecks / 128.0) * 100.0);
  std::printf("  GPU PPU vs 软件 PPU 像素一致性 (38,400 px): 完全一致 = %d / "
              "38400 (差值像素=%d, 最大通道误差=%d)\n",
              38400 - exactDiff, exactDiff, maxChanDiff);
  std::printf("  GPU Compute 单帧硬件耗时: %.4f ms | 端到端(含提交等待)平均: "
              "%.4f ms\n",
              gpuMsSum / kGpuFrames, gWallMs / kGpuFrames);

  // --- Part 4: UMA 零拷贝 vs replaceRegion: 对比 ---
  std::printf("\n=============================================================="
              "========\n");
  std::printf("[Part 4] Apple Silicon UMA 零拷贝三重直写纹理 vs 传统 "
              "replaceRegion: (720x480, 240 帧)\n");
  std::printf("=============================================================="
              "========\n");

  constexpr int kUmaFrames = 240;
  MTLTextureDescriptor *desc720 = [MTLTextureDescriptor
      texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                   width:720
                                  height:480
                               mipmapped:NO];
  desc720.usage = MTLTextureUsageShaderRead;
  desc720.storageMode = MTLStorageModeShared;

  // 方式 A: replaceRegion 拷贝上屏
  id<MTLTexture> texCopy = [device newTextureWithDescriptor:desc720];
  std::vector<uint32_t> stageBuf(720u * 480u, 0xFF336699u);
  for (int w = 0; w < 5; ++w) {
    [texCopy replaceRegion:MTLRegionMake2D(0, 0, 720, 480)
               mipmapLevel:0
                 withBytes:stageBuf.data()
               bytesPerRow:720 * 4];
  }
  auto r0 = std::chrono::steady_clock::now();
  for (int f = 0; f < kUmaFrames; ++f) {
    stageBuf[0] = static_cast<uint32_t>(f);
    [texCopy replaceRegion:MTLRegionMake2D(0, 0, 720, 480)
               mipmapLevel:0
                 withBytes:stageBuf.data()
               bytesPerRow:720 * 4];
  }
  double replaceMs = elapsedMs(r0, std::chrono::steady_clock::now());

  // 方式 B: UMA 零拷贝直写 MTLTexture
  NSUInteger align = [device
      minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA8Unorm];
  if (align < 64u)
    align = 64u;
  NSUInteger bpr = ((720u * 4u + align - 1u) / align) * align;
  id<MTLBuffer> umaBuf[3];
  id<MTLTexture> umaTex[3];
  for (int i = 0; i < 3; ++i) {
    umaBuf[i] = [device newBufferWithLength:bpr * 480u
                                    options:MTLResourceStorageModeShared];
    umaTex[i] = [umaBuf[i] newTextureWithDescriptor:desc720
                                             offset:0
                                        bytesPerRow:bpr];
  }
  auto u0 = std::chrono::steady_clock::now();
  for (int f = 0; f < kUmaFrames; ++f) {
    uint32_t *ptr = static_cast<uint32_t *>(umaBuf[f % 3].contents);
    ptr[0] = static_cast<uint32_t>(f);
    gReportSink += reinterpret_cast<uintptr_t>((__bridge void *)umaTex[f % 3]);
  }
  double umaMs = elapsedMs(u0, std::chrono::steady_clock::now());

  std::printf("  传统 replaceRegion: (1.38 MB/帧拷贝): %6.2f ms (单帧 %.3f ms, "
              "60FPS 拷贝带宽 %.1f MB/s)\n",
              replaceMs, replaceMs / kUmaFrames, 720.0 * 480.0 * 4.0 * 60.0 / (1024.0 * 1024.0));
  std::printf("  阶段 4 UMA 零拷贝三重直写 (0 拷贝): %6.2f ms (单帧 %.5f ms, "
              "bytesPerRow=%lu 对齐 %lu B)\n",
              umaMs, umaMs / kUmaFrames, static_cast<unsigned long>(bpr),
              static_cast<unsigned long>(align));
}

} // namespace

int main() {
  @autoreleasepool {
    std::printf("GBAEmu 阶段 4 综合压测与双管线校验报告\n");
    runPart1CoreBench();
    runPart2AllBackendsEndToEnd();
    runPart3And4MetalGPUAndUMAZeroCopy();
    std::printf("\nSink checksum: %llu\n",
                static_cast<unsigned long long>(gReportSink));
  }
  return 0;
}
