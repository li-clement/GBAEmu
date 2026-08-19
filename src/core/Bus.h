#pragma once

#include <cstdint>
#include <vector>

namespace Core {

class APU;    // Forward decl
class Backup; // Forward decl
class CPU;    // Forward decl
class GBA;    // Forward decl

class Bus {
public:
  Bus();
  ~Bus();

  void setAPU(APU *apu) { this->apu = apu; }
  void setCPU(CPU *cpu) { this->cpu = cpu; }
  void setGBA(GBA *gba) { this->gba = gba; }

  // Basic memory access
  template <typename T> T read(uint32_t addr);

  template <typename T> void write(uint32_t addr, T value);

  // Specialized for 8/16/32 bits
  uint8_t read8(uint32_t addr);
  uint16_t read16(uint32_t addr);
  uint32_t read32(uint32_t addr);

  void write8(uint32_t addr, uint8_t value);
  void write16(uint32_t addr, uint16_t value);
  void write32(uint32_t addr, uint32_t value);

  // Special IO methods
  void setKeyInput(uint16_t value);
  void requestInterrupt(uint16_t flag);
  void lockBIOSVectorTable() { vectorTableWritable_ = false; }

  void loadBIOS(const std::vector<uint8_t> &data);
  void loadROM(const std::vector<uint8_t> &data);

  // Direct memory access for PPU rendering optimization
  const uint8_t* getPalettePointer() const { return palette.data(); }
  const uint8_t* getVRAMPointer() const { return vram.data(); }
  const uint8_t* getOAMPointer() const { return oam.data(); }
  const uint8_t* getIORegsPointer() const { return io_regs.data(); }

  // Fast direct IO access for performance hot paths
  inline uint16_t readIO16Direct(uint16_t offset) const {
    return static_cast<uint16_t>(io_regs[offset]) |
           (static_cast<uint16_t>(io_regs[offset + 1]) << 8);
  }
  
  inline void writeIO16Direct(uint16_t offset, uint16_t value) {
    io_regs[offset] = static_cast<uint8_t>(value);
    io_regs[offset + 1] = static_cast<uint8_t>(value >> 8);
  }

  // 存档后端
  void setBackup(Backup *b) { backup = b; }

  // ROM 数据访问（供存档类型检测使用）
  const uint8_t* getROMData() const { return rom.data(); }
  size_t getROMSize() const { return rom.size(); }

private:
  void initMemoryMap();

  // Fast translation table for Memory Map:
  // We use the top 8 bits (addr >> 24) to find the page pointer.
  // GBA memory is mapped from 0x00 to 0x0E max.
  uint8_t* memory_map[256];
  
  std::vector<uint8_t> bios; // 16KB BIOS
  bool vectorTableWritable_ = true; // 无 BIOS 时可写 0x00-0x3F；有 BIOS 时只读
  std::vector<uint8_t> wram_board; // 256KB On-board WRAM
  std::vector<uint8_t> wram_chip;  // 32KB On-chip WRAM
  std::vector<uint8_t> io_regs;    // 1KB IO Registers
  std::vector<uint8_t> palette;    // 1KB Palette RAM
  std::vector<uint8_t> vram;       // 96KB VRAM
  std::vector<uint8_t> oam;        // 1KB OAM
  std::vector<uint8_t> rom;        // Cartridge ROM (up to 32MB)

  // Memory map regions
  // 00000000-00003FFF BIOS
  // 02000000-0203FFFF On-board WRAM
  // 03000000-03007FFF On-chip WRAM
  // 08000000-.......  Game ROM

  APU *apu = nullptr;
  Backup *backup = nullptr;
  CPU *cpu = nullptr;
  GBA *gba = nullptr;
};

} // namespace Core
