#include "CPU.h"
#include "Debugger.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

namespace Core {

namespace {

// 无分支写回 NZ 标志位（保留 C 与 V）
[[gnu::always_inline]] inline uint32_t setNZ(uint32_t cpsr, uint32_t res) {
  const uint32_t nz = (res & 0x80000000u) | ((res == 0u) ? 0x40000000u : 0u);
  return (cpsr & 0x3FFFFFFFu) | nz;
}

// 无分支写回 NZC 标志位（保留 V）
[[gnu::always_inline]] inline uint32_t setNZC(uint32_t cpsr, uint32_t res,
                                              bool carry) {
  const uint32_t nzc = (res & 0x80000000u) | ((res == 0u) ? 0x40000000u : 0u) |
                       (carry ? 0x20000000u : 0u);
  return (cpsr & 0x1FFFFFFFu) | nzc;
}

// 无分支写回加法 NZCV 标志位
[[gnu::always_inline]] inline uint32_t
setNZCV_Add(uint32_t cpsr, uint32_t op1, uint32_t op2, uint32_t res,
            bool carry) {
  const uint32_t n = res & 0x80000000u;
  const uint32_t z = (res == 0u) ? 0x40000000u : 0u;
  const uint32_t c = carry ? 0x20000000u : 0u;
  const uint32_t v = ((~(op1 ^ op2) & (op1 ^ res)) >> 3) & 0x10000000u;
  return (cpsr & 0x0FFFFFFFu) | n | z | c | v;
}

// 无分支写回减法 NZCV 标志位（op1 - op2）
[[gnu::always_inline]] inline uint32_t
setNZCV_Sub(uint32_t cpsr, uint32_t op1, uint32_t op2, uint32_t res,
            bool carry) {
  const uint32_t n = res & 0x80000000u;
  const uint32_t z = (res == 0u) ? 0x40000000u : 0u;
  const uint32_t c = carry ? 0x20000000u : 0u;
  const uint32_t v = (((op1 ^ op2) & (op1 ^ res)) >> 3) & 0x10000000u;
  return (cpsr & 0x0FFFFFFFu) | n | z | c | v;
}

inline int16_t readS16LE(Bus *bus, uint32_t addr) {
  return static_cast<int16_t>(bus->read16(addr));
}

inline int32_t readS32LE(Bus *bus, uint32_t addr) {
  return static_cast<int32_t>(bus->read32(addr));
}

} // namespace

CPU::CPU(std::shared_ptr<Bus> bus) : bus(bus), busRaw_(bus.get()) {
  initDecodeTables();
  reset();
}

CPU::~CPU() {}

void CPU::reset() {
  for (auto &r : registers)
    r = 0;
  cpsr = 0x13; // Supervisor mode, ARM state, IRQ/FIQ disabled
  spsr = 0;
  halted = false;
  intrWaitMask_ = 0;
  lastCycles_ = 0;
  batchCyclesAccum_ = 0;
  batchExitRequested_ = false;
  invalidateCodeCache();

  for (int i = 0; i < 6; i++) {
    banks[i].r13 = 0x03007F00;
    banks[i].r14 = 0;
    banks[i].spsr = 0;
    for (int j = 0; j < 5; j++)
      banks[i].r8_r12[j] = 0;
  }

  // GBA 标准栈地址
  banks[0].r13 = 0x03007F00; // User/System
  banks[2].r13 = 0x03007FA0; // IRQ
  banks[3].r13 = 0x03007FE0; // SVC

  registers[13] = banks[3].r13; // SVC SP
  registers[15] = 0x00000000;
  reloadPipeline();
}

void CPU::setEntryPoint(uint32_t addr) {
  codePageTag_ = 0xFFFFFFFFu;
  registers[15] = addr;
  cpsr &= ~0x20u; // ARM mode
  pipeline[0] = fetch32(registers[15]);
  registers[15] += 4;
  pipeline[1] = fetch32(registers[15]);
  registers[15] += 4;
}

inline void CPU::executeARM(uint32_t opcode) {
  const uint32_t index = ((opcode >> 16) & 0xFF0u) | ((opcode >> 4) & 0x00Fu);
  armTable[index](this, opcode);
}

inline void CPU::executeThumb(uint16_t opcode) {
  thumbTable[opcode >> 6](this, opcode);
}

int CPU::step() {
  if (halted)
    return 1;

#ifdef GBA_DEBUG_TRACE
  struct TraceEntry {
    uint32_t pc;
    uint32_t opc;
    uint32_t cpsr;
  };
  static TraceEntry traceBuf[200];
  static int traceIdx = 0;
  static bool crashed = false;

  if (!crashed) {
    traceBuf[traceIdx].pc = registers[15] - (cpsr & 0x20 ? 4 : 8);
    traceBuf[traceIdx].opc = pipeline[0];
    traceBuf[traceIdx].cpsr = cpsr;
    traceIdx = (traceIdx + 1) % 200;

    if (registers[15] >= 0x03000000 && registers[15] < 0x04000000 &&
        pipeline[0] == 0) {
      crashed = true;
      FILE *fp = fopen("/tmp/gba_crash.txt", "w");
      if (fp) {
        for (int i = 0; i < 200; i++) {
          int idx = (traceIdx + i) % 200;
          fprintf(fp, "PC:%08X OPC:%08X CPSR:%X\n", traceBuf[idx].pc,
                  traceBuf[idx].opc, traceBuf[idx].cpsr);
        }
        fclose(fp);
      }
    }
  }
#endif

  const uint32_t opcode = pipeline[0];
  pipelineFlushed = false;
  lastCycles_ = 1;

  if (cpsr & 0x20u) {
    executeThumb(static_cast<uint16_t>(opcode));
  } else {
    const uint32_t cond = opcode >> 28;
    if (checkCondition(cond)) {
      executeARM(opcode);
    }
  }

  if (!pipelineFlushed) {
    pipeline[0] = pipeline[1];
    if (cpsr & 0x20u) {
      pipeline[1] = fetch16(registers[15]);
      registers[15] += 2;
    } else {
      pipeline[1] = fetch32(registers[15]);
      registers[15] += 4;
    }
  }

  return lastCycles_;
}

int CPU::runArmLoop(int &ran, int budget) {
  while (ran < budget && !halted && !batchExitRequested_ && !(cpsr & 0x20u)) {
    const uint32_t opcode = pipeline[0];
    pipelineFlushed = false;
    lastCycles_ = 1;

    const uint32_t cond = opcode >> 28;
    if (checkCondition(cond)) {
      const uint32_t index =
          ((opcode >> 16) & 0xFF0u) | ((opcode >> 4) & 0x00Fu);
      armTable[index](this, opcode);
    }

    if (!pipelineFlushed) {
      pipeline[0] = pipeline[1];
      pipeline[1] = fetch32(registers[15]);
      registers[15] += 4;
    }

    ran += lastCycles_;
    batchCyclesAccum_ += lastCycles_;
  }
  return ran;
}

int CPU::runThumbLoop(int &ran, int budget) {
  while (ran < budget && !halted && !batchExitRequested_ && (cpsr & 0x20u)) {
    const uint16_t opcode = static_cast<uint16_t>(pipeline[0]);
    pipelineFlushed = false;
    lastCycles_ = 1;

    thumbTable[opcode >> 6](this, opcode);

    if (!pipelineFlushed) {
      pipeline[0] = pipeline[1];
      pipeline[1] = fetch16(registers[15]);
      registers[15] += 2;
    }

    ran += lastCycles_;
    batchCyclesAccum_ += lastCycles_;
  }
  return ran;
}

int CPU::runCycles(int budget) {
  int ran = 0;
  batchExitRequested_ = false;
  batchCyclesAccum_ = 0;

  while (ran < budget && !halted && !batchExitRequested_) {
    if (cpsr & 0x20u) {
      runThumbLoop(ran, budget);
    } else {
      runArmLoop(ran, budget);
    }
  }

  return ran;
}

void CPU::reloadPipeline() {
  const uint32_t target = registers[15];
  if (cpsr & 0x20u) {
    pipeline[0] = fetch16(target);
    registers[15] = target + 2;
    pipeline[1] = fetch16(registers[15]);
    registers[15] += 2;
  } else {
    pipeline[0] = fetch32(target);
    registers[15] = target + 4;
    pipeline[1] = fetch32(registers[15]);
    registers[15] += 4;
  }
  pipelineFlushed = true;
}

void CPU::initDecodeTables() {
  // === 1. 完整 ARM 12-bit 模板特化查找表: [27:20] | [7:4] ===
  constexpr auto kDataProcFns =
      CPU::makeArmDataProcArray(std::make_index_sequence<64>{});
  constexpr auto kLoadStoreFns =
      CPU::makeArmLoadStoreArray(std::make_index_sequence<64>{});

  constexpr ArmHandlerFn fnBlockTransfer = [](CPU *c, uint32_t op) {
    c->opBlockDataTransfer(op);
  };
  constexpr ArmHandlerFn fnBranch = [](CPU *c, uint32_t op) {
    c->opBranch(op);
  };
  constexpr ArmHandlerFn fnSWI = [](CPU *c, uint32_t op) { c->opSWI(op); };
  constexpr ArmHandlerFn fnMultiply = [](CPU *c, uint32_t op) {
    c->opMultiply(op);
  };
  constexpr ArmHandlerFn fnSWP = [](CPU *c, uint32_t op) { c->opSWP(op); };
  constexpr ArmHandlerFn fnHalfword = [](CPU *c, uint32_t op) {
    c->opHalfwordTransfer(op);
  };
  constexpr ArmHandlerFn fnBX = [](CPU *c, uint32_t op) { c->opBX(op); };
  constexpr ArmHandlerFn fnMRS = [](CPU *c, uint32_t op) { c->opMRS(op); };
  constexpr ArmHandlerFn fnMSR = [](CPU *c, uint32_t op) { c->opMSR(op); };
  constexpr ArmHandlerFn fnUnknownARM = [](CPU *c, uint32_t op) {
    c->opUnknownARM(op);
  };

  for (uint32_t i = 0; i < 4096; ++i) {
    const uint32_t hi8 = i >> 4;
    const uint32_t lo4 = i & 0xFu;

    // 默认按主指令族填入模板特化槽位
    if ((hi8 >> 6) == 0x0u) {
      armTable[i] = kDataProcFns[hi8 & 0x3Fu];
    } else if ((hi8 >> 6) == 0x1u) {
      armTable[i] = kLoadStoreFns[hi8 & 0x3Fu];
    } else if ((hi8 >> 5) == 0x4u) {
      armTable[i] = fnBlockTransfer;
    } else if ((hi8 >> 5) == 0x5u) {
      armTable[i] = fnBranch;
    } else if ((hi8 >> 4) == 0xFu) {
      armTable[i] = fnSWI;
    } else {
      armTable[i] = fnUnknownARM;
    }

    // 特殊子编码覆写（在 bits[27:25] == 000 空间内，必须在 DataProc 之后覆写）
    if ((hi8 >> 5) == 0x0u) {
      // Halfword / Signed Transfer: bits[7,4] == 1, [6:5] != 00
      if ((lo4 & 0x9u) == 0x9u && lo4 != 0x9u) {
        armTable[i] = fnHalfword;
        continue;
      }
      // Single Data Swap (SWP/SWPB): 0001 0B00 ... 1001
      if ((hi8 == 0x10u || hi8 == 0x14u) && lo4 == 0x9u) {
        armTable[i] = fnSWP;
        continue;
      }
      // Multiply / Multiply Long: bits[7:4] == 1001
      if (lo4 == 0x9u && (hi8 <= 0x03u || (hi8 >= 0x08u && hi8 <= 0x0Fu))) {
        armTable[i] = fnMultiply;
        continue;
      }
      // BX: 0001 0010 ... 0001
      if (hi8 == 0x12u && lo4 == 0x1u) {
        armTable[i] = fnBX;
        continue;
      }
      // MRS: 0001 0R00 ... 0000
      if ((hi8 == 0x10u || hi8 == 0x14u) && lo4 == 0x0u) {
        armTable[i] = fnMRS;
        continue;
      }
      // MSR Register: 0001 0R10 ... 0000
      if ((hi8 == 0x12u || hi8 == 0x16u) && lo4 == 0x0u) {
        armTable[i] = fnMSR;
        continue;
      }
    }

    // MSR Immediate: 0011 0R10
    if (hi8 == 0x32u || hi8 == 0x36u) {
      armTable[i] = fnMSR;
    }
  }

  // === 2. Thumb 细粒度 10-bit 模板特化查找表 (bits [15:6]) ===
  constexpr ThumbHandlerFn fnThumbUnknown = [](CPU *c, uint16_t op) {
    c->thumbUnknown(op);
  };
  constexpr ThumbHandlerFn fnThumbNOP = [](CPU *, uint16_t) {};

  constexpr ThumbHandlerFn fnFmt1[3] = {
      [](CPU *c, uint16_t op) { c->thumbFormat1T<0>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat1T<1>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat1T<2>(op); },
  };
  constexpr ThumbHandlerFn fnFmt2[4] = {
      [](CPU *c, uint16_t op) { c->thumbFormat2T<false, false>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat2T<false, true>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat2T<true, false>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat2T<true, true>(op); },
  };
  constexpr ThumbHandlerFn fnFmt3[4] = {
      [](CPU *c, uint16_t op) { c->thumbFormat3T<0>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat3T<1>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat3T<2>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat3T<3>(op); },
  };
  constexpr ThumbHandlerFn fnFmt4[16] = {
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0x0>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0x1>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0x2>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0x3>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0x4>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0x5>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0x6>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0x7>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0x8>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0x9>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0xA>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0xB>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0xC>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0xD>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0xE>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat4T<0xF>(op); },
  };
  constexpr ThumbHandlerFn fnFmt5[4] = {
      [](CPU *c, uint16_t op) { c->thumbFormat5T<0>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat5T<1>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat5T<2>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat5T<3>(op); },
  };
  constexpr ThumbHandlerFn fnFmt78[8] = {
      [](CPU *c, uint16_t op) { c->thumbFormat78T<0>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat78T<1>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat78T<2>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat78T<3>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat78T<4>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat78T<5>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat78T<6>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat78T<7>(op); },
  };
  constexpr ThumbHandlerFn fnFmt9[4] = {
      [](CPU *c, uint16_t op) { c->thumbFormat9T<false, false>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat9T<false, true>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat9T<true, false>(op); },
      [](CPU *c, uint16_t op) { c->thumbFormat9T<true, true>(op); },
  };

  for (uint32_t idx = 0; idx < 1024; ++idx) {
    const uint8_t hi = static_cast<uint8_t>(idx >> 2);
    if (hi == 0xDFu) {
      thumbTable[idx] = [](CPU *c, uint16_t op) { c->thumbSWI(op); };
    } else if ((hi >> 4) == 0xFu) {
      thumbTable[idx] = [](CPU *c, uint16_t op) { c->thumbFormat19(op); };
    } else if ((hi >> 4) == 0xDu) {
      thumbTable[idx] = [](CPU *c, uint16_t op) { c->thumbFormat16(op); };
    } else if ((hi >> 3) == 0x1Cu || (hi >> 3) == 0x1Du) {
      thumbTable[idx] = [](CPU *c, uint16_t op) { c->thumbFormat18(op); };
    } else if ((hi >> 4) == 0xCu) {
      thumbTable[idx] = [](CPU *c, uint16_t op) { c->thumbFormat15(op); };
    } else if ((hi >> 4) == 0x9u) {
      thumbTable[idx] = [](CPU *c, uint16_t op) { c->thumbFormat11(op); };
    } else if ((hi >> 4) == 0xAu) {
      thumbTable[idx] = [](CPU *c, uint16_t op) { c->thumbFormat12(op); };
    } else if ((hi >> 4) == 0x8u) {
      thumbTable[idx] = [](CPU *c, uint16_t op) { c->thumbFormat10(op); };
    } else if (hi == 0xB0u) {
      thumbTable[idx] = [](CPU *c, uint16_t op) { c->thumbFormat13(op); };
    } else if (hi == 0xB4u || hi == 0xB5u || hi == 0xBCu || hi == 0xBDu) {
      thumbTable[idx] = [](CPU *c, uint16_t op) { c->thumbFormat14(op); };
    } else if (hi == 0xBEu) {
      thumbTable[idx] = fnThumbNOP;
    } else if ((hi >> 3) == 0x09u) {
      thumbTable[idx] = [](CPU *c, uint16_t op) { c->thumbFormat6(op); };
    } else if ((hi >> 2) == 0x11u) {
      thumbTable[idx] = fnFmt5[(idx >> 2) & 0x3u];
    } else if ((hi >> 2) == 0x10u) {
      thumbTable[idx] = fnFmt4[idx & 0xFu];
    } else if ((hi >> 4) == 0x5u) {
      thumbTable[idx] = fnFmt78[(idx >> 3) & 0x7u];
    } else if ((hi >> 5) == 0x3u) {
      thumbTable[idx] = fnFmt9[(idx >> 5) & 0x3u];
    } else if ((hi >> 5) == 0x1u) {
      thumbTable[idx] = fnFmt3[(hi >> 3) & 0x3u];
    } else if ((hi >> 5) == 0x0u) {
      if ((hi >> 3) == 0x03u) {
        thumbTable[idx] = fnFmt2[(idx >> 3) & 0x3u];
      } else {
        const uint8_t sop = (hi >> 3) & 0x3u;
        thumbTable[idx] = (sop < 3) ? fnFmt1[sop] : fnThumbUnknown;
      }
    } else {
      thumbTable[idx] = fnThumbUnknown;
    }
  }
}

void CPU::opUnknownARM(uint32_t opcode) {
  Debugger::getInstance().logUnknownOpcode(registers[15] - 8, opcode, false);
}

void CPU::thumbUnknown(uint16_t opcode) {
  Debugger::getInstance().logUnknownOpcode(registers[15] - 2, opcode, true);
}

void CPU::opBX(uint32_t opcode) {
  if ((opcode & 0x0FFFFFF0u) != 0x012FFF10u) {
    opDataProcessing(opcode);
    return;
  }

  const uint8_t rn = opcode & 0xFu;
  uint32_t target = registers[rn];

  if (target & 1u) {
    cpsr |= 0x20u;
    target &= ~1u;
  } else {
    cpsr &= ~0x20u;
    target &= ~3u;
  }

  registers[15] = target;
  if (target == 0) {
    Debugger::getInstance().logMessage("!!! BX to ZERO at PC:" +
                                       std::to_string(registers[15]));
  }
  reloadPipeline();
  lastCycles_ = 3;
}

void CPU::opSWP(uint32_t opcode) {
  if ((opcode & 0x0FB00FF0u) != 0x01000090u) {
    opUnknownARM(opcode);
    return;
  }

  const bool B = ((opcode >> 22) & 1u) != 0;
  const uint8_t rn = (opcode >> 16) & 0xFu;
  const uint8_t rd = (opcode >> 12) & 0xFu;
  const uint8_t rm = opcode & 0xFu;
  const uint32_t addr = registers[rn];

  if (B) {
    const uint32_t tmp = busRaw_->read8(addr);
    busRaw_->write8(addr, static_cast<uint8_t>(registers[rm] & 0xFFu));
    registers[rd] = tmp;
  } else {
    const uint32_t tmp = read32Rotated(addr);
    busRaw_->write32(addr, registers[rm]);
    registers[rd] = tmp;
  }
  lastCycles_ = 4;
}

void CPU::opHalfwordTransfer(uint32_t opcode) {
  const bool P = (opcode >> 24) & 1u;
  const bool U = (opcode >> 23) & 1u;
  const bool I = (opcode >> 22) & 1u;
  const bool W = (opcode >> 21) & 1u;
  const bool L = (opcode >> 20) & 1u;
  const uint8_t rn = (opcode >> 16) & 0xFu;
  const uint8_t rd = (opcode >> 12) & 0xFu;
  const uint8_t SH = (opcode >> 5) & 0x3u;

  uint32_t offset;
  if (I) {
    offset = ((opcode >> 4) & 0xF0u) | (opcode & 0xFu);
  } else {
    offset = registers[opcode & 0xFu];
  }

  const uint32_t base = registers[rn];
  uint32_t addr = P ? (U ? base + offset : base - offset) : base;

  switch (SH) {
  case 1: // Unsigned halfword
    if (L) {
      registers[rd] = read16Rotated(addr);
    } else {
      busRaw_->write16(addr, static_cast<uint16_t>(registers[rd] & 0xFFFFu));
    }
    break;
  case 2: // Signed byte
    if (L) {
      const int8_t val = static_cast<int8_t>(busRaw_->read8(addr));
      registers[rd] = static_cast<uint32_t>(static_cast<int32_t>(val));
    }
    break;
  case 3: // Signed halfword（奇数地址按有符号字节读并符号扩展）
    if (L) {
      if (addr & 1u) {
        const int8_t val = static_cast<int8_t>(busRaw_->read8(addr));
        registers[rd] = static_cast<uint32_t>(static_cast<int32_t>(val));
      } else {
        const int16_t val = static_cast<int16_t>(busRaw_->read16(addr));
        registers[rd] = static_cast<uint32_t>(static_cast<int32_t>(val));
      }
    }
    break;
  default:
    break;
  }

  if (!P)
    addr = U ? base + offset : base - offset;
  if (W || !P)
    registers[rn] = addr;

  if (L) {
    if (rd == 15) {
      registers[15] &= ~3u;
      reloadPipeline();
      lastCycles_ = 5;
    } else {
      lastCycles_ = 3;
    }
  } else {
    lastCycles_ = 2;
  }
}

void CPU::thumbSWI(uint16_t opcode) {
  opSWI(opcode);
  lastCycles_ = 3;
}

template <uint8_t ShiftOp> void CPU::thumbFormat1T(uint16_t opcode) {
  const uint8_t shiftAmount = (opcode >> 6) & 0x1Fu;
  const uint8_t rs = (opcode >> 3) & 0x7u;
  const uint8_t rd = opcode & 0x7u;
  const uint32_t val = registers[rs];
  bool carry = ((cpsr >> 29) & 1u) != 0;
  uint32_t result = val;

  if constexpr (ShiftOp == 0) { // LSL
    if (shiftAmount != 0) {
      carry = ((val >> (32 - shiftAmount)) & 1u) != 0;
      result = val << shiftAmount;
    }
  } else if constexpr (ShiftOp == 1) { // LSR
    if (shiftAmount == 0) {
      carry = ((val >> 31) & 1u) != 0;
      result = 0;
    } else {
      carry = ((val >> (shiftAmount - 1)) & 1u) != 0;
      result = val >> shiftAmount;
    }
  } else if constexpr (ShiftOp == 2) { // ASR
    if (shiftAmount == 0) {
      carry = ((val >> 31) & 1u) != 0;
      result = (val & 0x80000000u) ? 0xFFFFFFFFu : 0u;
    } else {
      carry = ((val >> (shiftAmount - 1)) & 1u) != 0;
      result = static_cast<uint32_t>(static_cast<int32_t>(val) >> shiftAmount);
    }
  }

  registers[rd] = result;
  cpsr = setNZC(cpsr, result, carry); // 保留 V 标志位
  lastCycles_ = 2;
}

template <bool I, bool Sub> void CPU::thumbFormat2T(uint16_t opcode) {
  const uint8_t rs = (opcode >> 3) & 0x7u;
  const uint8_t rd = opcode & 0x7u;
  const uint32_t valS = registers[rs];
  const uint32_t valN =
      I ? static_cast<uint32_t>((opcode >> 6) & 0x7u)
        : registers[(opcode >> 6) & 0x7u];

  uint32_t result;
  if constexpr (Sub) {
    result = valS - valN;
    cpsr = setNZCV_Sub(cpsr, valS, valN, result, valS >= valN);
  } else {
    const uint64_t sum = static_cast<uint64_t>(valS) + valN;
    result = static_cast<uint32_t>(sum);
    cpsr = setNZCV_Add(cpsr, valS, valN, result, sum > 0xFFFFFFFFull);
  }
  registers[rd] = result;
  lastCycles_ = 1;
}

template <uint8_t Op> void CPU::thumbFormat3T(uint16_t opcode) {
  const uint8_t rd = (opcode >> 8) & 0x7u;
  const uint32_t imm = opcode & 0xFFu;
  const uint32_t val = registers[rd];

  if constexpr (Op == 0) { // MOV（仅改 NZ，保留 C/V）
    registers[rd] = imm;
    cpsr = setNZ(cpsr, imm);
  } else if constexpr (Op == 1) { // CMP
    const uint32_t result = val - imm;
    cpsr = setNZCV_Sub(cpsr, val, imm, result, val >= imm);
  } else if constexpr (Op == 2) { // ADD
    const uint64_t sum = static_cast<uint64_t>(val) + imm;
    const uint32_t result = static_cast<uint32_t>(sum);
    registers[rd] = result;
    cpsr = setNZCV_Add(cpsr, val, imm, result, sum > 0xFFFFFFFFull);
  } else if constexpr (Op == 3) { // SUB
    const uint32_t result = val - imm;
    registers[rd] = result;
    cpsr = setNZCV_Sub(cpsr, val, imm, result, val >= imm);
  }
  lastCycles_ = 1;
}

template <uint8_t Op> void CPU::thumbFormat4T(uint16_t opcode) {
  const uint8_t rs = (opcode >> 3) & 0x7u;
  const uint8_t rd = opcode & 0x7u;
  const uint32_t valD = registers[rd];
  const uint32_t valS = registers[rs];

  if constexpr (Op == 0x0) { // AND（仅改 NZ）
    const uint32_t res = valD & valS;
    registers[rd] = res;
    cpsr = setNZ(cpsr, res);
    lastCycles_ = 1;
  } else if constexpr (Op == 0x1) { // EOR（仅改 NZ）
    const uint32_t res = valD ^ valS;
    registers[rd] = res;
    cpsr = setNZ(cpsr, res);
    lastCycles_ = 1;
  } else if constexpr (Op == 0x2) { // LSL（仅改 NZC）
    bool carry = ((cpsr >> 29) & 1u) != 0;
    const uint8_t shift = valS & 0xFFu;
    uint32_t res;
    if (shift == 0) {
      res = valD;
    } else if (shift < 32) {
      carry = ((valD >> (32 - shift)) & 1u) != 0;
      res = valD << shift;
    } else if (shift == 32) {
      carry = (valD & 1u) != 0;
      res = 0;
    } else {
      carry = false;
      res = 0;
    }
    registers[rd] = res;
    cpsr = setNZC(cpsr, res, carry);
    lastCycles_ = 2;
  } else if constexpr (Op == 0x3) { // LSR（仅改 NZC）
    bool carry = ((cpsr >> 29) & 1u) != 0;
    const uint8_t shift = valS & 0xFFu;
    uint32_t res;
    if (shift == 0) {
      res = valD;
    } else if (shift < 32) {
      carry = ((valD >> (shift - 1)) & 1u) != 0;
      res = valD >> shift;
    } else if (shift == 32) {
      carry = ((valD >> 31) & 1u) != 0;
      res = 0;
    } else {
      carry = false;
      res = 0;
    }
    registers[rd] = res;
    cpsr = setNZC(cpsr, res, carry);
    lastCycles_ = 2;
  } else if constexpr (Op == 0x4) { // ASR（仅改 NZC）
    bool carry = ((cpsr >> 29) & 1u) != 0;
    const uint8_t shift = valS & 0xFFu;
    uint32_t res;
    if (shift == 0) {
      res = valD;
    } else if (shift < 32) {
      carry = ((valD >> (shift - 1)) & 1u) != 0;
      res = static_cast<uint32_t>(static_cast<int32_t>(valD) >> shift);
    } else {
      carry = ((valD >> 31) & 1u) != 0;
      res = (valD & 0x80000000u) ? 0xFFFFFFFFu : 0u;
    }
    registers[rd] = res;
    cpsr = setNZC(cpsr, res, carry);
    lastCycles_ = 2;
  } else if constexpr (Op == 0x5) { // ADC
    const uint64_t oldC = (cpsr >> 29) & 1ull;
    const uint64_t full =
        static_cast<uint64_t>(valD) + static_cast<uint64_t>(valS) + oldC;
    const uint32_t res = static_cast<uint32_t>(full);
    registers[rd] = res;
    cpsr = setNZCV_Add(cpsr, valD, valS, res, full > 0xFFFFFFFFull);
    lastCycles_ = 1;
  } else if constexpr (Op == 0x6) { // SBC（64 位防 0xFFFFFFFF 溢出）
    const uint64_t oldC = (cpsr >> 29) & 1ull;
    const uint64_t sub = static_cast<uint64_t>(valS) + (oldC ? 0ull : 1ull);
    const uint32_t res = static_cast<uint32_t>(static_cast<uint64_t>(valD) - sub);
    registers[rd] = res;
    cpsr = setNZCV_Sub(cpsr, valD, valS, res, static_cast<uint64_t>(valD) >= sub);
    lastCycles_ = 1;
  } else if constexpr (Op == 0x7) { // ROR（仅改 NZC）
    bool carry = ((cpsr >> 29) & 1u) != 0;
    const uint8_t shift = valS & 0xFFu;
    uint32_t res;
    if (shift == 0) {
      res = valD;
    } else {
      const uint8_t rot = shift & 31u;
      if (rot == 0) {
        carry = ((valD >> 31) & 1u) != 0;
        res = valD;
      } else {
        carry = ((valD >> (rot - 1)) & 1u) != 0;
        res = (valD >> rot) | (valD << (32 - rot));
      }
    }
    registers[rd] = res;
    cpsr = setNZC(cpsr, res, carry);
    lastCycles_ = 2;
  } else if constexpr (Op == 0x8) { // TST（仅改 NZ）
    cpsr = setNZ(cpsr, valD & valS);
    lastCycles_ = 1;
  } else if constexpr (Op == 0x9) { // NEG
    const uint32_t res = 0u - valS;
    registers[rd] = res;
    cpsr = setNZCV_Sub(cpsr, 0u, valS, res, valS == 0u);
    lastCycles_ = 1;
  } else if constexpr (Op == 0xA) { // CMP
    const uint32_t res = valD - valS;
    cpsr = setNZCV_Sub(cpsr, valD, valS, res, valD >= valS);
    lastCycles_ = 1;
  } else if constexpr (Op == 0xB) { // CMN
    const uint64_t sum = static_cast<uint64_t>(valD) + valS;
    const uint32_t res = static_cast<uint32_t>(sum);
    cpsr = setNZCV_Add(cpsr, valD, valS, res, sum > 0xFFFFFFFFull);
    lastCycles_ = 1;
  } else if constexpr (Op == 0xC) { // ORR（仅改 NZ）
    const uint32_t res = valD | valS;
    registers[rd] = res;
    cpsr = setNZ(cpsr, res);
    lastCycles_ = 1;
  } else if constexpr (Op == 0xD) { // MUL（仅改 NZ）
    const uint32_t res = valD * valS;
    registers[rd] = res;
    cpsr = setNZ(cpsr, res);
    lastCycles_ = 2;
  } else if constexpr (Op == 0xE) { // BIC（仅改 NZ）
    const uint32_t res = valD & (~valS);
    registers[rd] = res;
    cpsr = setNZ(cpsr, res);
    lastCycles_ = 1;
  } else if constexpr (Op == 0xF) { // MVN（仅改 NZ）
    const uint32_t res = ~valS;
    registers[rd] = res;
    cpsr = setNZ(cpsr, res);
    lastCycles_ = 1;
  }
}

template <uint8_t Op> void CPU::thumbFormat5T(uint16_t opcode) {
  const bool H1 = (opcode >> 7) & 1u;
  const bool H2 = (opcode >> 6) & 1u;
  const uint8_t rd = (opcode & 0x7u) | (H1 << 3);
  const uint8_t rs = ((opcode >> 3) & 0x7u) | (H2 << 3);

  lastCycles_ = 1;
  if constexpr (Op == 0) { // ADD
    registers[rd] += registers[rs];
    if (rd == 15) {
      registers[15] &= ~1u;
      reloadPipeline();
      lastCycles_ = 3;
    }
  } else if constexpr (Op == 1) { // CMP
    const uint32_t val1 = registers[rd];
    const uint32_t val2 = registers[rs];
    const uint32_t res = val1 - val2;
    cpsr = setNZCV_Sub(cpsr, val1, val2, res, val1 >= val2);
  } else if constexpr (Op == 2) { // MOV
    registers[rd] = registers[rs];
    if (rd == 15) {
      registers[15] &= ~1u;
      reloadPipeline();
      lastCycles_ = 3;
    }
  } else if constexpr (Op == 3) { // BX
    uint32_t target = registers[rs];
    if (target & 1u) {
      target &= ~1u;
      cpsr |= 0x20u;
    } else {
      target &= ~3u;
      cpsr &= ~0x20u;
    }
    registers[15] = target;
    reloadPipeline();
    lastCycles_ = 3;
  }
}

void CPU::thumbFormat6(uint16_t opcode) {
  const uint8_t rd = (opcode >> 8) & 0x7u;
  const uint32_t word8 = opcode & 0xFFu;
  const uint32_t pc = registers[15] & ~2u;
  const uint32_t addr = pc + (word8 << 2);

  registers[rd] = busRaw_->read32(addr);
  lastCycles_ = 3;
}

template <uint8_t Op> void CPU::thumbFormat78T(uint16_t opcode) {
  const uint8_t ro = (opcode >> 6) & 0x7u;
  const uint8_t rb = (opcode >> 3) & 0x7u;
  const uint8_t rd = opcode & 0x7u;
  const uint32_t addr = registers[rb] + registers[ro];

  if constexpr (Op == 0) { // STR
    busRaw_->write32(addr, registers[rd]);
    lastCycles_ = 2;
  } else if constexpr (Op == 1) { // STRH
    busRaw_->write16(addr, static_cast<uint16_t>(registers[rd] & 0xFFFFu));
    lastCycles_ = 2;
  } else if constexpr (Op == 2) { // STRB
    busRaw_->write8(addr, static_cast<uint8_t>(registers[rd] & 0xFFu));
    lastCycles_ = 2;
  } else if constexpr (Op == 3) { // LDSB
    registers[rd] = static_cast<uint32_t>(
        static_cast<int32_t>(static_cast<int8_t>(busRaw_->read8(addr))));
    lastCycles_ = 3;
  } else if constexpr (Op == 4) { // LDR
    registers[rd] = read32Rotated(addr);
    lastCycles_ = 3;
  } else if constexpr (Op == 5) { // LDRH
    registers[rd] = read16Rotated(addr);
    lastCycles_ = 3;
  } else if constexpr (Op == 6) { // LDRB
    registers[rd] = busRaw_->read8(addr);
    lastCycles_ = 3;
  } else if constexpr (Op == 7) { // LDSH
    if (addr & 1u) {
      registers[rd] = static_cast<uint32_t>(
          static_cast<int32_t>(static_cast<int8_t>(busRaw_->read8(addr))));
    } else {
      registers[rd] = static_cast<uint32_t>(
          static_cast<int32_t>(static_cast<int16_t>(busRaw_->read16(addr))));
    }
    lastCycles_ = 3;
  }
}

template <bool B, bool L> void CPU::thumbFormat9T(uint16_t opcode) {
  const uint32_t imm5 = (opcode >> 6) & 0x1Fu;
  const uint8_t rb = (opcode >> 3) & 0x7u;
  const uint8_t rd = opcode & 0x7u;
  const uint32_t offset = B ? imm5 : (imm5 << 2);
  const uint32_t addr = registers[rb] + offset;

  if constexpr (L) {
    lastCycles_ = 3;
    if constexpr (B)
      registers[rd] = busRaw_->read8(addr);
    else
      registers[rd] = read32Rotated(addr);
  } else {
    lastCycles_ = 2;
    if constexpr (B)
      busRaw_->write8(addr, static_cast<uint8_t>(registers[rd] & 0xFFu));
    else
      busRaw_->write32(addr, registers[rd]);
  }
}

void CPU::thumbFormat10(uint16_t opcode) {
  const bool L = ((opcode >> 11) & 1u) != 0;
  const uint8_t imm5 = (opcode >> 6) & 0x1Fu;
  const uint8_t rb = (opcode >> 3) & 0x7u;
  const uint8_t rd = opcode & 0x7u;

  const uint32_t addr = registers[rb] + (static_cast<uint32_t>(imm5) << 1);

  if (L) {
    registers[rd] = read16Rotated(addr);
    lastCycles_ = 3;
  } else {
    busRaw_->write16(addr, static_cast<uint16_t>(registers[rd] & 0xFFFFu));
    lastCycles_ = 2;
  }
}

void CPU::thumbFormat11(uint16_t opcode) {
  const bool L = ((opcode >> 11) & 1u) != 0;
  const uint8_t rd = (opcode >> 8) & 0x7u;
  const uint32_t imm8 = opcode & 0xFFu;
  const uint32_t addr = registers[13] + (imm8 << 2);

  if (L) {
    registers[rd] = read32Rotated(addr);
    lastCycles_ = 3;
  } else {
    busRaw_->write32(addr, registers[rd]);
    lastCycles_ = 2;
  }
}

void CPU::thumbFormat12(uint16_t opcode) {
  const bool SP = ((opcode >> 11) & 1u) != 0;
  const uint8_t rd = (opcode >> 8) & 0x7u;
  const uint32_t imm8 = opcode & 0xFFu;
  const uint32_t src = SP ? registers[13] : (registers[15] & ~2u);
  registers[rd] = src + (imm8 << 2);
  lastCycles_ = 1;
}

void CPU::thumbFormat13(uint16_t opcode) {
  const bool S = ((opcode >> 7) & 1u) != 0;
  const uint8_t imm7 = opcode & 0x7Fu;
  const uint32_t val = static_cast<uint32_t>(imm7) * 4u;
  if (S)
    registers[13] -= val;
  else
    registers[13] += val;
  lastCycles_ = 1;
}

void CPU::thumbFormat14(uint16_t opcode) {
  const uint32_t rlist = opcode & 0xFFu;
  int count = __builtin_popcount(rlist);
  lastCycles_ = 2 + count;

  if ((opcode >> 11) == 0x16) { // PUSH
    const bool LR = ((opcode >> 8) & 1u) != 0;
    if (LR)
      count++;
    const uint32_t startAddr = registers[13] - static_cast<uint32_t>(count * 4);
    uint32_t addr = startAddr;
    for (int i = 0; i < 8; i++) {
      if ((rlist >> i) & 1u) {
        busRaw_->write32(addr, registers[i]);
        addr += 4;
      }
    }
    if (LR)
      busRaw_->write32(addr, registers[14]);
    registers[13] = startAddr;
  } else { // POP
    const bool PC = ((opcode >> 8) & 1u) != 0;
    if (PC)
      lastCycles_ = 2 + count + 3;
    uint32_t addr = registers[13];
    for (int i = 0; i < 8; i++) {
      if ((rlist >> i) & 1u) {
        registers[i] = busRaw_->read32(addr);
        addr += 4;
      }
    }
    if (PC) {
      const uint32_t newPC = busRaw_->read32(addr);
      addr += 4;
      if (newPC & 1u) {
        registers[15] = newPC & ~1u;
        cpsr |= 0x20u;
      } else {
        registers[15] = newPC & ~3u;
        cpsr &= ~0x20u;
      }
      reloadPipeline();
    }
    registers[13] = addr;
  }
}

void CPU::thumbFormat15(uint16_t opcode) {
  const bool L = ((opcode >> 11) & 1u) != 0;
  const uint8_t rn = (opcode >> 8) & 0x7u;
  const uint32_t rlist = opcode & 0xFFu;
  uint32_t addr = registers[rn];

  const int count = __builtin_popcount(rlist);
  lastCycles_ = 2 + count;

  for (int i = 0; i < 8; i++) {
    if ((rlist >> i) & 1u) {
      if (L)
        registers[i] = busRaw_->read32(addr);
      else
        busRaw_->write32(addr, registers[i]);
      addr += 4;
    }
  }
  registers[rn] = addr;
}

void CPU::thumbFormat16(uint16_t opcode) {
  const uint8_t cond = (opcode >> 8) & 0xFu;
  const int8_t offset = static_cast<int8_t>(opcode & 0xFFu);
  lastCycles_ = 1;
  if (checkCondition(cond)) {
    registers[15] += static_cast<uint32_t>(static_cast<int32_t>(offset) << 1);
    reloadPipeline();
    lastCycles_ = 3;
  }
}

void CPU::thumbFormat18(uint16_t opcode) {
  int32_t offset = opcode & 0x7FF;
  if ((offset >> 10) & 1)
    offset |= static_cast<int32_t>(0xFFFFF800u);
  registers[15] += static_cast<uint32_t>(offset << 1);
  reloadPipeline();
  lastCycles_ = 3;
}

void CPU::thumbFormat19(uint16_t opcode) {
  const bool H = ((opcode >> 11) & 1u) != 0;
  int32_t offset = opcode & 0x7FF;
  lastCycles_ = 1;

  if (!H) {
    if ((offset >> 10) & 1)
      offset |= static_cast<int32_t>(0xFFFFF800u);
    registers[14] = registers[15] + static_cast<uint32_t>(offset << 12);
  } else {
    const uint32_t returnAddr = (registers[15] - 2) | 1u;
    const uint32_t target = registers[14] + static_cast<uint32_t>(offset << 1);
    registers[14] = returnAddr;
    registers[15] = target;
    reloadPipeline();
    lastCycles_ = 3;
  }
}

void CPU::opBranch(uint32_t opcode) {
  int32_t offset = static_cast<int32_t>(opcode & 0xFFFFFFu);
  if ((offset >> 23) & 1) {
    offset |= static_cast<int32_t>(0xFF000000u);
  }
  offset <<= 2;

  if ((opcode >> 24) & 1) {
    registers[14] = registers[15] - 4;
  }

  registers[15] = registers[15] + static_cast<uint32_t>(offset);
  reloadPipeline();
  lastCycles_ = 3;
}

template <bool I, uint8_t Op, bool S>
void CPU::opDataProcessingT(uint32_t opcode) {
  const uint8_t rn = (opcode >> 16) & 0xFu;
  const uint8_t rd = (opcode >> 12) & 0xFu;

  bool carryOut = ((cpsr >> 29) & 1u) != 0;
  uint32_t op2 = 0;
  int cycles = 1;

  if constexpr (I) {
    const uint32_t imm8 = opcode & 0xFFu;
    const uint32_t rotate = ((opcode >> 8) & 0xFu) * 2u;
    if (rotate > 0) {
      carryOut = ((imm8 >> (rotate - 1)) & 1u) != 0;
      op2 = (imm8 >> rotate) | (imm8 << (32 - rotate));
    } else {
      op2 = imm8;
    }
  } else {
    const uint8_t shiftType = (opcode >> 5) & 0x3u;
    const bool immediateShift = !((opcode >> 4) & 1u);
    uint8_t shiftAmt = 0;

    if (immediateShift) {
      shiftAmt = (opcode >> 7) & 0x1Fu;
    } else {
      const uint8_t rs = (opcode >> 8) & 0xFu;
      shiftAmt = registers[rs] & 0xFFu;
      cycles = 2; // 寄存器移位额外 1 个内部周期
    }

    op2 = barrelShifter(registers[opcode & 0xFu], shiftType, shiftAmt, carryOut,
                        immediateShift);
  }

  uint32_t res = 0;
  if constexpr (Op == 0x0) { // AND
    res = registers[rn] & op2;
    if constexpr (S)
      cpsr = setNZC(cpsr, res, carryOut);
    registers[rd] = res;
  } else if constexpr (Op == 0x1) { // EOR
    res = registers[rn] ^ op2;
    if constexpr (S)
      cpsr = setNZC(cpsr, res, carryOut);
    registers[rd] = res;
  } else if constexpr (Op == 0x2) { // SUB
    const uint32_t op1 = registers[rn];
    res = op1 - op2;
    if constexpr (S)
      cpsr = setNZCV_Sub(cpsr, op1, op2, res, op1 >= op2);
    registers[rd] = res;
  } else if constexpr (Op == 0x3) { // RSB
    const uint32_t op1 = registers[rn];
    res = op2 - op1;
    if constexpr (S)
      cpsr = setNZCV_Sub(cpsr, op2, op1, res, op2 >= op1);
    registers[rd] = res;
  } else if constexpr (Op == 0x4) { // ADD
    const uint32_t op1 = registers[rn];
    const uint64_t sum =
        static_cast<uint64_t>(op1) + static_cast<uint64_t>(op2);
    res = static_cast<uint32_t>(sum);
    if constexpr (S)
      cpsr = setNZCV_Add(cpsr, op1, op2, res, sum > 0xFFFFFFFFull);
    registers[rd] = res;
  } else if constexpr (Op == 0x5) { // ADC
    const uint32_t op1 = registers[rn];
    const uint64_t carry = (cpsr >> 29) & 1ull;
    const uint64_t fullRes =
        static_cast<uint64_t>(op1) + static_cast<uint64_t>(op2) + carry;
    res = static_cast<uint32_t>(fullRes);
    if constexpr (S)
      cpsr = setNZCV_Add(cpsr, op1, op2, res, fullRes > 0xFFFFFFFFull);
    registers[rd] = res;
  } else if constexpr (Op == 0x6) { // SBC（64 位防 0xFFFFFFFF 溢出）
    const uint32_t op1 = registers[rn];
    const uint64_t carry = (cpsr >> 29) & 1ull;
    const uint64_t sub = static_cast<uint64_t>(op2) + (carry ? 0ull : 1ull);
    res = static_cast<uint32_t>(static_cast<uint64_t>(op1) - sub);
    if constexpr (S)
      cpsr = setNZCV_Sub(cpsr, op1, op2, res, static_cast<uint64_t>(op1) >= sub);
    registers[rd] = res;
  } else if constexpr (Op == 0x7) { // RSC（64 位防 0xFFFFFFFF 溢出）
    const uint32_t op1 = registers[rn];
    const uint64_t carry = (cpsr >> 29) & 1ull;
    const uint64_t sub = static_cast<uint64_t>(op1) + (carry ? 0ull : 1ull);
    res = static_cast<uint32_t>(static_cast<uint64_t>(op2) - sub);
    if constexpr (S)
      cpsr = setNZCV_Sub(cpsr, op2, op1, res, static_cast<uint64_t>(op2) >= sub);
    registers[rd] = res;
  } else if constexpr (Op == 0x8) { // TST
    res = registers[rn] & op2;
    if constexpr (S)
      cpsr = setNZC(cpsr, res, carryOut);
    lastCycles_ = cycles;
    return;
  } else if constexpr (Op == 0x9) { // TEQ
    res = registers[rn] ^ op2;
    if constexpr (S)
      cpsr = setNZC(cpsr, res, carryOut);
    lastCycles_ = cycles;
    return;
  } else if constexpr (Op == 0xA) { // CMP
    const uint32_t op1 = registers[rn];
    res = op1 - op2;
    cpsr = setNZCV_Sub(cpsr, op1, op2, res, op1 >= op2);
    lastCycles_ = cycles;
    return;
  } else if constexpr (Op == 0xB) { // CMN
    const uint32_t op1 = registers[rn];
    const uint64_t sum =
        static_cast<uint64_t>(op1) + static_cast<uint64_t>(op2);
    res = static_cast<uint32_t>(sum);
    cpsr = setNZCV_Add(cpsr, op1, op2, res, sum > 0xFFFFFFFFull);
    lastCycles_ = cycles;
    return;
  } else if constexpr (Op == 0xC) { // ORR
    res = registers[rn] | op2;
    if constexpr (S)
      cpsr = setNZC(cpsr, res, carryOut);
    registers[rd] = res;
  } else if constexpr (Op == 0xD) { // MOV
    res = op2;
    if constexpr (S)
      cpsr = setNZC(cpsr, res, carryOut);
    registers[rd] = res;
  } else if constexpr (Op == 0xE) { // BIC
    res = registers[rn] & (~op2);
    if constexpr (S)
      cpsr = setNZC(cpsr, res, carryOut);
    registers[rd] = res;
  } else if constexpr (Op == 0xF) { // MVN
    res = ~op2;
    if constexpr (S)
      cpsr = setNZC(cpsr, res, carryOut);
    registers[rd] = res;
  }

  if (rd == 15) [[unlikely]] {
    cycles += 2;
    if constexpr (S) {
      const uint32_t oldCPSR = cpsr;
      const uint32_t saved_spsr = spsr;
      switchMode(saved_spsr & 0x1Fu);
      cpsr = saved_spsr;
      if ((oldCPSR & 0x80u) && !(cpsr & 0x80u)) {
        requestBatchExit();
      }
      if (cpsr & 0x20u)
        registers[15] &= ~1u;
      else
        registers[15] &= ~3u;
      reloadPipeline();
      onExceptionReturn();
    } else {
      if (cpsr & 0x20u)
        registers[15] &= ~1u;
      else
        registers[15] &= ~3u;
      reloadPipeline();
    }
  }
  lastCycles_ = cycles;
}

void CPU::opDataProcessing(uint32_t opcode) {
  const uint8_t op = (opcode >> 21) & 0xFu;
  const uint8_t rn = (opcode >> 16) & 0xFu;
  const uint8_t rd = (opcode >> 12) & 0xFu;

  bool carryOut = ((cpsr >> 29) & 1u) != 0;
  const bool I = ((opcode >> 25) & 1u) != 0;
  uint32_t op2 = 0;
  int cycles = 1;

  if (I) {
    const uint32_t imm8 = opcode & 0xFFu;
    const uint32_t rotate = ((opcode >> 8) & 0xFu) * 2u;
    if (rotate > 0) {
      carryOut = ((imm8 >> (rotate - 1)) & 1u) != 0;
      op2 = (imm8 >> rotate) | (imm8 << (32 - rotate));
    } else {
      op2 = imm8;
    }
  } else {
    const uint8_t shiftType = (opcode >> 5) & 0x3u;
    const bool immediateShift = !((opcode >> 4) & 1u);
    uint8_t shiftAmt = 0;

    if (immediateShift) {
      shiftAmt = (opcode >> 7) & 0x1Fu;
    } else {
      const uint8_t rs = (opcode >> 8) & 0xFu;
      shiftAmt = registers[rs] & 0xFFu;
      cycles = 2;
    }

    op2 = barrelShifter(registers[opcode & 0xFu], shiftType, shiftAmt, carryOut,
                        immediateShift);
  }

  const bool S = ((opcode >> 20) & 1u) != 0;
  uint32_t res = 0;

  switch (op) {
  case 0x0:
    res = registers[rn] & op2;
    break;
  case 0x1:
    res = registers[rn] ^ op2;
    break;
  case 0x2: {
    const uint32_t op1 = registers[rn];
    res = op1 - op2;
    if (S)
      cpsr = setNZCV_Sub(cpsr, op1, op2, res, op1 >= op2);
  } break;
  case 0x3: {
    const uint32_t op1 = registers[rn];
    res = op2 - op1;
    if (S)
      cpsr = setNZCV_Sub(cpsr, op2, op1, res, op2 >= op1);
  } break;
  case 0x4: {
    const uint32_t op1 = registers[rn];
    const uint64_t sum =
        static_cast<uint64_t>(op1) + static_cast<uint64_t>(op2);
    res = static_cast<uint32_t>(sum);
    if (S)
      cpsr = setNZCV_Add(cpsr, op1, op2, res, sum > 0xFFFFFFFFull);
  } break;
  case 0x5: {
    const uint32_t op1 = registers[rn];
    const uint64_t carry = (cpsr >> 29) & 1ull;
    const uint64_t fullRes =
        static_cast<uint64_t>(op1) + static_cast<uint64_t>(op2) + carry;
    res = static_cast<uint32_t>(fullRes);
    if (S)
      cpsr = setNZCV_Add(cpsr, op1, op2, res, fullRes > 0xFFFFFFFFull);
  } break;
  case 0x6: {
    const uint32_t op1 = registers[rn];
    const uint64_t carry = (cpsr >> 29) & 1ull;
    const uint64_t sub = static_cast<uint64_t>(op2) + (carry ? 0ull : 1ull);
    res = static_cast<uint32_t>(static_cast<uint64_t>(op1) - sub);
    if (S)
      cpsr = setNZCV_Sub(cpsr, op1, op2, res, static_cast<uint64_t>(op1) >= sub);
  } break;
  case 0x7: {
    const uint32_t op1 = registers[rn];
    const uint64_t carry = (cpsr >> 29) & 1ull;
    const uint64_t sub = static_cast<uint64_t>(op1) + (carry ? 0ull : 1ull);
    res = static_cast<uint32_t>(static_cast<uint64_t>(op2) - sub);
    if (S)
      cpsr = setNZCV_Sub(cpsr, op2, op1, res, static_cast<uint64_t>(op2) >= sub);
  } break;
  case 0x8:
    res = registers[rn] & op2;
    break;
  case 0x9:
    res = registers[rn] ^ op2;
    break;
  case 0xA: {
    const uint32_t op1 = registers[rn];
    res = op1 - op2;
    cpsr = setNZCV_Sub(cpsr, op1, op2, res, op1 >= op2);
    lastCycles_ = cycles;
    return;
  }
  case 0xB: {
    const uint32_t op1 = registers[rn];
    const uint64_t sum =
        static_cast<uint64_t>(op1) + static_cast<uint64_t>(op2);
    res = static_cast<uint32_t>(sum);
    cpsr = setNZCV_Add(cpsr, op1, op2, res, sum > 0xFFFFFFFFull);
    lastCycles_ = cycles;
    return;
  }
  case 0xC:
    res = registers[rn] | op2;
    break;
  case 0xD:
    res = op2;
    break;
  case 0xE:
    res = registers[rn] & (~op2);
    break;
  case 0xF:
    res = ~op2;
    break;
  }

  if (S && (op == 0x8 || op == 0x9 || op == 0x0 || op == 0x1 || op == 0xC ||
            op == 0xD || op == 0xE || op == 0xF)) {
    cpsr = setNZC(cpsr, res, carryOut);
  }

  if (op != 0x8 && op != 0x9) {
    registers[rd] = res;
  }

  if (rd == 15) {
    cycles += 2;
    if (S) {
      const uint32_t oldCPSR = cpsr;
      const uint32_t saved_spsr = spsr;
      switchMode(saved_spsr & 0x1Fu);
      cpsr = saved_spsr;
      if ((oldCPSR & 0x80u) && !(cpsr & 0x80u)) {
        requestBatchExit();
      }
      if (cpsr & 0x20u)
        registers[15] &= ~1u;
      else
        registers[15] &= ~3u;
      reloadPipeline();
      onExceptionReturn();
    } else {
      if (cpsr & 0x20u)
        registers[15] &= ~1u;
      else
        registers[15] &= ~3u;
      reloadPipeline();
    }
  }
  lastCycles_ = cycles;
}

template <bool I, bool P, bool U, bool B, bool W, bool L>
void CPU::opLoadStoreT(uint32_t opcode) {
  const uint8_t rn = (opcode >> 16) & 0xFu;
  const uint8_t rd = (opcode >> 12) & 0xFu;

  uint32_t offset = 0;
  if constexpr (!I) {
    offset = opcode & 0xFFFu;
  } else {
    const uint8_t rm = opcode & 0xFu;
    const uint8_t shiftType = (opcode >> 5) & 0x3u;
    const uint8_t shiftAmount = (opcode >> 7) & 0x1Fu;
    const uint32_t rmVal = registers[rm];

    switch (shiftType) {
    case 0:
      offset = rmVal << shiftAmount;
      break;
    case 1:
      offset = shiftAmount ? (rmVal >> shiftAmount) : 0u;
      break;
    case 2:
      if (shiftAmount)
        offset = static_cast<uint32_t>(static_cast<int32_t>(rmVal) >> shiftAmount);
      else
        offset = (rmVal & 0x80000000u) ? 0xFFFFFFFFu : 0u;
      break;
    case 3:
      if (shiftAmount)
        offset = (rmVal >> shiftAmount) | (rmVal << (32 - shiftAmount));
      else
        offset = (((cpsr >> 29) & 1u) << 31) | (rmVal >> 1);
      break;
    }
  }

  const uint32_t base = registers[rn];
  const uint32_t addr = P ? (U ? (base + offset) : (base - offset)) : base;

  if constexpr (L) {
    if constexpr (B) {
      registers[rd] = busRaw_->read8(addr);
    } else {
      registers[rd] =
          (rd == 15) ? busRaw_->read32(addr) : read32Rotated(addr);
    }
    if (rd == 15) [[unlikely]] {
      if (cpsr & 0x20u)
        registers[15] &= ~1u;
      else
        registers[15] &= ~3u;
      reloadPipeline();
      lastCycles_ = 5;
    } else {
      lastCycles_ = 3;
    }
  } else {
    const uint32_t val = registers[rd];
    if constexpr (B) {
      busRaw_->write8(addr, static_cast<uint8_t>(val & 0xFFu));
    } else {
      busRaw_->write32(addr, val);
    }
    lastCycles_ = 2;
  }

  if constexpr (!P) {
    if (!(L && rn == rd)) {
      registers[rn] = U ? (base + offset) : (base - offset);
    }
  } else if constexpr (W) {
    if (!(L && rn == rd)) {
      registers[rn] = addr;
    }
  }
}

void CPU::opLoadStore(uint32_t opcode) {
  const bool I = ((opcode >> 25) & 1u) != 0;
  const bool P = ((opcode >> 24) & 1u) != 0;
  const bool U = ((opcode >> 23) & 1u) != 0;
  const bool B = ((opcode >> 22) & 1u) != 0;
  const bool W = ((opcode >> 21) & 1u) != 0;
  const bool L = ((opcode >> 20) & 1u) != 0;

  const uint8_t rn = (opcode >> 16) & 0xFu;
  const uint8_t rd = (opcode >> 12) & 0xFu;

  uint32_t offset = 0;
  if (!I) {
    offset = opcode & 0xFFFu;
  } else {
    const uint8_t rm = opcode & 0xFu;
    const uint8_t shiftType = (opcode >> 5) & 0x3u;
    const uint8_t shiftAmount = (opcode >> 7) & 0x1Fu;
    const uint32_t rmVal = registers[rm];

    switch (shiftType) {
    case 0:
      offset = rmVal << shiftAmount;
      break;
    case 1:
      offset = shiftAmount ? (rmVal >> shiftAmount) : 0u;
      break;
    case 2:
      if (shiftAmount)
        offset = static_cast<uint32_t>(static_cast<int32_t>(rmVal) >> shiftAmount);
      else
        offset = (rmVal & 0x80000000u) ? 0xFFFFFFFFu : 0u;
      break;
    case 3:
      if (shiftAmount)
        offset = (rmVal >> shiftAmount) | (rmVal << (32 - shiftAmount));
      else
        offset = (((cpsr >> 29) & 1u) << 31) | (rmVal >> 1);
      break;
    }
  }

  const uint32_t base = registers[rn];
  const uint32_t addr = P ? (U ? (base + offset) : (base - offset)) : base;

  if (L) {
    if (B) {
      registers[rd] = busRaw_->read8(addr);
    } else {
      registers[rd] =
          (rd == 15) ? busRaw_->read32(addr) : read32Rotated(addr);
    }
    if (rd == 15) {
      if (cpsr & 0x20u)
        registers[15] &= ~1u;
      else
        registers[15] &= ~3u;
      reloadPipeline();
      lastCycles_ = 5;
    } else {
      lastCycles_ = 3;
    }
  } else {
    const uint32_t val = registers[rd];
    if (B) {
      busRaw_->write8(addr, static_cast<uint8_t>(val & 0xFFu));
    } else {
      busRaw_->write32(addr, val);
    }
    lastCycles_ = 2;
  }

  if (!P) {
    if (!(L && rn == rd)) {
      registers[rn] = U ? (base + offset) : (base - offset);
    }
  } else if (W) {
    if (!(L && rn == rd)) {
      registers[rn] = addr;
    }
  }
}

uint32_t CPU::getRegister(int reg) const { return registers[reg]; }

void CPU::setRegister(int reg, uint32_t value) {
  if (reg >= 0 && reg < 16) {
    registers[reg] = value;
    if (reg == 15) {
      reloadPipeline();
    }
  }
}

void CPU::setPC(uint32_t val) {
  registers[15] = val;
  reloadPipeline();
}

void CPU::setCPSR(uint32_t val) {
  const uint32_t oldMode = cpsr & 0x1Fu;
  const uint32_t newMode = val & 0x1Fu;
  cpsr = val;
  if (oldMode != newMode) {
    switchMode(newMode);
  }
}

int CPU::getBankIndex(uint32_t mode) const {
  switch (mode) {
  case 0x11:
    return 1; // FIQ
  case 0x12:
    return 2; // IRQ
  case 0x13:
    return 3; // SVC
  case 0x17:
    return 4; // Abort
  case 0x1B:
    return 5; // Undef
  case 0x10:
  case 0x1F:
  default:
    return 0; // User/System
  }
}

void CPU::switchMode(uint32_t newMode) {
  const uint32_t oldMode = cpsr & 0x1Fu;
  if (oldMode == newMode)
    return;

  const int oldIdx = getBankIndex(oldMode);
  const int newIdx = getBankIndex(newMode);

  banks[oldIdx].r13 = registers[13];
  banks[oldIdx].r14 = registers[14];
  banks[oldIdx].spsr = spsr;
  if (oldMode == 0x11u) {
    for (int i = 0; i < 5; i++)
      banks[oldIdx].r8_r12[i] = registers[8 + i];
  }

  cpsr = (cpsr & ~0x1Fu) | (newMode & 0x1Fu);

  registers[13] = banks[newIdx].r13;
  registers[14] = banks[newIdx].r14;
  spsr = banks[newIdx].spsr;
  if (newMode == 0x11u) {
    for (int i = 0; i < 5; i++)
      registers[8 + i] = banks[newIdx].r8_r12[i];
  } else if (oldMode == 0x11u) {
    for (int i = 0; i < 5; i++)
      registers[8 + i] = banks[0].r8_r12[i];
  }
}

void CPU::irq() {
  halted = false;
  const uint32_t oldCPSR = cpsr;
  const uint32_t oldPC = (cpsr & 0x20u) ? registers[15] : (registers[15] - 4);

  switchMode(0x12u);

  cpsr &= ~0x20u; // ARM mode
  cpsr |= 0x80u;  // Disable IRQ

  spsr = oldCPSR;
  registers[14] = oldPC;

  registers[15] = 0x18u;
  reloadPipeline();
}

uint32_t CPU::barrelShifter(uint32_t val, uint8_t shiftType,
                            uint8_t shiftAmount, bool &carryOut,
                            bool immediateShift) {
  switch (shiftType) {
  case 0: // LSL
    if (shiftAmount == 0) {
      // 无移位，C 不受影响
    } else if (shiftAmount < 32) {
      carryOut = ((val >> (32 - shiftAmount)) & 1u) != 0;
      val <<= shiftAmount;
    } else if (shiftAmount == 32) {
      carryOut = (val & 1u) != 0;
      val = 0;
    } else {
      carryOut = false;
      val = 0;
    }
    break;

  case 1: // LSR
    if (shiftAmount == 0) {
      if (immediateShift) {
        carryOut = ((val >> 31) & 1u) != 0;
        val = 0;
      }
    } else if (shiftAmount < 32) {
      carryOut = ((val >> (shiftAmount - 1)) & 1u) != 0;
      val >>= shiftAmount;
    } else if (shiftAmount == 32) {
      carryOut = ((val >> 31) & 1u) != 0;
      val = 0;
    } else {
      carryOut = false;
      val = 0;
    }
    break;

  case 2: // ASR
    if (shiftAmount == 0) {
      if (immediateShift) {
        carryOut = ((val >> 31) & 1u) != 0;
        val = static_cast<uint32_t>(static_cast<int32_t>(val) >> 31);
      }
    } else if (shiftAmount < 32) {
      carryOut = ((val >> (shiftAmount - 1)) & 1u) != 0;
      val = static_cast<uint32_t>(static_cast<int32_t>(val) >> shiftAmount);
    } else {
      carryOut = ((val >> 31) & 1u) != 0;
      val = static_cast<uint32_t>(static_cast<int32_t>(val) >> 31);
    }
    break;

  case 3: // ROR
    if (shiftAmount == 0) {
      if (immediateShift) {
        const bool oldC = ((cpsr >> 29) & 1u) != 0;
        carryOut = (val & 1u) != 0;
        val = (val >> 1) | ((oldC ? 1u : 0u) << 31);
      }
    } else {
      shiftAmount &= 31u;
      if (shiftAmount == 0) {
        carryOut = ((val >> 31) & 1u) != 0;
      } else {
        carryOut = ((val >> (shiftAmount - 1)) & 1u) != 0;
        val = (val >> shiftAmount) | (val << (32 - shiftAmount));
      }
    }
    break;
  }
  return val;
}

void CPU::opMultiply(uint32_t opcode) {
  const bool L = ((opcode >> 23) & 1u) != 0;
  const bool U = ((opcode >> 22) & 1u) != 0;
  const bool A = ((opcode >> 21) & 1u) != 0;
  const bool S = ((opcode >> 20) & 1u) != 0;

  const uint8_t rdHi = (opcode >> 16) & 0xFu;
  const uint8_t rdLo = (opcode >> 12) & 0xFu;
  const uint8_t rs = (opcode >> 8) & 0xFu;
  const uint8_t rm = opcode & 0xFu;

  if (!L) {
    const uint32_t rd = rdHi;
    const uint32_t rn = rdLo;
    uint32_t res = registers[rm] * registers[rs];
    if (A)
      res += registers[rn];
    registers[rd] = res;

    if (S) {
      cpsr = setNZ(cpsr, res);
    }
    lastCycles_ = A ? 3 : 2;
  } else {
    uint64_t res = 0;
    if (U) {
      res = static_cast<uint64_t>(
          static_cast<int64_t>(static_cast<int32_t>(registers[rm])) *
          static_cast<int64_t>(static_cast<int32_t>(registers[rs])));
      if (A) {
        const uint64_t accum =
            (static_cast<uint64_t>(registers[rdHi]) << 32) | registers[rdLo];
        res += accum;
      }
    } else {
      res = static_cast<uint64_t>(registers[rm]) *
            static_cast<uint64_t>(registers[rs]);
      if (A) {
        const uint64_t accum =
            (static_cast<uint64_t>(registers[rdHi]) << 32) | registers[rdLo];
        res += accum;
      }
    }

    registers[rdHi] = static_cast<uint32_t>(res >> 32);
    registers[rdLo] = static_cast<uint32_t>(res & 0xFFFFFFFFu);

    if (S) {
      cpsr = (cpsr & 0x3FFFFFFFu) | (((res >> 63) & 1ull) << 31) |
             ((res == 0ull) ? (1u << 30) : 0u);
    }
    lastCycles_ = A ? 4 : 3;
  }
}

void CPU::hleIntrWait(uint32_t discardOld, uint16_t waitMask) {
  if (waitMask == 0u) {
    intrWaitMask_ = 0u;
    halted = true;
    batchExitRequested_ = true;
    return;
  }

  uint16_t flags = busRaw_->read16(0x03007FF8u);
  if (discardOld != 0u) {
    flags &= static_cast<uint16_t>(~waitMask);
    busRaw_->write16(0x03007FF8u, flags);
  }

  if ((flags & waitMask) != 0u) {
    busRaw_->write16(0x03007FF8u, static_cast<uint16_t>(flags & ~waitMask));
    intrWaitMask_ = 0u;
    return;
  }

  // 严格记录等待的中断位掩码；在无关 IRQ 触发并返回后由 onExceptionReturn 继续挂起
  intrWaitMask_ = waitMask;
  halted = true;
  batchExitRequested_ = true;
}

void CPU::opSWI(uint32_t opcode) {
  const uint8_t swi = (cpsr & 0x20u)
                          ? static_cast<uint8_t>(opcode & 0xFFu)
                          : static_cast<uint8_t>((opcode >> 16) & 0xFFu);

  if (hasBIOS_) {
    const uint32_t oldCPSR = cpsr;
    const uint32_t oldPC =
        (cpsr & 0x20u) ? (registers[15] - 2) : (registers[15] - 4);

    switchMode(0x13u);

    spsr = oldCPSR;
    registers[14] = oldPC;
    cpsr &= ~0x20u;
    cpsr |= 0x80u;

    registers[15] = 0x08u;
    reloadPipeline();
    lastCycles_ = 3;
    return;
  }

  lastCycles_ = 3;
  switch (swi) {
  case 0x00: // SoftReset
    return;
  case 0x01: // RegisterRamReset
    return;
  case 0x02: // Halt
    intrWaitMask_ = 0u;
    halted = true;
    batchExitRequested_ = true;
    return;
  case 0x04: // IntrWait
    hleIntrWait(registers[0], static_cast<uint16_t>(registers[1] & 0xFFFFu));
    return;
  case 0x05: // VBlankIntrWait
    hleIntrWait(1u, 0x0001u);
    return;
  case 0x06: // Div
  {
    const int32_t num = static_cast<int32_t>(registers[0]);
    const int32_t den = static_cast<int32_t>(registers[1]);
    if (den != 0) {
      if (num == std::numeric_limits<int32_t>::min() && den == -1) {
        registers[0] = static_cast<uint32_t>(num);
        registers[1] = 0;
        registers[3] = static_cast<uint32_t>(num);
      } else {
        const int32_t q = num / den;
        registers[0] = static_cast<uint32_t>(q);
        registers[1] = static_cast<uint32_t>(num % den);
        registers[3] = static_cast<uint32_t>(std::abs(q));
      }
    }
    return;
  }
  case 0x07: // DivArm (R1 / R0)
  {
    const int32_t num = static_cast<int32_t>(registers[1]);
    const int32_t den = static_cast<int32_t>(registers[0]);
    if (den != 0) {
      if (num == std::numeric_limits<int32_t>::min() && den == -1) {
        registers[0] = static_cast<uint32_t>(num);
        registers[1] = 0;
        registers[3] = static_cast<uint32_t>(num);
      } else {
        const int32_t q = num / den;
        registers[0] = static_cast<uint32_t>(q);
        registers[1] = static_cast<uint32_t>(num % den);
        registers[3] = static_cast<uint32_t>(std::abs(q));
      }
    }
    return;
  }
  case 0x08: // Sqrt
    registers[0] = hleSqrt(registers[0]);
    return;
  case 0x0B: // CpuSet
    hleCpuSet(registers[0], registers[1], registers[2]);
    return;
  case 0x0C: // CpuFastSet
    hleCpuFastSet(registers[0], registers[1], registers[2]);
    return;
  case 0x0E: // BgAffineSet
    hleBgAffineSet(registers[0], registers[1], registers[2]);
    return;
  case 0x0F: // ObjAffineSet
    hleObjAffineSet(registers[0], registers[1], registers[2], registers[3]);
    return;
  case 0x10: // BitUnPack
    hleBitUnPack(registers[0], registers[1], registers[2]);
    return;
  case 0x11: // LZ77UnCompWram
    hleLZ77UnComp(registers[0], registers[1], false);
    return;
  case 0x12: // LZ77UnCompVram
    hleLZ77UnComp(registers[0], registers[1], true);
    return;
  case 0x14: // RLUnCompWram
    hleRLUnComp(registers[0], registers[1], false);
    return;
  case 0x15: // RLUnCompVram
    hleRLUnComp(registers[0], registers[1], true);
    return;
  }

  printf("Unhandled SWI %02X at %08X, ignoring...\n", swi, registers[15]);
}

void CPU::opMRS(uint32_t opcode) {
  if ((opcode & 0x0FBF0FFFu) != 0x010F0000u) {
    opDataProcessing(opcode);
    return;
  }

  const bool R = ((opcode >> 22) & 1u) != 0;
  const uint8_t rd = (opcode >> 12) & 0xFu;
  registers[rd] = R ? spsr : cpsr;
  lastCycles_ = 1;
}

void CPU::opMSR(uint32_t opcode) {
  const bool I = ((opcode >> 25) & 1u) != 0;
  if (I) {
    if ((opcode & 0x0FB0F000u) != 0x0320F000u) {
      opDataProcessing(opcode);
      return;
    }
  } else {
    if ((opcode & 0x0FB0FFF0u) != 0x0120F000u) {
      opDataProcessing(opcode);
      return;
    }
  }

  const bool R = ((opcode >> 22) & 1u) != 0;
  uint32_t op2 = 0;

  if (I) {
    const uint32_t imm8 = opcode & 0xFFu;
    const uint32_t rotate = ((opcode >> 8) & 0xFu) * 2u;
    if (rotate > 0) {
      op2 = (imm8 >> rotate) | (imm8 << (32 - rotate));
    } else {
      op2 = imm8;
    }
  } else {
    op2 = registers[opcode & 0xFu];
  }

  uint32_t mask = 0;
  if ((opcode >> 16) & 1u)
    mask |= 0x000000FFu;
  if ((opcode >> 17) & 1u)
    mask |= 0x0000FF00u;
  if ((opcode >> 18) & 1u)
    mask |= 0x00FF0000u;
  if ((opcode >> 19) & 1u)
    mask |= 0xFF000000u;

  if (R) {
    spsr = (spsr & ~mask) | (op2 & mask);
  } else {
    const uint32_t oldCPSR = cpsr;
    const uint32_t newVal = (cpsr & ~mask) | (op2 & mask);
    if (mask & 0x1Fu) {
      switchMode(newVal & 0x1Fu);
      cpsr = (cpsr & ~mask) | (op2 & mask);
    } else {
      cpsr = newVal;
    }
    if ((oldCPSR & 0x80u) && !(cpsr & 0x80u)) {
      requestBatchExit();
    }
  }
  lastCycles_ = 1;
}

void CPU::opBlockDataTransfer(uint32_t opcode) {
  const bool P = ((opcode >> 24) & 1u) != 0;
  const bool U = ((opcode >> 23) & 1u) != 0;
  const bool S = ((opcode >> 22) & 1u) != 0;
  const bool W = ((opcode >> 21) & 1u) != 0;
  const bool L = ((opcode >> 20) & 1u) != 0;
  const uint8_t rn = (opcode >> 16) & 0xFu;
  const uint32_t regList = opcode & 0xFFFFu;

  const int distinctRegs = __builtin_popcount(regList);
  uint32_t base = registers[rn];

  if (U) {
    if (P)
      base += 4; // IB
  } else {
    base -= static_cast<uint32_t>(distinctRegs * 4);
    if (!P)
      base += 4; // DA
  }

  uint32_t currentAddr = base;
  for (int i = 0; i < 16; i++) {
    if ((regList >> i) & 1u) {
      if (L) {
        registers[i] = busRaw_->read32(currentAddr);
      } else {
        busRaw_->write32(currentAddr, registers[i]);
      }
      currentAddr += 4;
    }
  }

  if (W && !(L && ((regList >> rn) & 1u))) {
    if (U) {
      registers[rn] += static_cast<uint32_t>(distinctRegs * 4);
    } else {
      registers[rn] -= static_cast<uint32_t>(distinctRegs * 4);
    }
  }

  bool restoredSpsr = false;
  if (S) {
    if (L && ((regList >> 15) & 1u)) {
      const uint32_t oldCPSR = cpsr;
      const uint32_t saved_spsr = spsr;
      switchMode(saved_spsr & 0x1Fu);
      cpsr = saved_spsr;
      restoredSpsr = true;
      if ((oldCPSR & 0x80u) && !(cpsr & 0x80u)) {
        requestBatchExit();
      }
    }
  }

  if (L && ((regList >> 15) & 1u)) {
    if (cpsr & 0x20u)
      registers[15] &= ~1u;
    else
      registers[15] &= ~3u;
    reloadPipeline();
    if (restoredSpsr) {
      onExceptionReturn();
    }
    lastCycles_ = 4 + distinctRegs;
  } else {
    lastCycles_ = 2 + distinctRegs;
  }
}

// HLE Implementations
uint32_t CPU::hleSqrt(uint32_t val) {
  uint32_t res = 0;
  uint32_t bit = 1u << 30;
  while (bit > val) {
    bit >>= 2;
  }
  while (bit != 0) {
    if (val >= res + bit) {
      val -= res + bit;
      res = (res >> 1) + bit;
    } else {
      res >>= 1;
    }
    bit >>= 2;
  }
  return res;
}

void CPU::hleCpuSet(uint32_t src, uint32_t dst, uint32_t control) {
  const uint32_t count = control & 0x1FFFFFu;
  const bool fixedSrc = ((control >> 24) & 1u) != 0;
  const bool is32 = ((control >> 26) & 1u) != 0;

  if (count == 0)
    return;

  if (is32) {
    if (!fixedSrc && ((src | dst) & 3u) == 0) {
      const uint32_t byteLen = count * 4u;
      bool dummyPal = false;
      bool hitsPalette = false;
      uint8_t *srcPtr = busRaw_->getDMAPointer(src, byteLen, false, dummyPal);
      uint8_t *dstPtr = busRaw_->getDMAPointer(dst, byteLen, true, hitsPalette);
      if (srcPtr && dstPtr &&
          (dstPtr + byteLen <= srcPtr || srcPtr + byteLen <= dstPtr)) {
        std::memcpy(dstPtr, srcPtr, byteLen);
        if (hitsPalette)
          busRaw_->markPaletteDirty();
        return;
      }
    }

    uint32_t val = busRaw_->read32(src);
    for (uint32_t i = 0; i < count; i++) {
      busRaw_->write32(dst, val);
      dst += 4;
      if (!fixedSrc) {
        src += 4;
        val = busRaw_->read32(src);
      }
    }
  } else {
    if (!fixedSrc && ((src | dst) & 1u) == 0) {
      const uint32_t byteLen = count * 2u;
      bool dummyPal = false;
      bool hitsPalette = false;
      uint8_t *srcPtr = busRaw_->getDMAPointer(src, byteLen, false, dummyPal);
      uint8_t *dstPtr = busRaw_->getDMAPointer(dst, byteLen, true, hitsPalette);
      if (srcPtr && dstPtr &&
          (dstPtr + byteLen <= srcPtr || srcPtr + byteLen <= dstPtr)) {
        std::memcpy(dstPtr, srcPtr, byteLen);
        if (hitsPalette)
          busRaw_->markPaletteDirty();
        return;
      }
    }

    uint16_t val = busRaw_->read16(src);
    for (uint32_t i = 0; i < count; i++) {
      busRaw_->write16(dst, val);
      dst += 2;
      if (!fixedSrc) {
        src += 2;
        val = busRaw_->read16(src);
      }
    }
  }
}

void CPU::hleCpuFastSet(uint32_t src, uint32_t dst, uint32_t control) {
  const uint32_t count = (control & 0x1FFFFFu) * 8u;
  const bool fixedSrc = ((control >> 24) & 1u) != 0;

  if (count == 0)
    return;

  if (!fixedSrc && ((src | dst) & 3u) == 0) {
    const uint32_t byteLen = count * 4u;
    bool dummyPal = false;
    bool hitsPalette = false;
    uint8_t *srcPtr = busRaw_->getDMAPointer(src, byteLen, false, dummyPal);
    uint8_t *dstPtr = busRaw_->getDMAPointer(dst, byteLen, true, hitsPalette);
    if (srcPtr && dstPtr &&
        (dstPtr + byteLen <= srcPtr || srcPtr + byteLen <= dstPtr)) {
      std::memcpy(dstPtr, srcPtr, byteLen);
      if (hitsPalette)
        busRaw_->markPaletteDirty();
      return;
    }
  }

  uint32_t val = busRaw_->read32(src);
  for (uint32_t i = 0; i < count; i++) {
    busRaw_->write32(dst, val);
    dst += 4;
    if (!fixedSrc) {
      src += 4;
      val = busRaw_->read32(src);
    }
  }
}

void CPU::hleBgAffineSet(uint32_t src, uint32_t dst, uint32_t count) {
  for (uint32_t i = 0; i < count; ++i) {
    const int32_t ox = readS32LE(busRaw_, src + 0x00);
    const int32_t oy = readS32LE(busRaw_, src + 0x04);
    const int16_t cx = readS16LE(busRaw_, src + 0x08);
    const int16_t cy = readS16LE(busRaw_, src + 0x0A);
    const int16_t sx = readS16LE(busRaw_, src + 0x0C);
    const int16_t sy = readS16LE(busRaw_, src + 0x0E);
    const uint16_t theta = busRaw_->read16(src + 0x10);
    src += 0x14;

    const double rad =
        (static_cast<double>(theta) * (2.0 * M_PI)) / 65536.0;
    const double sVal = std::sin(rad);
    const double cVal = std::cos(rad);
    const double sxD = static_cast<double>(sx) / 256.0;
    const double syD = static_cast<double>(sy) / 256.0;

    const int16_t pa = static_cast<int16_t>(std::llround(cVal * sxD * 256.0));
    const int16_t pb = static_cast<int16_t>(std::llround(-sVal * sxD * 256.0));
    const int16_t pc = static_cast<int16_t>(std::llround(sVal * syD * 256.0));
    const int16_t pd = static_cast<int16_t>(std::llround(cVal * syD * 256.0));

    const int32_t dx = ox - (pa * cx + pb * cy);
    const int32_t dy = oy - (pc * cx + pd * cy);

    busRaw_->write16(dst + 0x00, static_cast<uint16_t>(pa));
    busRaw_->write16(dst + 0x02, static_cast<uint16_t>(pb));
    busRaw_->write16(dst + 0x04, static_cast<uint16_t>(pc));
    busRaw_->write16(dst + 0x06, static_cast<uint16_t>(pd));
    busRaw_->write32(dst + 0x08, static_cast<uint32_t>(dx));
    busRaw_->write32(dst + 0x0C, static_cast<uint32_t>(dy));
    dst += 0x10;
  }
}

void CPU::hleObjAffineSet(uint32_t src, uint32_t dst, uint32_t count,
                          uint32_t stride) {
  for (uint32_t i = 0; i < count; ++i) {
    const int16_t sx = readS16LE(busRaw_, src + 0x00);
    const int16_t sy = readS16LE(busRaw_, src + 0x02);
    const uint16_t theta = busRaw_->read16(src + 0x04);
    src += 0x08;

    const double rad =
        (static_cast<double>(theta) * (2.0 * M_PI)) / 65536.0;
    const double sVal = std::sin(rad);
    const double cVal = std::cos(rad);
    const double sxD = static_cast<double>(sx) / 256.0;
    const double syD = static_cast<double>(sy) / 256.0;

    const int16_t pa = static_cast<int16_t>(std::llround(cVal * sxD * 256.0));
    const int16_t pb = static_cast<int16_t>(std::llround(-sVal * sxD * 256.0));
    const int16_t pc = static_cast<int16_t>(std::llround(sVal * syD * 256.0));
    const int16_t pd = static_cast<int16_t>(std::llround(cVal * syD * 256.0));

    busRaw_->write16(dst + 0 * stride, static_cast<uint16_t>(pa));
    busRaw_->write16(dst + 1 * stride, static_cast<uint16_t>(pb));
    busRaw_->write16(dst + 2 * stride, static_cast<uint16_t>(pc));
    busRaw_->write16(dst + 3 * stride, static_cast<uint16_t>(pd));
    dst += 4 * stride;
  }
}

void CPU::hleBitUnPack(uint32_t src, uint32_t dst, uint32_t infoAddr) {
  const uint16_t srcLen = busRaw_->read16(infoAddr + 0);
  const uint8_t srcWidth = busRaw_->read8(infoAddr + 2);
  const uint8_t dstWidth = busRaw_->read8(infoAddr + 3);
  const uint32_t dataOffset = busRaw_->read32(infoAddr + 4);
  const bool zeroFlag = (dataOffset & 0x80000000u) != 0u;
  const uint32_t offsetVal = dataOffset & 0x7FFFFFFFu;

  if (srcWidth == 0 || dstWidth == 0)
    return;

  const uint32_t srcMask = (1u << srcWidth) - 1u;
  uint32_t outWord = 0;
  uint32_t outBits = 0;

  for (uint16_t i = 0; i < srcLen; ++i) {
    const uint8_t byte = busRaw_->read8(src + i);
    for (int b = 0; b < 8; b += srcWidth) {
      uint32_t unit = (byte >> b) & srcMask;
      if (unit != 0u || zeroFlag) {
        unit += offsetVal;
      }
      outWord |= (unit << outBits);
      outBits += dstWidth;
      if (outBits >= 32u) {
        busRaw_->write32(dst, outWord);
        dst += 4;
        outWord = 0;
        outBits = 0;
      }
    }
  }
}

void CPU::hleLZ77UnComp(uint32_t src, uint32_t dst, bool isVram) {
  const uint32_t header = busRaw_->read32(src);
  src += 4;

  const uint32_t decompressedSize = header >> 8;
  uint32_t written = 0;

  uint8_t halfPair = 0;
  auto emitByte = [&](uint8_t b) {
    if (isVram) {
      if ((written & 1u) == 0u) {
        halfPair = b;
      } else {
        const uint16_t hw =
            static_cast<uint16_t>(halfPair) | (static_cast<uint16_t>(b) << 8);
        busRaw_->write16(dst + (written - 1u), hw);
      }
    } else {
      busRaw_->write8(dst + written, b);
    }
    ++written;
  };

  auto readBack = [&](int disp) -> uint8_t {
    return busRaw_->read8(dst + written - static_cast<uint32_t>(disp));
  };

  // VRAM 半字写入模式下维护近期滑窗，防止奇数未刷盘字节回读失效
  std::vector<uint8_t> vramWindow;
  if (isVram) {
    vramWindow.reserve(decompressedSize);
  }

  while (written < decompressedSize) {
    const uint8_t flags = busRaw_->read8(src++);

    for (int i = 0; i < 8; i++) {
      if (written >= decompressedSize)
        break;

      if (((flags >> (7 - i)) & 1) == 0) {
        const uint8_t byte = busRaw_->read8(src++);
        if (isVram) {
          vramWindow.push_back(byte);
        }
        emitByte(byte);
      } else {
        const uint8_t byte1 = busRaw_->read8(src++);
        const uint8_t byte2 = busRaw_->read8(src++);

        const int disp = (((byte1 & 0xF) << 8) | byte2) + 1;
        const int len = (byte1 >> 4) + 3;

        for (int j = 0; j < len; j++) {
          if (written >= decompressedSize)
            break;
          uint8_t val = 0;
          if (isVram) {
            val = (written >= static_cast<uint32_t>(disp))
                      ? vramWindow[written - static_cast<uint32_t>(disp)]
                      : 0u;
            vramWindow.push_back(val);
          } else {
            val = readBack(disp);
          }
          emitByte(val);
        }
      }
    }
  }
}

void CPU::hleRLUnComp(uint32_t src, uint32_t dst, bool isVram) {
  const uint32_t header = busRaw_->read32(src);
  src += 4;
  const uint32_t decompressedSize = header >> 8;
  uint32_t written = 0;
  uint8_t halfPair = 0;

  auto emitByte = [&](uint8_t b) {
    if (isVram) {
      if ((written & 1u) == 0u) {
        halfPair = b;
      } else {
        const uint16_t hw =
            static_cast<uint16_t>(halfPair) | (static_cast<uint16_t>(b) << 8);
        busRaw_->write16(dst + (written - 1u), hw);
      }
    } else {
      busRaw_->write8(dst + written, b);
    }
    ++written;
  };

  while (written < decompressedSize) {
    const uint8_t flag = busRaw_->read8(src++);
    if ((flag & 0x80u) == 0u) {
      const uint32_t len = (flag & 0x7Fu) + 1u;
      for (uint32_t i = 0; i < len && written < decompressedSize; ++i) {
        emitByte(busRaw_->read8(src++));
      }
    } else {
      const uint32_t len = (flag & 0x7Fu) + 3u;
      const uint8_t val = busRaw_->read8(src++);
      for (uint32_t i = 0; i < len && written < decompressedSize; ++i) {
        emitByte(val);
      }
    }
  }
}

void CPU::serialize(StateWriter &w) const {
  w.writePod(registers);
  w.writePod(cpsr);
  w.writePod(spsr);
  for (int i = 0; i < 6; ++i) {
    w.writePod(banks[i].r8_r12);
    w.writePod(banks[i].r13);
    w.writePod(banks[i].r14);
    w.writePod(banks[i].spsr);
  }
  w.writePod(pipeline);
  w.writeBool(pipelineFlushed);
  w.writeBool(halted);
  w.writePod(lastCycles_);
  w.writePod(intrWaitMask_);
}

bool CPU::deserialize(StateReader &r, uint32_t version) {
  if (!r.readPod(registers) || !r.readPod(cpsr) || !r.readPod(spsr))
    return false;
  for (int i = 0; i < 6; ++i) {
    if (!r.readPod(banks[i].r8_r12) || !r.readPod(banks[i].r13) ||
        !r.readPod(banks[i].r14) || !r.readPod(banks[i].spsr))
      return false;
  }
  if (!r.readPod(pipeline) || !r.readBool(pipelineFlushed) ||
      !r.readBool(halted) || !r.readPod(lastCycles_)) {
    return false;
  }
  if (version >= 2) {
    if (!r.readPod(intrWaitMask_))
      return false;
  } else {
    intrWaitMask_ = 0;
  }
  // 读档后失效取指页缓存，防止跨页取指错误
  invalidateCodeCache();
  batchCyclesAccum_ = 0;
  batchExitRequested_ = false;
  return r.ok();
}

} // namespace Core
