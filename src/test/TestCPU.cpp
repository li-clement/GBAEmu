#include "../core/APU.h"
#include "../core/Accel/AccelBackend.h"
#include "../core/Backup.h"
#include "../core/Bus.h"
#include "../core/CPU.h"
#include "../core/GBA.h"
#include "../core/IORegisters.h"
#include "../core/PPU.h"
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
  if (failures != 0) {
    std::cerr << failures << " test assertion(s) failed" << std::endl;
    return 1;
  }
  std::cout << "All Tests Passed!" << std::endl;
  return 0;
}
