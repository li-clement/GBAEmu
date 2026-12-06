#pragma once

#include "APU.h"
#include "Backup.h"
#include "Bus.h"
#include "CPU.h"
#include "CheatEngine.h"
#include "PPU.h"
#include "SaveState.h"
#include <memory>
#include <string>
#include <vector>

namespace Core {

class GBA {
public:
  GBA();
  ~GBA();

  void reset();
  void step();                                     // Run one instruction
  void stepFrame(uint32_t *buffer, size_t stride); // Run a full frame

  // Input
  void setKeyStatus(uint16_t mask, bool pressed);

  // DMA / Timer / APU / IRQ 事件驱动回调接口
  inline void setDMADirty() { dmaImmediatePending_ = true; }
  void onDMAWrite(uint32_t offset);
  void onTimerWrite(uint32_t offset, uint32_t value, int width);
  void onInterruptRegWrite();
  uint16_t readTimerCounter(int timerIdx) const;
  void syncAPU();
  void syncTimersAndAPU();

  // ROM / BIOS Loading
  void loadBIOS(const std::vector<uint8_t> &data);
  void loadROM(const std::vector<uint8_t> &data);

  // 存档持久化
  void setROMPath(const std::string &path);
  void loadSave(); // 从 .sav 文件加载存档
  void saveSave(); // 将存档写入 .sav 文件

  // 即时存档与读档（Save State / Load State）
  bool saveStateToBytes(std::vector<uint8_t> &outData);
  bool loadStateFromBytes(const std::vector<uint8_t> &inData,
                          std::string *errorOut = nullptr);
  bool saveStateToFile(const std::string &path,
                       std::string *errorOut = nullptr);
  bool loadStateFromFile(const std::string &path,
                         std::string *errorOut = nullptr);
  std::string deriveStatePath(int slot) const; // 根据 ROM 路径推导槽位 1..5 存档路径

  // Debugging & Cheats
  const CPU &getCPU() const { return *cpu; }
  Bus &getBus() { return *bus; }
  PPU &getPPU() { return *ppu; }
  APU &getAPU() { return *apu; }
  CheatEngine &getCheats() { return cheats_; }
  const CheatEngine &getCheats() const { return cheats_; }

private:
  std::shared_ptr<Bus> bus;
  std::unique_ptr<CPU> cpu;
  std::unique_ptr<PPU> ppu;
  std::unique_ptr<APU> apu;
  std::unique_ptr<Backup> backup;
  CheatEngine cheats_;

  std::string romPath_; // ROM 文件路径（用于推导 .sav 路径）

  // Timers (状态全部本地缓存，避免逐指令读写 Bus)
  struct Timer {
    uint16_t reload = 0;
    uint16_t control = 0;
    uint16_t counter = 0;
    int cycles = 0;
    uint8_t shift = 0;
    bool enabled = false;
    bool cascade = false;
    bool irqEnable = false;
  } timers[4];
  uint8_t activeTimerMask_ = 0;

  // 子系统批同步状态
  int apuPendingCycles_ = 0;
  int lineCyclesConsumed_ = 0;
  bool inCpuBatch_ = false;
  bool irqPending_ = false;
  bool dmaImmediatePending_ = false;

  int cyclesUntilNextTimerOverflow(int maxCycles) const;
  void advanceTimers(int cycles);
  void advanceSubsystems(int cycles);
  void runCycleSegment(int targetCycles);
  void checkSoundDMA(int timerId);

  // Interrupts
  void updateIrqPending();
  void requestInterrupt(uint16_t flag);
  void checkInterrupts();

  // DMA
  struct DMA {
    uint32_t sad = 0;
    uint32_t dad = 0;
    uint32_t count = 0; // 使用 32 位避免 Sound DMA 减法无符号下溢
    uint16_t control = 0;
    bool active = false;
  } dma[4];

  void processPendingImmediateDMA();
  void transferDMA(int channel);
  void latchDMA(int channel);

  bool hasBIOS = false;
};

} // namespace Core
