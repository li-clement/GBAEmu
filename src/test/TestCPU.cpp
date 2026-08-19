#include "../core/APU.h"
#include "../core/Backup.h"
#include "../core/Bus.h"
#include "../core/CPU.h"
#include "../core/PPU.h"
#include <cassert>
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

int main() {
  testARMDataProcessing();
  testThumbDataProcessing();
  testPPUAffineAndBitmap();
  testAPURegistersAndRouting();
  testBackupPersistence();
  testLZ77();
  if (failures != 0) {
    std::cerr << failures << " test assertion(s) failed" << std::endl;
    return 1;
  }
  std::cout << "All Tests Passed!" << std::endl;
  return 0;
}
