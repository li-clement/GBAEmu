#include "Bus.h"
#include "APU.h"
#include "Backup.h"
#include "CPU.h"
#include "Debugger.h"
#include "GBA.h"
#include <cstring>

namespace Core {

namespace {
uint16_t load16LE(const uint8_t *ptr) {
  return static_cast<uint16_t>(ptr[0]) |
         (static_cast<uint16_t>(ptr[1]) << 8);
}

uint32_t load32LE(const uint8_t *ptr) {
  return static_cast<uint32_t>(ptr[0]) |
         (static_cast<uint32_t>(ptr[1]) << 8) |
         (static_cast<uint32_t>(ptr[2]) << 16) |
         (static_cast<uint32_t>(ptr[3]) << 24);
}

void store16LE(uint8_t *ptr, uint16_t value) {
  ptr[0] = static_cast<uint8_t>(value);
  ptr[1] = static_cast<uint8_t>(value >> 8);
}

void store32LE(uint8_t *ptr, uint32_t value) {
  ptr[0] = static_cast<uint8_t>(value);
  ptr[1] = static_cast<uint8_t>(value >> 8);
  ptr[2] = static_cast<uint8_t>(value >> 16);
  ptr[3] = static_cast<uint8_t>(value >> 24);
}
}

Bus::Bus() {
  bios.resize(16 * 1024);
  wram_board.resize(256 * 1024);
  wram_chip.resize(32 * 1024);
  io_regs.resize(0x1000); // 扩展至覆盖 0x04000800 (WAITCNT) 等
  // KEYINPUT (0x04000130) 初始化为 0x03FF (所有按键抬起)
  io_regs[0x130] = 0xFF;
  io_regs[0x131] = 0x03;
  palette.resize(1024);
  vram.resize(96 * 1024);
  oam.resize(1024);
  rom.resize(32 * 1024 * 1024); // Pre-allocate max size for simplicity
  initMemoryMap();
}

Bus::~Bus() {}

void Bus::loadBIOS(const std::vector<uint8_t> &data) {
  if (data.size() <= bios.size()) {
    std::copy(data.begin(), data.end(), bios.begin());
    vectorTableWritable_ = false; // 真实 BIOS 的向量表只读
  }
}

void Bus::loadROM(const std::vector<uint8_t> &data) {
  if (data.size() <= rom.size()) {
    std::copy(data.begin(), data.end(), rom.begin());
  }
}

void Bus::initMemoryMap() {
  for (int i = 0; i < 256; i++) {
    memory_map[i] = nullptr;
  }

  // BIOS 0x00
  memory_map[0x00] = bios.data();
  // EWRAM 0x02
  memory_map[0x02] = wram_board.data();
  // IWRAM 0x03
  memory_map[0x03] = wram_chip.data();
  // IO 0x04
  memory_map[0x04] = io_regs.data();
  // Palette 0x05
  memory_map[0x05] = palette.data();
  // VRAM 0x06
  memory_map[0x06] = vram.data();
  // OAM 0x07
  memory_map[0x07] = oam.data();

  // ROM 0x08 - 0x0D (mirrors)
  for (int i = 0x08; i <= 0x0D; i++) {
    memory_map[i] = rom.data();
  }
}

uint8_t Bus::read8(uint32_t addr) {
  // Simple memory map implementation
  if (addr < 0x00004000) {
    return bios[addr];
  } else if (addr >= 0x02000000 && addr < 0x03000000) {
    // 256KB On-board WRAM mirrored
    return wram_board[(addr - 0x02000000) & 0x3FFFF];
  } else if (addr >= 0x03000000 && addr < 0x04000000) {
    // 32KB On-chip WRAM mirrored
    return wram_chip[(addr - 0x03000000) & 0x7FFF];
  } else if (addr >= 0x04000000 && addr < 0x04001000) {
    return io_regs[addr - 0x04000000];
  } else if (addr >= 0x05000000 && addr < 0x05000400) {
    return palette[addr - 0x05000000];
  } else if (addr >= 0x06000000 && addr < 0x06018000) {
    return vram[addr - 0x06000000];
  } else if (addr >= 0x07000000 && addr < 0x07000400) {
    return oam[addr - 0x07000000];
  } else if (addr >= 0x08000000 && addr < 0x0E000000) {
    // ROM Mirroring handled simplistically
    if (addr - 0x08000000 < rom.size())
      return rom[addr - 0x08000000];
    // EEPROM: 某些游戏通过 0x0DFFFF00+ 访问 EEPROM
    if (backup && (backup->getType() == Backup::Type::EEPROM_512 ||
                   backup->getType() == Backup::Type::EEPROM_8K)) {
      if (addr >= 0x0D000000) {
        return backup->eepromRead() & 0xFF;
      }
    }
  } else if (addr >= 0x0E000000 && addr < 0x0E010000) {
    // SRAM / Flash 存档区域
    if (backup)
      return backup->read8(addr & 0xFFFF);
    return 0xFF; // 无存档时返回 0xFF（开路总线）
  }

  // Unmapped
  Debugger::getInstance().logBusRead(addr, 0, 8);
  return 0;
}

uint16_t Bus::read16(uint32_t addr) {
  uint8_t page = addr >> 24;
  uint8_t *ptr = memory_map[page];

  if (ptr) {
    switch (page) {
    case 0x00:
      if (addr < 0x4000)
        return load16LE(&ptr[addr & ~1]);
      return 0; // BIOS 越界
    case 0x02:
      return load16LE(&ptr[addr & 0x3FFFE]);
    case 0x03:
      return load16LE(&ptr[addr & 0x7FFE]);
    case 0x04:
      return read8(addr) | (read8(addr + 1) << 8); // IO 需要副作用处理
    case 0x05:
      return load16LE(&ptr[(addr - 0x05000000) & 0x3FE]);
    case 0x06:
      return load16LE(&ptr[(addr - 0x06000000) % 0x18000]);
    case 0x07:
      return load16LE(&ptr[(addr - 0x07000000) & 0x3FE]);
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B:
    case 0x0C:
    case 0x0D: {
      uint32_t offset = addr & 0x01FFFFFF;
      // EEPROM 拦截：0x0D 页的高地址区域
      if (page == 0x0D && backup &&
          (backup->getType() == Backup::Type::EEPROM_512 ||
           backup->getType() == Backup::Type::EEPROM_8K)) {
        return backup->eepromRead();
      }
      if (offset < rom.size() - 1)
        return load16LE(&ptr[offset & ~1]);
      return 0;
    }
    case 0x0E: {
      // SRAM / Flash 存档区域（8位访问，16位读取时高字节镜像）
      if (backup) {
        uint8_t lo = backup->read8(addr & 0xFFFF);
        return lo | ((uint16_t)lo << 8);
      }
      return 0xFFFF;
    }
    default:
      break;
    }
  }

  return read8(addr) | (read8(addr + 1) << 8);
}

uint32_t Bus::read32(uint32_t addr) {
  uint8_t page = addr >> 24;
  uint8_t *ptr = memory_map[page];

  if (ptr) {
    switch (page) {
    case 0x00:
      if (addr < 0x4000)
        return load32LE(&ptr[addr & ~3]);
      return 0; // BIOS 越界
    case 0x02:
      return load32LE(&ptr[addr & 0x3FFFC]);
    case 0x03:
      return load32LE(&ptr[addr & 0x7FFC]); // 32KB IWRAM
    case 0x04:
      return read16(addr) | (read16(addr + 2) << 16); // IO 需要副作用
    case 0x05:
      return load32LE(&ptr[(addr - 0x05000000) & 0x3FC]);
    case 0x06:
      return load32LE(&ptr[(addr - 0x06000000) % 0x18000]);
    case 0x07:
      return load32LE(&ptr[(addr - 0x07000000) & 0x3FC]);
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B:
    case 0x0C:
    case 0x0D: {
      uint32_t offset = addr & 0x01FFFFFF;
      if (offset < rom.size() - 3)
        return load32LE(&ptr[offset & ~3]);
      return 0;
    }
    case 0x0E: {
      // SRAM / Flash 存档区域（8位访问，32位读取时各字节镜像）
      if (backup) {
        uint8_t b = backup->read8(addr & 0xFFFF);
        return b | ((uint32_t)b << 8) | ((uint32_t)b << 16) |
               ((uint32_t)b << 24);
      }
      return 0xFFFFFFFF;
    }
    default:
      break;
    }
  }

  return read16(addr) | (read16(addr + 2) << 16);
}

void Bus::write8(uint32_t addr, uint8_t value) {
  // BIOS 区域写保护：加载真实 BIOS 后或 lockBIOSVectorTable 后整个区域只读
  // vectorTableWritable_=true 时允许写入（供 HLE handler 安装）
  if (addr < 0x00004000) {
    if (vectorTableWritable_) {
      bios[addr] = value;
    }
    return;
  }

  if (addr >= 0x02000000 && addr < 0x03000000) {
    // 256KB On-board WRAM mirrored
    wram_board[(addr - 0x02000000) % 0x40000] = value;
  } else if (addr >= 0x03000000 && addr < 0x04000000) {
    // 32KB On-chip WRAM mirrored
    wram_chip[(addr - 0x03000000) % 0x8000] = value;
  } else if (addr >= 0x04000000 && addr < 0x04000400) {
    uint32_t offset = addr - 0x04000000;
    if (apu && offset >= 0x60 && offset <= 0xA8) {
      apu->write8(addr, value);
    }
    if (offset == 0x202 || offset == 0x203) {
      // IF register clear by writing 1
      io_regs[offset] &= ~value;
    } else {
      io_regs[offset] = value;
    }
  } else if (addr >= 0x05000000 && addr < 0x05000400) {
    palette[addr - 0x05000000] = value;
  } else if (addr >= 0x06000000 && addr < 0x06018000) {
    vram[addr - 0x06000000] = value;
  } else if (addr >= 0x07000000 && addr < 0x07000400) {
    oam[addr - 0x07000000] = value;
  } else if (addr >= 0x0E000000 && addr < 0x0E010000) {
    // SRAM / Flash 存档写入
    if (backup)
      backup->write8(addr & 0xFFFF, value);
  } else if (addr >= 0x0D000000 && addr < 0x0E000000) {
    // EEPROM 串行写入
    if (backup && (backup->getType() == Backup::Type::EEPROM_512 ||
                   backup->getType() == Backup::Type::EEPROM_8K)) {
      backup->eepromWrite(value & 1);
    }
  }
}

void Bus::write16(uint32_t addr, uint16_t value) {
  // Write to IO
  if ((addr >> 24) == 0x04) {
    uint32_t offset = addr & 0x3FF;
    if (apu && offset >= 0x60 && offset <= 0xA8) {
      apu->write16(addr, value);
    }
    if (offset >= 0xB0 && offset <= 0xDF) {
      if (gba) gba->setDMADirty();
    }
    if (offset == 0x202) {
      // REG_IF is acknowledge-by-writing-1
      uint16_t currentIF = load16LE(&io_regs[0x202]);
      store16LE(&io_regs[0x202], currentIF & ~value);
    } else {
      store16LE(&io_regs[offset], value);
    }
    return;
  }
  // 快速路径：IWRAM
  if ((addr >> 24) == 0x03) {
    store16LE(&wram_chip[addr & 0x7FFE], value);
    return;
  }
  // 快速路径：EWRAM
  if ((addr >> 24) == 0x02) {
    store16LE(&wram_board[addr & 0x3FFFE], value);
    return;
  }
  // Palette (0x05)
  if ((addr >> 24) == 0x05) {
    store16LE(&palette[(addr - 0x05000000) & 0x3FE], value);
    return;
  }
  // VRAM (0x06)
  if ((addr >> 24) == 0x06) {
    store16LE(&vram[(addr - 0x06000000) % 0x18000], value);
    return;
  }
  // OAM (0x07)
  if ((addr >> 24) == 0x07) {
    store16LE(&oam[(addr - 0x07000000) & 0x3FE], value);
    return;
  }
  write8(addr, value & 0xFF);
  write8(addr + 1, (value >> 8) & 0xFF);
}

void Bus::write32(uint32_t addr, uint32_t value) {
  // IO Registers
  if ((addr >> 24) == 0x04) {
    uint32_t offset = addr & 0x3FF;
    // APU FIFO 必须整字写入
    if (apu && offset >= 0x60 && offset <= 0xA8) {
      apu->write32(addr, value);
      return;
    }
    // DMA SAD/DAD 等 32 位寄存器直接写（不含 CNT_H 等需要副作用的地址）
    if (offset >= 0xB0 && offset <= 0xDF && (offset & 3) != 0xA) {
      store32LE(&io_regs[offset], value);
      if (gba) gba->setDMADirty(); // Added this line
      return;
    }
    // 其他 IO 通过 write16 拆分，保留副作用
    write16(addr, value & 0xFFFF);
    write16(addr + 2, (value >> 16) & 0xFFFF);
    return;
  }
  // 快速路径：IWRAM
  if ((addr >> 24) == 0x03) {
    store32LE(&wram_chip[addr & 0x7FFC], value);
    return;
  }
  // 快速路径：EWRAM
  if ((addr >> 24) == 0x02) {
    store32LE(&wram_board[addr & 0x3FFFC], value);
    return;
  }
  // Palette (0x05)
  if ((addr >> 24) == 0x05) {
    store32LE(&palette[(addr - 0x05000000) & 0x3FC], value);
    return;
  }
  // VRAM (0x06)
  if ((addr >> 24) == 0x06) {
    store32LE(&vram[(addr - 0x06000000) % 0x18000], value);
    return;
  }
  // OAM (0x07)
  if ((addr >> 24) == 0x07) {
    store32LE(&oam[(addr - 0x07000000) & 0x3FC], value);
    return;
  }
  write16(addr, value & 0xFFFF);
  write16(addr + 2, (value >> 16) & 0xFFFF);
}

void Bus::setKeyInput(uint16_t value) {
  // 0x4000130 - 0x04000000 = 0x130
  uint32_t offset = 0x130;
  if (offset < io_regs.size()) {
    io_regs[offset] = value & 0xFF;
    io_regs[offset + 1] = (value >> 8) & 0xFF;
  }
}

void Bus::requestInterrupt(uint16_t flag) {
  uint16_t currentIF = load16LE(&io_regs[0x202]);
  store16LE(&io_regs[0x202], currentIF | flag);
}

// setAPU moved to header inline

} // namespace Core
