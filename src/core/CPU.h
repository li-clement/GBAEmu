#pragma once

#include "Bus.h"
#include "SaveState.h"
#include <array>
#include <cstdint>
#include <memory>

namespace Core {

namespace detail {
constexpr std::array<std::array<uint8_t, 16>, 16> buildCondTable() {
  std::array<std::array<uint8_t, 16>, 16> tbl{};
  for (uint32_t f = 0; f < 16; ++f) {
    bool N = (f & 8) != 0;
    bool Z = (f & 4) != 0;
    bool C = (f & 2) != 0;
    bool V = (f & 1) != 0;
    tbl[f][0x0] = Z;
    tbl[f][0x1] = !Z;
    tbl[f][0x2] = C;
    tbl[f][0x3] = !C;
    tbl[f][0x4] = N;
    tbl[f][0x5] = !N;
    tbl[f][0x6] = V;
    tbl[f][0x7] = !V;
    tbl[f][0x8] = C && !Z;
    tbl[f][0x9] = !C || Z;
    tbl[f][0xA] = (N == V);
    tbl[f][0xB] = (N != V);
    tbl[f][0xC] = !Z && (N == V);
    tbl[f][0xD] = Z || (N != V);
    tbl[f][0xE] = 1;
    tbl[f][0xF] = 0;
  }
  return tbl;
}
} // namespace detail

// Processor Modes
enum class Mode : uint32_t {
  User = 0x10,
  FIQ = 0x11,
  IRQ = 0x12,
  Supervisor = 0x13,
  Abort = 0x17,
  Undefined = 0x1B,
  System = 0x1F
};

// Condition Codes
enum class Condition {
  EQ,
  NE,
  CS,
  CC,
  MI,
  PL,
  VS,
  VC,
  HI,
  LS,
  GE,
  LT,
  GT,
  LE,
  AL,
  NV
};

class CPU {
public:
  CPU(std::shared_ptr<Bus> bus);
  ~CPU();

  void reset();
  uint32_t getPC() const { return registers[15]; }
  bool isIRQEnabled() const { return (cpsr & 0x80) == 0; }
  bool isHalted() const { return halted; }
  void setHalted(bool h) { halted = h; }
  void setHasBIOS(bool b) { hasBIOS_ = b; }
  void setEntryPoint(uint32_t addr); // 设置 PC 并重填流水线（有 BIOS 时从 0 启动）

  int step();               // 单步执行一条指令，返回消耗周期数
  int runCycles(int budget); // 批量执行指令直到耗尽周期预算或遇到事件退出

  inline void requestBatchExit() { batchExitRequested_ = true; }
  inline int consumeBatchCycles() {
    int c = batchCyclesAccum_;
    batchCyclesAccum_ = 0;
    return c;
  }

  void irq();

  // Registers
  uint32_t getRegister(int reg) const;
  void setRegister(int reg, uint32_t value);

  uint32_t getCPSR() const { return cpsr; }
  void setCPSR(uint32_t val);
  void setPC(uint32_t val);

  // 即时存档序列化与反序列化
  void serialize(StateWriter &w) const;
  bool deserialize(StateReader &r);

private:
  std::shared_ptr<Bus> bus;

  std::array<uint32_t, 16> registers; // Current visible registers
  uint32_t cpsr;
  uint32_t spsr;

  struct {
    uint32_t r8_r12[5];
    uint32_t r13, r14;
    uint32_t spsr;
  } banks[6]; // User/System(0), FIQ(1), IRQ(2), SVC(3), Abort(4), Undef(5)

  int getBankIndex(uint32_t mode) const;
  void switchMode(uint32_t newMode);
  void reloadPipeline();

  // 快速指令取指（命中高速代码页时直接内存读取，跳过 Bus 分发）
  inline uint16_t fetch16(uint32_t addr) {
    uint32_t page = addr >> 24;
    if (page != codePageTag_) [[unlikely]] {
      uint32_t mask = 0;
      const uint8_t *ptr = bus->getFastCodePage(page, mask);
      if (!ptr)
        return bus->read16(addr);
      codePagePtr_ = ptr;
      codePageMask_ = mask;
      codePageTag_ = page;
    }
    return Bus::load16LE(&codePagePtr_[addr & codePageMask_ & ~1u]);
  }

  inline uint32_t fetch32(uint32_t addr) {
    uint32_t page = addr >> 24;
    if (page != codePageTag_) [[unlikely]] {
      uint32_t mask = 0;
      const uint8_t *ptr = bus->getFastCodePage(page, mask);
      if (!ptr)
        return bus->read32(addr);
      codePagePtr_ = ptr;
      codePageMask_ = mask;
      codePageTag_ = page;
    }
    return Bus::load32LE(&codePagePtr_[addr & codePageMask_ & ~3u]);
  }

  const uint8_t *codePagePtr_ = nullptr;
  uint32_t codePageTag_ = 0xFFFFFFFFu;
  uint32_t codePageMask_ = 0;

  uint32_t pipeline[2];
  bool pipelineFlushed;
  bool halted = false;   // SWI IntrWait/VBlankIntrWait 暂停 CPU
  bool hasBIOS_ = false; // 是否加载了真实 BIOS
  int lastCycles_ = 0;   // 上一条指令消耗的周期数
  int batchCyclesAccum_ = 0;
  bool batchExitRequested_ = false;

  static constexpr auto kCondTable = detail::buildCondTable();

  inline bool checkCondition(uint32_t cond) const {
    return (cond == 0xEu) || (kCondTable[cpsr >> 28][cond] != 0);
  }

  // Instruction decoding (使用静态函数指针消除成员函数指针 16B 开销)
  inline void executeARM(uint32_t opcode);
  inline void executeThumb(uint16_t opcode);

  using ArmHandlerFn = void (*)(CPU *, uint32_t);
  ArmHandlerFn armTable[4096]; // ARM: bits [27:20] | [7:4] (完整 12-bit 索引)

  using ThumbHandlerFn = void (*)(CPU *, uint16_t);
  ThumbHandlerFn thumbTable[256]; // Thumb: bits [15:8] 作为索引

  void initDecodeTables();

  // Thumb Format handlers
  void thumbFormat1(uint16_t opcode);  // Move Shifted Register
  void thumbFormat2(uint16_t opcode);  // Add/Sub
  void thumbFormat3(uint16_t opcode);  // MOV/CMP/ADD/SUB Immediate
  void thumbFormat4(uint16_t opcode);  // ALU Operations
  void thumbFormat5(uint16_t opcode);  // Hi-Register / BX
  void thumbFormat6(uint16_t opcode);  // PC-relative Load
  void thumbFormat78(uint16_t opcode); // Load/Store Register Offset
  void thumbFormat9(uint16_t opcode);  // Load/Store Immediate Offset
  void thumbFormat10(uint16_t opcode); // Load/Store Halfword
  void thumbFormat11(uint16_t opcode); // SP-relative Load/Store
  void thumbFormat12(uint16_t opcode); // Load Address
  void thumbFormat13(uint16_t opcode); // Add Offset to SP
  void thumbFormat14(uint16_t opcode); // Push/Pop
  void thumbFormat15(uint16_t opcode); // Multiple Load/Store
  void thumbFormat16(uint16_t opcode); // Conditional Branch
  void thumbFormat18(uint16_t opcode); // Unconditional Branch
  void thumbFormat19(uint16_t opcode); // Long Branch with Link
  void thumbSWI(uint16_t opcode);      // Thumb SWI 包装
  void thumbUnknown(uint16_t opcode);

  uint32_t barrelShifter(uint32_t val, uint8_t shiftType, uint8_t shiftAmount,
                         bool &carryOut, bool immediateShift);

  // Instruction groups
  void opDataProcessing(uint32_t opcode);
  void opMultiply(uint32_t opcode);
  void opHalfwordTransfer(uint32_t opcode);
  void opBX(uint32_t opcode);
  void opSWI(uint32_t opcode);
  void opMRS(uint32_t opcode);
  void opMSR(uint32_t opcode);
  void opBranch(uint32_t opcode);
  void opLoadStore(uint32_t opcode);
  void opBlockDataTransfer(uint32_t opcode);
  void opUnknownARM(uint32_t opcode);

  // HLE BIOS Helpers
  void hleCpuSet(uint32_t src, uint32_t dst, uint32_t control);
  void hleCpuFastSet(uint32_t src, uint32_t dst, uint32_t control);
  void hleLZ77UnComp(uint32_t src, uint32_t dst);
};

} // namespace Core
