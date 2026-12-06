#include "GBA.h"
#include "APU.h"
#include "Backup.h"
#include "Debugger.h"
#include "IORegisters.h"
#include "Timing.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>

namespace Core {

GBA::GBA() {
  bus = std::make_shared<Bus>();
  cpu = std::make_unique<CPU>(bus);
  ppu = std::make_unique<PPU>(bus);
  apu = std::make_unique<APU>();

  bus->setAPU(apu.get());
  bus->setCPU(cpu.get());
  bus->setGBA(this);
}

GBA::~GBA() {}

void GBA::reset() {
  // 清除 IO 寄存器
  for (int i = 0; i < 1024; i++) {
    bus->write8(0x04000000 + i, 0);
  }
  // KEYINPUT 默认值
  bus->write16(0x04000130, 0x03FF);

  for (int i = 0; i < 4; ++i) {
    timers[i] = Timer{};
    dma[i] = DMA{};
  }
  activeTimerMask_ = 0;
  apuPendingCycles_ = 0;
  lineCyclesConsumed_ = 0;
  inCpuBatch_ = false;
  irqPending_ = false;
  dmaImmediatePending_ = false;

  apu->reset();
  cpu->reset();

  // FORCE SKIP BIOS (HLE BOOT)
  bool skipBios = true;
  if (skipBios) {
    // System Mode (User/System Stack)
    cpu->setCPSR(0x1F);
    cpu->setRegister(13, 0x03007F00);

    // IRQ Mode
    cpu->setCPSR(0x12);
    cpu->setRegister(13, 0x03007FA0);

    // Supervisor Mode
    cpu->setCPSR(0x13);
    cpu->setRegister(13, 0x03007FE0);

    // Switch back to System Mode for Entry
    cpu->setCPSR(0x1F);
    cpu->setPC(0x08000000);

    printf("GBAEmu: RESET - HLE BOOT ACTIVATED. PC=0x08000000\n");
    printf("ROM Header: %08X %08X %08X %08X\n", bus->read32(0x08000000),
           bus->read32(0x08000004), bus->read32(0x08000008),
           bus->read32(0x0800000C));
  } else {
    if (hasBIOS)
      cpu->setEntryPoint(0x00000000u);
  }
  cheats_.syncRomPatches(*bus);
}

void GBA::step() {
  int cycles = cpu->step();
  advanceSubsystems(cycles);
  syncAPU();
  if (dmaImmediatePending_) {
    processPendingImmediateDMA();
  }
  checkInterrupts();
}

void GBA::runCycleSegment(int targetCycles) {
  lineCyclesConsumed_ = 0;
  while (lineCyclesConsumed_ < targetCycles) {
    if (dmaImmediatePending_) {
      processPendingImmediateDMA();
    }
    checkInterrupts();

    int remaining = targetCycles - lineCyclesConsumed_;
    if (remaining <= 0)
      break;

    int budget = cyclesUntilNextTimerOverflow(remaining);
    if (cpu->isHalted()) {
      advanceSubsystems(budget);
      continue;
    }

    inCpuBatch_ = true;
    cpu->runCycles(budget);
    inCpuBatch_ = false;

    int tailCycles = cpu->consumeBatchCycles();
    if (tailCycles > 0) {
      advanceSubsystems(tailCycles);
    }
  }

  if (dmaImmediatePending_) {
    processPendingImmediateDMA();
  }
  syncAPU();
}

void GBA::stepFrame(uint32_t *buffer, size_t stride) {
  for (int line = 0; line < TOTAL_LINES; line++) {
    // 写入当前扫描线 VCOUNT
    bus->writeIO16Direct(0x006, static_cast<uint16_t>(line));

    // 更新 DISPSTAT 的 VBlank、HBlank 和 VCount match 标志
    uint16_t dispstat = bus->readIO16Direct(0x004);
    uint8_t vcountTarget = (dispstat >> 8) & 0xFF;

    dispstat &= ~0x7; // 清除 VBlank、HBlank、VCount match 标志

    if (line >= VISIBLE_LINES && line < TOTAL_LINES - 1) {
      dispstat |= 0x1; // VBlank flag（第 227 行硬件自动复位）
    }

    if (line == vcountTarget) {
      dispstat |= 0x4; // VCount match flag
      if (dispstat & 0x20) {
        requestInterrupt(0x4); // VCount IRQ
      }
    }

    bus->writeIO16Direct(0x004, dispstat);

    // 进入 VBlank（第 160 行行首）时应用激活的 RAM 金手指，并触发 VBlank IRQ 与 VBlank DMA
    if (line == VISIBLE_LINES) {
      if (cheats_.hasActiveRamCheats()) [[unlikely]] {
        cheats_.applyFrame(*bus);
      }

      if (dispstat & 0x8) {
        requestInterrupt(0x1); // VBlank IRQ
      }

      for (int c = 0; c < 4; c++) {
        uint16_t regOff = static_cast<uint16_t>(0xB0 + c * 0xC);
        uint16_t cnt_h = bus->readIO16Direct(regOff + 0xA);
        if ((cnt_h & 0x8000u) && ((cnt_h >> 12) & 3u) == 1u) {
          latchDMA(c);
          if (dma[c].active)
            transferDMA(c);
        }
      }
    }

    // Phase 1: HDraw (960 周期)
    runCycleSegment(CYCLES_HDRAW);

    if (line < VISIBLE_LINES) {
      if (buffer != nullptr) {
        size_t pixelStride = stride / 4;
        ppu->renderScanline(line, buffer + (line * pixelStride));
      } else {
        ppu->captureScanlineState(line);
      }
    }

    // 进入 HBlank：置位 DISPSTAT HBlank 标志、触发 HBlank IRQ 与可见行 HBlank DMA
    uint16_t hdispstat = bus->readIO16Direct(0x004);
    bus->writeIO16Direct(0x004, hdispstat | 0x0002u);
    if (hdispstat & 0x0010u) {
      requestInterrupt(0x0002u); // HBlank IRQ
    }

    if (line < VISIBLE_LINES) {
      for (int c = 0; c < 4; c++) {
        uint16_t regOff = static_cast<uint16_t>(0xB0 + c * 0xC);
        uint16_t cnt_h = bus->readIO16Direct(regOff + 0xA);
        if ((cnt_h & 0x8000u) && ((cnt_h >> 12) & 3u) == 2u) {
          latchDMA(c);
          if (dma[c].active)
            transferDMA(c);
        }
      }
    }

    // Phase 2: HBlank (272 周期)
    runCycleSegment(CYCLES_HBLANK);
  }
  if (buffer == nullptr) {
    ppu->updateOamRowTable();
  }
  // 帧末把本帧剩余高采样率样本刷新至多相 FIR 输出端
  syncAPU();
  apu->flushFrame();
}

void GBA::setKeyStatus(uint16_t keyMask, bool pressed) {
  uint16_t current = bus->readIO16Direct(0x130);
  if (pressed) {
    current &= ~keyMask;
  } else {
    current |= keyMask;
  }
  bus->setKeyInput(current);
}

void GBA::latchDMA(int c) {
  uint16_t ioOff = static_cast<uint16_t>(0xB0 + c * 0xC);
  uint16_t cnt_h = bus->readIO16Direct(ioOff + 0xA);

  if ((cnt_h & 0x8000u) && !dma[c].active) {
    dma[c].active = true;
    dma[c].sad = bus->readIO32Direct(ioOff);
    dma[c].dad = bus->readIO32Direct(ioOff + 4);
    dma[c].count = bus->readIO16Direct(ioOff + 8);
    dma[c].control = cnt_h;
  } else if (!(cnt_h & 0x8000u)) {
    dma[c].active = false;
  }
}

void GBA::onDMAWrite(uint32_t offset) {
  if (offset < 0xB0u || offset > 0xDFu)
    return;
  int c = static_cast<int>((offset - 0xB0u) / 0xCu);
  uint32_t regOff = (offset - 0xB0u) % 0xCu;

  if (regOff >= 0xAu) {
    latchDMA(c);
    uint16_t cnt_h = bus->readIO16Direct(static_cast<uint16_t>(0xB0 + c * 0xC + 0xA));
    dma[c].control = cnt_h;
    if (dma[c].active && ((cnt_h >> 12) & 3u) == 0u) {
      dmaImmediatePending_ = true;
      cpu->requestBatchExit();
    }
  }
}

void GBA::processPendingImmediateDMA() {
  dmaImmediatePending_ = false;
  for (int c = 0; c < 4; c++) {
    latchDMA(c);
    if (!dma[c].active)
      continue;
    uint16_t cnt_h =
        bus->readIO16Direct(static_cast<uint16_t>(0xB0 + c * 0xC + 0xA));
    if ((cnt_h & 0x8000u) && ((cnt_h >> 12) & 3u) == 0u) {
      transferDMA(c);
    }
  }
}

void GBA::transferDMA(int channel) {
  uint16_t ioOff = static_cast<uint16_t>(0xB0 + channel * 0xC);
  uint32_t sad = dma[channel].sad;
  uint32_t dad = dma[channel].dad;
  uint16_t cnt_h = bus->readIO16Direct(ioOff + 0xA);

  uint32_t count = dma[channel].count;
  if (count == 0)
    count = (channel == 3) ? 0x10000u : 0x4000u;

  uint32_t run_count = count;
  uint32_t timing = (cnt_h >> 12) & 0x3u;

  // Sound DMA（timing=3, channel 1/2）：固定传输 4 个 word
  bool isSoundDMA = (timing == 3u && (channel == 1 || channel == 2));
  if (isSoundDMA) {
    run_count = 4u;
    dma[channel].count =
        (dma[channel].count > 4u) ? (dma[channel].count - 4u) : 0u;
  } else {
    dma[channel].count = 0u;
  }

  uint32_t width = (cnt_h & 0x0400u) ? 4u : 2u;
  uint32_t srcAdj = (cnt_h >> 7) & 0x3u;
  uint32_t dstAdj = (cnt_h >> 5) & 0x3u;

  if (isSoundDMA) {
    width = 4u;
    dstAdj = 2u; // Fixed
  }

  // 快速路径：连续无重叠的同向递增（含 Increment+Reload）DMA 块直接使用 memcpy
  bool copiedFast = false;
  if (srcAdj == 0u && (dstAdj == 0u || dstAdj == 3u) && !isSoundDMA) {
    uint32_t byteLen = run_count * width;
    uint32_t alignMask = (width == 4u) ? ~3u : ~1u;
    uint32_t alignedSad = sad & alignMask;
    uint32_t alignedDad = dad & alignMask;
    bool dummyPal = false;
    bool hitsPalette = false;
    uint8_t *srcPtr = bus->getDMAPointer(alignedSad, byteLen, false, dummyPal);
    uint8_t *dstPtr = bus->getDMAPointer(alignedDad, byteLen, true, hitsPalette);

    if (srcPtr && dstPtr &&
        (dstPtr + byteLen <= srcPtr || srcPtr + byteLen <= dstPtr)) {
      std::memcpy(dstPtr, srcPtr, byteLen);
      if (hitsPalette)
        bus->markPaletteDirty();
      sad += byteLen;
      dad += byteLen;
      copiedFast = true;
    }
  }

  if (!copiedFast) {
    for (uint32_t n = 0; n < run_count; n++) {
      if (width == 4u) {
        uint32_t val = bus->read32(sad);
        bus->write32(dad, val);
      } else {
        uint16_t val = bus->read16(sad);
        bus->write16(dad, val);
      }

      if (srcAdj == 0u)
        sad += width;
      else if (srcAdj == 1u)
        sad -= width;

      if (dstAdj == 0u || dstAdj == 3u)
        dad += width;
      else if (dstAdj == 1u)
        dad -= width;
    }
  }

  dma[channel].sad = sad;
  dma[channel].dad = dad;

  if (dma[channel].count == 0u) {
    if (cnt_h & 0x4000u) {
      requestInterrupt(static_cast<uint16_t>(0x0100u << channel));
    }

    if (cnt_h & 0x0200u) {
      dma[channel].count = bus->readIO16Direct(ioOff + 8);
      if (dstAdj == 3u || isSoundDMA) {
        dma[channel].dad = bus->readIO32Direct(ioOff + 4);
      }
    } else {
      cnt_h &= ~0x8000u;
      bus->writeIO16Direct(ioOff + 0xA, cnt_h);
      dma[channel].active = false;
    }
  }
}

void GBA::loadBIOS(const std::vector<uint8_t> &data) {
  if (!data.empty()) {
    bus->loadBIOS(data);
    hasBIOS = true;
  }
}

void GBA::loadROM(const std::vector<uint8_t> &data) {
  cheats_.onRomUnloaded();
  if (data.empty()) {
    std::vector<uint8_t> bios(16 * 1024);
    uint32_t *p = reinterpret_cast<uint32_t *>(bios.data());

    p[0] = 0xE3A00404; // MOV R0, #0x04000000
    p[1] = 0xE3A01080; // MOV R1, #0x80
    p[2] = 0xE5C01084; // STRB R1, [R0, #0x84] (SOUNDCNT_X)
    p[3] = 0xE3A01C11; // MOV R1, #0x1100
    p[4] = 0xE2811077; // ADD R1, R1, #0x77
    p[5] = 0xE1C018B0; // STRH R1, [R0, #0x80] (SOUNDCNT_L)
    p[6] = 0xE3A01000; // MOV R1, #0
    p[7] = 0xE1C016B0; // STRH R1, [R0, #0x60]
    p[8] = 0xE3A01CF0; // MOV R1, #0xF000
    p[9] = 0xE2811080; // ADD R1, R1, #0x80
    p[10] = 0xE1C016B2;
    p[11] = 0xE3A01C86;
    p[12] = 0xE28110D6;
    p[13] = 0xE1C016B4;
    p[14] = 0xEAFFFFFE; // B .

    bus->loadBIOS(bios);
    return;
  }
  bus->loadROM(data);

  auto backupType = Backup::detectFromROM(data.data(), data.size());
  if (backupType != Backup::Type::None) {
    backup = std::make_unique<Backup>(backupType);
    bus->setBackup(backup.get());
    const char *typeNames[] = {"None",       "SRAM",       "Flash64",
                               "Flash128",   "EEPROM_512", "EEPROM_8K"};
    printf("GBAEmu: 检测到存档类型: %s\n", typeNames[(int)backupType]);
  } else {
    backup.reset();
    bus->setBackup(nullptr);
    printf("GBAEmu: 未检测到存档类型\n");
  }

  if (!romPath_.empty() && backup) {
    loadSave();
  }

  if (!hasBIOS) {
    cpu->setHasBIOS(false);

    // === IRQ Vector (0x18): B 0x120 ===
    bus->write32(0x18, 0xEA000040u);

    // === 完整 HLE BIOS IRQ Handler (0x120 - 0x188) ===
    bus->write32(0x120, 0xE92D500Fu); // STMFD SP!, {R0-R3, R12, LR}
    bus->write32(0x124, 0xE3A00404u); // MOV R0, #0x04000000
    bus->write32(0x128, 0xE2800C02u); // ADD R0, R0, #0x200
    bus->write32(0x12C, 0xE5901000u); // LDR R1, [R0]
    bus->write32(0x130, 0xE0012821u); // AND R2, R1, R1, LSR #16
    bus->write32(0x134, 0xE1C020B2u); // STRH R2, [R0, #2]
    bus->write32(0x138, 0xE3A03403u); // MOV R3, #0x03000000
    bus->write32(0x13C, 0xE2833C7Fu); // ADD R3, R3, #0x7F00
    bus->write32(0x140, 0xE28330F8u); // ADD R3, R3, #0xF8
    bus->write32(0x144, 0xE593C000u); // LDR R12, [R3]
    bus->write32(0x148, 0xE18CC002u); // ORR R12, R12, R2
    bus->write32(0x14C, 0xE583C000u); // STR R12, [R3]
    bus->write32(0x150, 0xE593C004u); // LDR R12, [R3, #4]
    bus->write32(0x154, 0xE10F0000u); // MRS R0, CPSR
    bus->write32(0x158, 0xE3C0001Fu); // BIC R0, R0, #0x1F
    bus->write32(0x15C, 0xE380001Fu); // ORR R0, R0, #0x1F
    bus->write32(0x160, 0xE121F000u); // MSR CPSR_c, R0
    bus->write32(0x164, 0xE92D4000u); // STMFD SP!, {LR}
    bus->write32(0x168, 0xE1A0E00Fu); // MOV LR, PC
    bus->write32(0x16C, 0xE12FFF1Cu); // BX R12
    bus->write32(0x170, 0xE8BD4000u); // LDMFD SP!, {LR}
    bus->write32(0x174, 0xE10F0000u); // MRS R0, CPSR
    bus->write32(0x178, 0xE3C0001Fu); // BIC R0, R0, #0x1F
    bus->write32(0x17C, 0xE3800092u); // ORR R0, R0, #0x92
    bus->write32(0x180, 0xE121F000u); // MSR CPSR_c, R0
    bus->write32(0x184, 0xE8BD500Fu); // LDMFD SP!, {R0-R3, R12, LR}
    bus->write32(0x188, 0xE25EF004u); // SUBS PC, LR, #4

    bus->lockBIOSVectorTable();
    printf("GBAEmu: Installed HLE BIOS IRQ handler at 0x120-0x188\n");
  } else {
    cpu->setHasBIOS(true);
  }
}

void GBA::setROMPath(const std::string &path) { romPath_ = path; }

static std::string deriveSavePath(const std::string &romPath) {
  size_t dotPos = romPath.rfind('.');
  if (dotPos != std::string::npos) {
    return romPath.substr(0, dotPos) + ".sav";
  }
  return romPath + ".sav";
}

void GBA::loadSave() {
  if (!backup || romPath_.empty())
    return;
  std::string savPath = deriveSavePath(romPath_);
  backup->loadFromFile(savPath);
}

void GBA::saveSave() {
  if (!backup || romPath_.empty())
    return;
  if (!backup->isDirty())
    return;
  std::string savPath = deriveSavePath(romPath_);
  if (backup->saveToFile(savPath)) {
    backup->clearDirty();
  }
}

void GBA::onTimerWrite(uint32_t offset, uint32_t value, int width) {
  (void)width;
  if (offset < 0x100u || offset > 0x10Eu)
    return;

  int i = static_cast<int>((offset - 0x100u) >> 2);
  if ((offset & 2u) == 0u) {
    timers[i].reload = static_cast<uint16_t>(value & 0xFFFFu);
  } else {
    uint16_t ctrl = static_cast<uint16_t>(value & 0xFFFFu);
    bool wasEnabled = timers[i].enabled;
    bool nowEnabled = (ctrl & 0x0080u) != 0u;
    timers[i].control = ctrl;
    timers[i].enabled = nowEnabled;
    timers[i].cascade = ((ctrl & 0x0004u) != 0u) && (i > 0);
    timers[i].irqEnable = (ctrl & 0x0040u) != 0u;

    static constexpr uint8_t kShifts[4] = {0, 6, 8, 10};
    timers[i].shift = kShifts[ctrl & 0x3u];

    if (!wasEnabled && nowEnabled) {
      timers[i].counter = timers[i].reload;
      timers[i].cycles = 0;
    }

    if (nowEnabled && !timers[i].cascade) {
      activeTimerMask_ |= static_cast<uint8_t>(1u << i);
    } else {
      activeTimerMask_ &= static_cast<uint8_t>(~(1u << i));
    }
    cpu->requestBatchExit();
  }
}

uint16_t GBA::readTimerCounter(int timerIdx) const {
  if (timerIdx < 0 || timerIdx >= 4)
    return 0;
  return timers[timerIdx].counter;
}

void GBA::syncAPU() {
  if (apuPendingCycles_ > 0) {
    int c = apuPendingCycles_;
    apuPendingCycles_ = 0;
    apu->step(c);
  }
}

void GBA::syncTimersAndAPU() {
  int batchCycles = cpu->consumeBatchCycles();
  if (batchCycles > 0) {
    advanceSubsystems(batchCycles);
  }
  syncAPU();
}

void GBA::advanceSubsystems(int cycles) {
  lineCyclesConsumed_ += cycles;
  apuPendingCycles_ += cycles;
  if (activeTimerMask_ != 0) {
    advanceTimers(cycles);
  }
}

int GBA::cyclesUntilNextTimerOverflow(int maxCycles) const {
  if (activeTimerMask_ == 0)
    return maxCycles;

  int minRem = maxCycles;
  for (int i = 0; i < 4; ++i) {
    if ((activeTimerMask_ & (1u << i)) == 0)
      continue;
    int ticksLeft = 0x10000 - static_cast<int>(timers[i].counter);
    int rem = (ticksLeft << timers[i].shift) - timers[i].cycles;
    if (rem < 1)
      rem = 1;
    if (rem < minRem)
      minRem = rem;
  }
  return minRem;
}

void GBA::checkSoundDMA(int timerId) {
  for (int c = 1; c <= 2; c++) {
    if (!dma[c].active)
      continue;
    uint16_t cnt_h =
        bus->readIO16Direct(static_cast<uint16_t>(0xB0 + c * 0xC + 0xA));
    if (((cnt_h >> 12) & 0x3u) == 3u) {
      if (dma[c].dad == 0x040000A0u && apu->timerForFifoA() == timerId) {
        if (apu->fifoA_count() <= 16)
          transferDMA(c);
      } else if (dma[c].dad == 0x040000A4u &&
                 apu->timerForFifoB() == timerId) {
        if (apu->fifoB_count() <= 16)
          transferDMA(c);
      }
    }
  }
}

void GBA::advanceTimers(int cycles) {
  if (cycles <= 0 || activeTimerMask_ == 0)
    return;

  for (int i = 0; i < 4; i++) {
    if ((activeTimerMask_ & (1u << i)) == 0)
      continue;

    Timer &tm = timers[i];
    tm.cycles += cycles;
    uint32_t shift = tm.shift;
    uint32_t ticks = static_cast<uint32_t>(tm.cycles) >> shift;
    if (ticks == 0)
      continue;

    tm.cycles &= static_cast<int>((1u << shift) - 1u);

    uint32_t sum = static_cast<uint32_t>(tm.counter) + ticks;
    if (sum < 0x10000u) {
      tm.counter = static_cast<uint16_t>(sum);
      continue;
    }

    // 处理一次或多次溢出
    uint32_t remTicks = ticks;
    while (remTicks > 0) {
      uint32_t toOverflow = 0x10000u - tm.counter;
      if (remTicks < toOverflow) {
        tm.counter = static_cast<uint16_t>(tm.counter + remTicks);
        remTicks = 0;
      } else {
        remTicks -= toOverflow;
        tm.counter = tm.reload;

        syncAPU();
        apu->onTimerOverflow(i);
        checkSoundDMA(i);

        if (tm.irqEnable) {
          requestInterrupt(static_cast<uint16_t>(0x8u << i));
        }

        // 级联触发后续定时器
        for (int j = i + 1; j < 4; ++j) {
          Timer &nextTm = timers[j];
          if (!nextTm.enabled || !nextTm.cascade)
            break;
          uint16_t nextVal = static_cast<uint16_t>(nextTm.counter + 1u);
          nextTm.counter = nextVal;
          if (nextVal != 0)
            break;

          nextTm.counter = nextTm.reload;
          syncAPU();
          apu->onTimerOverflow(j);
          checkSoundDMA(j);
          if (nextTm.irqEnable) {
            requestInterrupt(static_cast<uint16_t>(0x8u << j));
          }
        }
      }
    }
  }
}

void GBA::updateIrqPending() {
  uint16_t ie = bus->readIO16Direct(0x200);
  uint16_t if_reg = bus->readIO16Direct(0x202);
  uint16_t ime = bus->readIO16Direct(0x208);
  bool anyMatch = (ie & if_reg) != 0u;
  if (anyMatch) {
    cpu->setHalted(false);
  }
  irqPending_ = ((ime & 1u) != 0u) && anyMatch;
  if (irqPending_) {
    cpu->requestBatchExit();
  }
}

void GBA::onInterruptRegWrite() { updateIrqPending(); }

void GBA::requestInterrupt(uint16_t flag) {
  uint16_t currentIF = bus->readIO16Direct(0x202);
  bus->writeIO16Direct(0x202, currentIF | flag);
  updateIrqPending();
  if (!inCpuBatch_) {
    checkInterrupts();
  }
}

void GBA::checkInterrupts() {
  if (!irqPending_)
    return;
  if (cpu->isIRQEnabled()) {
    cpu->setHalted(false);
    cpu->irq();
  }
}

std::string GBA::deriveStatePath(int slot) const {
  int clamped = std::clamp(slot, 1, 5);
  std::string suffix = ".slot" + std::to_string(clamped) + ".gbastate";
  if (romPath_.empty()) {
    return "/tmp/gbaemu_slot" + std::to_string(clamped) + ".gbastate";
  }
  size_t dotPos = romPath_.rfind('.');
  if (dotPos != std::string::npos) {
    return romPath_.substr(0, dotPos) + suffix;
  }
  return romPath_ + suffix;
}

bool GBA::saveStateToBytes(std::vector<uint8_t> &outData) {
  syncTimersAndAPU();

  StateWriter payload(512 * 1024);
  // 1. 写入 GBA 主控制器状态（Timers / DMA / IRQ / 批调度计数）
  for (int i = 0; i < 4; ++i) {
    payload.writePod(timers[i]);
  }
  payload.writePod(activeTimerMask_);
  for (int i = 0; i < 4; ++i) {
    payload.writePod(dma[i]);
  }
  payload.writePod(apuPendingCycles_);
  payload.writePod(lineCyclesConsumed_);
  payload.writeBool(irqPending_);
  payload.writeBool(dmaImmediatePending_);

  // 2. 写入各子系统快照
  cpu->serialize(payload);
  bus->serialize(payload);
  apu->serialize(payload);

  const bool hasBackup = (backup != nullptr);
  payload.writeBool(hasBackup);
  if (hasBackup) {
    backup->serialize(payload);
  }

  // 3. 拼装带 ROM 指纹与校验和的 24 字节文件头
  const auto &payBuf = payload.buffer();
  SaveStateHeader hdr{};
  std::memcpy(hdr.magic, kSaveStateMagic, sizeof(kSaveStateMagic));
  hdr.version = kSaveStateVersion;
  hdr.romFingerprint = bus->computeROMFingerprint();
  hdr.payloadSize = static_cast<uint32_t>(payBuf.size());
  hdr.payloadChecksum = fnv1a32(payBuf.data(), payBuf.size());

  outData.resize(sizeof(SaveStateHeader) + payBuf.size());
  std::memcpy(outData.data(), &hdr, sizeof(SaveStateHeader));
  std::memcpy(outData.data() + sizeof(SaveStateHeader), payBuf.data(),
              payBuf.size());
  return true;
}

bool GBA::loadStateFromBytes(const std::vector<uint8_t> &inData,
                             std::string *errorOut) {
  auto fail = [&](const char *msg) {
    if (errorOut)
      *errorOut = msg;
    return false;
  };

  if (inData.size() < sizeof(SaveStateHeader)) {
    return fail("即时存档文件过小或已损坏");
  }

  SaveStateHeader hdr{};
  std::memcpy(&hdr, inData.data(), sizeof(SaveStateHeader));
  if (std::memcmp(hdr.magic, kSaveStateMagic, sizeof(kSaveStateMagic)) != 0) {
    return fail("非法的即时存档格式（魔数不匹配）");
  }
  if (hdr.version < 1u || hdr.version > kSaveStateVersion) {
    return fail("即时存档版本不受支持");
  }
  if (hdr.romFingerprint != bus->computeROMFingerprint()) {
    return fail("即时存档与当前游戏 ROM 不匹配");
  }
  if (hdr.payloadSize != inData.size() - sizeof(SaveStateHeader)) {
    return fail("即时存档净荷长度不匹配或已截断");
  }

  const uint8_t *payPtr = inData.data() + sizeof(SaveStateHeader);
  if (fnv1a32(payPtr, hdr.payloadSize) != hdr.payloadChecksum) {
    return fail("即时存档校验和失败（数据已损坏）");
  }

  // 所有前置校验通过后，再修改核心运行状态
  StateReader reader(payPtr, hdr.payloadSize);
  for (int i = 0; i < 4; ++i) {
    if (!reader.readPod(timers[i]))
      return fail("读取 Timer 状态失败");
  }
  if (!reader.readPod(activeTimerMask_))
    return fail("读取 Timer 掩码失败");
  for (int i = 0; i < 4; ++i) {
    if (!reader.readPod(dma[i]))
      return fail("读取 DMA 状态失败");
  }
  if (!reader.readPod(apuPendingCycles_) ||
      !reader.readPod(lineCyclesConsumed_) || !reader.readBool(irqPending_) ||
      !reader.readBool(dmaImmediatePending_)) {
    return fail("读取子系统同步状态失败");
  }

  if (!cpu->deserialize(reader, hdr.version))
    return fail("恢复 CPU 状态失败");
  if (!bus->deserialize(reader))
    return fail("恢复 Bus 内存状态失败");
  if (!apu->deserialize(reader, hdr.version))
    return fail("恢复 APU 音频状态失败");

  bool savedHasBackup = false;
  if (!reader.readBool(savedHasBackup))
    return fail("读取存档标记失败");
  if (savedHasBackup) {
    if (backup) {
      if (!backup->deserialize(reader))
        return fail("恢复卡带存档数据失败");
    } else {
      return fail("当前 ROM 未配置卡带存档控制器");
    }
  }

  if (!reader.ok())
    return fail("即时存档内部结构解析异常");

  inCpuBatch_ = false;
  updateIrqPending();
  return true;
}

bool GBA::saveStateToFile(const std::string &path, std::string *errorOut) {
  std::vector<uint8_t> data;
  if (!saveStateToBytes(data)) {
    if (errorOut)
      *errorOut = "序列化模拟器状态失败";
    return false;
  }

  const std::string tmpPath = path + ".tmp";
  std::ofstream ofs(tmpPath, std::ios::binary);
  if (!ofs.is_open()) {
    if (errorOut)
      *errorOut = "无法创建即时存档文件";
    return false;
  }
  ofs.write(reinterpret_cast<const char *>(data.data()),
            static_cast<std::streamsize>(data.size()));
  ofs.flush();
  const bool good = ofs.good();
  ofs.close();
  if (!good) {
    std::remove(tmpPath.c_str());
    if (errorOut)
      *errorOut = "写入即时存档文件失败";
    return false;
  }
  if (std::rename(tmpPath.c_str(), path.c_str()) != 0) {
    std::remove(tmpPath.c_str());
    if (errorOut)
      *errorOut = "提交即时存档文件失败";
    return false;
  }
  return true;
}

bool GBA::loadStateFromFile(const std::string &path, std::string *errorOut) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs.is_open()) {
    if (errorOut)
      *errorOut = "该槽位尚无即时存档";
    return false;
  }
  const std::streampos endPos = ifs.tellg();
  if (endPos <= 0) {
    if (errorOut)
      *errorOut = "即时存档文件为空";
    return false;
  }
  std::vector<uint8_t> data(static_cast<size_t>(endPos));
  ifs.seekg(0, std::ios::beg);
  if (!ifs.read(reinterpret_cast<char *>(data.data()), endPos)) {
    if (errorOut)
      *errorOut = "读取即时存档文件失败";
    return false;
  }
  return loadStateFromBytes(data, errorOut);
}

} // namespace Core
