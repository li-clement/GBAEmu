#pragma once

#include "SaveState.h"
#include <cstdint>
#include <cstring>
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

  // 显式小端内存读写助手（编译为单条加载/存储指令并遵守 strict-aliasing）
  static inline uint16_t load16LE(const uint8_t *ptr) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    uint16_t v;
    std::memcpy(&v, ptr, sizeof(v));
    return v;
#else
    return static_cast<uint16_t>(ptr[0]) |
           (static_cast<uint16_t>(ptr[1]) << 8);
#endif
  }

  static inline uint32_t load32LE(const uint8_t *ptr) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    uint32_t v;
    std::memcpy(&v, ptr, sizeof(v));
    return v;
#else
    return static_cast<uint32_t>(ptr[0]) |
           (static_cast<uint32_t>(ptr[1]) << 8) |
           (static_cast<uint32_t>(ptr[2]) << 16) |
           (static_cast<uint32_t>(ptr[3]) << 24);
#endif
  }

  static inline void store16LE(uint8_t *ptr, uint16_t value) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    std::memcpy(ptr, &value, sizeof(value));
#else
    ptr[0] = static_cast<uint8_t>(value);
    ptr[1] = static_cast<uint8_t>(value >> 8);
#endif
  }

  static inline void store32LE(uint8_t *ptr, uint32_t value) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    std::memcpy(ptr, &value, sizeof(value));
#else
    ptr[0] = static_cast<uint8_t>(value);
    ptr[1] = static_cast<uint8_t>(value >> 8);
    ptr[2] = static_cast<uint8_t>(value >> 16);
    ptr[3] = static_cast<uint8_t>(value >> 24);
#endif
  }

  // GBA VRAM 128KB 地址空间镜像至 96KB（0x18000..0x1FFFF -> 0x10000..0x17FFF）
  static inline uint32_t mirrorVRAM(uint32_t addr) {
    uint32_t off = addr & 0x1FFFFu;
    if (off >= 0x18000u)
      off -= 0x8000u;
    return off;
  }

  // 高速内联内存访问（热路径直接命中，带副作用/特殊页走慢路径）
  inline uint8_t read8(uint32_t addr) {
    switch (addr >> 24) {
    case 0x02:
      return wram_board[addr & 0x3FFFFu];
    case 0x03:
      return wram_chip[addr & 0x7FFFu];
    case 0x05:
      return palette[addr & 0x3FFu];
    case 0x06:
      return vram[mirrorVRAM(addr)];
    case 0x07:
      return oam[addr & 0x3FFu];
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B:
    case 0x0C:
      return rom[addr & 0x01FFFFFFu];
    case 0x0D:
      if (!hasEEPROM_)
        return rom[addr & 0x01FFFFFFu];
      return read8Slow(addr);
    default:
      return read8Slow(addr);
    }
  }

  inline uint16_t read16(uint32_t addr) {
    switch (addr >> 24) {
    case 0x02:
      return load16LE(&wram_board[addr & 0x3FFFEu]);
    case 0x03:
      return load16LE(&wram_chip[addr & 0x7FFEu]);
    case 0x05:
      return load16LE(&palette[addr & 0x3FEu]);
    case 0x06:
      return load16LE(&vram[mirrorVRAM(addr) & ~1u]);
    case 0x07:
      return load16LE(&oam[addr & 0x3FEu]);
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B:
    case 0x0C:
      return load16LE(&rom[addr & 0x01FFFFFEu]);
    case 0x0D:
      if (!hasEEPROM_)
        return load16LE(&rom[addr & 0x01FFFFFEu]);
      return read16Slow(addr);
    default:
      return read16Slow(addr);
    }
  }

  inline uint32_t read32(uint32_t addr) {
    switch (addr >> 24) {
    case 0x02:
      return load32LE(&wram_board[addr & 0x3FFFCu]);
    case 0x03:
      return load32LE(&wram_chip[addr & 0x7FFCu]);
    case 0x05:
      return load32LE(&palette[addr & 0x3FCu]);
    case 0x06:
      return load32LE(&vram[mirrorVRAM(addr) & ~3u]);
    case 0x07:
      return load32LE(&oam[addr & 0x3FCu]);
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B:
    case 0x0C:
      return load32LE(&rom[addr & 0x01FFFFFCu]);
    case 0x0D:
      if (!hasEEPROM_)
        return load32LE(&rom[addr & 0x01FFFFFCu]);
      return read32Slow(addr);
    default:
      return read32Slow(addr);
    }
  }

  inline void write8(uint32_t addr, uint8_t value) {
    switch (addr >> 24) {
    case 0x02:
      wram_board[addr & 0x3FFFFu] = value;
      return;
    case 0x03:
      wram_chip[addr & 0x7FFFu] = value;
      return;
    case 0x05:
      palette[addr & 0x3FFu] = value;
      paletteDirty_ = true;
      return;
    case 0x06:
      vram[mirrorVRAM(addr)] = value;
      return;
    case 0x07:
      oam[addr & 0x3FFu] = value;
      oamDirty_ = true;
      return;
    default:
      write8Slow(addr, value);
      return;
    }
  }

  inline void write16(uint32_t addr, uint16_t value) {
    switch (addr >> 24) {
    case 0x02:
      store16LE(&wram_board[addr & 0x3FFFEu], value);
      return;
    case 0x03:
      store16LE(&wram_chip[addr & 0x7FFEu], value);
      return;
    case 0x05:
      store16LE(&palette[addr & 0x3FEu], value);
      paletteDirty_ = true;
      return;
    case 0x06:
      store16LE(&vram[mirrorVRAM(addr) & ~1u], value);
      return;
    case 0x07:
      store16LE(&oam[addr & 0x3FEu], value);
      oamDirty_ = true;
      return;
    default:
      write16Slow(addr, value);
      return;
    }
  }

  inline void write32(uint32_t addr, uint32_t value) {
    switch (addr >> 24) {
    case 0x02:
      store32LE(&wram_board[addr & 0x3FFFCu], value);
      return;
    case 0x03:
      store32LE(&wram_chip[addr & 0x7FFCu], value);
      return;
    case 0x05:
      store32LE(&palette[addr & 0x3FCu], value);
      paletteDirty_ = true;
      return;
    case 0x06:
      store32LE(&vram[mirrorVRAM(addr) & ~3u], value);
      return;
    case 0x07:
      store32LE(&oam[addr & 0x3FCu], value);
      oamDirty_ = true;
      return;
    default:
      write32Slow(addr, value);
      return;
    }
  }

  // Special IO methods
  void setKeyInput(uint16_t value);
  void requestInterrupt(uint16_t flag);
  void lockBIOSVectorTable() { vectorTableWritable_ = false; }

  void loadBIOS(const std::vector<uint8_t> &data);
  void loadROM(const std::vector<uint8_t> &data);

  // Direct memory access for PPU rendering optimization
  const uint8_t *getPalettePointer() const { return palette.data(); }
  const uint8_t *getVRAMPointer() const { return vram.data(); }
  const uint8_t *getOAMPointer() const { return oam.data(); }
  const uint8_t *getIORegsPointer() const { return io_regs.data(); }

  // 调色板与 OAM 脏标记（供 PPU 维护 RGBA 查找表与行级精灵索引表）
  inline bool isPaletteDirty() const { return paletteDirty_; }
  inline void clearPaletteDirty() { paletteDirty_ = false; }
  inline void markPaletteDirty() { paletteDirty_ = true; }
  inline bool isOamDirty() const { return oamDirty_; }
  inline void clearOamDirty() { oamDirty_ = false; }
  inline void markOamDirty() { oamDirty_ = true; }

  // Fast direct IO access for performance hot paths
  inline uint16_t readIO16Direct(uint16_t offset) const {
    return load16LE(&io_regs[offset]);
  }

  inline uint32_t readIO32Direct(uint16_t offset) const {
    return load32LE(&io_regs[offset]);
  }

  inline void writeIO16Direct(uint16_t offset, uint16_t value) {
    store16LE(&io_regs[offset], value);
  }

  // CPU 快速取指页指针（仅对无副作用且大小固定为 2^N 的代码页生效）
  inline const uint8_t *getFastCodePage(uint32_t page, uint32_t &mask) const {
    switch (page) {
    case 0x02:
      mask = 0x3FFFFu;
      return wram_board.data();
    case 0x03:
      mask = 0x7FFFu;
      return wram_chip.data();
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B:
    case 0x0C:
      mask = 0x01FFFFFFu;
      return rom.data();
    default:
      return nullptr;
    }
  }

  // DMA / HLE 连续内存块快速指针（越界或存在 IO/Backup 副作用时返回 nullptr）
  uint8_t *getDMAPointer(uint32_t addr, uint32_t byteLen, bool isWrite,
                         bool &hitsPalette);

  // 存档后端
  void setBackup(Backup *b);

  // ROM 数据访问（供存档类型检测使用）
  const uint8_t *getROMData() const { return rom.data(); }
  size_t getROMSize() const { return rom.size(); }

  // 计算 ROM 指纹（用于防止跨游戏误读即时存档）
  uint32_t computeROMFingerprint() const;

  // 即时存档序列化与反序列化
  void serialize(StateWriter &w) const;
  bool deserialize(StateReader &r);

private:
  void initMemoryMap();

  uint8_t read8Slow(uint32_t addr);
  uint16_t read16Slow(uint32_t addr);
  uint32_t read32Slow(uint32_t addr);
  void write8Slow(uint32_t addr, uint8_t value);
  void write16Slow(uint32_t addr, uint16_t value);
  void write32Slow(uint32_t addr, uint32_t value);

  uint8_t *memory_map[256];

  std::vector<uint8_t> bios;        // 16KB BIOS
  bool vectorTableWritable_ = true; // 无 BIOS 时可写 0x00-0x3F；有 BIOS 时只读
  std::vector<uint8_t> wram_board;  // 256KB On-board WRAM
  std::vector<uint8_t> wram_chip;   // 32KB On-chip WRAM
  std::vector<uint8_t> io_regs;     // 4KB IO Registers
  std::vector<uint8_t> palette;     // 1KB Palette RAM
  std::vector<uint8_t> vram;        // 96KB VRAM
  std::vector<uint8_t> oam;         // 1KB OAM
  std::vector<uint8_t> rom;         // Cartridge ROM (up to 32MB)

  bool hasEEPROM_ = false;
  bool paletteDirty_ = true;
  bool oamDirty_ = true;

  APU *apu = nullptr;
  Backup *backup = nullptr;
  CPU *cpu = nullptr;
  GBA *gba = nullptr;
};

} // namespace Core
