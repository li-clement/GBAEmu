#include "../core/APU.h"
#include "../core/Bus.h"
#include "../core/CPU.h"
#include "../core/GBA.h"
#include "../core/IORegisters.h"
#include "../core/PPU.h"
#include "../core/Timing.h"
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

using namespace Core;

namespace {

// 构造大端/小端小工具：按 32 位或 16 位写入字节数组
void writeU32(std::vector<uint8_t> &buf, size_t offset, uint32_t val) {
  buf[offset + 0] = static_cast<uint8_t>(val & 0xFF);
  buf[offset + 1] = static_cast<uint8_t>((val >> 8) & 0xFF);
  buf[offset + 2] = static_cast<uint8_t>((val >> 16) & 0xFF);
  buf[offset + 3] = static_cast<uint8_t>((val >> 24) & 0xFF);
}

void writeU16(std::vector<uint8_t> &buf, size_t offset, uint16_t val) {
  buf[offset + 0] = static_cast<uint8_t>(val & 0xFF);
  buf[offset + 1] = static_cast<uint8_t>((val >> 8) & 0xFF);
}

double elapsedMs(std::chrono::steady_clock::time_point t0,
                 std::chrono::steady_clock::time_point t1) {
  return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

// 防止编译器优化掉测试计算结果
volatile uint64_t gBenchSink = 0;

// 基准 1：CPU 密集循环（ARM 60 帧 + Thumb 60 帧，共 120 帧）
void benchCPUIntensive() {
  // 1A: ARM 密集循环 ROM
  std::vector<uint8_t> armRom(4096, 0);
  writeU32(armRom, 0x00, 0xE3A00403); // MOV R0, #0x03000000
  writeU32(armRom, 0x04, 0xE3A01001); // MOV R1, #1
  writeU32(armRom, 0x08, 0xE3A02000); // MOV R2, #0
  // 循环起点 0x0800000C
  writeU32(armRom, 0x0C, 0xE0822001); // ADD R2, R2, R1
  writeU32(armRom, 0x10, 0xE2222055); // EOR R2, R2, #0x55
  writeU32(armRom, 0x14, 0xE5802000); // STR R2, [R0]
  writeU32(armRom, 0x18, 0xE5903000); // LDR R3, [R0]
  writeU32(armRom, 0x1C, 0xE2811001); // ADD R1, R1, #1
  writeU32(armRom, 0x20, 0xE20330FF); // AND R3, R3, #0xFF
  writeU32(armRom, 0x24, 0xE0822003); // ADD R2, R2, R3
  writeU32(armRom, 0x28, 0xEAFFFFF7); // B 0x0800000C

  GBA gbaArm;
  gbaArm.loadROM(armRom);
  gbaArm.reset();

  // 1B: Thumb 密集循环 ROM
  std::vector<uint8_t> thumbRom(4096, 0);
  writeU32(thumbRom, 0x00, 0xE3A00403); // MOV R0, #0x03000000
  writeU32(thumbRom, 0x04, 0xE3A04408); // MOV R4, #0x08000000
  writeU32(thumbRom, 0x08, 0xE2844021); // ADD R4, R4, #0x21 (Thumb 目标)
  writeU32(thumbRom, 0x0C, 0xE12FFF14); // BX R4
  // Thumb 代码起点 0x08000020
  writeU16(thumbRom, 0x20, 0x2101); // MOVS R1, #1
  writeU16(thumbRom, 0x22, 0x2200); // MOVS R2, #0
  // 循环起点 0x08000024
  writeU16(thumbRom, 0x24, 0x1852); // ADDS R2, R2, R1
  writeU16(thumbRom, 0x26, 0x6002); // STR R2, [R0, #0]
  writeU16(thumbRom, 0x28, 0x6803); // LDR R3, [R0, #0]
  writeU16(thumbRom, 0x2A, 0x3101); // ADDS R1, #1
  writeU16(thumbRom, 0x2C, 0x18D2); // ADDS R2, R2, R3
  writeU16(thumbRom, 0x2E, 0xE7F9); // B 0x08000024

  GBA gbaThumb;
  gbaThumb.loadROM(thumbRom);
  gbaThumb.reset();

  // 预热
  for (int i = 0; i < 4; ++i) {
    gbaArm.stepFrame(nullptr, 0);
    gbaArm.getAPU().clearBuffer();
    gbaThumb.stepFrame(nullptr, 0);
    gbaThumb.getAPU().clearBuffer();
  }

  auto t0 = std::chrono::steady_clock::now();
  for (int f = 0; f < 60; ++f) {
    gbaArm.stepFrame(nullptr, 0);
    gbaArm.getAPU().clearBuffer();
  }
  auto t1 = std::chrono::steady_clock::now();
  for (int f = 0; f < 60; ++f) {
    gbaThumb.stepFrame(nullptr, 0);
    gbaThumb.getAPU().clearBuffer();
  }
  auto t2 = std::chrono::steady_clock::now();

  double msArm = elapsedMs(t0, t1);
  double msThumb = elapsedMs(t1, t2);
  double msTotal = msArm + msThumb;
  double fps = 120.0 / (msTotal / 1000.0);

  gBenchSink += gbaArm.getCPU().getRegister(2) + gbaThumb.getCPU().getRegister(2);
  std::printf("[Bench 1] CPU 密集循环 (120 帧): 总耗时 = %.2f ms (ARM=%.2f ms, "
              "Thumb=%.2f ms) | 等效 FPS = %.1f\n",
              msTotal, msArm, msThumb, fps);
}

// 基准 2：CPU + 活跃 Timer0 + APU (DirectSound + Square1) 仿真（120 帧）
void benchTimerAndAPU() {
  std::vector<uint8_t> rom(4096, 0);
  writeU32(rom, 0x00, 0xE3A00403); // MOV R0, #0x03000000
  writeU32(rom, 0x04, 0xE3A01001); // MOV R1, #1
  writeU32(rom, 0x08, 0xE3A02000); // MOV R2, #0
  writeU32(rom, 0x0C, 0xE0822001); // ADD R2, R2, R1
  writeU32(rom, 0x10, 0xE5802000); // STR R2, [R0]
  writeU32(rom, 0x14, 0xE5903000); // LDR R3, [R0]
  writeU32(rom, 0x18, 0xE2811001); // ADD R1, R1, #1
  writeU32(rom, 0x1C, 0xEAFFFFFA); // B 0x0800000C

  GBA gba;
  gba.loadROM(rom);
  gba.reset();

  auto &bus = gba.getBus();
  // 开启声音主控与 Square1 / DirectSound
  bus.write16(0x04000084, 0x0080); // SOUNDCNT_X enable
  bus.write16(0x04000082, 0x0B0C); // SOUNDCNT_H: DS A/B 100%, L+R, Timer0
  bus.write16(0x04000062, 0xF080); // SOUND1CNT_H
  bus.write16(0x04000064, 0x8400); // SOUND1CNT_X trigger
  // 写入 Timer0 重载值与启动控制（约 16.384 kHz 溢出）
  bus.write16(0x04000100, 0xFC00);
  bus.write16(0x04000102, 0x0080);

  for (int i = 0; i < 4; ++i) {
    bus.write32(0x040000A0, 0x11223344);
    gba.stepFrame(nullptr, 0);
    gba.getAPU().clearBuffer();
  }

  auto t0 = std::chrono::steady_clock::now();
  uint64_t sampleCount = 0;
  for (int f = 0; f < 120; ++f) {
    // 定期向 FIFO 补样
    for (int w = 0; w < 8; ++w) {
      bus.write32(0x040000A0, 0x10203040u + static_cast<uint32_t>(f));
    }
    gba.stepFrame(nullptr, 0);
    sampleCount += gba.getAPU().getBuffer().size();
    gba.getAPU().clearBuffer();
  }
  auto t1 = std::chrono::steady_clock::now();

  double ms = elapsedMs(t0, t1);
  double fps = 120.0 / (ms / 1000.0);
  gBenchSink += sampleCount + gba.getCPU().getRegister(2);
  std::printf("[Bench 2] CPU + 活跃 Timer + APU (120 帧): 耗时 = %.2f ms | "
              "等效 FPS = %.1f | 采样数 = %llu\n",
              ms, fps, static_cast<unsigned long long>(sampleCount));
}

// 基准 3：VBlankIntrWait / HALT 空转等待场景（240 帧）
void benchHaltWait() {
  std::vector<uint8_t> rom(4096, 0);
  // 0x08000000: 开启中断后循环执行 SWI 0x05 (VBlankIntrWait)
  writeU32(rom, 0x00, 0xEF050000); // SWI 0x05
  writeU32(rom, 0x04, 0xEAFFFFFD); // B 0x08000000
  // 0x08000040: 游戏 IRQ handler 直接 BX LR 返回到 HLE BIOS
  writeU32(rom, 0x40, 0xE12FFF1E); // BX LR

  GBA gba;
  gba.loadROM(rom);
  gba.reset();

  auto &bus = gba.getBus();
  bus.write32(0x03007FFC, 0x08000040); // 设置 HLE IRQ 回调地址
  bus.write16(0x04000004, 0x0008);     // DISPSTAT 开启 VBlank IRQ
  bus.write16(0x04000200, 0x0001);     // IE = VBlank
  bus.write16(0x04000208, 0x0001);     // IME = 1

  for (int i = 0; i < 4; ++i) {
    gba.stepFrame(nullptr, 0);
    gba.getAPU().clearBuffer();
  }

  auto t0 = std::chrono::steady_clock::now();
  for (int f = 0; f < 240; ++f) {
    gba.stepFrame(nullptr, 0);
    gba.getAPU().clearBuffer();
  }
  auto t1 = std::chrono::steady_clock::now();

  double ms = elapsedMs(t0, t1);
  double fps = 240.0 / (ms / 1000.0);
  gBenchSink += bus.read16(0x03007FF8);
  std::printf("[Bench 3] HALT / VBlankIntrWait (240 帧): 耗时 = %.2f ms | "
              "等效 FPS = %.1f\n",
              ms, fps);
}

// 基准 4：软件 PPU 渲染吞吐（Mode 0 + Mode 2 + Mode 3 各 300 帧）
void benchSoftwarePPU() {
  auto bus = std::make_shared<Bus>();
  PPU ppu(bus);
  std::vector<uint32_t> framebuf(240 * 160, 0);

  // 初始化调色板与 Tile/VRAM 数据
  for (int i = 0; i < 256; ++i) {
    uint16_t color = static_cast<uint16_t>(((i * 3) & 0x1F) |
                                           (((i * 5) & 0x1F) << 5) |
                                           (((i * 7) & 0x1F) << 10));
    bus->write16(0x05000000 + i * 2, color);
    bus->write16(0x05000200 + i * 2, color ^ 0x3DEF);
  }
  for (uint32_t off = 0; off < 0x18000; off += 4) {
    bus->write32(0x06000000 + off, 0x12345678u + off);
  }
  // 写入 Mode 0 Tilemap（SBB 24..27）
  for (int sbb = 24; sbb < 28; ++sbb) {
    for (int i = 0; i < 1024; ++i) {
      bus->write16(0x06000000 + sbb * 2048 + i * 2,
                   static_cast<uint16_t>((i & 0x3F) | ((i & 0xF) << 12)));
    }
  }
  // 配置 32 个 16x16 精灵
  for (int s = 0; s < 128; ++s) {
    if (s < 32) {
      uint16_t attr0 = static_cast<uint16_t>((s * 4) & 0xFF); // Normal 4bpp Square
      uint16_t attr1 = static_cast<uint16_t>(((s * 7) % 220) | (1 << 14)); // 16x16
      uint16_t attr2 = static_cast<uint16_t>((s & 0x1F) | ((s & 3) << 10));
      bus->write16(0x07000000 + s * 8 + 0, attr0);
      bus->write16(0x07000000 + s * 8 + 2, attr1);
      bus->write16(0x07000000 + s * 8 + 4, attr2);
    } else {
      bus->write16(0x07000000 + s * 8 + 0, 0x0200); // 禁用其余精灵
    }
  }

  // Mode 0：4 层 BG + OBJ
  bus->write16(0x04000000, 0x1F40); // Mode 0 + BG0-3 + OBJ + 1D
  for (int bg = 0; bg < 4; ++bg) {
    bus->write16(0x04000008 + bg * 2,
                 static_cast<uint16_t>(((24 + bg) << 8) | bg));
  }
  auto t0 = std::chrono::steady_clock::now();
  for (int f = 0; f < 300; ++f) {
    for (int y = 0; y < 160; ++y) {
      ppu.renderScanline(y, framebuf.data() + y * 240);
    }
  }
  auto t1 = std::chrono::steady_clock::now();
  gBenchSink += framebuf[120 * 240 + 100];

  // Mode 2：BG2 Affine + wrap + OBJ
  bus->write16(0x04000000, 0x1442); // Mode 2 + BG2 + OBJ
  bus->write16(0x0400000C, 0x6000); // BG2CNT: sizeCode=1 (256x256), wrap=1
  bus->write16(0x04000020, 0x0120); // PA
  bus->write16(0x04000022, 0x0040); // PB
  bus->write16(0x04000024, 0xFFC0); // PC
  bus->write16(0x04000026, 0x0120); // PD
  bus->write32(0x04000028, 0);
  bus->write32(0x0400002C, 0);
  auto t2 = std::chrono::steady_clock::now();
  for (int f = 0; f < 300; ++f) {
    for (int y = 0; y < 160; ++y) {
      ppu.renderScanline(y, framebuf.data() + y * 240);
    }
  }
  auto t3 = std::chrono::steady_clock::now();
  gBenchSink += framebuf[80 * 240 + 50];

  // Mode 3：15-bit 位图 + OBJ
  bus->write16(0x04000000, 0x1403);
  auto t4 = std::chrono::steady_clock::now();
  for (int f = 0; f < 300; ++f) {
    for (int y = 0; y < 160; ++y) {
      ppu.renderScanline(y, framebuf.data() + y * 240);
    }
  }
  auto t5 = std::chrono::steady_clock::now();
  gBenchSink += framebuf[10 * 240 + 20];

  double msM0 = elapsedMs(t0, t1);
  double msM2 = elapsedMs(t2, t3);
  double msM3 = elapsedMs(t4, t5);
  double msTotal = msM0 + msM2 + msM3;
  std::printf("[Bench 4] 软件 PPU 渲染 (900 帧): 总耗时 = %.2f ms (Mode0=%.2f ms, "
              "Mode2=%.2f ms, Mode3=%.2f ms)\n",
              msTotal, msM0, msM2, msM3);
}

// 基准 5：DMA3 连续块传输吞吐（2000 次 x 16KB = 32 MB）
void benchDMATransfer() {
  std::vector<uint8_t> rom(64 * 1024, 0x5A);
  writeU32(rom, 0x00, 0xEAFFFFFE); // B .

  GBA gba;
  gba.loadROM(rom);
  gba.reset();
  auto &bus = gba.getBus();

  // 预热
  for (int i = 0; i < 10; ++i) {
    bus.write32(0x040000D4, 0x08001000);
    bus.write32(0x040000D8, 0x06000000);
    bus.write16(0x040000DC, 4096);
    bus.write16(0x040000DE, 0x8400);
    gba.step();
  }

  auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 2000; ++i) {
    bus.write32(0x040000D4, 0x08001000);
    bus.write32(0x040000D8, 0x06000000);
    bus.write16(0x040000DC, 4096);
    bus.write16(0x040000DE, 0x8400);
    gba.step();
  }
  auto t1 = std::chrono::steady_clock::now();

  double ms = elapsedMs(t0, t1);
  double totalBytes = 2000.0 * 4096.0 * 4.0;
  double gbps = (totalBytes / (1024.0 * 1024.0 * 1024.0)) / (ms / 1000.0);
  gBenchSink += bus.read32(0x06000000);
  std::printf("[Bench 5] DMA3 批量传输 (32 MB): 耗时 = %.2f ms | 吞吐 = %.2f GB/s\n",
              ms, gbps);
}

} // namespace

int main() {
  std::printf("=== GBAEmu 核心微基准测试 ===\n");
  benchCPUIntensive();
  benchTimerAndAPU();
  benchHaltWait();
  benchSoftwarePPU();
  benchDMATransfer();
  std::printf("Sink checksum: %llu\n", static_cast<unsigned long long>(gBenchSink));
  return 0;
}
