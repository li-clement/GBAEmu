#include "../core/APU.h"
#include "../core/Accel/AccelBackend.h"
#include "../core/Backup.h"
#include "../core/Bus.h"
#include "../core/CPU.h"
#include "../core/CheatEngine.h"
#include "../core/GBA.h"
#include "../core/IORegisters.h"
#include "../core/PPU.h"
#include "../core/RingBuffer.h"
#include "../core/SaveState.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <memory>
#include <vector>

using namespace Core;

namespace {
int failures = 0;

void expect(bool condition, const char *message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << std::endl;
    ++failures;
  }
}
}

void testARMDataProcessing() {
  std::cout << "Testing ARM Data Processing..." << std::endl;
  auto bus = std::make_shared<Bus>();
  auto cpu = std::make_unique<CPU>(bus);

  // MOV R0, #42
  // 1110 001 1101 0 0000 0000 0000 00101010
  // E3A0002A
  bus->write32(0x00000000, 0xE3A0002A);

  // ADD R1, R0, #10
  // 1110 001 0100 0 0000 0001 0000 00001010
  // E280100A
  bus->write32(0x00000004, 0xE280100A);

  // Infinite Loop (B .)
  // EAFFFFFE
  bus->write32(0x00000008, 0xEAFFFFFE);

  // CPU reset() calls reloadPipeline which calls bus->read32, 
  // ensuring we run reset() *after* writes are finished 
  // avoids Bus returning garbage before memory is set if needed.
  // Actually, wait, Bus constructor calls initMemoryMap, so pointers 
  // should be valid. Let's make sure.
  cpu->reset();
  cpu->setPC(0x00000000);

  // Pipeline fill
  // Fetch 0, Fetch 4
  // Execute 0 (MOV)
  cpu->step();
  // Execute 4 (ADD)
  cpu->step();

  expect(cpu->getRegister(0) == 42, "ARM MOV should set R0 to 42");
  expect(cpu->getRegister(1) == 52, "ARM ADD should set R1 to 52");

  std::cout << "ARM Data Processing Passed!" << std::endl;
}

void testThumbDataProcessing() {
  std::cout << "Testing Thumb Data Processing..." << std::endl;
  auto bus = std::make_shared<Bus>();
  auto cpu = std::make_unique<CPU>(bus);

  // MOV R0, #10 (MOVS R0, #10)
  // 001 00 000 00001010
  // 200A
  bus->write16(0x00000000, 0x200A);

  // ADD R0, #5 (ADDS R0, #5)
  // 001 10 000 00000101
  // 3005
  bus->write16(0x00000002, 0x3005);

  // B .
  // E7FE
  bus->write16(0x00000004, 0xE7FE);

  cpu->reset();
  // Switch to Thumb mode
  cpu->setCPSR(cpu->getCPSR() | 0x20);
  cpu->setPC(0x00000000);

  cpu->step(); // MOV
  cpu->step(); // ADD

  expect(cpu->getRegister(0) == 15, "Thumb MOVS/ADDS should set R0 to 15");

  std::cout << "Thumb Data Processing Passed!" << std::endl;
}

void testAPURegistersAndRouting() {
  APU apu;
  constexpr uint32_t base = 0x04000000;

  apu.write16(base + 0x060, 0x1234);
  apu.write8(base + 0x061, 0xAB);
  expect(apu.read16(base + 0x060) == 0xAB34,
         "APU byte writes must preserve the other register byte");
  expect(apu.read8(base + 0x061) == 0xAB,
         "APU byte reads must return the selected register byte");

  apu.write32(base + 0x0A0, 0x01020304);
  expect(apu.fifoA_count() == 4, "FIFO A must accept four bytes per word write");
  apu.onTimerOverflow(0);
  expect(apu.fifoA_count() == 4,
         "disabled DirectSound A must not consume FIFO samples");

  apu.write16(base + 0x082, 0x0300);
  apu.onTimerOverflow(0);
  expect(apu.fifoA_count() == 3,
         "enabled DirectSound A must consume one FIFO sample per timer overflow");

  apu.write16(base + 0x084, 0x0080);
  apu.write16(base + 0x064, 0x8000);
  apu.step(16'777'216);
  expect(!apu.getBuffer().empty(), "APU must emit samples after one CPU second");
  apu.reset();
  expect(apu.getBuffer().empty(), "APU reset must clear buffered samples");
}

void testPPUAffineAndBitmap() {
  auto bus = std::make_shared<Bus>();
  PPU ppu(bus);
  std::vector<uint32_t> line(240, 0);

  // Mode 2, BG2 identity affine transform, 256x256 8bpp map.
  bus->write16(0x04000000, 0x0402);
  bus->write16(0x0400000C, 0x0000);
  bus->write16(0x04000020, 0x0100);
  bus->write16(0x04000022, 0x0000);
  bus->write16(0x04000024, 0x0000);
  bus->write16(0x04000026, 0x0100);
  bus->write32(0x04000028, 0);
  bus->write32(0x0400002C, 0);
  bus->write8(0x06000000, 1); // tile 0, first map entry
  bus->write8(0x06000000 + 64, 1); // tile pixel (0,0)
  bus->write16(0x05000002, 0x001F);
  ppu.renderScanline(0, line.data());
  expect(line[0] == 0xFF0000FF,
         "Mode 2 identity affine BG2 should sample tile pixel 0");

  // Mode 4 must treat palette index 0 as an ordinary bitmap color.
  bus->write16(0x04000000, 0x0004);
  bus->write8(0x06000000, 0);
  bus->write16(0x05000000, 0x03E0);
  ppu.renderScanline(0, line.data());
  expect(line[0] == 0xFF00FF00,
         "Mode 4 palette index 0 should be rendered");

  // Bitmap modes must still composite OBJ pixels above the bitmap backdrop.
  bus->write16(0x04000000, 0x1004);
  bus->write8(0x06010000, 1); // OBJ tile 0, pixel (0,0)
  bus->write16(0x05000202, 0x001F); // OBJ palette index 1: red
  bus->write16(0x07000000, 0x0000); // Y=0, normal OBJ
  bus->write16(0x07000002, 0x0000); // X=0, 8x8 square
  bus->write16(0x07000004, 0x0000); // tile 0, priority 0
  ppu.renderScanline(0, line.data());
  expect(line[0] == 0xFF0000FF,
         "Bitmap mode should composite a visible OBJ pixel");
}

void testBackupPersistence() {
  const char *path = "/tmp/gbaemu-backup-test.sav";
  Core::Backup backup(Core::Backup::Type::SRAM);
  std::ofstream shortFile(path, std::ios::binary);
  shortFile.put(static_cast<char>(0x12));
  shortFile.close();
  expect(!backup.loadFromFile(path), "short save files must be rejected");

  backup.write8(0, 0x5A);
  expect(backup.saveToFile(path), "valid save files must be written");
  Core::Backup loaded(Core::Backup::Type::SRAM);
  expect(loaded.loadFromFile(path), "valid save files must be loaded");
  expect(loaded.read8(0) == 0x5A, "loaded save data must be preserved");
  std::remove(path);
}

void testLZ77() {
  std::cout << "Testing LZ77 Decompression..." << std::endl;
  auto bus = std::make_shared<Bus>();
  auto cpu = std::make_unique<CPU>(bus);

  // Prepare compressed data at 0x02000000
  // "A" + 7 "A"s
  std::vector<uint8_t> data = {
      0x10, 0x08, 0x00, 0x00, // Header: LZ77, Size 8
      0x40,                   // Flags: 0 (Byte), 1 (Comp), 0...
      0x41,                   // Byte 'A'
      0x40, 0x00              // Block: Len=(4+3)=7, Disp=(0+1)=1
  };

  for (size_t i = 0; i < data.size(); i++) {
    bus->write8(0x02000000 + i, data[i]);
  }

  // SWI 0x11 (ARM)
  bus->write32(0x00000000, 0xEF110000);

  // Infinite loop to stop
  bus->write32(0x00000004, 0xEAFFFFFE);

  cpu->reset();
  cpu->setPC(0x00000000);

  // Set up registers for SWI 0x11 (LZ77UnComp)
  // R0 = Source, R1 = Dest
  cpu->setRegister(0, 0x02000000);
  cpu->setRegister(1, 0x02000100);

  // Execute SWI
  cpu->step(); // Pipeline fill 1
  cpu->step(); // Pipeline fill 2 (actually SWI executes in Execute stage)

  // Verify results
  for (int i = 0; i < 8; i++) {
    uint8_t val = bus->read8(0x02000100 + i);
    if (val != 0x41) {
      std::cerr << "LZ77 Mismatch at " << i << ": " << (int)val << std::endl;
    }
    expect(val == 0x41, "LZ77 output should contain the expected byte");
  }

  std::cout << "LZ77 Decompression Passed!" << std::endl;
}

void testARMDecodeTableFull() {
  std::cout << "Testing Full ARM 4096 Decode Table..." << std::endl;
  auto bus = std::make_shared<Bus>();
  auto cpu = std::make_unique<CPU>(bus);

  // 通过 loadROM 装入只读 ROM (0x08000000)
  std::vector<uint8_t> rom(256, 0);
  auto putU32 = [&](size_t off, uint32_t v) {
    rom[off + 0] = v & 0xFF;
    rom[off + 1] = (v >> 8) & 0xFF;
    rom[off + 2] = (v >> 16) & 0xFF;
    rom[off + 3] = (v >> 24) & 0xFF;
  };
  auto putU16 = [&](size_t off, uint16_t v) {
    rom[off + 0] = v & 0xFF;
    rom[off + 1] = (v >> 8) & 0xFF;
  };

  // ARM 测试序列 @ 0x08000000
  uint32_t off = 0;
  putU32(off, 0xE3A00403); off += 4; // MOV R0, #0x03000000
  putU32(off, 0xE2800C01); off += 4; // ADD R0, R0, #0x100 -> 0x03000100
  putU32(off, 0xE3A01006); off += 4; // MOV R1, #6
  putU32(off, 0xE3A02007); off += 4; // MOV R2, #7
  putU32(off, 0xE3A0300A); off += 4; // MOV R3, #10
  putU32(off, 0xE0040291); off += 4; // MUL R4, R1, R2 (=42)
  putU32(off, 0xE0253291); off += 4; // MLA R5, R1, R2, R3 (=52)
  putU32(off, 0xE3A06C12); off += 4; // MOV R6, #0x1200
  putU32(off, 0xE2866034); off += 4; // ADD R6, R6, #0x34 (=0x1234)
  putU32(off, 0xE1C060B4); off += 4; // STRH R6, [R0, #4]
  putU32(off, 0xE1D070B4); off += 4; // LDRH R7, [R0, #4]
  putU32(off, 0xE1D080D0); off += 4; // LDRSB R8, [R0, #0]
  putU32(off, 0xE1D090F0); off += 4; // LDRSH R9, [R0, #0]
  putU32(off, 0xE10FA000); off += 4; // MRS R10, CPSR
  putU32(off, 0xE321F01F); off += 4; // MSR CPSR_c, #0x1F (System Mode)
  putU32(off, 0xE92D0030); off += 4; // STMFD SP!, {R4, R5}
  putU32(off, 0xE3A04000); off += 4; // MOV R4, #0
  putU32(off, 0xE3A05000); off += 4; // MOV R5, #0
  putU32(off, 0xE8BD0030); off += 4; // LDMFD SP!, {R4, R5}
  // BX 到 Thumb @ 0x08000081 并通过 BX LR 返回
  putU32(off, 0xE3A0B408); off += 4; // MOV R11, #0x08000000
  putU32(off, 0xE28BB081); off += 4; // ADD R11, R11, #0x81
  putU32(off, 0xE1A0E00F); off += 4; // MOV LR, PC (返回到 B .)
  putU32(off, 0xE12FFF1B); off += 4; // BX R11
  putU32(off, 0xEAFFFFFE);            // B .

  // Thumb 子程序 @ 0x08000080
  putU16(0x80, 0x2163); // MOVS R1, #99
  putU16(0x82, 0x4770); // BX LR

  bus->loadROM(rom);
  // 在 IWRAM 准备测试数据
  bus->write16(0x03000100, 0x80FE); // 字节 0xFE (-2), 半字 0x80FE (-32514)

  cpu->reset();
  cpu->setPC(0x08000000);
  for (int i = 0; i < 32; ++i)
    cpu->step();

  expect(cpu->getRegister(4) == 42, "ARM MUL should compute R4=42");
  expect(cpu->getRegister(5) == 52, "ARM MLA should compute R5=52");
  expect(cpu->getRegister(7) == 0x1234, "ARM STRH/LDRH round-trip failed");
  expect(cpu->getRegister(8) == 0xFFFFFFFEu, "ARM LDRSB sign extension failed");
  expect(cpu->getRegister(9) == 0xFFFF80FEu, "ARM LDRSH sign extension failed");
  expect((cpu->getCPSR() & 0x3Fu) == 0x1Fu,
         "ARM MSR CPSR_c should switch to System mode and return from Thumb");
  expect(cpu->getRegister(1) == 99, "ARM BX->Thumb->BX LR should set R1=99");
  expect(cpu->getRegister(10) != 0, "ARM MRS should capture non-zero CPSR");

  std::cout << "Full ARM 4096 Decode Table Passed!" << std::endl;
}

void testBusMirroringAndSRAM() {
  std::cout << "Testing Bus VRAM Mirroring & SRAM..." << std::endl;
  auto bus = std::make_shared<Bus>();

  // VRAM 0x06018000..0x0601FFFF 镜像至 0x06010000..0x06017FFF
  bus->write32(0x06010000, 0xCAFEBABEu);
  expect(bus->read32(0x06018000) == 0xCAFEBABEu,
         "VRAM 0x06018000 should mirror 0x06010000");
  bus->write32(0x06018004, 0x12345678u);
  expect(bus->read32(0x06010004) == 0x12345678u,
         "Writing VRAM 0x06018004 should write 0x06010004");

  // 0x0E SRAM 8/16/32 位镜像读取（验证修复 memory_map[0x0E] 死代码）
  Backup sram(Backup::Type::SRAM);
  bus->setBackup(&sram);
  bus->write8(0x0E000010, 0x3Cu);
  expect(bus->read8(0x0E000010) == 0x3Cu, "SRAM read8 should return 0x3C");
  expect(bus->read16(0x0E000010) == 0x3C3Cu,
         "SRAM read16 should mirror byte across 16 bits");
  expect(bus->read32(0x0E000010) == 0x3C3C3C3Cu,
         "SRAM read32 should mirror byte across 32 bits");

  std::cout << "Bus VRAM Mirroring & SRAM Passed!" << std::endl;
}

void testTimerCascadeAndHalt() {
  std::cout << "Testing Timer Cascade & HALT Wakeup..." << std::endl;
  std::vector<uint8_t> rom(256, 0);
  auto putU32 = [&](size_t off, uint32_t v) {
    rom[off + 0] = v & 0xFF;
    rom[off + 1] = (v >> 8) & 0xFF;
    rom[off + 2] = (v >> 16) & 0xFF;
    rom[off + 3] = (v >> 24) & 0xFF;
  };
  putU32(0x00, 0xEF050000u); // SWI 0x05 (VBlankIntrWait -> HALT)
  putU32(0x04, 0xEAFFFFFDu); // B 0x08000000
  putU32(0x40, 0xE12FFF1Eu); // BX LR (IRQ handler)

  GBA gba;
  gba.loadROM(rom);
  gba.reset();
  auto &bus = gba.getBus();

  bus.write32(0x03007FFC, 0x08000040u); // 游戏 IRQ 处理函数
  bus.write16(0x04000200, 0x0010u);     // IE = Timer 1 IRQ (bit 4)
  bus.write16(0x04000208, 0x0001u);     // IME = 1

  // Timer0 每 2 周期溢出，级联 Timer1（再经 2 次 Timer0 溢出触发 IRQ）
  bus.write16(0x04000100, 0xFFFEu);
  bus.write16(0x04000102, 0x0080u);
  bus.write16(0x04000104, 0xFFFEu);
  bus.write16(0x04000106, 0x00C4u); // Enable + IRQ + Cascade

  gba.stepFrame(nullptr, 0);

  expect((bus.read16(0x03007FF8) & 0x0010u) != 0,
         "Timer 1 cascade IRQ should set IntrWait flag 0x10 and wake CPU");
  std::cout << "Timer Cascade & HALT Wakeup Passed!" << std::endl;
}

void testDMAFastPathAndSoundDMA() {
  std::cout << "Testing DMA Fast Path & Sound DMA..." << std::endl;
  std::vector<uint8_t> rom(4096, 0);
  rom[0] = 0xFE;
  rom[1] = 0xFF;
  rom[2] = 0xFF;
  rom[3] = 0xEA; // B .

  for (uint32_t i = 0; i < 64; ++i) {
    uint32_t val = 0xA5000000u + i;
    rom[0x100 + i * 4 + 0] = val & 0xFF;
    rom[0x100 + i * 4 + 1] = (val >> 8) & 0xFF;
    rom[0x100 + i * 4 + 2] = (val >> 16) & 0xFF;
    rom[0x100 + i * 4 + 3] = (val >> 24) & 0xFF;
  }

  GBA gba;
  gba.loadROM(rom);
  gba.reset();
  auto &bus = gba.getBus();

  // 1. DMA3 连续递增拷贝到 Palette (64 words = 256 bytes)
  bus.clearPaletteDirty();
  bus.write32(0x040000D4, 0x08000100u);
  bus.write32(0x040000D8, 0x05000000u);
  bus.write16(0x040000DC, 64u);
  bus.write16(0x040000DE, 0x8400u);
  gba.step();

  expect(bus.isPaletteDirty(),
         "DMA fast memcpy to palette must mark palette dirty");
  for (uint32_t i = 0; i < 64; ++i) {
    expect(bus.read32(0x05000000u + i * 4u) == (0xA5000000u + i),
           "DMA fast path word mismatch");
  }

  // 2. Sound DMA1 多次触发（验证 count 不会无符号下溢）
  bus.write16(0x04000084, 0x0080u);
  bus.write16(0x04000082, 0x0B00u); // DirectSound A, Timer 0
  bus.write32(0x040000BC, 0x08000100u);
  bus.write32(0x040000C0, 0x040000A0u);
  bus.write16(0x040000C4, 2u);
  bus.write16(0x040000C6, 0xB600u); // Enable + Repeat + 32-bit + Sound DMA
  bus.write16(0x04000100, 0xFFF0u);
  bus.write16(0x04000102, 0x0080u);

  gba.stepFrame(nullptr, 0);
  expect(gba.getAPU().fifoA_count() >= 0 && gba.getAPU().fifoA_count() <= 32,
         "Sound DMA must keep FIFO A count within valid bounds");
  std::cout << "DMA Fast Path & Sound DMA Passed!" << std::endl;
}

void testPPUBugFixes() {
  std::cout << "Testing PPU Affine/Mode5/PaletteCache Fixes..." << std::endl;
  auto bus = std::make_shared<Bus>();
  PPU ppu(bus);
  std::vector<uint32_t> line(240, 0);

  // 1. Mode 2 Affine sizeCode=0 (128x128), wrap=1
  // 在像素 (20, 0) 和 (128, 0) 验证（原 Bug 写成 16x16 会错）
  bus->write16(0x04000000, 0x0402);
  bus->write16(0x0400000C, 0x2000); // wrap=1, sizeCode=0 (128x128)
  bus->write16(0x04000020, 0x0100);
  bus->write16(0x04000022, 0x0000);
  bus->write16(0x04000024, 0x0000);
  bus->write16(0x04000026, 0x0100);
  bus->write32(0x04000028, 0);
  bus->write32(0x0400002C, 0);

  bus->write8(0x06000000 + 0, 1);        // tile (0,0) -> tile #1
  bus->write8(0x06000000 + 2, 2);        // tile (2,0) (x=16..23) -> tile #2
  bus->write8(0x06000000 + 64 + 0, 1);   // tile #1 pixel (0,0) -> pal 1
  bus->write8(0x06000000 + 128 + 4, 2);  // tile #2 pixel (4,0) -> x=20 -> pal 2
  bus->write16(0x05000002, 0x001F);      // pal 1: red
  bus->write16(0x05000004, 0x03E0);      // pal 2: green

  ppu.renderScanline(0, line.data());
  expect(line[20] == 0xFF00FF00u,
         "Mode 2 128x128 affine BG2 should render pixel at x=20");
  expect(line[128] == 0xFF0000FFu,
         "Mode 2 128x128 wrap should map x=128 back to x=0");

  // 2. 调色板缓存脏失效测试
  bus->write16(0x05000002, 0x7C00); // pal 1 改为 blue
  ppu.renderScanline(0, line.data());
  expect(line[0] == 0xFFFF0000u,
         "Palette cache must invalidate and reflect updated color");

  // 3. Mode 5 居中与前 40 列像素修复
  bus->write16(0x04000000, 0x0005);
  bus->write16(0x05000000, 0x0000);       // backdrop black
  bus->write16(0x06000000, 0x001F);       // src (0,0) -> red
  bus->write16(0x06000000 + 159 * 2, 0x7C00); // src (159,0) -> blue
  ppu.renderScanline(16, line.data());
  expect(line[0] == 0xFF000000u, "Mode 5 left border should stay backdrop");
  expect(line[40] == 0xFF0000FFu,
         "Mode 5 src x=0 should render at screen x=40");
  expect(line[199] == 0xFFFF0000u,
         "Mode 5 src x=159 should render at screen x=199");

  std::cout << "PPU Affine/Mode5/PaletteCache Fixes Passed!" << std::endl;
}

void testCrossPageFastFetch() {
  std::cout << "Testing Cross-Page Fast Fetch (ROM -> BIOS -> ROM)..." << std::endl;
  auto bus = std::make_shared<Bus>();
  auto cpu = std::make_unique<CPU>(bus);

  std::vector<uint8_t> bios(16384, 0);
  auto put32 = [](std::vector<uint8_t> &buf, size_t off, uint32_t v) {
    buf[off + 0] = v & 0xFF;
    buf[off + 1] = (v >> 8) & 0xFF;
    buf[off + 2] = (v >> 16) & 0xFF;
    buf[off + 3] = (v >> 24) & 0xFF;
  };
  // 0x08: SWI 入口直接 MOVS PC, LR
  put32(bios, 0x08, 0xE1B0F00Eu);
  bus->loadBIOS(bios);

  std::vector<uint8_t> rom(512, 0);
  // 若 codePageMask_ 被破坏清零，从 BIOS 返回后会错取到 0x08000000 的 MOV R0, #1
  put32(rom, 0x000, 0xE3A00001u); // MOV R0, #1
  put32(rom, 0x004, 0xEAFFFFFEu); // B .
  put32(rom, 0x100, 0xEF000000u); // SWI 0
  put32(rom, 0x104, 0xE3A0004Du); // MOV R0, #77
  put32(rom, 0x108, 0xEAFFFFFEu); // B .
  bus->loadROM(rom);

  cpu->reset();
  cpu->setHasBIOS(true);
  cpu->setCPSR(0x1Fu);
  cpu->setPC(0x08000100u);
  for (int i = 0; i < 8; ++i)
    cpu->step();

  expect(cpu->getRegister(0) == 77u,
         "Cross-page fast fetch must preserve ROM mask after BIOS SWI return");
  std::cout << "Cross-Page Fast Fetch Passed!" << std::endl;
}

void testAccelBackends() {
  std::cout << "Testing Accel Backends (Scalar/NEON/Accelerate/AMXDirect)..."
            << std::endl;
  using namespace Core::Accel;

  auto nextRand = [](uint32_t &seed) -> float {
    seed = seed * 1664525u + 1013904223u;
    return static_cast<float>(static_cast<int32_t>(seed >> 16) - 32768) /
           32768.0f;
  };

  const Backend backends[] = {Backend::NEON, Backend::Accelerate,
                              Backend::AMXDirect, Backend::Auto};
  const auto &ref = getScalarOps();

  // 1. generateAffineGrid（奇数行 17 x 240）
  {
    constexpr int R = 17, C = 240;
    std::vector<float> pa(R), pc(R), rx(R), ry(R);
    uint32_t seed = 12345u;
    for (int r = 0; r < R; ++r) {
      pa[r] = nextRand(seed) * 1.5f;
      pc[r] = nextRand(seed) * 1.5f;
      rx[r] = nextRand(seed) * 64.0f + 0.125f;
      ry[r] = nextRand(seed) * 64.0f + 0.125f;
    }
    std::vector<int32_t> refX(R * C), refY(R * C), outX(R * C), outY(R * C);
    ref.generateAffineGrid(R, C, pa.data(), pc.data(), rx.data(), ry.data(),
                           refX.data(), refY.data());
    for (Backend b : backends) {
      if (!isBackendAvailable(b))
        continue;
      std::fill(outX.begin(), outX.end(), 0);
      std::fill(outY.begin(), outY.end(), 0);
      getOps(b).generateAffineGrid(R, C, pa.data(), pc.data(), rx.data(),
                                   ry.data(), outX.data(), outY.data());
      int mismatch = 0;
      for (int i = 0; i < R * C; ++i) {
        if (outX[i] != refX[i] || outY[i] != refY[i])
          ++mismatch;
      }
      expect(mismatch == 0, "generateAffineGrid must match Scalar exactly");
    }
  }

  // 2. blendLayersAlpha（非对齐偏移 + 奇数长度 1003）
  {
    constexpr size_t N = 1003;
    std::vector<int16_t> top(N + 7), bot(N + 7), eva(N + 7), evb(N + 7),
        refOut(N), out(N);
    uint32_t seed = 54321u;
    for (size_t i = 0; i < N + 7; ++i) {
      seed = seed * 1664525u + 1013904223u;
      top[i] = static_cast<int16_t>((seed >> 16) & 0xFFu);
      bot[i] = static_cast<int16_t>((seed >> 24) & 0xFFu);
      eva[i] = static_cast<int16_t>((seed >> 8) % 17u);
      evb[i] = static_cast<int16_t>((seed >> 12) % 17u);
    }
    ref.blendLayersAlpha(N, top.data() + 3, bot.data() + 3, eva.data() + 3,
                         evb.data() + 3, refOut.data());
    for (Backend b : backends) {
      if (!isBackendAvailable(b))
        continue;
      std::fill(out.begin(), out.end(), -1);
      getOps(b).blendLayersAlpha(N, top.data() + 3, bot.data() + 3,
                                 eva.data() + 3, evb.data() + 3, out.data());
      int mismatch = 0;
      for (size_t i = 0; i < N; ++i) {
        if (out[i] != refOut[i])
          ++mismatch;
      }
      expect(mismatch == 0, "blendLayersAlpha must match Scalar bit-exactly");
    }
  }

  // 3. applyColorMatrixSoA（非对齐 + 奇数长度 1005）
  {
    constexpr size_t N = 1005;
    std::vector<float> inR(N + 3), inG(N + 3), inB(N + 3);
    uint32_t seed = 99991u;
    for (size_t i = 0; i < N + 3; ++i) {
      inR[i] = (nextRand(seed) + 1.0f) * 0.5f;
      inG[i] = (nextRand(seed) + 1.0f) * 0.5f;
      inB[i] = (nextRand(seed) + 1.0f) * 0.5f;
    }
    const float mat[9] = {0.85f, 0.12f, 0.03f, 0.06f, 0.78f,
                          0.16f, 0.05f, 0.14f, 0.81f};
    const float bias[3] = {0.01f, -0.02f, 0.015f};
    std::vector<float> rRef(N), gRef(N), bRef(N), rOut(N), gOut(N), bOut(N);
    ref.applyColorMatrixSoA(N, inR.data() + 1, inG.data() + 1, inB.data() + 1,
                            mat, bias, rRef.data(), gRef.data(), bRef.data());
    for (Backend b : backends) {
      if (!isBackendAvailable(b))
        continue;
      getOps(b).applyColorMatrixSoA(N, inR.data() + 1, inG.data() + 1,
                                    inB.data() + 1, mat, bias, rOut.data(),
                                    gOut.data(), bOut.data());
      float maxErr = 0.0f;
      for (size_t i = 0; i < N; ++i) {
        maxErr = std::max(maxErr, std::fabs(rOut[i] - rRef[i]));
        maxErr = std::max(maxErr, std::fabs(gOut[i] - gRef[i]));
        maxErr = std::max(maxErr, std::fabs(bOut[i] - bRef[i]));
      }
      expect(maxErr < 1e-4f, "applyColorMatrixSoA error exceeded tolerance");
    }
  }

  // 4. gemmFP32（奇异尺寸 M=37, N=53, K=19 及跨 K 切片 K=273）与 separableConv2D
  {
    auto checkGemm = [&](int M, int N, int K) {
      std::vector<float> A(M * K), B(K * N), Cref(M * N), C(M * N);
      uint32_t seed = static_cast<uint32_t>(M * 131 + K);
      for (auto &v : A)
        v = nextRand(seed);
      for (auto &v : B)
        v = nextRand(seed);
      ref.gemmFP32(M, N, K, A.data(), K, B.data(), N, Cref.data(), N);
      for (Backend b : backends) {
        if (!isBackendAvailable(b))
          continue;
        std::fill(C.begin(), C.end(), 0.0f);
        getOps(b).gemmFP32(M, N, K, A.data(), K, B.data(), N, C.data(), N);
        float maxErr = 0.0f;
        for (int i = 0; i < M * N; ++i)
          maxErr = std::max(maxErr, std::fabs(C[i] - Cref[i]));
        expect(maxErr < 1e-3f, "gemmFP32 error exceeded tolerance");
      }
    };
    checkGemm(37, 53, 19);
    checkGemm(37, 53, 273);

    constexpr int SH = 35, SW = 49, DH = 67, DW = 99;
    std::vector<float> src(SH * SW), wV(DH * SH), wH(SW * DW),
        scratch(DH * SW), dstRef(DH * DW), dst(DH * DW);
    uint32_t seed = 7777u;
    for (auto &v : src)
      v = nextRand(seed);
    for (auto &v : wV)
      v = nextRand(seed) * 0.1f;
    for (auto &v : wH)
      v = nextRand(seed) * 0.1f;
    separableConv2D(Backend::Scalar, SH, SW, DH, DW, src.data(), wV.data(),
                    wH.data(), scratch.data(), dstRef.data());
    for (Backend b : backends) {
      if (!isBackendAvailable(b))
        continue;
      separableConv2D(b, SH, SW, DH, DW, src.data(), wV.data(), wH.data(),
                      scratch.data(), dst.data());
      float maxErr = 0.0f;
      for (int i = 0; i < DH * DW; ++i)
        maxErr = std::max(maxErr, std::fabs(dst[i] - dstRef[i]));
      expect(maxErr < 1e-3f, "separableConv2D error exceeded tolerance");
    }
  }

  // 5. mixAudioChannels（2194 样本）与 resampleFIR（735 输出样本 x 64 taps + 奇数 23 taps）
  {
    constexpr int S = 2194;
    std::vector<float> ch6(6 * S), outLRef(S), outRRef(S), outL(S), outR(S);
    float mix[12];
    uint32_t seed = 2026u;
    for (auto &v : ch6)
      v = nextRand(seed);
    for (auto &v : mix)
      v = nextRand(seed);
    ref.mixAudioChannels(S, ch6.data(), mix, outLRef.data(), outRRef.data());
    for (Backend b : backends) {
      if (!isBackendAvailable(b))
        continue;
      getOps(b).mixAudioChannels(S, ch6.data(), mix, outL.data(), outR.data());
      float maxErr = 0.0f;
      for (int i = 0; i < S; ++i) {
        maxErr = std::max(maxErr, std::fabs(outL[i] - outLRef[i]));
        maxErr = std::max(maxErr, std::fabs(outR[i] - outRRef[i]));
      }
      expect(maxErr < 1e-4f, "mixAudioChannels error exceeded tolerance");
    }

    auto checkFIR = [&](int outN, int taps) {
      std::vector<float> inPad(S + taps + 16), coeffs(outN * taps),
          outRef(outN), outRes(outN);
      std::vector<int> offsets(outN);
      for (auto &v : inPad)
        v = nextRand(seed);
      for (auto &v : coeffs)
        v = nextRand(seed) * 0.05f;
      for (int i = 0; i < outN; ++i)
        offsets[i] = (i * 29) % S;
      ref.resampleFIR(outN, taps, inPad.data(), offsets.data(), coeffs.data(),
                      outRef.data());
      for (Backend b : backends) {
        if (!isBackendAvailable(b))
          continue;
        getOps(b).resampleFIR(outN, taps, inPad.data(), offsets.data(),
                              coeffs.data(), outRes.data());
        float maxErr = 0.0f;
        for (int i = 0; i < outN; ++i)
          maxErr = std::max(maxErr, std::fabs(outRes[i] - outRef[i]));
        expect(maxErr < 1e-4f, "resampleFIR error exceeded tolerance");
      }
    };
    checkFIR(735, 64);
    checkFIR(735, 23);
  }

  // 6. PerfStats 耗时计数归类验证（Auto 2D卷积->AMX, Auto混音->NEON, NEON卷积->NEON）
  {
    resetPerfStats();
    constexpr int SH = 16, SW = 16, DH = 32, DW = 32;
    std::vector<float> src(SH * SW, 1.0f), wV(DH * SH, 1.0f / SH),
        wH(SW * DW, 1.0f / SW), scratch(DH * SW), dst(DH * DW);
    separableConv2D(Backend::Auto, SH, SW, DH, DW, src.data(), wV.data(),
                    wH.data(), scratch.data(), dst.data());
    PerfStats s1 = getPerfStats();
    expect(s1.amxCalls >= 1 && s1.amxTimeNs > 0,
           "Auto separableConv2D should increment AMX PerfStats");

    separableConv2D(Backend::NEON, SH, SW, DH, DW, src.data(), wV.data(),
                    wH.data(), scratch.data(), dst.data());
    PerfStats s2 = getPerfStats();
    expect(s2.neonCalls >= 1 && s2.neonTimeNs > 0,
           "NEON separableConv2D should increment NEON PerfStats");
  }

  std::cout << "Accel Backends Passed!" << std::endl;
}

void testPPUBlendAndColorAndUpscale() {
  std::cout << "Testing PPU Alpha/Brightness, LCD Color & AMX Lanczos-3..."
            << std::endl;
  using namespace Core::Accel;

  auto bus = std::make_shared<Bus>();
  PPU ppu(bus);
  std::vector<uint32_t> line(240, 0);

  // 1. Alpha Blending (Mode 1): BG0 (红色, 1st) 覆盖 BG1 (蓝色, 2nd), EVA=8, EVB=8
  bus->write16(0x04000000, 0x0300); // Mode 0, 开启 BG0 + BG1
  bus->write16(0x04000008, 0x1000); // BG0CNT: priority 0, SBB 16, CBB 0
  bus->write16(0x0400000A, 0x1101); // BG1CNT: priority 1, SBB 17, CBB 0
  bus->write16(0x04000050, 0x0241); // BLDCNT: Mode=1, 1st=BG0(0x01), 2nd=BG1(0x02<<8)
  bus->write16(0x04000052, 0x0808); // BLDALPHA: EVA=8, EVB=8

  // 写入 Tile #1（4bpp 全像素 1）与 Tile #2（4bpp 全像素 2）
  for (int row = 0; row < 8; ++row) {
    bus->write32(0x06000020 + row * 4, 0x11111111u);
    bus->write32(0x06000040 + row * 4, 0x22222222u);
  }
  bus->write16(0x06000000 + 16 * 2048, 0x0001u); // BG0 (0,0) -> Tile #1
  bus->write16(0x06000000 + 17 * 2048, 0x0002u); // BG1 (0,0) -> Tile #2
  bus->write16(0x05000000, 0x0000u);             // Backdrop Black
  bus->write16(0x05000002, 0x001Fu);             // pal 1: Red (255,0,0)
  bus->write16(0x05000004, 0x7C00u);             // pal 2: Blue (0,0,255)

  ppu.renderScanline(0, line.data());
  const uint32_t alphaPx = line[0];
  const int alphaR = static_cast<int>(alphaPx & 0xFFu);
  const int alphaG = static_cast<int>((alphaPx >> 8) & 0xFFu);
  const int alphaB = static_cast<int>((alphaPx >> 16) & 0xFFu);
  expect(std::abs(alphaR - 127) <= 1 && alphaG == 0 &&
             std::abs(alphaB - 127) <= 1,
         "Mode 1 Alpha blend (Red+Blue 50/50) should yield (127,0,127)");

  // 2. Semi-transparent OBJ 强制混合 & 两颗 OBJ 不互为 Bottom
  bus->write16(0x04000000, 0x1200); // Mode 0, BG1 + OBJ
  bus->write16(0x04000050, 0x0200); // BLDCNT: Mode=0, 2nd Target = BG1
  bus->write16(0x04000052, 0x0808); // EVA=8, EVB=8
  // OBJ Tile #0（4bpp 全像素 1），使用 OBJ pal 1 = Green (0,255,0)
  for (int row = 0; row < 8; ++row) {
    bus->write32(0x06010000 + row * 4, 0x11111111u);
  }
  bus->write16(0x05000202, 0x03E0u); // OBJ pal 1: Green
  bus->write16(0x05000204, 0x7FFFu); // OBJ pal 2: White
  // OBJ 0：半透明 Green (gfxMode=1 -> 0x0400), Y=0, X=0
  bus->write16(0x07000000, 0x0400u);
  bus->write16(0x07000002, 0x0000u);
  bus->write16(0x07000004, 0x0000u);
  // OBJ 1：普通 OBJ 叠加在同一坐标但优先级较低（不应作为 Bottom 破坏混合）
  for (int row = 0; row < 8; ++row) {
    bus->write32(0x06010020 + row * 4, 0x22222222u);
  }
  bus->write16(0x07000008, 0x0000u);
  bus->write16(0x0700000A, 0x0000u);
  bus->write16(0x0700000C, 0x0401u); // Tile 1, prio 1

  ppu.renderScanline(0, line.data());
  const uint32_t semiPx = line[0];
  const int semiR = static_cast<int>(semiPx & 0xFFu);
  const int semiG = static_cast<int>((semiPx >> 8) & 0xFFu);
  const int semiB = static_cast<int>((semiPx >> 16) & 0xFFu);
  expect(semiR == 0 && std::abs(semiG - 127) <= 1 &&
             std::abs(semiB - 127) <= 1,
         "Semi-transparent OBJ must blend with BG1 without lower OBJ leaking");

  // 3. Brightness Increase / Decrease (Mode 2 / Mode 3)
  bus->write16(0x04000000, 0x0200); // Mode 0, BG1 (Blue)
  bus->write16(0x04000050, 0x0082); // BLDCNT: Mode=2 (Increase), 1st=BG1
  bus->write16(0x04000054, 0x0008); // EVY=8
  ppu.renderScanline(0, line.data());
  const uint32_t incPx = line[0];
  const int incR = static_cast<int>(incPx & 0xFFu);
  const int incG = static_cast<int>((incPx >> 8) & 0xFFu);
  const int incB = static_cast<int>((incPx >> 16) & 0xFFu);
  expect(std::abs(incR - 127) <= 1 && std::abs(incG - 127) <= 1 && incB == 255,
         "Brightness increase EVY=8 on Blue should yield (~127,~127,255)");

  bus->write16(0x04000050, 0x00C2); // BLDCNT: Mode=3 (Decrease), 1st=BG1
  ppu.renderScanline(0, line.data());
  const uint32_t decPx = line[0];
  const int decR = static_cast<int>(decPx & 0xFFu);
  const int decG = static_cast<int>((decPx >> 8) & 0xFFu);
  const int decB = static_cast<int>((decPx >> 16) & 0xFFu);
  expect(decR == 0 && decG == 0 && std::abs(decB - 127) <= 1,
         "Brightness decrease EVY=8 on Blue should yield (0,0,~127)");

  // 关闭混合避免影响后续测试
  bus->write16(0x04000050, 0x0000);

  // 4. GBA LCD 色彩矩阵校准验证
  {
    std::vector<uint32_t> frame(240 * 160, 0);
    frame[0] = 0xFF000000u; // Black
    frame[1] = 0xFFFFFFFFu; // White
    frame[2] = 0xFF0000FFu; // Red
    ppu.applyColorCorrectionFrame(frame.data(), 240, 160, 240);
    expect(frame[0] == 0xFF000000u, "LCD color matrix must keep black at 0");
    const uint32_t w = frame[1];
    expect(std::abs(static_cast<int>(w & 0xFFu) - 255) <= 1 &&
               std::abs(static_cast<int>((w >> 8) & 0xFFu) - 255) <= 1 &&
               std::abs(static_cast<int>((w >> 16) & 0xFFu) - 255) <= 1,
           "LCD color matrix must keep white balanced");
    const uint32_t redOut = frame[2];
    const int rr = static_cast<int>(redOut & 0xFFu);
    const int rg = static_cast<int>((redOut >> 8) & 0xFFu);
    const int rb = static_cast<int>((redOut >> 16) & 0xFFu);
    expect(std::abs(rr - static_cast<int>(std::lround(0.82f * 255.0f))) <= 1 &&
               std::abs(rg - static_cast<int>(std::lround(0.04f * 255.0f))) <= 1 &&
               std::abs(rb - static_cast<int>(std::lround(0.06f * 255.0f))) <= 1,
           "LCD color matrix must transform pure red accurately");
  }

  // 5. AMX 2D 可分离卷积 3x 超分（PixelSharp 零模糊验证 + LCDGrid/Lanczos3 + 五后端对比）
  {
    std::vector<uint32_t> src(240 * 160);
    for (int y = 0; y < 160; ++y) {
      for (int x = 0; x < 240; ++x) {
        if (y < 80 && x < 120) {
          src[y * 240 + x] = 0xFF804020u; // 纯色象限用于验证零亮度漂移
        } else {
          uint32_t v = ((x ^ y) & 1) ? 0xFFE0A060u : 0xFF204080u;
          src[y * 240 + x] = v;
        }
      }
    }

    const Backend prev = getActiveBackend();
    std::vector<uint32_t> refDst(720 * 480, 0), dst(720 * 480, 0);

    // 5A. 默认 PixelSharp：整数倍 3x 下每个 3x3 块必须严格等于原棋盘格像素（零模糊零振铃）
    setActiveBackend(Backend::Scalar);
    ppu.postProcessAndUpscale(src.data(), 240, refDst.data(), 720, 480, 720,
                              false, PPU::UpscaleFilter::PixelSharp);
    int sharpBlockErr = 0;
    for (int sy = 80; sy < 90; ++sy) {
      for (int sx = 120; sx < 130; ++sx) {
        uint32_t expectedPx = src[sy * 240 + sx];
        for (int dy = 0; dy < 3; ++dy) {
          for (int dx = 0; dx < 3; ++dx) {
            if (refDst[(sy * 3 + dy) * 720 + (sx * 3 + dx)] != expectedPx)
              ++sharpBlockErr;
          }
        }
      }
    }
    expect(sharpBlockErr == 0,
           "PixelSharp 3x upscale must keep every 3x3 block crisp and identical to source");

    const Backend testBends[] = {Backend::NEON, Backend::Accelerate,
                                 Backend::AMXDirect, Backend::Auto};
    for (Backend b : testBends) {
      if (!isBackendAvailable(b))
        continue;
      setActiveBackend(b);
      std::fill(dst.begin(), dst.end(), 0);
      ppu.postProcessAndUpscale(src.data(), 240, dst.data(), 720, 480, 720,
                                false, PPU::UpscaleFilter::PixelSharp);
      int maxChannelDiff = 0;
      for (size_t i = 0; i < dst.size(); ++i) {
        for (int s = 0; s < 24; s += 8) {
          int a = static_cast<int>((refDst[i] >> s) & 0xFFu);
          int bCh = static_cast<int>((dst[i] >> s) & 0xFFu);
          maxChannelDiff = std::max(maxChannelDiff, std::abs(a - bCh));
        }
      }
      expect(maxChannelDiff <= 1,
             "PixelSharp upscale backend output must match Scalar within +-1");
    }

    // 5B. LCDGrid 与 Lanczos3 一致性与纯色亮度保持验证
    const PPU::UpscaleFilter extraFilters[] = {PPU::UpscaleFilter::LCDGrid,
                                               PPU::UpscaleFilter::Lanczos3};
    for (PPU::UpscaleFilter f : extraFilters) {
      setActiveBackend(Backend::Scalar);
      ppu.postProcessAndUpscale(src.data(), 240, refDst.data(), 720, 480, 720,
                                false, f);
      if (f == PPU::UpscaleFilter::Lanczos3) {
        const uint32_t midPx = refDst[120 * 720 + 180];
        expect(std::abs(static_cast<int>(midPx & 0xFFu) - 0x20) <= 1 &&
                   std::abs(static_cast<int>((midPx >> 8) & 0xFFu) - 0x40) <= 1 &&
                   std::abs(static_cast<int>((midPx >> 16) & 0xFFu) - 0x80) <= 1,
               "Lanczos-3 3x upscale must preserve flat region brightness");
      }
      for (Backend b : testBends) {
        if (!isBackendAvailable(b))
          continue;
        setActiveBackend(b);
        std::fill(dst.begin(), dst.end(), 0);
        ppu.postProcessAndUpscale(src.data(), 240, dst.data(), 720, 480, 720,
                                  false, f);
        int maxChannelDiff = 0;
        for (size_t i = 0; i < dst.size(); ++i) {
          for (int s = 0; s < 24; s += 8) {
            int a = static_cast<int>((refDst[i] >> s) & 0xFFu);
            int bCh = static_cast<int>((dst[i] >> s) & 0xFFu);
            maxChannelDiff = std::max(maxChannelDiff, std::abs(a - bCh));
          }
        }
        expect(maxChannelDiff <= 1,
               "LCDGrid/Lanczos3 upscale backend output must match Scalar within +-1");
      }
    }
    setActiveBackend(prev);
  }

  // 6. 批处理仿射网格 generateAffineGridBatch 验证
  {
    bus->write16(0x04000000, 0x0402); // Mode 2, BG2
    bus->write16(0x0400000C, 0x2000); // size 128x128, wrap=1
    bus->write16(0x04000020, 0x0140); // PA = 1.25
    bus->write16(0x04000022, 0x0040); // PB = 0.25
    bus->write16(0x04000024, 0xFFC0); // PC = -0.25
    bus->write16(0x04000026, 0x0100); // PD = 1.0
    bus->write32(0x04000028, 0x00000200);
    bus->write32(0x0400002C, 0x00000300);

    for (int l = 0; l < 16; ++l) {
      ppu.renderScanline(l, line.data());
    }
    std::vector<int32_t> batchX(16 * 240), batchY(16 * 240);
    ppu.generateAffineGridBatch(2, 0, 16, batchX.data(), batchY.data());
    // 第 0 行 (line=0, x=8): tx = floor(2.0 + 1.25*8) = 12, ty = floor(3.0 - 0.25*8) = 1
    expect(batchX[8] == 12 && batchY[8] == 1,
           "generateAffineGridBatch row 0 col 8 mismatch");
    // 第 8 行 (line=8, x=4): curX = 2.0 + 0.25*8 = 4.0, tx = floor(4.0 + 5.0) = 9
    //                       curY = 3.0 + 1.0*8 = 11.0, ty = floor(11.0 - 1.0) = 10
    expect(batchX[8 * 240 + 4] == 9 && batchY[8 * 240 + 4] == 10,
           "generateAffineGridBatch row 8 col 4 mismatch");
  }

  std::cout << "PPU Alpha/Brightness, LCD Color & AMX Lanczos-3 Passed!"
            << std::endl;
}

void testAPUAntiAliasingAndContinuity() {
  std::cout << "Testing APU 64-Tap FIR Anti-Aliasing & Frame Continuity..."
            << std::endl;
  using namespace Core::Accel;
  constexpr uint32_t base = 0x04000000;

  // 1. 跨帧无缝连续性与精确采样率 (DirectSound A 恒定直流值 64)
  {
    APU apu;
    apu.write16(base + 0x084, 0x0080); // SOUNDCNT_X Master Enable
    apu.write16(base + 0x082, 0x0304); // DS A 100%, L+R
    apu.write32(base + 0x0A0, 0x40404040u);
    apu.onTimerOverflow(0); // 弹出一个样值 64 (lastSample = 64 -> 0.50 -> * 0.50 = 0.25)

    // 跑 60 帧，每帧 280,896 周期（对应 1.0045 秒 GBA 时间）
    for (int f = 0; f < 60; ++f) {
      apu.step(280'896);
      apu.flushFrame();
    }
    const auto &buf = apu.getBuffer();
    const size_t pairs = buf.size() / 2;
    expect(pairs >= 44'220 && pairs <= 44'380,
           "APU 60 frames output sample pairs should track ~44,301 Hz ratio");

    // 跳过前 100 对 FIR 启动瞬态，后续所有立体声样本应对齐直流期望 ~8192 无掉零毛刺
    int16_t minSteady = 32767, maxSteady = -32768;
    for (size_t i = 100; i < pairs; ++i) {
      minSteady = std::min(minSteady, buf[i * 2]);
      maxSteady = std::max(maxSteady, buf[i * 2]);
      expect(buf[i * 2] == buf[i * 2 + 1],
             "Equal L+R DirectSound routing must yield identical L/R samples");
    }
    expect(minSteady >= 8185 && maxSteady <= 8199,
           "APU steady-state DC response across 60 frame boundaries must stay flat");
  }

  // 2. 高频 Nyquist 混叠抑制测试（131,072 Hz 交替方波 -> 44.1 kHz 低通衰减小于 3%）
  {
    APU apu;
    apu.write16(base + 0x084, 0x0080);
    apu.write16(base + 0x082, 0x0304);

    // 交替推送 +120 / -120，每 128 周期翻转一次（65.536 kHz 纯高频阻塞信号）
    for (int step = 0; step < 4096; ++step) {
      int8_t val = (step & 1) ? static_cast<int8_t>(120) : static_cast<int8_t>(-120);
      uint32_t packed = static_cast<uint8_t>(val) * 0x01010101u;
      apu.write32(base + 0x0A0, packed);
      apu.onTimerOverflow(0);
      apu.step(128);
    }
    apu.flushFrame();
    const auto &buf = apu.getBuffer();
    expect(buf.size() > 600, "Nyquist rejection test must emit audio samples");

    int peakSteady = 0;
    // 跳过前 120 样本阶跃启动瞬态后检查稳态峰峰值衰减（理想直流参考幅度 ~15360）
    for (size_t i = 240; i < buf.size(); ++i) {
      peakSteady = std::max(peakSteady, std::abs(static_cast<int>(buf[i])));
    }
    expect(peakSteady < 450,
           "64-tap windowed-sinc FIR must attenuate 65.5 kHz signal by >30 dB");
  }

  // 3. 多声道（Square1 + Square2 + DS A）在 Auto 与 Scalar 后端间一致性验证
  {
    auto runSeq = [](Backend b) {
      const Backend prev = getActiveBackend();
      setActiveBackend(b);
      APU apu;
      apu.write16(base + 0x084, 0x0080);
      apu.write16(base + 0x080, 0xFF77); // PSG 全部声道 L+R 最大音量
      apu.write16(base + 0x082, 0x0306); // PSG 100% + DS A 100% L+R
      apu.write16(base + 0x062, 0xF080); // Square 1
      apu.write16(base + 0x064, 0x8400);
      apu.write16(base + 0x068, 0xE040); // Square 2
      apu.write16(base + 0x06C, 0x8520);
      apu.write32(base + 0x0A0, 0x20E020E0u);
      for (int f = 0; f < 4; ++f) {
        apu.onTimerOverflow(0);
        apu.step(70'224);
      }
      apu.flushFrame();
      setActiveBackend(prev);
      return apu.getBuffer();
    };

    auto ref = runSeq(Backend::Scalar);
    auto opt = runSeq(Backend::Auto);
    expect(ref.size() == opt.size() && !ref.empty(),
           "APU Scalar vs Auto output sample counts must match");
    int maxDiff = 0;
    for (size_t i = 0; i < std::min(ref.size(), opt.size()); ++i) {
      maxDiff = std::max(maxDiff, std::abs(ref[i] - opt[i]));
    }
    expect(maxDiff <= 2,
           "APU Auto backend output must match Scalar within +-2 LSB");
  }

  // 4. 动态速率微调（DRC）验证：按 60.0 / 59.7275 锁相跑 60 帧精确产出 ~44,100 立体声对
  {
    APU apu;
    apu.write16(base + 0x084, 0x0080);
    apu.write16(base + 0x082, 0x0304);
    apu.write32(base + 0x0A0, 0x40404040u);
    apu.onTimerOverflow(0);
    apu.setDynamicRateRatio(60.0 / 59.7275);
    for (int f = 0; f < 60; ++f) {
      apu.step(280'896);
      apu.flushFrame();
    }
    const auto &buf = apu.getBuffer();
    const size_t pairs = buf.size() / 2;
    expect(pairs >= 44'050 && pairs <= 44'150,
           "APU DRC rate 60/59.7275 must lock 60 frames output to ~44,100 pairs");
    int16_t minSteady = 32767, maxSteady = -32768;
    for (size_t i = 100; i < pairs; ++i) {
      minSteady = std::min(minSteady, buf[i * 2]);
      maxSteady = std::max(maxSteady, buf[i * 2]);
    }
    expect(minSteady >= 8185 && maxSteady <= 8199,
           "APU DRC must keep steady-state DC flat without artifacts");
  }

  std::cout << "APU 64-Tap FIR Anti-Aliasing & Frame Continuity Passed!"
            << std::endl;
}

void testSaveAndLoadState() {
  std::cout << "Testing Save State / Load State (CPU/Bus/APU/Backup/PPU)..."
            << std::endl;

  // 构造带 SRAM_V 标识的测试 ROM：每轮自增 R2、写入 IWRAM/EWRAM、滚动屏幕偏移
  std::vector<uint8_t> rom(4096, 0);
  auto put32 = [&](size_t off, uint32_t v) {
    rom[off + 0] = v & 0xFF;
    rom[off + 1] = (v >> 8) & 0xFF;
    rom[off + 2] = (v >> 16) & 0xFF;
    rom[off + 3] = (v >> 24) & 0xFF;
  };
  put32(0x00, 0xE3A00403u); // MOV R0, #0x03000000 (IWRAM)
  put32(0x04, 0xE3A01402u); // MOV R1, #0x02000000 (EWRAM)
  put32(0x08, 0xE3A02001u); // MOV R2, #1
  put32(0x0C, 0xE2822003u); // ADD R2, R2, #3  (循环起点 0x0800000C)
  put32(0x10, 0xE5802000u); // STR R2, [R0]
  put32(0x14, 0xE5812000u); // STR R2, [R1]
  put32(0x18, 0xEAFFFFFBu); // B 0x0800000C
  std::memcpy(rom.data() + 0x200, "SRAM_V113", 9);

  GBA gba;
  gba.setROMPath("/tmp/gbaemu_savestate_unit.gba");
  gba.loadROM(rom);
  gba.reset();
  auto &bus = gba.getBus();

  // 初始化屏幕（Mode 0, BG0）、调色板、Timer0 与卡带 SRAM 字节
  bus.write16(0x04000000, 0x0100u);
  bus.write16(0x04000008, 0x0800u);
  bus.write16(0x05000002, 0x001Fu);
  bus.write32(0x06000020, 0x11111111u);
  bus.write16(0x06004000, 0x0001u);
  bus.write16(0x04000100, 0xFF00u);
  bus.write16(0x04000102, 0x0080u);
  bus.write8(0x0E000042, 0x5Au);

  std::vector<uint32_t> frameTmp(240 * 160, 0);
  for (int f = 0; f < 10; ++f) {
    gba.stepFrame(frameTmp.data(), 240 * 4);
    gba.getAPU().clearBuffer();
  }

  // 在第 10 帧保存即时存档
  std::vector<uint8_t> stateBytes;
  expect(gba.saveStateToBytes(stateBytes) && stateBytes.size() > 400000,
         "saveStateToBytes must produce complete binary snapshot");

  // 再跑 10 帧并记录基准状态与帧输出
  std::vector<uint32_t> expectedFrame(240 * 160, 0);
  for (int f = 0; f < 10; ++f) {
    gba.stepFrame(expectedFrame.data(), 240 * 4);
    gba.getAPU().clearBuffer();
  }
  const uint32_t expectedR2 = gba.getCPU().getRegister(2);
  const uint32_t expectedPC = gba.getCPU().getPC();
  const uint32_t expectedIWRAM = bus.read32(0x03000000);
  const uint32_t expectedEWRAM = bus.read32(0x02000000);

  // 故意修改内存、调色板和 SRAM 污染现场
  bus.write8(0x0E000042, 0xEEu);
  bus.write16(0x05000002, 0x7C00u);
  bus.write32(0x03000000, 0xDEADBEEFu);

  // 读回第 10 帧即时存档并复跑 10 帧，对比必须位精确一致
  std::string errMsg;
  expect(gba.loadStateFromBytes(stateBytes, &errMsg),
         "loadStateFromBytes must succeed on valid snapshot");
  expect(bus.read8(0x0E000042) == 0x5Au,
         "loadState must restore cartridge SRAM contents");

  std::vector<uint32_t> replayedFrame(240 * 160, 0);
  for (int f = 0; f < 10; ++f) {
    gba.stepFrame(replayedFrame.data(), 240 * 4);
    gba.getAPU().clearBuffer();
  }
  expect(gba.getCPU().getRegister(2) == expectedR2 &&
             gba.getCPU().getPC() == expectedPC &&
             bus.read32(0x03000000) == expectedIWRAM &&
             bus.read32(0x02000000) == expectedEWRAM,
         "Replaying after loadState must produce bit-exact CPU and RAM state");
  expect(expectedFrame == replayedFrame,
         "Replaying after loadState must produce identical PPU framebuffer");

  // 验证文件存读档（槽位路径）与自动清理
  const std::string slotPath = "/tmp/gbaemu_unit_slot1.gbastate";
  expect(gba.saveStateToFile(slotPath, &errMsg),
         "saveStateToFile must write snapshot to disk");
  expect(gba.loadStateFromFile(slotPath, &errMsg),
         "loadStateFromFile must restore snapshot from disk");
  std::remove(slotPath.c_str());

  // 验证破坏校验和与更换 ROM 时必须拒绝加载，且不破坏现存状态
  std::vector<uint8_t> corrupted = stateBytes;
  corrupted.back() ^= 0xFFu;
  expect(!gba.loadStateFromBytes(corrupted, &errMsg),
         "Corrupted save state checksum must be rejected");
  expect(bus.read32(0x03000000) == expectedIWRAM,
         "Failed loadState must not corrupt current emulator state");

  std::vector<uint8_t> otherRom(4096, 0xABu);
  put32(0x00, 0xEAFFFFFEu);
  GBA otherGba;
  otherGba.loadROM(otherRom);
  otherGba.reset();
  expect(!otherGba.loadStateFromBytes(stateBytes, &errMsg),
         "Save state from different ROM must be rejected by fingerprint check");

  std::cout << "Save State / Load State Passed!" << std::endl;
}

void testPPUAffineObjAndWindows() {
  std::cout << "Testing PPU Affine OBJ, Double-Size & GBA Windows..."
            << std::endl;
  auto bus = std::make_shared<Bus>();
  PPU ppu(bus);
  std::vector<uint32_t> line(240, 0);

  // 准备 OBJ Tile #0（仅左上角 (0,0) 为 pal 1 其余透明）与 Tile #1（全部填 pal 2）
  bus->write8(0x06010000, 0x01u); // (0,0) = 1
  for (int row = 0; row < 8; ++row) {
    bus->write32(0x06010020 + row * 4, 0x22222222u);
  }
  bus->write16(0x05000000, 0x0000u); // Backdrop: Black
  bus->write16(0x05000202, 0x001Fu); // OBJ pal 1: Red
  bus->write16(0x05000204, 0x03E0u); // OBJ pal 2: Green

  // 1. Affine OBJ 90 度旋转（使用 affIdx=12 使 attr1 bit12==1，回归原误判 hFlip 的缺陷）
  //    8x8 精灵置于 (0,0)，中心为 (4,4)。取 PA=0, PB=256, PC=-256, PD=0：
  //    line=1 (dy=-3) -> fx = 256*(-3) + 1024 = 256 (texX=1)；
  //    col=7  (dx=+3) -> fy = -256*(3) + 1024 = 256 (texY=1) -> 采样 texel(1,1)！
  //    若错误读了 hFlip，x=7 的像素实际会来自非仿射 texel(0,1) 而非 texel(1,1)！
  //    设 texel(1, 1) = pal 1 (Red)，row=1, col=1 在 4bpp 字节 row*4+(col>>1)=4，高 4 位 = 0x10！
  bus->write8(0x06010004, 0x10u); // row 1: texel(0,1)=0, texel(1,1)=1
  bus->write16(0x04000000, 0x1040u); // Mode 0, OBJ enable, 1D
  bus->write16(0x07000000, 0x0100u); // Y=0, objMode=1 (Affine), gfx=0, 8x8
  bus->write16(0x07000002, static_cast<uint16_t>((12 << 9) | 0)); // affIdx=12, X=0
  bus->write16(0x07000004, 0x0000u); // Tile #0
  bus->write16(0x07000000 + 12 * 32 + 6, 0);
  bus->write16(0x07000000 + 12 * 32 + 14, 256);
  bus->write16(0x07000000 + 12 * 32 + 22, static_cast<uint16_t>(-256));
  bus->write16(0x07000000 + 12 * 32 + 30, 0);

  ppu.renderScanline(1, line.data());
  expect(line[7] == 0xFF0000FFu && line[0] == 0xFF000000u,
         "Affine OBJ 90deg rotation with affIdx=12 must place texel(1,1) at (7,1)");

  // 2. Hidden OBJ (objMode=2) 必须完全不绘制，Double-Size Affine (objMode=3) 必须扩大到 16x16 包围盒
  bus->write16(0x07000000, 0x0200u); // objMode=2 Hidden
  ppu.renderScanline(0, line.data());
  expect(line[7] == 0xFF000000u, "Hidden objMode=2 sprite must not render");

  // Double-Size 2x 放大：PA=128, PD=128，8x8 -> 16x16 (X=0, Y=0)，Tile #1 全绿
  bus->write16(0x07000000, 0x0300u); // objMode=3 Double-Size Affine
  bus->write16(0x07000002, 0x0000u); // affIdx=0, X=0
  bus->write16(0x07000004, 0x0001u); // Tile #1 (all green)
  bus->write16(0x07000000 + 6, 128);
  bus->write16(0x07000000 + 14, 0);
  bus->write16(0x07000000 + 22, 0);
  bus->write16(0x07000000 + 30, 128);
  ppu.renderScanline(12, line.data());
  expect(line[12] == 0xFF00FF00u,
         "Double-Size Affine objMode=3 sprite must cover 16x16 box up to x=15,y=15");

  // 3. OBJ Window 遮罩 (gfxMode=2) 验证：遮罩精灵自身隐形且能准确裁掉重叠的普通精灵
  bus->write16(0x04000000, 0x9040u); // OBJ + OBJWIN enable
  bus->write16(0x0400004A, 0x2F3Fu); // WINOUT: 外部全开(0x3F), OBJWIN内关闭OBJ(0x2F)
  // OAM[0]: gfxMode=2 隐形遮罩 Tile #1 (0..7, 0..7)
  bus->write16(0x07000000, 0x0800u); // objMode=0, gfxMode=2 (OBJWIN), Y=0
  bus->write16(0x07000002, 0x0000u); // X=0
  bus->write16(0x07000004, 0x0001u); // Tile #1 全不透明
  // OAM[1]: 普通可见绿精灵 (0..15, 0..7, 16x8)，需要前 2 个连续 tile (#1 和 #2) 全非零！
  for (int row = 0; row < 8; ++row) {
    bus->write32(0x06010040 + row * 4, 0x22222222u);
  }
  bus->write16(0x07000008, 0x4000u); // shape=1 (16x8), gfxMode=0, Y=0
  bus->write16(0x0700000A, 0x0000u); // X=0
  bus->write16(0x0700000C, 0x0001u); // Tile #1 (#1,#2)

  ppu.renderScanline(0, line.data());
  expect(line[3] == 0xFF000000u && line[10] == 0xFF00FF00u,
         "OBJWIN mask must be invisible and clip overlapping OBJ while preserving outside OBJ");

  // 4. WIN0 矩形窗口裁剪 BG0 验证
  bus->write16(0x04000000, 0x2100u); // Mode 0, BG0 + WIN0
  bus->write16(0x04000008, 0x1000u); // BG0CNT: SBB 16
  for (int r = 0; r < 8; ++r)
    bus->write32(0x06000020 + r * 4, 0x11111111u);
  bus->write16(0x06000000 + 16 * 2048, 0x0001u);
  bus->write16(0x06000000 + 16 * 2048 + 2, 0x0001u);
  bus->write16(0x05000002, 0x7C00u); // BG pal 1: Blue
  bus->write16(0x04000040, 0x0004u); // WIN0H: [0, 4)
  bus->write16(0x04000044, 0x0008u); // WIN0V: [0, 8)
  bus->write16(0x04000048, 0x003Eu); // WININ: WIN0 内屏蔽 BG0 (bit0=0)
  bus->write16(0x0400004A, 0x003Fu); // WINOUT: 外部全开

  ppu.renderScanline(0, line.data());
  expect(line[2] == 0xFF000000u && line[6] == 0xFFFF0000u,
         "WIN0 must hide BG0 inside [0,4) and render BG0 outside");

  std::cout << "PPU Affine OBJ, Double-Size & GBA Windows Passed!"
            << std::endl;
}

void testOamRowTableAndScanlineCapture() {
  std::cout << "Testing OAM Row Table & Per-Scanline Capture..." << std::endl;
  expect(sizeof(PPU::ScanlineState) == 80,
         "ScanlineState size must stay 80 bytes for Metal layout");
  expect(sizeof(PPU::LineOamList) == 272,
         "LineOamList size must stay 272 bytes for Metal layout");

  auto bus = std::make_shared<Bus>();
  PPU ppu(bus);

  // 初始化全 128 OAM 为隐藏 (objMode = 2)
  for (int i = 0; i < 128; ++i) {
    bus->write16(0x07000000 + i * 8, 0x0200u);
  }
  // OAM[0]: 普通 8x8，(x=10, y=5) -> 行 [5, 13)
  bus->write16(0x07000000, 0x0005u);
  bus->write16(0x07000002, 10u);
  // OAM[3]: Double-Size Affine 8x8，(x=20, y=10) -> box=16x16，行 [10, 26)
  bus->write16(0x07000000 + 3 * 8, 0x030Au);
  bus->write16(0x07000002 + 3 * 8, 20u);
  // OAM[5]: Hidden (objMode=2) -> 不入表
  bus->write16(0x07000000 + 5 * 8, 0x0205u);
  bus->write16(0x07000002 + 5 * 8, 30u);
  // OAM[7]: OBJ Window (gfxMode=2) 8x8，(x=40, y=5) -> winIndices
  bus->write16(0x07000000 + 7 * 8, 0x0805u);
  bus->write16(0x07000002 + 7 * 8, 40u);
  // OAM[9]: 半透明 OBJ (gfxMode=1) 8x8，(x=50, y=12) -> hasSemiObj=1
  bus->write16(0x07000000 + 9 * 8, 0x040Cu);
  bus->write16(0x07000002 + 9 * 8, 50u);
  // OAM[11]: 屏幕左外边缘 (x=-8, y=5) -> 完全不可见剔除
  bus->write16(0x07000000 + 11 * 8, 0x0005u);
  bus->write16(0x07000002 + 11 * 8, static_cast<uint16_t>((-8) & 0x1FF));
  // OAM[12]: 跨顶部 y=-4 (252), x=-4 (508) 8x8 -> 覆盖行 [0, 4)
  bus->write16(0x07000000 + 12 * 8, 0x00FCu);
  bus->write16(0x07000002 + 12 * 8, static_cast<uint16_t>((-4) & 0x1FF));

  expect(bus->isOamDirty(), "Writing OAM must set Bus::oamDirty_");
  ppu.updateOamRowTable();
  expect(!bus->isOamDirty(), "updateOamRowTable must clear Bus::oamDirty_");

  const PPU::LineOamList *rows = ppu.getOamRowTablePointer();
  expect(rows[0].count == 1 && rows[0].indices[0] == 12 && rows[0].winCount == 0,
         "Line 0 must contain only wrapped OAM[12]");
  expect(rows[5].count == 1 && rows[5].indices[0] == 0 &&
             rows[5].winCount == 1 && rows[5].winIndices[0] == 7 &&
             rows[5].hasSemiObj == 0,
         "Line 5 must separate normal OBJ[0] and OBJWIN[7]");
  expect(rows[12].count == 3 && rows[12].indices[0] == 0 &&
             rows[12].indices[1] == 3 && rows[12].indices[2] == 9 &&
             rows[12].hasSemiObj == 1,
         "Line 12 must list OAM[0,3,9] in index order with hasSemiObj=1");
  expect(rows[20].count == 1 && rows[20].indices[0] == 3 &&
             rows[20].winCount == 0 && rows[20].hasSemiObj == 0,
         "Line 20 must contain Double-Size Affine OAM[3]");

  // 运行期动态修改 OAM 坐标后通过 renderScanline 自动刷新
  for (int r = 0; r < 8; ++r)
    bus->write32(0x06010020 + r * 4, 0x11111111u);
  bus->write16(0x05000000, 0x0000u);
  bus->write16(0x05000202, 0x001Fu); // Red
  bus->write16(0x04000000, 0x1040u); // Mode 0 + OBJ + 1D
  bus->write16(0x07000004, 0x0001u); // OAM[0] Tile #1
  bus->write16(0x07000002, 100u);    // 将 OAM[0] 移到 x=100
  expect(bus->isOamDirty(), "Moving OAM sprite must mark Bus::oamDirty_");

  std::vector<uint32_t> scanbuf(240, 0);
  ppu.renderScanline(6, scanbuf.data());
  expect(!bus->isOamDirty(), "renderScanline must refresh dirty OAM row table");
  expect(scanbuf[10] == 0xFF000000u && scanbuf[102] == 0xFF0000FFu,
         "Moved OAM sprite must render at new X=100 position");

  // 验证逐行完整 ScanlineState 捕获（包括窗口、混合、滚动与 28-bit 负仿射参考坐标）
  bus->write16(0x04000000, 0xE142u); // Mode 2 + BG0/BG2 + OBJ + WIN0/1/OBJWIN
  bus->write16(0x04000010, 0x0123u); // BG0HOFS
  bus->write16(0x04000012, 0x0045u); // BG0VOFS
  bus->write16(0x04000040, 0x1050u); // WIN0H
  bus->write16(0x04000044, 0x0830u); // WIN0V
  bus->write16(0x04000048, 0x3F1Fu); // WININ
  bus->write16(0x0400004A, 0x2F0Fu); // WINOUT
  bus->write16(0x04000050, 0x0F51u); // BLDCNT
  bus->write16(0x04000052, 0x060Au); // BLDALPHA
  bus->write16(0x04000054, 0x0007u); // BLDY
  bus->write32(0x04000028, 0x0FFFFF00u); // 28-bit -256

  ppu.captureScanlineState(42);
  const PPU::ScanlineState &st = ppu.getScanlineState(42);
  expect(st.dispcnt == 0xE142u && st.bghofs[0] == 0x0123u &&
             st.bgvofs[0] == 0x0045u && st.win0h == 0x1050u &&
             st.win0v == 0x0830u && st.winin == 0x3F1Fu &&
             st.winout == 0x2F0Fu && st.bldcnt == 0x0F51u &&
             st.bldalpha == 0x060Au && st.bldy == 0x0007u && st.bg2x == -256,
         "captureScanlineState must record full per-scanline registers");

  std::cout << "OAM Row Table & Per-Scanline Capture Passed!" << std::endl;
}

void testEndToEndAllBackendsConsistency() {
  std::cout << "Testing End-to-End 5-Backend Pixel & Audio Consistency..."
            << std::endl;
  using namespace Core::Accel;

  auto bus = std::make_shared<Bus>();
  PPU ppu(bus);

  // 准备 BG0 Tile #1 + 半透明 & 普通 OBJ + WIN0 + Alpha 混合全场景
  bus->write16(0x05000000, 0x0000u); // Backdrop: Black
  bus->write16(0x05000002, 0x7C00u); // BG pal 1: Blue
  bus->write16(0x05000202, 0x001Fu); // OBJ pal 1: Red
  bus->write16(0x05000204, 0x03E0u); // OBJ pal 2: Green
  for (int r = 0; r < 8; ++r) {
    bus->write32(0x06000020 + r * 4, 0x11111111u); // BG Tile #1
    bus->write32(0x06010020 + r * 4, 0x11111111u); // OBJ Tile #1
    bus->write32(0x06010040 + r * 4, 0x22222222u); // OBJ Tile #2
  }
  for (int i = 0; i < 32 * 32; ++i) {
    bus->write16(0x06000000 + 16 * 2048 + i * 2, 0x0001u);
  }
  bus->write16(0x04000008, 0x1001u); // BG0CNT: SBB 16, prio 1
  bus->write16(0x04000000, 0x3140u); // Mode 0 + BG0 + OBJ + WIN0 + 1D
  bus->write16(0x04000040, 0x0078u); // WIN0H [0, 120)
  bus->write16(0x04000044, 0x00A0u); // WIN0V [0, 160)
  bus->write16(0x04000048, 0x003Fu); // WININ all + color effect
  bus->write16(0x0400004A, 0x001Fu); // WINOUT disable color effect
  bus->write16(0x04000050, 0x0151u); // BLDCNT: BG0+OBJ vs BG0, Alpha mode
  bus->write16(0x04000052, 0x060Au); // EVA=10, EVB=6

  for (int i = 0; i < 128; ++i)
    bus->write16(0x07000000 + i * 8, 0x0200u);
  // OAM[0]: 普通精灵 (x=10, y=10, 16x16)
  bus->write16(0x07000000, 0x000Au);
  bus->write16(0x07000002, 0x400Au);
  bus->write16(0x07000004, 0x0001u);
  // OAM[1]: 半透明 Affine Double-Size 精灵 (x=80, y=30)
  bus->write16(0x07000008, 0x071Eu); // objMode=3, gfxMode=1 (semi)
  bus->write16(0x0700000A, 0x0050u); // x=80
  bus->write16(0x0700000C, 0x0002u); // Tile #2
  bus->write16(0x07000006, 200);     // PA
  bus->write16(0x0700000E, 60);      // PB
  bus->write16(0x07000016, static_cast<uint16_t>(-60)); // PC
  bus->write16(0x0700001E, 200);     // PD

  const Backend testBackends[] = {Backend::Scalar, Backend::NEON,
                                  Backend::Accelerate, Backend::AMXDirect,
                                  Backend::Auto};
  const PPU::UpscaleFilter filters[] = {PPU::UpscaleFilter::PixelSharp,
                                        PPU::UpscaleFilter::LCDGrid,
                                        PPU::UpscaleFilter::Lanczos3};

  std::vector<uint32_t> refNative(240u * 160u);
  std::vector<std::vector<uint32_t>> refUpscaled(
      3, std::vector<uint32_t>(720u * 480u));
  std::vector<uint32_t> curNative(240u * 160u);
  std::vector<uint32_t> curUpscaled(720u * 480u);

  for (Backend b : testBackends) {
    if (!isBackendAvailable(b))
      continue;
    setActiveBackend(b);
    for (int y = 0; y < 160; ++y) {
      ppu.renderScanline(y, curNative.data() + static_cast<size_t>(y) * 240u);
    }
    if (b == Backend::Scalar) {
      refNative = curNative;
    } else {
      int natDiff = 0;
      for (size_t i = 0; i < curNative.size(); ++i) {
        if (curNative[i] != refNative[i])
          ++natDiff;
      }
      expect(natDiff == 0,
             "240x160 PPU output must match Scalar bit-exactly across all backends");
    }

    for (size_t fi = 0; fi < 3; ++fi) {
      ppu.postProcessAndUpscale(curNative.data(), 240, curUpscaled.data(), 720,
                                480, 720, true, filters[fi]);
      if (b == Backend::Scalar) {
        refUpscaled[fi] = curUpscaled;
      } else {
        int maxChanDiff = 0;
        for (size_t i = 0; i < curUpscaled.size(); ++i) {
          uint32_t a = curUpscaled[i];
          uint32_t c = refUpscaled[fi][i];
          for (int shift : {0, 8, 16}) {
            int da = static_cast<int>((a >> shift) & 0xFFu);
            int dc = static_cast<int>((c >> shift) & 0xFFu);
            maxChanDiff = std::max(maxChanDiff, std::abs(da - dc));
          }
        }
        expect(maxChanDiff <= 1,
               "720x480 LCD+Upscale output must match Scalar within 1 LSB across all backends");
      }
    }
  }

  // APU 5 后端一致性校验：从完全相同的序列化状态步进并 flushFrame
  constexpr uint32_t ioBase = 0x04000000u;
  APU baseApu;
  baseApu.reset();
  baseApu.write16(ioBase + 0x084, 0x0080u); // SOUNDCNT_X Master Enable
  baseApu.write16(ioBase + 0x080, 0xFF77u); // SOUNDCNT_L PSG L+R Max
  baseApu.write16(ioBase + 0x082, 0x0B0Eu); // SOUNDCNT_H PSG 100% + DS A(Timer0)/B(Timer0)
  baseApu.write16(ioBase + 0x062, 0xF080u); // Square 1 Env+Duty
  baseApu.write16(ioBase + 0x064, 0x8400u); // Square 1 Trigger
  baseApu.write16(ioBase + 0x078, 0xF024u); // Noise Env
  baseApu.write16(ioBase + 0x07C, 0x8024u); // Noise Trigger
  for (int i = 0; i < 4; ++i) {
    baseApu.write32(ioBase + 0x0A0, 0x20E040C0u);
    baseApu.write32(ioBase + 0x0A4, 0xC040E020u);
  }
  baseApu.onTimerOverflow(0);
  StateWriter sw(4096);
  baseApu.serialize(sw);

  std::vector<int16_t> refAudio;
  for (Backend b : testBackends) {
    if (!isBackendAvailable(b))
      continue;
    setActiveBackend(b);
    APU curApu;
    StateReader sr(sw.buffer().data(), sw.buffer().size());
    expect(curApu.deserialize(sr), "APU snapshot deserialize must succeed");
    curApu.step(280896);
    curApu.flushFrame();
    const auto &buf = curApu.getBuffer();
    expect(!buf.empty(), "APU consistency run must emit samples");
    if (b == Backend::Scalar) {
      refAudio = buf;
    } else {
      expect(buf.size() == refAudio.size(),
             "APU sample count must match across all backends");
      int maxSampleDiff = 0;
      size_t n = std::min(buf.size(), refAudio.size());
      for (size_t i = 0; i < n; ++i) {
        maxSampleDiff = std::max(
            maxSampleDiff, std::abs(static_cast<int>(buf[i]) - refAudio[i]));
      }
      expect(maxSampleDiff <= 1,
             "APU 64-tap FIR output must match Scalar within 1 LSB across all backends");
    }
  }

  setActiveBackend(getDefaultBackend());
  std::cout << "End-to-End 5-Backend Pixel & Audio Consistency Passed!"
            << std::endl;
}

void testARMCyclesAndSWPAndUnaligned() {
  std::cout << "Testing ARM Cycles, SWP/SWPB & Unaligned LDR/LDRH/LDRSH..."
            << std::endl;
  auto bus = std::make_shared<Bus>();
  auto cpu = std::make_unique<CPU>(bus);

  std::vector<uint8_t> rom(16 * 1024, 0);
  auto putU32 = [&](size_t off, uint32_t v) {
    rom[off + 0] = v & 0xFF;
    rom[off + 1] = (v >> 8) & 0xFF;
    rom[off + 2] = (v >> 16) & 0xFF;
    rom[off + 3] = (v >> 24) & 0xFF;
  };

  // IWRAM 数据准备: 0x03000100 = 0x11223344, 0x03000104 = 0x80FEAABB
  bus->write32(0x03000100u, 0x11223344u);
  bus->write32(0x03000104u, 0x80FEAABBu);

  uint32_t off = 0;
  putU32(off, 0xE3A00403u); off += 4; // MOV R0, #0x03000000 (1c)
  putU32(off, 0xE2800C01u); off += 4; // ADD R0, R0, #0x100  (1c)
  putU32(off, 0xE3A010AAu); off += 4; // MOV R1, #0xAA       (1c)
  putU32(off, 0xE1002091u); off += 4; // SWP R2, R1, [R0]    (4c): R2=0x11223344, [R0]=0xAA
  putU32(off, 0xE1403091u); off += 4; // SWPB R3, R1, [R0]   (4c): R3=0xAA, [R0]=0xAA
  putU32(off, 0xE5904001u); off += 4; // LDR R4, [R0, #1]    (3c) 非对齐读旋转: 0xAA000000
  putU32(off, 0xE1D050B5u); off += 4; // LDRH R5, [R0, #5]   (3c) 奇数半字旋转: 0xBB0000AA
  putU32(off, 0xE1D060F5u); off += 4; // LDRSH R6, [R0, #5]  (3c) 奇数半字有符号扩展字节: 0xFFFFFFAA
  putU32(off, 0xEAFFFFFEu);           // B .                 (3c)

  bus->loadROM(rom);
  cpu->reset();
  cpu->setPC(0x08000000u);

  int cMov0 = cpu->step();
  int cAdd0 = cpu->step();
  int cMov1 = cpu->step();
  int cSwp  = cpu->step();
  int cSwpb = cpu->step();
  int cLdr  = cpu->step();
  int cLdrh = cpu->step();
  int cLdrsh = cpu->step();
  int cBr   = cpu->step();

  expect(cMov0 == 1 && cAdd0 == 1 && cMov1 == 1,
         "ARM ALU immediate should consume 1 cycle");
  expect(cSwp == 4 && cSwpb == 4, "ARM SWP/SWPB should consume 4 cycles");
  expect(cLdr == 3 && cLdrh == 3 && cLdrsh == 3,
         "ARM LDR/LDRH/LDRSH should consume 3 cycles");
  expect(cBr == 3, "ARM Branch should consume 3 cycles");

  expect(cpu->getRegister(2) == 0x11223344u,
         "SWP should return original word before write");
  expect(bus->read32(0x03000100u) == 0x000000AAu,
         "SWP/SWPB should write new value to memory");
  expect(cpu->getRegister(3) == 0xAAu,
         "SWPB should return previous byte at [R0]");
  expect(cpu->getRegister(4) == 0xAA000000u,
         "Unaligned ARM LDR at +1 should rotate right by 8 bits");
  expect(cpu->getRegister(5) == 0xBB0000AAu,
         "Unaligned ARM LDRH at +5 should rotate right by 8 bits");
  expect(cpu->getRegister(6) == 0xFFFFFFAAu,
         "Unaligned ARM LDRSH at +5 should sign-extend byte at addr");

  std::cout << "ARM Cycles, SWP/SWPB & Unaligned LDR/LDRH/LDRSH Passed!"
            << std::endl;
}

void testALUFlagsEdgeCases() {
  std::cout << "Testing SBC/RSC Overflow & Thumb Flag Preservation..."
            << std::endl;
  auto bus = std::make_shared<Bus>();
  auto cpu = std::make_unique<CPU>(bus);

  std::vector<uint8_t> rom(16 * 1024, 0);
  auto putU32 = [&](size_t off, uint32_t v) {
    rom[off + 0] = v & 0xFF;
    rom[off + 1] = (v >> 8) & 0xFF;
    rom[off + 2] = (v >> 16) & 0xFF;
    rom[off + 3] = (v >> 24) & 0xFF;
  };
  auto putU16 = [&](size_t off, uint16_t v) {
    rom[off + 0] = v & 0xFF;
    rom[off + 1] = (v >> 8) & 0xFF;
  };

  // 1. ARM SBC R2, R0, R1 when R0=5, R1=0xFFFFFFFF, C=0 -> 借位后应保持 C=0 (64位不回绕!)
  uint32_t off = 0;
  putU32(off, 0xE3A00005u); off += 4; // MOV R0, #5
  putU32(off, 0xE3E01000u); off += 4; // MVN R1, #0 (0xFFFFFFFF)
  putU32(off, 0xE350000Au); off += 4; // CMP R0, #10 -> C=0
  putU32(off, 0xE0D02001u); off += 4; // SBCS R2, R0, R1 -> 5 - 0xFFFFFFFF - 1 = 5, C=0!
  // 2. 设置 N=0, Z=0, C=1, V=1 后跳到 Thumb，验证 Thumb MOVS #imm 与 ANDS/MUL 保留 V 和 C
  putU32(off, 0xE328F203u); off += 4; // MSR CPSR_f, #0x30000000 (imm8=0x03, ror=4 -> 0x30000000, C=1, V=1)
  putU32(off, 0xE3A03408u); off += 4; // MOV R3, #0x08000000
  putU32(off, 0xE2833081u); off += 4; // ADD R3, R3, #0x81
  putU32(off, 0xE12FFF13u); off += 4; // BX R3

  // Thumb @ 0x08000080
  putU16(0x80, 0x2001u); // MOVS R0, #1 -> 应保留 C=1, V=1
  putU16(0x82, 0x2103u); // MOVS R1, #3 -> 应保留 C=1, V=1
  putU16(0x84, 0x4008u); // ANDS R0, R1 -> R0=1, 应保留 C=1, V=1
  putU16(0x86, 0x0040u); // LSLS R0, R0, #1 -> R0=2, 应保留 V=1 (C=0)
  putU16(0x88, 0xE7FEu); // B .

  bus->loadROM(rom);
  cpu->reset();
  cpu->setPC(0x08000000u);

  for (int i = 0; i < 4; ++i)
    cpu->step();
  expect(cpu->getRegister(2) == 5u, "ARM SBCS 5 - 0xFFFFFFFF - 1 should yield 5");
  expect((cpu->getCPSR() & (1u << 29)) == 0u,
         "ARM SBCS with op2=0xFFFFFFFF and C=0 must keep C=0 (no 32-bit wrap)");

  for (int i = 0; i < 7; ++i)
    cpu->step(); // 执行 MSR, MOV, ADD, BX, MOVS, MOVS, ANDS
  expect((cpu->getCPSR() & 0x30000000u) == 0x30000000u,
         "Thumb MOVS/ANDS must preserve both C and V flags");

  cpu->step(); // LSLS R0, R0, #1
  expect((cpu->getCPSR() & (1u << 28)) != 0u,
         "Thumb LSLS must preserve V flag");

  std::cout << "SBC/RSC Overflow & Thumb Flag Preservation Passed!"
            << std::endl;
}

void testHBlankIRQAndDMADstReload() {
  std::cout << "Testing HDraw/HBlank Split, HBlank IRQ & DMA dstAdj=3..."
            << std::endl;

  std::vector<uint8_t> rom(16 * 1024, 0);
  auto putU32 = [&](size_t off, uint32_t v) {
    rom[off + 0] = v & 0xFF;
    rom[off + 1] = (v >> 8) & 0xFF;
    rom[off + 2] = (v >> 16) & 0xFF;
    rom[off + 3] = (v >> 24) & 0xFF;
  };
  // 主循环不断递增 R0; IRQ handler 给 R5 加 1 后 BX LR
  putU32(0x00, 0xE3A00000u); // MOV R0, #0
  putU32(0x04, 0xE3A05000u); // MOV R5, #0
  putU32(0x08, 0xE2800001u); // ADD R0, R0, #1
  putU32(0x0C, 0xEAFFFFFDu); // B 0x08000008
  putU32(0x40, 0xE2855001u); // ADD R5, R5, #1 (IRQ callback)
  putU32(0x44, 0xE12FFF1Eu); // BX LR

  GBA gba;
  gba.loadROM(rom);
  gba.reset();
  auto &bus = gba.getBus();

  // 1. 验证 HBlank IRQ 每帧在 228 扫描线上可精确触发
  bus.write32(0x03007FFCu, 0x08000040u);
  bus.write16(0x04000004u, 0x0010u); // DISPSTAT HBlank IRQ Enable
  bus.write16(0x04000200u, 0x0002u); // IE = HBlank IRQ
  bus.write16(0x04000208u, 0x0001u); // IME = 1

  // 2. 验证 HBlank DMA (timing=2) 使用 dstAdj=3 (Increment & Reload) 跨行拷贝
  // 源数据: 第1行(前2 word) + 第2行(后2 word) 共 4 words，验证每次重复都写回 Palette[0..1]
  bus.write32(0x02000000u, 0x03E0001Fu);
  bus.write32(0x02000004u, 0x7FFF7C00u);
  bus.write32(0x02000008u, 0x11112222u);
  bus.write32(0x0200000Cu, 0x33334444u);
  bus.write32(0x040000D4u, 0x02000000u); // DMA3SAD
  bus.write32(0x040000D8u, 0x05000000u); // DMA3DAD
  bus.write16(0x040000DCu, 2u);          // 2 words
  bus.write16(0x040000DEu, 0xA660u);     // Enable|Repeat|32bit|HBlank|dstAdj=3(0x0060)

  gba.stepFrame(nullptr, 0);

  expect(gba.getCPU().getRegister(5) == 228u,
         "HBlank IRQ should fire once per scanline (228 times/frame)");
  expect(bus.read32(0x05000000u) == 0u && bus.read32(0x05000004u) == 0u,
         "HBlank Repeat DMA should reload dad every scanline while advancing sad");

  // 用纯 2 行源数据（先测试前两行写出内容）验证第 1 行完成后写回 Palette[0..1]
  GBA gba2;
  gba2.loadROM(rom);
  gba2.reset();
  auto &b2 = gba2.getBus();
  b2.write32(0x02000000u, 0x03E0001Fu);
  b2.write32(0x02000004u, 0x7FFF7C00u);
  b2.write32(0x040000D4u, 0x02000000u);
  b2.write32(0x040000D8u, 0x05000000u);
  b2.write16(0x040000DCu, 2u);
  b2.write16(0x040000DEu, 0x8460u); // Immediate 2 words with dstAdj=3 (不重复但检验单次递增!)
  gba2.step();
  expect(b2.read32(0x05000000u) == 0x03E0001Fu &&
             b2.read32(0x05000004u) == 0x7FFF7C00u,
         "DMA dstAdj=3 should increment destination across words within transfer");

  std::cout << "HDraw/HBlank Split, HBlank IRQ & DMA dstAdj=3 Passed!"
            << std::endl;
}

void testIntrWaitStrictMaskAndHleSwi() {
  std::cout << "Testing IntrWait Strict Mask & Extended HLE SWI..."
            << std::endl;

  // 1. SWI 0x05 (VBlankIntrWait) 收到 Timer0 IRQ 时应仍挂起，直到 VBlank IRQ 到达才继续
  std::vector<uint8_t> rom(16 * 1024, 0);
  auto putU32 = [&](size_t off, uint32_t v) {
    rom[off + 0] = v & 0xFF;
    rom[off + 1] = (v >> 8) & 0xFF;
    rom[off + 2] = (v >> 16) & 0xFF;
    rom[off + 3] = (v >> 24) & 0xFF;
  };
  putU32(0x00, 0xE3A07000u); // MOV R7, #0
  putU32(0x04, 0xEF050000u); // SWI 0x05 (VBlankIntrWait)
  putU32(0x08, 0xE2877001u); // ADD R7, R7, #1
  putU32(0x0C, 0xEAFFFFFCu); // B 0x08000004
  putU32(0x40, 0xE12FFF1Eu); // BX LR (IRQ handler)

  GBA gba;
  gba.loadROM(rom);
  gba.reset();
  auto &bus = gba.getBus();

  bus.write32(0x03007FFCu, 0x08000040u);
  bus.write16(0x04000004u, 0x0008u); // VBlank IRQ Enable
  bus.write16(0x04000200u, 0x0009u); // IE = VBlank (0x1) | Timer0 (0x8)
  bus.write16(0x04000208u, 0x0001u); // IME = 1
  bus.write16(0x04000100u, 0xFE00u); // Timer0 频繁溢出但无 VBlank
  bus.write16(0x04000102u, 0x00C0u); // Enable + IRQ

  gba.stepFrame(nullptr, 0);
  // 一帧仅一次 VBlank，即便 Timer0 在一帧内溢出 ~548 次，R7 只能递增 1 次！
  expect(gba.getCPU().getRegister(7) == 1u,
         "VBlankIntrWait must stay halted across Timer0 IRQs and wake exactly once on VBlank");

  // 2. 验证 SWI DivArm (0x07), Sqrt (0x08), RLUnCompWram (0x14), LZ77UnCompVram (0x12)
  auto cpu = std::make_unique<CPU>(std::make_shared<Bus>());
  // 用独立总线验证
  auto b2 = std::make_shared<Bus>();
  auto c2 = std::make_unique<CPU>(b2);
  std::vector<uint8_t> rom2(16 * 1024, 0);
  auto put2 = [&](size_t off, uint32_t v) {
    rom2[off + 0] = v & 0xFF;
    rom2[off + 1] = (v >> 8) & 0xFF;
    rom2[off + 2] = (v >> 16) & 0xFF;
    rom2[off + 3] = (v >> 24) & 0xFF;
  };
  put2(0x00, 0xEF070000u); // DivArm: R1 / R0
  put2(0x04, 0xEF080000u); // Sqrt(R0)
  put2(0x08, 0xEAFFFFFEu);
  b2->loadROM(rom2);
  c2->reset();
  c2->setPC(0x08000000u);
  c2->setRegister(0, 7u);
  c2->setRegister(1, 50u);
  c2->step(); // DivArm: 50 / 7 = 7 rem 1
  expect(c2->getRegister(0) == 7u && c2->getRegister(1) == 1u,
         "SWI 0x07 DivArm should compute R1/R0");
  c2->setRegister(0, 144u);
  c2->step(); // Sqrt(144) = 12
  expect(c2->getRegister(0) == 12u, "SWI 0x08 Sqrt(144) should return 12");

  // 测试 RLUnCompWram (0x14): 压缩 6 个 0x5A（header len=6 -> 0x00000630, flag=0x83 (len=6), byte=0x5A）
  b2->write32(0x02000000u, 0x00000630u);
  b2->write8(0x02000004u, 0x83u);
  b2->write8(0x02000005u, 0x5Au);
  std::vector<uint8_t> rom3(16 * 1024, 0);
  rom3[0] = 0x00;
  rom3[1] = 0x00;
  rom3[2] = 0x14;
  rom3[3] = 0xEF; // SWI 0x14
  rom3[4] = 0xFE;
  rom3[5] = 0xFF;
  rom3[6] = 0xFF;
  rom3[7] = 0xEA;
  b2->loadROM(rom3);
  c2->reset();
  c2->setPC(0x08000000u);
  c2->setRegister(0, 0x02000000u);
  c2->setRegister(1, 0x02000200u);
  c2->step();
  for (int i = 0; i < 6; ++i) {
    expect(b2->read8(0x02000200u + i) == 0x5Au,
           "SWI 0x14 RLUnCompWram output byte mismatch");
  }

  std::cout << "IntrWait Strict Mask & Extended HLE SWI Passed!" << std::endl;
}

void testFastUpscaleAndDynamicROMMirror() {
  std::cout << "Testing Fast Sparse Upscale & Dynamic ROM Mirror..."
            << std::endl;
  using namespace Core::Accel;

  // 1. 动态 2 的幂次 ROM 镜像验证（16KB ROM 在 0x08004000 镜像回到 0x08000000）
  auto bus = std::make_shared<Bus>();
  std::vector<uint8_t> smallRom(8192, 0);
  smallRom[0] = 0x12;
  smallRom[1] = 0x34;
  smallRom[2] = 0x56;
  smallRom[3] = 0x78;
  bus->loadROM(smallRom);
  expect(bus->getROMSize() == 16 * 1024,
         "Small ROM should round up to minimum 16KB power-of-2 mirror");
  expect(bus->read32(0x08000000u) == 0x78563412u &&
             bus->read32(0x08004000u) == 0x78563412u &&
             bus->read32(0x08008000u) == 0x78563412u,
         "ROM should mirror cleanly at power-of-2 boundary");

  // 2. 稀疏直出路径 (Auto/NEON/Scalar) vs Accelerate 稠密路径严格对照（<= 1 LSB）
  PPU ppu(bus);
  std::vector<uint32_t> src(240u * 160u);
  for (int y = 0; y < 160; ++y) {
    for (int x = 0; x < 240; ++x) {
      uint32_t r = static_cast<uint32_t>((x * 7 + y * 3) & 0xFFu);
      uint32_t g = static_cast<uint32_t>((x * 5 + y * 11) & 0xFFu);
      uint32_t b = static_cast<uint32_t>((x * 13 + y * 2) & 0xFFu);
      src[y * 240 + x] = 0xFF000000u | (b << 16) | (g << 8) | r;
    }
  }

  std::vector<uint32_t> refOut(720u * 480u), fastOut(720u * 480u);
  const Backend prev = getActiveBackend();
  for (PPU::UpscaleFilter f :
       {PPU::UpscaleFilter::PixelSharp, PPU::UpscaleFilter::LCDGrid,
        PPU::UpscaleFilter::Lanczos3}) {
    for (bool lcd : {false, true}) {
      setActiveBackend(Backend::Accelerate);
      ppu.postProcessAndUpscale(src.data(), 240, refOut.data(), 720, 480, 720,
                                lcd, f);
      setActiveBackend(Backend::Auto);
      ppu.postProcessAndUpscale(src.data(), 240, fastOut.data(), 720, 480, 720,
                                lcd, f);
      int maxDiff = 0;
      for (size_t i = 0; i < refOut.size(); ++i) {
        for (int s : {0, 8, 16}) {
          int d = std::abs(static_cast<int>((refOut[i] >> s) & 0xFFu) -
                           static_cast<int>((fastOut[i] >> s) & 0xFFu));
          maxDiff = std::max(maxDiff, d);
        }
      }
      expect(maxDiff <= 1,
             "Fast sparse upscale + LCD must match Accelerate AMX within 1 LSB");
    }
  }
  setActiveBackend(prev);

  std::cout << "Fast Sparse Upscale & Dynamic ROM Mirror Passed!" << std::endl;
}

void testPPUForcedBlankAndVramDirtyPages() {
  std::cout << "Testing PPU Forced Blank, Affine Step & VRAM Dirty Pages..."
            << std::endl;
  auto bus = std::make_shared<Bus>();
  auto ppu = std::make_unique<PPU>(bus);

  // 1. 验证 DISPCNT bit7 (Forced Blank) 直接输出纯白像素，不受非白色调色板影响
  bus->write16(0x05000000u, 0x001Fu); // Backdrop 红色
  bus->write16(0x04000000u, 0x0180u); // BG0 开启 + Forced Blank
  std::vector<uint32_t> line(240, 0);
  ppu->renderScanline(0, line.data());
  for (int x = 0; x < 240; ++x) {
    expect(line[static_cast<size_t>(x)] == 0xFFFFFFFFu,
           "Forced Blank 扫描线必须输出纯白 0xFFFFFFFF");
  }

  // 2. 验证 Bus 4KB VRAM 脏页位图精确追踪与重设全脏
  bus->consumeVramDirtyPages();
  expect(bus->getVramDirtyPages() == 0u,
         "consumeVramDirtyPages 后脏页掩码应清零");
  bus->write8(0x06000000u, 0x11u);  // 第 0 页 (0KB..4KB)
  bus->write16(0x06001000u, 0x2222u); // 第 1 页 (4KB..8KB)
  bus->write8(0x06017FFFu, 0x33u);  // 第 23 页 (92KB..96KB)
  const uint32_t expectedMask = (1u << 0) | (1u << 1) | (1u << 23);
  expect(bus->consumeVramDirtyPages() == expectedMask,
         "VRAM 4KB 脏页位图未准确记录页 0/1/23");
  expect(bus->getVramDirtyPages() == 0u, "消费后脏页位图应自动清空");
  bus->markAllVramDirty();
  expect(bus->getVramDirtyPages() == 0x00FFFFFFu,
         "markAllVramDirty 应点亮全部 24 页");

  // 3. 验证 Mode 2 内部仿射坐标自动递增与写入 BG2Y 触发基准重载
  bus->write16(0x05000002u, 0x001Fu); // 索引 1: 红色 (ABGR: R=255)
  bus->write16(0x05000004u, 0x03E0u); // 索引 2: 绿色 (ABGR: G=255)
  bus->write16(0x04000000u, 0x0402u); // Mode 2 + BG2 开启
  bus->write16(0x0400000Cu, 0x1000u); // BG2CNT: ScreenBase=16 (0x06008000), CharBase=0
  for (int i = 0; i < 8; ++i) {
    bus->write8(0x06000000u + static_cast<uint32_t>(i), 1u);     // Tile 0 第 0 行
    bus->write8(0x06000008u + static_cast<uint32_t>(i), 2u);     // Tile 0 第 1 行
  }
  bus->write8(0x06008000u, 0u); // Map(0,0) = Tile 0
  bus->write16(0x04000020u, 0x0100u); // BG2PA = 1.0
  bus->write16(0x04000022u, 0x0000u); // BG2PB = 0.0
  bus->write16(0x04000024u, 0x0000u); // BG2PC = 0.0
  bus->write16(0x04000026u, 0x0100u); // BG2PD = 1.0
  bus->write32(0x04000028u, 0u);      // BG2X = 0
  bus->write32(0x0400002Cu, 0u);      // BG2Y = 0

  std::vector<uint32_t> row0(240, 0), row1(240, 0), row2(240, 0);
  ppu->renderScanline(0, row0.data());
  ppu->renderScanline(1, row1.data());
  // 重新写 BG2Y = 0 后渲染第 2 行，应重锁至纹理第 0 行（红色）
  bus->write32(0x0400002Cu, 0u);
  ppu->renderScanline(2, row2.data());

  expect((row0[0] & 0xFFu) > 200u && ((row0[0] >> 8) & 0xFFu) == 0u,
         "Mode 2 扫描线 0 应采样纹理第 0 行红色");
  expect((row1[0] & 0xFFu) == 0u && ((row1[0] >> 8) & 0xFFu) > 200u,
         "Mode 2 扫描线 1 应依靠内部累加器步进至纹理第 1 行绿色");
  expect((row2[0] & 0xFFu) > 200u && ((row2[0] >> 8) & 0xFFu) == 0u,
         "写入 BG2Y 参考点后 PPU 应在下一行立即重载仿射内部坐标");

  bus->write16(0x0400002Cu, 0u);
  expect(bus->consumeBgAffineRefDirty(),
         "写入仿射参考点寄存器应置位 bgAffineRefDirty");
  expect(!bus->consumeBgAffineRefDirty(),
         "consumeBgAffineRefDirty 消费后应恢复 false");

  std::cout << "PPU Forced Blank, Affine Step & VRAM Dirty Pages Passed!"
            << std::endl;
}

void testAPUSweepDualBankAndDcBlocker() {
  std::cout << "Testing APU Sweep, DAC Disable, Dual-Bank Wave & DC Blocker..."
            << std::endl;
  APU apu;
  apu.reset();

  // 1. Channel 1 Sweep 硬件上溢自动关闭
  apu.write16(0x04000084u, 0x0080u); // Master On
  apu.write16(0x04000060u, 0x0011u); // period=1, negate=0, shift=1
  apu.write16(0x04000062u, 0xF000u); // vol=15, dacEnabled=true
  apu.write16(0x04000064u, 0x8400u); // freq=1024 + trigger (1024+512=1536 尚合法)
  expect((apu.read16(0x04000084u) & 1u) != 0u,
         "Channel 1 合法 Sweep 触发后应保持开启");
  apu.step(200000); // 跨越多个 128Hz Sweep 时钟，1536+768=2304 > 2047 溢出关闭
  expect((apu.read16(0x04000084u) & 1u) == 0u,
         "Channel 1 Sweep 溢出 (>2047) 后应自动禁用声道");

  // 2. DAC 禁用规则：SOUND2CNT_L 高 5 位全 0 时无法触发开启
  apu.write16(0x04000068u, 0x0000u);
  apu.write16(0x0400006Cu, 0x8400u);
  expect((apu.read16(0x04000084u) & 2u) == 0u,
         "DAC 关闭状态下写入 trigger 不应开启 Channel 2");

  // 3. Channel 3 双 Bank 64-step Wave RAM CPU 访问隔离与自动交替播放
  // playBank=1 时 CPU 写 Bank 0 全 0xFF
  apu.write16(0x04000070u, 0x00C0u);
  for (uint32_t off = 0; off < 16u; off += 2u) {
    apu.write16(0x04000090u + off, 0xFFFFu);
  }
  // 切回 playBank=0 时 CPU 读出 Bank 1（仍为 0x0000，未受 Bank 0 写入污染），随后写入 0x0000
  apu.write16(0x04000070u, 0x0080u);
  expect(apu.read16(0x04000090u) == 0x0000u,
         "双 Bank Wave RAM CPU 写 Bank 0 不应覆盖 Bank 1");
  for (uint32_t off = 0; off < 16u; off += 2u) {
    apu.write16(0x04000090u + off, 0x0000u);
  }
  apu.clearBuffer();
  apu.write16(0x04000080u, 0x4477u); // PSG Ch3 L/R 满音量开启
  apu.write16(0x04000082u, 0x0002u); // PSG 100% 音量
  apu.write16(0x04000070u, 0x00A0u); // bit5=1(64步), bit6=0(从Bank 0起), bit7=1
  apu.write16(0x04000072u, 0x2000u); // 100% 音量
  apu.write16(0x04000074u, 0x87F0u); // 高频使一帧内多次交替翻转 Bank 0/1
  apu.step(280896);
  apu.flushFrame();
  const auto &waveBuf = apu.getBuffer();
  int16_t minS = 32767, maxS = -32768;
  for (int16_t s : waveBuf) {
    minS = std::min(minS, s);
    maxS = std::max(maxS, s);
  }
  expect(maxS > 1000 && minS < -1000,
         "Channel 3 64 步双 Bank 模式应交替输出 Bank 0 (+1) 与 Bank 1 (-1) 波形");

  // 4. 可选 DC Blocker 开关与高通直流衰减校验
  APU dcApu;
  expect(!dcApu.isDcBlockerEnabled(), "APU 默认必须关闭 DC Blocker");
  dcApu.write16(0x04000084u, 0x0080u);
  dcApu.write16(0x04000082u, 0x0304u); // FIFO A L/R 100% 音量
  dcApu.write32(0x040000A0u, 0x40404040u);
  dcApu.onTimerOverflow(0);
  dcApu.step(280896);
  dcApu.flushFrame();
  const auto &flatBuf = dcApu.getBuffer();
  expect(!flatBuf.empty() && flatBuf.back() > 5000,
         "关闭 DC Blocker 时恒定 +64 FIFO A 样本应保留 ~8192 直流偏置");

  dcApu.clearBuffer();
  dcApu.setDcBlockerEnabled(true);
  for (int f = 0; f < 10; ++f) {
    dcApu.step(280896);
  }
  dcApu.flushFrame();
  const auto &hpBuf = dcApu.getBuffer();
  expect(!hpBuf.empty() && std::abs(hpBuf.back()) < 500,
         "启用 DC Blocker 后稳态直流偏置应迅速衰减趋零");

  std::cout << "APU Sweep, DAC Disable, Dual-Bank Wave & DC Blocker Passed!"
            << std::endl;
}

void testRingBufferLockFreePowerOf2() {
  std::cout << "Testing RingBuffer Power-of-2 & Lock-free RequestClear..."
            << std::endl;
  RingBuffer<int16_t> rb(1000);
  expect(rb.capacity() == 1024u,
         "RingBuffer 非 2 次幂容量应向上对齐至 1024");

  std::vector<int16_t> in700(700);
  for (size_t i = 0; i < in700.size(); ++i)
    in700[i] = static_cast<int16_t>(i);
  expect(rb.push(in700.data(), in700.size()) == 700u,
         "RingBuffer 首次写入 700 样本应全部成功");

  std::vector<int16_t> out600(600, -1);
  expect(rb.pop(out600.data(), 600u) == 600u,
         "RingBuffer 读取 600 样本应全部成功");
  for (int i = 0; i < 600; ++i) {
    expect(out600[static_cast<size_t>(i)] == i,
           "RingBuffer 首次读取数据应保持顺序一致");
  }

  // 写入 800 样本跨越 1024 容量边界回卷
  std::vector<int16_t> in800(800);
  for (size_t i = 0; i < in800.size(); ++i)
    in800[i] = static_cast<int16_t>(700 + i);
  expect(rb.push(in800.data(), in800.size()) == 800u,
         "RingBuffer 跨边界回卷写入 800 样本应全部成功");

  std::vector<int16_t> out900(900, -1);
  expect(rb.pop(out900.data(), 900u) == 900u,
         "RingBuffer 跨边界回卷读取 900 样本应全部成功");
  for (int i = 0; i < 900; ++i) {
    expect(out900[static_cast<size_t>(i)] == (600 + i),
           "RingBuffer 回卷读写后每个样本必须精确匹配");
  }

  // 测试无锁 requestClear() 同步交接清空机制
  expect(rb.push(in700.data(), 500u) == 500u,
         "写入 500 样本准备测试无锁清空");
  rb.requestClear();
  expect(rb.size() == 0u, "requestClear 后 size() 应立即对外报告 0");
  std::vector<int16_t> dummy(128, 123);
  expect(rb.pop(dummy.data(), dummy.size()) == 0u,
         "requestClear 后首次 pop() 应同步丢弃旧数据并返回 0");

  std::vector<int16_t> in128(128);
  for (int i = 0; i < 128; ++i)
    in128[static_cast<size_t>(i)] = static_cast<int16_t>(2000 + i);
  expect(rb.push(in128.data(), 128u) == 128u,
         "requestClear 后重新写入应正常工作");
  expect(rb.pop(dummy.data(), 128u) == 128u,
         "requestClear 后重新读出应正常返回 128 样本");
  for (int i = 0; i < 128; ++i) {
    expect(dummy[static_cast<size_t>(i)] == (2000 + i),
           "requestClear 后新写入样本数值应精确一致");
  }

  std::cout << "RingBuffer Power-of-2 & Lock-free RequestClear Passed!"
            << std::endl;
}

void testAMXDirect4WayGemmAccuracy() {
  std::cout << "Testing AMXDirect 4-Way Unrolled GEMM Accuracy..." << std::endl;
  using namespace Core::Accel;
  if (!isBackendAvailable(Backend::AMXDirect)) {
    std::cout << "AMXDirect unavailable; skipping." << std::endl;
    return;
  }

  const auto &scalarOps = getOps(Backend::Scalar);
  const auto &amxOps = getOps(Backend::AMXDirect);

  struct GemmCase {
    int M;
    int N;
    int K;
  };
  const GemmCase cases[] = {
      {32, 32, 1},
      {32, 32, 5},
      {64, 64, 67},
      {45, 53, 300},
  };

  for (const auto &c : cases) {
    std::vector<float> A(static_cast<size_t>(c.M) * c.K);
    std::vector<float> B(static_cast<size_t>(c.K) * c.N);
    std::vector<float> refC(static_cast<size_t>(c.M) * c.N, 0.0f);
    std::vector<float> amxC(static_cast<size_t>(c.M) * c.N, 0.0f);

    for (size_t i = 0; i < A.size(); ++i) {
      A[i] = static_cast<float>((static_cast<int>((i * 17u + 3u) % 29u)) - 14) /
             14.0f;
    }
    for (size_t i = 0; i < B.size(); ++i) {
      B[i] = static_cast<float>((static_cast<int>((i * 13u + 7u) % 23u)) - 11) /
             11.0f;
    }

    scalarOps.gemmFP32(c.M, c.N, c.K, A.data(), c.K, B.data(), c.N, refC.data(),
                       c.N);
    amxOps.gemmFP32(c.M, c.N, c.K, A.data(), c.K, B.data(), c.N, amxC.data(),
                    c.N);

    float maxDiff = 0.0f;
    for (size_t i = 0; i < refC.size(); ++i) {
      maxDiff = std::max(maxDiff, std::abs(refC[i] - amxC[i]));
    }
    expect(maxDiff <= 1e-3f,
           "AMXDirect 4 路展开微内核 GEMM 输出应与 Scalar 基准一致 (误差 <= 1e-3)");
  }

  std::cout << "AMXDirect 4-Way Unrolled GEMM Accuracy Passed!" << std::endl;
}

void testCheatCodeBreakerAndChtSerialization() {
  std::cout << "Testing CheatEngine CodeBreaker, CBACrypt & .cht Round-Trip..."
            << std::endl;

  // 1. 语法校验与格式推断
  auto badRes = CheatEngine::validateAndAnalyze("03001D04+000000\x3F\x3F");
  expect(!badRes.ok && !badRes.errorMessage.empty(),
         "含问号占位符的金手指应校验失败并返回错误原因");

  auto compactRes = CheatEngine::validateAndAnalyze("8202BCF8C350");
  expect(compactRes.ok &&
             compactRes.detectedFormat == CheatFormat::CodeBreaker,
         "无分隔 12 位十六进制应自动识别为 CodeBreaker");

  // 2. CodeBreaker 8/16-bit、位运算、加法、Slide(字节步长)、Super(3半字/行)与条件跳转
  Bus bus;
  CheatEngine engine;
  bus.write16(0x02000104u, 0x00F0u);
  bus.write16(0x02000400u, 0x0001u); // 条件寄存器: == 1
  bus.write16(0x02000420u, static_cast<uint16_t>(-2)); // 有符号负数 -2

  std::vector<CheatEntry> entries = {
      {"CB8", "32000100+005A", CheatFormat::CodeBreaker, true},
      {"CB16", "82000102+1234", CheatFormat::CodeBreaker, true},
      {"CBOr", "22000104+000F", CheatFormat::CodeBreaker, true},
      {"CBAnd", "62000104+0FF0", CheatFormat::CodeBreaker, true},
      {"CBAdd", "E2000104+0012", CheatFormat::CodeBreaker, true},
      {"CBCompact", "8202BCF8C350", CheatFormat::Auto, true},
      {"CBSlide", "42000200+6363+00010004+0048", CheatFormat::CodeBreaker, true},
      {"CBSuper", "52000300+0004+11223344+5566+77880000+0000",
       CheatFormat::CodeBreaker, true},
      // 条件为假时必须完整跳过紧跟的多行 4 Slide（不得把参数行误当指令执行）
      {"CBCondSkipSlide",
       "72000400+0002+42000410+AAAA+00010003+0002", CheatFormat::CodeBreaker,
       true},
      // 有符号 > (-2 与 1) 与按位 & 测试
      {"CBSignedGt", "C2000420+0001+82000430+0077", CheatFormat::CodeBreaker,
       true},
      {"CBBitAnd", "F2000400+0001+82000432+0088", CheatFormat::CodeBreaker,
       true},
      // D0000020 按键触发测试（A键 = bit0）
      {"CBKeyA", "D0000020+0001+82000440+0099", CheatFormat::CodeBreaker, true},
  };
  engine.setEnabled(true);
  engine.setEntries(entries);

  bus.setKeyInput(0x03FFu); // 全部抬起
  engine.applyFrame(bus);

  expect(bus.read8(0x02000100u) == 0x5Au, "CB Type 3 应写入 8-bit 数值");
  expect(bus.read16(0x02000102u) == 0x1234u, "CB Type 8 应写入 16-bit 数值");
  expect(bus.read16(0x02000104u) == 0x0102u,
         "CB Type 2(OR)/6(AND)/E(ADD) 组合运算结果应为 0x0102");
  expect(bus.read16(0x0202BCF8u) == 0xC350u,
         "12 位连写 CB 代码应写入 0x0202BCF8 = 0xC350");

  expect(bus.read16(0x02000200u) == 0x6363u &&
             bus.read16(0x02000248u) == 0x6364u &&
             bus.read16(0x02000290u) == 0x6365u &&
             bus.read16(0x020002D8u) == 0x6366u,
         "CB Type 4 Slide 应按字节步长 0x48 写入递增值");

  expect(bus.read32(0x02000300u) == 0x44332211u &&
             bus.read32(0x02000304u) == 0x88776655u,
         "CB Type 5 Super 应按大端字节序逐字节填入连续内存");

  expect(bus.read16(0x02000410u) == 0u && bus.read16(0x02000412u) == 0u,
         "CB Type 7 条件为假时必须跳过紧随的整条多行 Slide 指令");
  expect(bus.read16(0x02000430u) == 0x0077u,
         "CB Type C 有符号比较 (-2 < 1) 应为真并写入 0x0077");
  expect(bus.read16(0x02000432u) == 0x0088u,
         "CB Type F 按位与比较应为真并写入 0x0088");
  expect(bus.read16(0x02000440u) == 0u,
         "CB D0000020 未按下 A 键时不得写入 0x02000440");

  bus.setKeyInput(0x03FEu); // 按下 A 键 (bit0=0)
  engine.applyFrame(bus);
  expect(bus.read16(0x02000440u) == 0x0099u,
         "CB D0000020 按下 A 键后应触发写入 0x0099");

  // 3. CBACrypt (9 种子) 加解密端到端自洽校验
  auto cbEncRand = [](uint32_t &rng) -> uint32_t {
    uint32_t r1 = rng * 0x41C64E6Du + 0x3039u;
    uint32_t r2 = r1 * 0x41C64E6Du + 0x3039u;
    uint32_t r3 = r2 * 0x41C64E6Du + 0x3039u;
    rng = r3;
    return ((r1 << 14) & 0xC0000000u) | ((r2 >> 1) & 0x3FFF8000u) |
           ((r3 >> 16) & 0x00007FFFu);
  };
  auto cbEncRor = [](uint32_t v, int b) { return (v >> b) | (v << (32 - b)); };
  auto cbEncSwap = [&](uint32_t &rng, size_t n) -> size_t {
    uint32_t roll = cbEncRand(rng);
    uint32_t count = static_cast<uint32_t>(n);
    if (roll == count)
      roll = 0;
    if (roll < count)
      return roll;
    uint32_t bit = 1;
    while (count < 0x10000000u && count < roll) {
      count <<= 4;
      bit <<= 4;
    }
    while (count < 0x80000000u && count < roll) {
      count <<= 1;
      bit <<= 1;
    }
    uint32_t mask = 0;
    while (true) {
      mask = 0;
      if (roll >= count)
        roll -= count;
      if (roll >= (count >> 1)) {
        roll -= (count >> 1);
        mask |= cbEncRor(bit, 1);
      }
      if (roll >= (count >> 2)) {
        roll -= (count >> 2);
        mask |= cbEncRor(bit, 2);
      }
      if (roll >= (count >> 3)) {
        roll -= (count >> 3);
        mask |= cbEncRor(bit, 3);
      }
      if (roll == 0 || (bit >> 4) == 0)
        break;
      bit >>= 4;
      count >>= 4;
    }
    mask &= 0xE0000000u;
    if (mask != 0 && (bit & 7u) != 0) {
      if (mask & cbEncRor(bit, 3))
        roll += count >> 3;
      if (mask & cbEncRor(bit, 2))
        roll += count >> 2;
      if (mask & cbEncRor(bit, 1))
        roll += count >> 1;
    }
    return std::min<size_t>(roll, n - 1u);
  };
  // 用种子 91234567 1234 加密明文 82000500 CAFE
  uint32_t mOp1 = 0x91234567u;
  uint16_t mOp2 = 0x1234u;
  uint32_t rng = (mOp2 & 0xFFu) ^ 0x1111u;
  uint8_t tbl[48];
  for (int i = 0; i < 48; ++i)
    tbl[i] = static_cast<uint8_t>(i);
  for (int i = 0; i < 0x50; ++i) {
    size_t x = cbEncSwap(rng, 48);
    size_t y = cbEncSwap(rng, 48);
    std::swap(tbl[x], tbl[y]);
  }
  rng = 0x4EFAD1C3u;
  for (uint32_t i = 0; i < ((mOp1 >> 24) & 0xFu); ++i)
    rng = cbEncRand(rng);
  uint32_t s2 = cbEncRand(rng), s3 = cbEncRand(rng);
  rng = (mOp2 >> 8) ^ 0xF254u;
  for (uint32_t i = 0; i < (mOp2 >> 8); ++i)
    rng = cbEncRand(rng);
  uint32_t s0 = cbEncRand(rng), s1 = cbEncRand(rng);

  uint32_t pOp1 = 0x82000500u ^ s2;
  uint16_t pOp2 = static_cast<uint16_t>(0xCAFEu ^ (s3 & 0xFFFFu));
  uint8_t buf[6] = {static_cast<uint8_t>(pOp1 >> 24),
                    static_cast<uint8_t>(pOp1 >> 16),
                    static_cast<uint8_t>(pOp1 >> 8),
                    static_cast<uint8_t>(pOp1),
                    static_cast<uint8_t>(pOp2 >> 8),
                    static_cast<uint8_t>(pOp2)};
  // 逆向实施 XOR 混淆层与比特置换层
  buf[0] ^= static_cast<uint8_t>(mOp1);
  for (int i = 1; i <= 5; ++i)
    buf[i] ^= static_cast<uint8_t>(mOp1 ^ buf[i - 1]);
  buf[5] ^= static_cast<uint8_t>(mOp1 >> 8);
  for (int i = 4; i >= 0; --i)
    buf[i] ^= static_cast<uint8_t>((mOp1 >> 8) ^ buf[i + 1]);
  pOp1 = ((static_cast<uint32_t>(buf[0]) << 24) |
          (static_cast<uint32_t>(buf[1]) << 16) |
          (static_cast<uint32_t>(buf[2]) << 8) | buf[3]) ^
         s0;
  pOp2 = static_cast<uint16_t>(((static_cast<uint16_t>(buf[4]) << 8) | buf[5]) ^
                               (s1 & 0xFFFFu));
  uint8_t ebuf[6] = {static_cast<uint8_t>(pOp1 >> 24),
                     static_cast<uint8_t>(pOp1 >> 16),
                     static_cast<uint8_t>(pOp1 >> 8),
                     static_cast<uint8_t>(pOp1),
                     static_cast<uint8_t>(pOp2 >> 8),
                     static_cast<uint8_t>(pOp2)};
  for (int i = 0; i < 48; ++i) {
    const size_t ox = static_cast<size_t>(i) >> 3;
    const size_t oy = static_cast<size_t>(tbl[i]) >> 3;
    const int bx = i & 7;
    const int by = tbl[i] & 7;
    const uint8_t x = (ebuf[ox] >> bx) & 1u;
    const uint8_t y = (ebuf[oy] >> by) & 1u;
    ebuf[ox] = static_cast<uint8_t>((ebuf[ox] & ~(1u << bx)) | (y << bx));
    ebuf[oy] = static_cast<uint8_t>((ebuf[oy] & ~(1u << by)) | (x << by));
  }
  pOp1 = (static_cast<uint32_t>(ebuf[0]) << 24) |
         (static_cast<uint32_t>(ebuf[1]) << 16) |
         (static_cast<uint32_t>(ebuf[2]) << 8) | ebuf[3];
  pOp2 = static_cast<uint16_t>((static_cast<uint16_t>(ebuf[4]) << 8) | ebuf[5]);
  char cbEncBuf[64];
  std::snprintf(cbEncBuf, sizeof(cbEncBuf), "%08X %04X+%08X %04X", mOp1, mOp2,
                pOp1, pOp2);
  engine.setEntries({{"CBEnc", cbEncBuf, CheatFormat::CodeBreaker, true}});
  engine.applyFrame(bus);
  expect(bus.read16(0x02000500u) == 0xCAFEu,
         "CBACrypt (9 种子) 解密后应精确写入 0x02000500 = 0xCAFE");

  // 4. .cht 文件解析与序列化双向往返
  const std::string chtSample =
      "cheats = 2\n\n"
      "cheat0_desc = \"Infinite \\\"HP\\\"\"\n"
      "cheat0_code = \"8201327A+270F\"\n"
      "cheat0_enable = true\n\n"
      "cheat1_desc = \"Max Money\"\n"
      "cheat1_code = \"02000250:05F5E0FF\"\n"
      "cheat1_enable = false\n";
  auto parsed = CheatEngine::parseChtText(chtSample);
  expect(parsed.size() == 2u && parsed[0].enabled && !parsed[1].enabled &&
             parsed[0].format == CheatFormat::CodeBreaker &&
             parsed[1].format == CheatFormat::Raw,
         "parseChtText 应准确解析数量、启用状态及格式");
  auto serialized = CheatEngine::serializeChtText(parsed);
  auto reparsed = CheatEngine::parseChtText(serialized);
  expect(reparsed.size() == 2u && reparsed[0].code == parsed[0].code &&
             reparsed[1].code == parsed[1].code &&
             reparsed[0].enabled == parsed[0].enabled,
         "serializeChtText -> parseChtText 往返应完全一致");

  std::cout << "CheatEngine CodeBreaker, CBACrypt & .cht Round-Trip Passed!"
            << std::endl;
}

void testCheatARv3GameSharkAndRomPatch() {
  std::cout << "Testing CheatEngine ARv3 TEA, GameShark v1 & Reversible ROM "
               "Patch..."
            << std::endl;

  GBA gba;
  std::vector<uint8_t> rom(512u * 1024u, 0);
  // 写入最小合法 ROM 入口与 0x0804C078 处的原始半字 0x1234
  rom[0] = 0xFE;
  rom[1] = 0xFF;
  rom[2] = 0xFF;
  rom[3] = 0xEA; // B .
  std::memcpy(&rom[0xA0], "POKEMON FIRE", 12);
  std::memcpy(&rom[0xAC], "BPRE", 4);
  rom[0x4C078u] = 0x34u;
  rom[0x4C079u] = 0x12u;

  gba.loadROM(rom);
  gba.reset();
  Bus &bus = gba.getBus();
  const uint32_t origFp = bus.computeROMFingerprint();
  expect(bus.read16(0x0804C078u) == 0x1234u, "ROM 初始半字应为 0x1234");

  // 1. 真实 ARv3 TEA 加密 ROM Patch + SaveState 稳定性测试
  auto arRes = CheatEngine::validateAndAnalyze(
      "24C35E88+037C3033+78DA95DF+44018CB4", CheatFormat::Auto);
  expect(arRes.ok && arRes.detectedFormat == CheatFormat::ActionReplayV3,
         "应自动识别为 ActionReplayV3 并成功解密 ROM Patch");

  auto &cheats = gba.getCheats();
  cheats.setEnabled(true);
  cheats.setEntries(
      {{"FireRed AntiDMA", "24C35E88+037C3033+78DA95DF+44018CB4",
        CheatFormat::Auto, true}});
  cheats.syncRomPatches(bus);
  expect(bus.read16(0x0804C078u) == 0x2100u,
         "启用 ARv3 ROM Patch 后 0x0804C078 应变为 0x2100");
  expect(bus.computeROMFingerprint() == origFp,
         "启用 ROM Patch 后 computeROMFingerprint() 必须保持不变");

  std::vector<uint8_t> stateBytes;
  std::string errMsg;
  expect(gba.saveStateToBytes(stateBytes) &&
             gba.loadStateFromBytes(stateBytes, &errMsg),
         "开启 ROM Patch 期间即时存读档应通过指纹校验");

  cheats.setEntries(
      {{"FireRed AntiDMA", "24C35E88+037C3033+78DA95DF+44018CB4",
        CheatFormat::Auto, false}});
  cheats.syncRomPatches(bus);
  expect(bus.read16(0x0804C078u) == 0x1234u,
         "禁用 ROM Patch 后 0x0804C078 必须精确还原为原始 0x1234");

  // 2. 真实 GameShark v1 TEA 加密样例: 8212A4CD+CA2569BD -> [0x0202DE90] = 0x09010902
  auto gsRes =
      CheatEngine::validateAndAnalyze("8212A4CD+CA2569BD", CheatFormat::Auto);
  expect(gsRes.ok && gsRes.detectedFormat == CheatFormat::GameSharkV1,
         "应自动识别为 GameSharkV1 TEA 密文");
  cheats.setEntries(
      {{"BoF GSv1", "8212A4CD+CA2569BD", CheatFormat::Auto, true}});
  cheats.applyFrame(bus);
  expect(bus.read32(0x0202DE90u) == 0x09010902u,
         "GameShark v1 解密后应写入 0x0202DE90 = 0x09010902");

  // 3. ARv3 间接写(42)、范围写(00)、IF...ELSE...ENDIF 条件块
  bus.write32(0x02000500u, 0x02000600u);
  bus.write8(0x02000800u, 1u);
  cheats.setEntries({
      {"PAR3 Indirect+Range+Block",
       "42200500 00031122 "
       "00200700 000003AA "
       "88200800 00000001 "
       "02200810 0000BBBB "
       "00000000 60000000 "
       "02200810 0000CCCC "
       "00000000 40000000",
       CheatFormat::ActionReplayV3, true},
  });
  cheats.applyFrame(bus);
  expect(bus.read16(0x02000606u) == 0x1122u,
         "ARv3 间接写 (42) 应向 [0x02000500]+6 写入 0x1122");
  expect(bus.read8(0x02000700u) == 0xAAu && bus.read8(0x02000703u) == 0xAAu,
         "ARv3 范围写 (00) 应填充 4 字节 0xAA");
  expect(bus.read16(0x02000810u) == 0xBBBBu,
         "ARv3 条件块为真时应执行 IF 分支写入 0xBBBB");

  bus.write8(0x02000800u, 0u);
  cheats.applyFrame(bus);
  expect(bus.read16(0x02000810u) == 0xCCCCu,
         "ARv3 条件块为假时应跳过 IF 并执行 ELSE 分支写入 0xCCCC");

  std::cout
      << "CheatEngine ARv3 TEA, GameShark v1 & Reversible ROM Patch Passed!"
      << std::endl;
}

void testCheatGBAIntegrationAndGameMatcher() {
  std::cout << "Testing GBA stepFrame Cheat Integration & Game Matcher..."
            << std::endl;

  GBA gba;
  std::vector<uint8_t> rom(64u * 1024u, 0);
  rom[0] = 0xFE;
  rom[1] = 0xFF;
  rom[2] = 0xFF;
  rom[3] = 0xEA; // B .
  gba.loadROM(rom);
  gba.reset();

  gba.getCheats().setEnabled(true);
  gba.getCheats().setEntries({
      {"RawWrite", "02000100:BEEF", CheatFormat::Raw, true},
      {"CBWrite", "82000104+CAFE", CheatFormat::CodeBreaker, true},
  });
  gba.stepFrame(nullptr, 0);
  expect(gba.getBus().read16(0x02000100u) == 0xBEEFu &&
             gba.getBus().read16(0x02000104u) == 0xCAFEu,
         "GBA::stepFrame 在金手指启用时应每帧写入 RAM");

  gba.getCheats().setEnabled(false);
  gba.getBus().write16(0x02000100u, 0u);
  gba.getBus().write16(0x02000104u, 0u);
  gba.stepFrame(nullptr, 0);
  expect(gba.getBus().read16(0x02000100u) == 0u &&
             gba.getBus().read16(0x02000104u) == 0u,
         "关闭全局金手指开关后 stepFrame 不得继续覆写 RAM");

  // 验证内置金手指库真实游戏名精准匹配（含易混淆系列续作）
  const std::vector<std::string> libFiles = {
      "Castlevania - Aria of Sorrow (USA, Europe) (Code Breaker).cht",
      "Castlevania - Circle of the Moon (USA) (Code Breaker).cht",
      "Fire Emblem (USA, Australia).cht",
      "Fire Emblem - The Sacred Stones (USA, Australia) (CodeBreaker).cht",
      "Golden Sun (USA, Europe).cht",
      "Golden Sun - The Lost Age (USA, Europe).cht",
      "Advance Wars (USA, Europe) (Code Breaker).cht",
  };
  auto bestMatch = [&](const std::string &romFile, const std::string &hdr) {
    std::string best;
    int bestScore = -1;
    for (const auto &f : libFiles) {
      int sc = CheatEngine::scoreGameMatch(romFile, hdr, f);
      if (sc > bestScore) {
        bestScore = sc;
        best = f;
      }
    }
    return best;
  };

  expect(bestMatch("Castlevania - Aria of Sorrow (USA).gba", "CASTLEVANIA2") ==
             "Castlevania - Aria of Sorrow (USA, Europe) (Code Breaker).cht",
         "应精准匹配 Castlevania - Aria of Sorrow");
  expect(bestMatch("Fire Emblem - The Sacred Stones (USA, Australia).gba",
                   "FIREEMBLEM2E") ==
             "Fire Emblem - The Sacred Stones (USA, Australia) "
             "(CodeBreaker).cht",
         "应精准匹配 Fire Emblem - The Sacred Stones");
  expect(bestMatch("Golden Sun (USA, Europe).gba", "Golden_Sun_A") ==
             "Golden Sun (USA, Europe).cht",
         "应精准匹配 Golden Sun 原作而非续作 The Lost Age");

  std::cout << "GBA stepFrame Cheat Integration & Game Matcher Passed!"
            << std::endl;
}

int main() {
  testARMDataProcessing();
  testThumbDataProcessing();
  testPPUAffineAndBitmap();
  testAPURegistersAndRouting();
  testBackupPersistence();
  testLZ77();
  testARMDecodeTableFull();
  testBusMirroringAndSRAM();
  testTimerCascadeAndHalt();
  testDMAFastPathAndSoundDMA();
  testPPUBugFixes();
  testCrossPageFastFetch();
  testAccelBackends();
  testPPUBlendAndColorAndUpscale();
  testAPUAntiAliasingAndContinuity();
  testSaveAndLoadState();
  testPPUAffineObjAndWindows();
  testOamRowTableAndScanlineCapture();
  testEndToEndAllBackendsConsistency();
  testARMCyclesAndSWPAndUnaligned();
  testALUFlagsEdgeCases();
  testHBlankIRQAndDMADstReload();
  testIntrWaitStrictMaskAndHleSwi();
  testFastUpscaleAndDynamicROMMirror();
  testPPUForcedBlankAndVramDirtyPages();
  testAPUSweepDualBankAndDcBlocker();
  testRingBufferLockFreePowerOf2();
  testAMXDirect4WayGemmAccuracy();
  testCheatCodeBreakerAndChtSerialization();
  testCheatARv3GameSharkAndRomPatch();
  testCheatGBAIntegrationAndGameMatcher();
  if (failures != 0) {
    std::cerr << failures << " test assertion(s) failed" << std::endl;
    return 1;
  }
  std::cout << "All Tests Passed!" << std::endl;
  return 0;
}
