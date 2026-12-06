#pragma once

#include "SaveState.h"
#include <cstdint>
#include <cstring>
#include <string>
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

  // 高速 FastMem 页表内联内存访问（热路径单次查表命中，带副作用/VRAM/特殊页回落）
  inline uint8_t read8(uint32_t addr) {
    const uint32_t page = addr >> 24;
    if (page < 16u) [[likely]] {
      const uint8_t *ptr = fastReadPtr_[page];
      if (ptr) [[likely]] {
        return ptr[addr & fastReadMask_[page]];
      }
      if (page == 0x06u) {
        return vram[mirrorVRAM(addr)];
      }
    }
    return read8Slow(addr);
  }

  inline uint16_t read16(uint32_t addr) {
    const uint32_t page = addr >> 24;
    if (page < 16u) [[likely]] {
      const uint8_t *ptr = fastReadPtr_[page];
      if (ptr) [[likely]] {
        return load16LE(&ptr[addr & fastReadMask_[page] & ~1u]);
      }
      if (page == 0x06u) {
        return load16LE(&vram[mirrorVRAM(addr) & ~1u]);
      }
    }
    return read16Slow(addr);
  }

  inline uint32_t read32(uint32_t addr) {
    const uint32_t page = addr >> 24;
    if (page < 16u) [[likely]] {
      const uint8_t *ptr = fastReadPtr_[page];
      if (ptr) [[likely]] {
        return load32LE(&ptr[addr & fastReadMask_[page] & ~3u]);
      }
      if (page == 0x06u) {
        return load32LE(&vram[mirrorVRAM(addr) & ~3u]);
      }
    }
    return read32Slow(addr);
  }

  inline void write8(uint32_t addr, uint8_t value) {
    const uint32_t page = addr >> 24;
    if (page < 16u) [[likely]] {
      uint8_t *ptr = fastWritePtr_[page];
      if (ptr) [[likely]] {
        ptr[addr & fastWriteMask_[page]] = value;
        return;
      }
      if (page == 0x06u) {
        const uint32_t off = mirrorVRAM(addr);
        vram[off] = value;
        vramDirtyPages_ |= (1u << (off >> 12));
        return;
      }
      if (page == 0x05u) {
        palette[addr & 0x3FFu] = value;
        paletteDirty_ = true;
        return;
      }
      if (page == 0x07u) {
        oam[addr & 0x3FFu] = value;
        oamDirty_ = true;
        return;
      }
    }
    write8Slow(addr, value);
  }

  inline void write16(uint32_t addr, uint16_t value) {
    const uint32_t page = addr >> 24;
    if (page < 16u) [[likely]] {
      uint8_t *ptr = fastWritePtr_[page];
      if (ptr) [[likely]] {
        store16LE(&ptr[addr & fastWriteMask_[page] & ~1u], value);
        return;
      }
      if (page == 0x06u) {
        const uint32_t off = mirrorVRAM(addr) & ~1u;
        store16LE(&vram[off], value);
        vramDirtyPages_ |= (1u << (off >> 12));
        return;
      }
      if (page == 0x05u) {
        store16LE(&palette[addr & 0x3FEu], value);
        paletteDirty_ = true;
        return;
      }
      if (page == 0x07u) {
        store16LE(&oam[addr & 0x3FEu], value);
        oamDirty_ = true;
        return;
      }
    }
    write16Slow(addr, value);
  }

  inline void write32(uint32_t addr, uint32_t value) {
    const uint32_t page = addr >> 24;
    if (page < 16u) [[likely]] {
      uint8_t *ptr = fastWritePtr_[page];
      if (ptr) [[likely]] {
        store32LE(&ptr[addr & fastWriteMask_[page] & ~3u], value);
        return;
      }
      if (page == 0x06u) {
        const uint32_t off = mirrorVRAM(addr) & ~3u;
        store32LE(&vram[off], value);
        vramDirtyPages_ |= (1u << (off >> 12));
        return;
      }
      if (page == 0x05u) {
        store32LE(&palette[addr & 0x3FCu], value);
        paletteDirty_ = true;
        return;
      }
      if (page == 0x07u) {
        store32LE(&oam[addr & 0x3FCu], value);
        oamDirty_ = true;
        return;
      }
    }
    write32Slow(addr, value);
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

  // 调色板、OAM、VRAM 4KB 页及仿射参考点脏标记
  inline bool isPaletteDirty() const { return paletteDirty_; }
  inline void clearPaletteDirty() { paletteDirty_ = false; }
  inline void markPaletteDirty() { paletteDirty_ = true; }
  inline bool isOamDirty() const { return oamDirty_; }
  inline void clearOamDirty() { oamDirty_ = false; }
  inline void markOamDirty() { oamDirty_ = true; }
  inline uint32_t getVramDirtyPages() const { return vramDirtyPages_; }
  inline uint32_t consumeVramDirtyPages() {
    const uint32_t d = vramDirtyPages_;
    vramDirtyPages_ = 0u;
    return d;
  }
  inline void clearVramDirtyPages() { vramDirtyPages_ = 0u; }
  inline void markAllVramDirty() { vramDirtyPages_ = 0x00FFFFFFu; }
  inline uint8_t consumeBgAffineRefDirty() {
    const uint8_t d = bgAffineRefDirty_;
    bgAffineRefDirty_ = 0u;
    return d;
  }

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
      mask = romMask_;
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

  // ROM 数据访问（供存档类型检测与金手指匹配使用）
  const uint8_t *getROMData() const { return rom.data(); }
  size_t getROMSize() const { return rom.size(); }
  uint32_t getROMMask() const { return romMask_; }
  std::string getROMTitle() const;
  std::string getROMGameCode() const;

  // 受控 ROM 16-bit 补丁写入与还原（专供金手指 ROM Patch 使用，不改变 ROM 指纹）
  bool patchROM16(uint32_t addr, uint16_t value,
                  uint16_t *outOriginal = nullptr);
  bool restoreROM16(uint32_t addr, uint16_t originalValue);

  // 计算 ROM 指纹（用于防止跨游戏误读即时存档）
  uint32_t computeROMFingerprint() const;

  // 即时存档序列化与反序列化
  void serialize(StateWriter &w) const;
  bool deserialize(StateReader &r);

private:
  void initFastPageTables();

  uint8_t read8Slow(uint32_t addr);
  uint16_t read16Slow(uint32_t addr);
  uint32_t read32Slow(uint32_t addr);
  void write8Slow(uint32_t addr, uint8_t value);
  void write16Slow(uint32_t addr, uint16_t value);
  void write32Slow(uint32_t addr, uint32_t value);

  const uint8_t *fastReadPtr_[16] = {};
  uint32_t fastReadMask_[16] = {};
  uint8_t *fastWritePtr_[16] = {};
  uint32_t fastWriteMask_[16] = {};

  std::vector<uint8_t> bios;        // 16KB BIOS
  bool vectorTableWritable_ = true; // 无 BIOS 时可写 0x00-0x3F；有 BIOS 时只读
  std::vector<uint8_t> wram_board;  // 256KB On-board WRAM
  std::vector<uint8_t> wram_chip;   // 32KB On-chip WRAM
  std::vector<uint8_t> io_regs;     // 4KB IO Registers
  std::vector<uint8_t> palette;     // 1KB Palette RAM
  std::vector<uint8_t> vram;        // 96KB VRAM
  std::vector<uint8_t> oam;         // 1KB OAM
  std::vector<uint8_t> rom;         // Cartridge ROM (按 2 的幂次动态镜像)
  uint32_t romMask_ = 0x3FFFu;
  uint32_t romFingerprint_ = 0u;
  size_t rawRomSize_ = 0u;

  bool hasEEPROM_ = false;
  bool paletteDirty_ = true;
  bool oamDirty_ = true;
  uint32_t vramDirtyPages_ = 0x00FFFFFFu; // 24 个 4KB 页位图覆盖 96KB VRAM
  uint8_t bgAffineRefDirty_ = 0x0Fu;      // bit0:BG2X, bit1:BG2Y, bit2:BG3X, bit3:BG3Y

  APU *apu = nullptr;
  Backup *backup = nullptr;
  CPU *cpu = nullptr;
  GBA *gba = nullptr;
};

} // namespace Core
