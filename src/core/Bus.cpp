#include "Bus.h"
#include "APU.h"
#include "Backup.h"
#include "CPU.h"
#include "Debugger.h"
#include "GBA.h"
#include <algorithm>
#include <cstring>

namespace Core {

Bus::Bus() {
  bios.resize(16 * 1024);
  wram_board.resize(256 * 1024);
  wram_chip.resize(32 * 1024);
  io_regs.resize(0x1000); // 覆盖 0x04000800 (WAITCNT) 等
  // KEYINPUT (0x04000130) 初始化为 0x03FF (所有按键抬起)
  io_regs[0x130] = 0xFF;
  io_regs[0x131] = 0x03;
  palette.resize(1024);
  vram.resize(96 * 1024);
  oam.resize(1024);
  rom.assign(16 * 1024, 0); // 默认按最小 16KB 分配，加载 ROM 后按 2 的幂次动态伸缩
  romMask_ = 0x3FFFu;
  rawRomSize_ = 0u;
  romFingerprint_ = fnv1a32(rom.data(), std::min<size_t>(rom.size(), 256u));
  initFastPageTables();
}

Bus::~Bus() {}

void Bus::loadBIOS(const std::vector<uint8_t> &data) {
  if (data.size() <= bios.size()) {
    std::copy(data.begin(), data.end(), bios.begin());
    vectorTableWritable_ = false; // 真实 BIOS 的向量表只读
  }
}

void Bus::loadROM(const std::vector<uint8_t> &data) {
  // 计算不小于 ROM 实际大小的最小 2 的幂次（钳位在 16KB ~ 32MB），精确支持硬件镜像并节省内存
  size_t pow2Size = 16u * 1024u;
  constexpr size_t kMaxRomSize = 32u * 1024u * 1024u;
  const size_t targetSize = std::min(data.size(), kMaxRomSize);
  while (pow2Size < targetSize && pow2Size < kMaxRomSize) {
    pow2Size <<= 1;
  }

  rom.assign(pow2Size, 0);
  if (targetSize > 0) {
    std::memcpy(rom.data(), data.data(), targetSize);
  }
  rawRomSize_ = targetSize;
  romMask_ = static_cast<uint32_t>(pow2Size - 1u);
  // 加载时缓存原始 ROM 指纹，保证启用 ROM Patch 金手指后仍可正常校对存档指纹
  const size_t checkLen = std::min<size_t>(rom.size(), 256u);
  romFingerprint_ = fnv1a32(rom.data(), checkLen);
  initFastPageTables();
  if (cpu) {
    cpu->invalidateCodeCache();
  }
}

void Bus::setBackup(Backup *b) {
  backup = b;
  hasEEPROM_ =
      (b != nullptr) && (b->getType() == Backup::Type::EEPROM_512 ||
                         b->getType() == Backup::Type::EEPROM_8K);
  fastReadPtr_[0x0D] = hasEEPROM_ ? nullptr : rom.data();
  fastReadMask_[0x0D] = romMask_;
}

void Bus::initFastPageTables() {
  for (int i = 0; i < 16; ++i) {
    fastReadPtr_[i] = nullptr;
    fastReadMask_[i] = 0;
    fastWritePtr_[i] = nullptr;
    fastWriteMask_[i] = 0;
  }

  fastReadPtr_[0x02] = wram_board.data();
  fastReadMask_[0x02] = 0x3FFFFu;
  fastWritePtr_[0x02] = wram_board.data();
  fastWriteMask_[0x02] = 0x3FFFFu;

  fastReadPtr_[0x03] = wram_chip.data();
  fastReadMask_[0x03] = 0x7FFFu;
  fastWritePtr_[0x03] = wram_chip.data();
  fastWriteMask_[0x03] = 0x7FFFu;

  fastReadPtr_[0x05] = palette.data();
  fastReadMask_[0x05] = 0x3FFu;

  fastReadPtr_[0x07] = oam.data();
  fastReadMask_[0x07] = 0x3FFu;

  for (int i = 0x08; i <= 0x0C; ++i) {
    fastReadPtr_[i] = rom.data();
    fastReadMask_[i] = romMask_;
  }
  fastReadPtr_[0x0D] = hasEEPROM_ ? nullptr : rom.data();
  fastReadMask_[0x0D] = romMask_;
}

uint8_t *Bus::getDMAPointer(uint32_t addr, uint32_t byteLen, bool isWrite,
                            bool &hitsPalette) {
  if (byteLen == 0)
    return nullptr;

  switch (addr >> 24) {
  case 0x02: {
    uint32_t off = addr & 0x3FFFFu;
    if (off + byteLen <= 0x40000u)
      return wram_board.data() + off;
    return nullptr;
  }
  case 0x03: {
    uint32_t off = addr & 0x7FFFu;
    if (off + byteLen <= 0x8000u)
      return wram_chip.data() + off;
    return nullptr;
  }
  case 0x05: {
    uint32_t off = addr & 0x3FFu;
    if (off + byteLen <= 0x400u) {
      if (isWrite)
        hitsPalette = true;
      return palette.data() + off;
    }
    return nullptr;
  }
  case 0x06: {
    uint32_t off = mirrorVRAM(addr);
    if (off + byteLen <= 0x18000u) {
      if (isWrite) {
        const uint32_t p0 = off >> 12;
        const uint32_t p1 = (off + byteLen - 1u) >> 12;
        for (uint32_t p = p0; p <= p1 && p < 24u; ++p) {
          vramDirtyPages_ |= (1u << p);
        }
      }
      return vram.data() + off;
    }
    return nullptr;
  }
  case 0x07: {
    uint32_t off = addr & 0x3FFu;
    if (off + byteLen <= 0x400u) {
      if (isWrite)
        oamDirty_ = true;
      return oam.data() + off;
    }
    return nullptr;
  }
  case 0x08:
  case 0x09:
  case 0x0A:
  case 0x0B:
  case 0x0C:
    if (!isWrite) {
      uint32_t off = addr & romMask_;
      if (off + byteLen <= rom.size())
        return rom.data() + off;
    }
    return nullptr;
  case 0x0D:
    if (!isWrite && !hasEEPROM_) {
      uint32_t off = addr & romMask_;
      if (off + byteLen <= rom.size())
        return rom.data() + off;
    }
    return nullptr;
  default:
    return nullptr;
  }
}

uint8_t Bus::read8Slow(uint32_t addr) {
  uint32_t page = addr >> 24;
  switch (page) {
  case 0x00:
    if (addr < 0x00004000u)
      return bios[addr];
    break;
  case 0x04: {
    uint32_t offset = addr - 0x04000000u;
    if (offset < io_regs.size()) {
      // 读取 Timer 当前计数值前先结算已执行周期
      if (gba && offset >= 0x100u && offset <= 0x10Fu && (offset & 2u) == 0) {
        gba->syncTimersAndAPU();
        uint16_t cnt = gba->readTimerCounter(static_cast<int>((offset - 0x100u) >> 2));
        return (offset & 1u) ? static_cast<uint8_t>(cnt >> 8)
                             : static_cast<uint8_t>(cnt);
      }
      if (apu && offset >= 0x60u && offset <= 0x9Fu) {
        return apu->read8(addr);
      }
      return io_regs[offset];
    }
    break;
  }
  case 0x0D:
    if (hasEEPROM_ && addr >= 0x0D000000u)
      return static_cast<uint8_t>(backup->eepromRead() & 0xFFu);
    return rom[addr & romMask_];
  case 0x0E:
    if (backup)
      return backup->read8(addr & 0xFFFFu);
    return 0xFFu;
  default:
    break;
  }

  Debugger::getInstance().logBusRead(addr, 0, 8);
  return 0;
}

uint16_t Bus::read16Slow(uint32_t addr) {
  uint32_t page = addr >> 24;
  switch (page) {
  case 0x00:
    if (addr < 0x00004000u)
      return load16LE(&bios[addr & ~1u]);
    return 0;
  case 0x04: {
    uint32_t offset = (addr - 0x04000000u) & ~1u;
    if (offset + 1 < io_regs.size()) {
      if (gba && offset >= 0x100u && offset <= 0x10Eu && (offset & 2u) == 0) {
        gba->syncTimersAndAPU();
        return gba->readTimerCounter(static_cast<int>((offset - 0x100u) >> 2));
      }
      if (apu && offset >= 0x60u && offset <= 0x9Fu) {
        return apu->read16(addr & ~1u);
      }
      return load16LE(&io_regs[offset]);
    }
    return 0;
  }
  case 0x0D:
    if (hasEEPROM_)
      return backup->eepromRead();
    return load16LE(&rom[addr & romMask_ & ~1u]);
  case 0x0E:
    if (backup) {
      uint8_t lo = backup->read8(addr & 0xFFFFu);
      return static_cast<uint16_t>(lo) | (static_cast<uint16_t>(lo) << 8);
    }
    return 0xFFFFu;
  default:
    return static_cast<uint16_t>(read8Slow(addr)) |
           (static_cast<uint16_t>(read8Slow(addr + 1)) << 8);
  }
}

uint32_t Bus::read32Slow(uint32_t addr) {
  uint32_t page = addr >> 24;
  switch (page) {
  case 0x00:
    if (addr < 0x00004000u)
      return load32LE(&bios[addr & ~3u]);
    return 0;
  case 0x04: {
    uint32_t aligned = addr & ~3u;
    return static_cast<uint32_t>(read16Slow(aligned)) |
           (static_cast<uint32_t>(read16Slow(aligned + 2)) << 16);
  }
  case 0x0D:
    return load32LE(&rom[addr & romMask_ & ~3u]);
  case 0x0E:
    if (backup) {
      uint8_t b = backup->read8(addr & 0xFFFFu);
      return static_cast<uint32_t>(b) * 0x01010101u;
    }
    return 0xFFFFFFFFu;
  default:
    return static_cast<uint32_t>(read16Slow(addr)) |
           (static_cast<uint32_t>(read16Slow(addr + 2)) << 16);
  }
}

void Bus::write8Slow(uint32_t addr, uint8_t value) {
  // BIOS 区域写保护：加载真实 BIOS 后或 lockBIOSVectorTable 后整个区域只读
  if (addr < 0x00004000u) {
    if (vectorTableWritable_) {
      bios[addr] = value;
    }
    return;
  }

  uint32_t page = addr >> 24;
  if (page == 0x04) {
    uint32_t offset = addr - 0x04000000u;
    if (offset < io_regs.size()) {
      if (apu && offset >= 0x60u && offset <= 0xA8u) {
        if (gba)
          gba->syncTimersAndAPU();
        apu->write8(addr, value);
      }
      if (gba && offset >= 0x100u && offset <= 0x10Fu) {
        gba->syncTimersAndAPU();
      }

      if (offset == 0x202u || offset == 0x203u) {
        // REG_IF 写 1 清除
        io_regs[offset] &= ~value;
      } else {
        io_regs[offset] = value;
        if (offset >= 0x28u && offset <= 0x2Bu)
          bgAffineRefDirty_ |= 0x01u;
        else if (offset >= 0x2Cu && offset <= 0x2Fu)
          bgAffineRefDirty_ |= 0x02u;
        else if (offset >= 0x38u && offset <= 0x3Bu)
          bgAffineRefDirty_ |= 0x04u;
        else if (offset >= 0x3Cu && offset <= 0x3Fu)
          bgAffineRefDirty_ |= 0x08u;
      }

      if (gba) {
        if (offset >= 0xB0u && offset <= 0xDFu) {
          gba->onDMAWrite(offset);
        } else if (offset >= 0x100u && offset <= 0x10Fu) {
          uint32_t alignedOff = offset & ~1u;
          gba->onTimerWrite(alignedOff, load16LE(&io_regs[alignedOff]), 2);
        } else if (offset >= 0x200u && offset <= 0x209u) {
          gba->onInterruptRegWrite();
        }
      }
      if (cpu && offset == 0x301u && (value & 0x80u) == 0) {
        cpu->setHalted(true);
        cpu->requestBatchExit();
      }
    }
    return;
  }

  if (page == 0x0E && addr < 0x0E010000u) {
    if (backup)
      backup->write8(addr & 0xFFFFu, value);
    return;
  }

  if (page == 0x0D) {
    if (hasEEPROM_) {
      backup->eepromWrite(value & 1u);
    }
  }
}

void Bus::write16Slow(uint32_t addr, uint16_t value) {
  if ((addr >> 24) == 0x04) {
    uint32_t offset = (addr - 0x04000000u) & ~1u;
    if (offset + 1 < io_regs.size()) {
      if (apu && offset >= 0x60u && offset <= 0xA8u) {
        if (gba)
          gba->syncTimersAndAPU();
        apu->write16(addr & ~1u, value);
      }
      if (gba && offset >= 0x100u && offset <= 0x10Eu) {
        gba->syncTimersAndAPU();
      }

      if (offset == 0x202u) {
        uint16_t currentIF = load16LE(&io_regs[0x202u]);
        store16LE(&io_regs[0x202u], currentIF & ~value);
      } else {
        store16LE(&io_regs[offset], value);
        if (offset == 0x28u || offset == 0x2Au)
          bgAffineRefDirty_ |= 0x01u;
        else if (offset == 0x2Cu || offset == 0x2Eu)
          bgAffineRefDirty_ |= 0x02u;
        else if (offset == 0x38u || offset == 0x3Au)
          bgAffineRefDirty_ |= 0x04u;
        else if (offset == 0x3Cu || offset == 0x3Eu)
          bgAffineRefDirty_ |= 0x08u;
      }

      if (gba) {
        if (offset >= 0xB0u && offset <= 0xDFu) {
          gba->onDMAWrite(offset);
        } else if (offset >= 0x100u && offset <= 0x10Eu) {
          gba->onTimerWrite(offset, value, 2);
        } else if (offset >= 0x200u && offset <= 0x208u) {
          gba->onInterruptRegWrite();
        }
      }
      if (cpu && offset == 0x300u && ((value >> 8) & 0x80u) == 0) {
        cpu->setHalted(true);
        cpu->requestBatchExit();
      }
    }
    return;
  }

  write8Slow(addr, static_cast<uint8_t>(value & 0xFFu));
  write8Slow(addr + 1, static_cast<uint8_t>((value >> 8) & 0xFFu));
}

void Bus::write32Slow(uint32_t addr, uint32_t value) {
  if ((addr >> 24) == 0x04) {
    uint32_t offset = (addr - 0x04000000u) & ~3u;
    if (offset + 3 < io_regs.size()) {
      // APU FIFO 必须整字写入
      if (apu && offset >= 0x60u && offset <= 0xA8u) {
        if (gba)
          gba->syncTimersAndAPU();
        apu->write32(addr & ~3u, value);
        return;
      }
      // DMA 32 位写入直接落盘后通知控制器（可能覆盖 CNT_L + CNT_H）
      if (offset >= 0xB0u && offset <= 0xDFu) {
        store32LE(&io_regs[offset], value);
        if (gba) {
          gba->onDMAWrite(offset);
          gba->onDMAWrite(offset + 2);
        }
        return;
      }
      // 其他 IO 通过 write16Slow 拆分，保留 Timer/IF/IME 副作用
      write16Slow(addr & ~3u, static_cast<uint16_t>(value & 0xFFFFu));
      write16Slow((addr & ~3u) + 2,
                  static_cast<uint16_t>((value >> 16) & 0xFFFFu));
    }
    return;
  }

  write16Slow(addr, static_cast<uint16_t>(value & 0xFFFFu));
  write16Slow(addr + 2, static_cast<uint16_t>((value >> 16) & 0xFFFFu));
}

void Bus::setKeyInput(uint16_t value) {
  if (0x130u + 1 < io_regs.size()) {
    store16LE(&io_regs[0x130u], value);
  }
}

void Bus::requestInterrupt(uint16_t flag) {
  uint16_t currentIF = load16LE(&io_regs[0x202u]);
  store16LE(&io_regs[0x202u], currentIF | flag);
}

std::string Bus::getROMTitle() const {
  if (rom.size() < 0xACu || rawRomSize_ < 0xACu)
    return {};
  std::string out;
  out.reserve(12);
  for (size_t i = 0xA0u; i < 0xACu; ++i) {
    unsigned char ch = rom[i];
    if (ch == 0)
      break;
    if (ch >= 0x20u && ch <= 0x7Eu) {
      out.push_back(static_cast<char>(ch));
    }
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

std::string Bus::getROMGameCode() const {
  if (rom.size() < 0xB0u || rawRomSize_ < 0xB0u)
    return {};
  std::string out;
  out.reserve(4);
  for (size_t i = 0xACu; i < 0xB0u; ++i) {
    unsigned char ch = rom[i];
    if (ch == 0)
      break;
    if (ch >= 0x20u && ch <= 0x7Eu) {
      out.push_back(static_cast<char>(ch));
    }
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

bool Bus::patchROM16(uint32_t addr, uint16_t value, uint16_t *outOriginal) {
  const uint32_t page = addr >> 24;
  if (page < 0x08u || page > 0x0Du)
    return false;
  const uint32_t off = (addr & romMask_) & ~1u;
  if (static_cast<size_t>(off) + 1u >= rom.size())
    return false;
  if (outOriginal) {
    *outOriginal = load16LE(&rom[off]);
  }
  store16LE(&rom[off], value);
  if (cpu) {
    cpu->invalidateCodeCache();
  }
  return true;
}

bool Bus::restoreROM16(uint32_t addr, uint16_t originalValue) {
  const uint32_t page = addr >> 24;
  if (page < 0x08u || page > 0x0Du)
    return false;
  const uint32_t off = (addr & romMask_) & ~1u;
  if (static_cast<size_t>(off) + 1u >= rom.size())
    return false;
  store16LE(&rom[off], originalValue);
  if (cpu) {
    cpu->invalidateCodeCache();
  }
  return true;
}

uint32_t Bus::computeROMFingerprint() const {
  if (romFingerprint_ != 0u) {
    return romFingerprint_;
  }
  // 兜底对 ROM 前 256 字节（含入口与卡带头标题/游戏 ID/校验）计算 32 位指纹
  const size_t checkLen = std::min<size_t>(rom.size(), 256u);
  return fnv1a32(rom.data(), checkLen);
}

void Bus::serialize(StateWriter &w) const {
  w.writeBytes(wram_board.data(), wram_board.size());
  w.writeBytes(wram_chip.data(), wram_chip.size());
  w.writeBytes(io_regs.data(), io_regs.size());
  w.writeBytes(palette.data(), palette.size());
  w.writeBytes(vram.data(), vram.size());
  w.writeBytes(oam.data(), oam.size());
  w.writeBool(vectorTableWritable_);
}

bool Bus::deserialize(StateReader &r) {
  if (!r.readBytes(wram_board.data(), wram_board.size()) ||
      !r.readBytes(wram_chip.data(), wram_chip.size()) ||
      !r.readBytes(io_regs.data(), io_regs.size()) ||
      !r.readBytes(palette.data(), palette.size()) ||
      !r.readBytes(vram.data(), vram.size()) ||
      !r.readBytes(oam.data(), oam.size()) ||
      !r.readBool(vectorTableWritable_)) {
    return false;
  }
  // 恢复调色板、OAM、VRAM 与仿射参考点脏标志，确保立刻同步最新状态
  markPaletteDirty();
  markOamDirty();
  markAllVramDirty();
  bgAffineRefDirty_ = 0x0Fu;
  return r.ok();
}

} // namespace Core
