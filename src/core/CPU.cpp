#include "CPU.h"
#include "Debugger.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Core {

CPU::CPU(std::shared_ptr<Bus> bus) : bus(bus) {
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
  lastCycles_ = 0;
  batchCyclesAccum_ = 0;
  batchExitRequested_ = false;
  codePagePtr_ = nullptr;
  codePageTag_ = 0xFFFFFFFFu;
  codePageMask_ = 0;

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
  uint32_t index = ((opcode >> 16) & 0xFF0u) | ((opcode >> 4) & 0x00Fu);
  armTable[index](this, opcode);
}

inline void CPU::executeThumb(uint16_t opcode) {
  thumbTable[opcode >> 8](this, opcode);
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

  uint32_t opcode = pipeline[0];
  pipelineFlushed = false;
  lastCycles_ = 1;

  if (cpsr & 0x20u) {
    executeThumb(static_cast<uint16_t>(opcode));
  } else {
    uint32_t cond = opcode >> 28;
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

int CPU::runCycles(int budget) {
  int ran = 0;
  batchExitRequested_ = false;
  batchCyclesAccum_ = 0;

  while (ran < budget && !halted && !batchExitRequested_) {
    uint32_t opcode = pipeline[0];
    pipelineFlushed = false;
    lastCycles_ = 1;

    if (cpsr & 0x20u) {
      executeThumb(static_cast<uint16_t>(opcode));
    } else {
      uint32_t cond = opcode >> 28;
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

    ran += lastCycles_;
    batchCyclesAccum_ += lastCycles_;
  }

  return ran;
}

void CPU::reloadPipeline() {
  uint32_t target = registers[15];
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
  // === 1. 完整 ARM 12-bit 指令查找表: [27:20] | [7:4] ===
  constexpr ArmHandlerFn fnDataProc = [](CPU *c, uint32_t op) {
    c->opDataProcessing(op);
  };
  constexpr ArmHandlerFn fnLoadStore = [](CPU *c, uint32_t op) {
    c->opLoadStore(op);
  };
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
    uint32_t hi8 = i >> 4;
    uint32_t lo4 = i & 0xFu;

    // 默认按主指令族分类
    if ((hi8 >> 6) == 0x0u) {
      armTable[i] = fnDataProc;
    } else if ((hi8 >> 6) == 0x1u) {
      armTable[i] = fnLoadStore;
    } else if ((hi8 >> 5) == 0x4u) {
      armTable[i] = fnBlockTransfer;
    } else if ((hi8 >> 5) == 0x5u) {
      armTable[i] = fnBranch;
    } else if ((hi8 >> 4) == 0xFu) {
      armTable[i] = fnSWI;
    } else {
      armTable[i] = fnUnknownARM;
    }

    // 特殊子编码覆写（在 bits[27:25] == 000 空间内）
    if ((hi8 >> 5) == 0x0u) {
      // Halfword / Signed Transfer: bits[7,4] == 1, [6:5] != 00
      if ((lo4 & 0x9u) == 0x9u && lo4 != 0x9u) {
        armTable[i] = fnHalfword;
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

  // === 2. Thumb 指令查找表 (bits [15:8]) ===
  constexpr ThumbHandlerFn fnThumbUnknown = [](CPU *c, uint16_t op) {
    c->thumbUnknown(op);
  };
  constexpr ThumbHandlerFn fnThumbNOP = [](CPU *, uint16_t) {};

  for (int i = 0; i < 256; i++) {
    uint8_t hi = static_cast<uint8_t>(i);
    if (hi == 0xDF) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbSWI(op); };
    } else if ((hi >> 4) == 0xF) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat19(op); };
    } else if ((hi >> 4) == 0xD) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat16(op); };
    } else if ((hi >> 3) == 0x1C || (hi >> 3) == 0x1D) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat18(op); };
    } else if ((hi >> 4) == 0xC) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat15(op); };
    } else if ((hi >> 4) == 0x9) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat11(op); };
    } else if ((hi >> 4) == 0xA) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat12(op); };
    } else if ((hi >> 4) == 0x8) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat10(op); };
    } else if (hi == 0xB0) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat13(op); };
    } else if (hi == 0xB4 || hi == 0xB5 || hi == 0xBC || hi == 0xBD) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat14(op); };
    } else if (hi == 0xBE) {
      thumbTable[i] = fnThumbNOP;
    } else if ((hi >> 3) == 0x09) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat6(op); };
    } else if ((hi >> 2) == 0x11) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat5(op); };
    } else if ((hi >> 2) == 0x10) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat4(op); };
    } else if ((hi >> 4) == 0x5) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat78(op); };
    } else if ((hi >> 5) == 0x3) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat9(op); };
    } else if ((hi >> 5) == 0x1) {
      thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat3(op); };
    } else if ((hi >> 5) == 0x0) {
      if ((hi >> 3) == 0x03) {
        thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat2(op); };
      } else {
        thumbTable[i] = [](CPU *c, uint16_t op) { c->thumbFormat1(op); };
      }
    } else {
      thumbTable[i] = fnThumbUnknown;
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

  uint8_t rn = opcode & 0xFu;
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
}

void CPU::opHalfwordTransfer(uint32_t opcode) {
  bool P = (opcode >> 24) & 1u;
  bool U = (opcode >> 23) & 1u;
  bool I = (opcode >> 22) & 1u;
  bool W = (opcode >> 21) & 1u;
  bool L = (opcode >> 20) & 1u;
  uint8_t rn = (opcode >> 16) & 0xFu;
  uint8_t rd = (opcode >> 12) & 0xFu;
  uint8_t SH = (opcode >> 5) & 0x3u;

  uint32_t offset;
  if (I) {
    offset = ((opcode >> 4) & 0xF0u) | (opcode & 0xFu);
  } else {
    offset = registers[opcode & 0xFu];
  }

  uint32_t base = registers[rn];
  uint32_t addr = P ? (U ? base + offset : base - offset) : base;

  switch (SH) {
  case 1: // Unsigned halfword
    if (L) {
      registers[rd] = bus->read16(addr);
    } else {
      bus->write16(addr, static_cast<uint16_t>(registers[rd] & 0xFFFFu));
    }
    break;
  case 2: // Signed byte
    if (L) {
      int8_t val = static_cast<int8_t>(bus->read8(addr));
      registers[rd] = static_cast<uint32_t>(static_cast<int32_t>(val));
    }
    break;
  case 3: // Signed halfword
    if (L) {
      int16_t val = static_cast<int16_t>(bus->read16(addr));
      registers[rd] = static_cast<uint32_t>(static_cast<int32_t>(val));
    }
    break;
  default:
    break;
  }

  if (!P)
    addr = U ? base + offset : base - offset;
  if (W || !P)
    registers[rn] = addr;
}

void CPU::thumbSWI(uint16_t opcode) {
  opSWI(opcode);
  lastCycles_ = 3;
}

void CPU::thumbFormat1(uint16_t opcode) {
  uint8_t shiftOp = (opcode >> 11) & 0x3;
  uint8_t shiftAmount = (opcode >> 6) & 0x1F;
  uint8_t rs = (opcode >> 3) & 0x7;
  uint8_t rd = opcode & 0x7;
  uint32_t val = registers[rs];
  bool carry = (cpsr >> 29) & 1;
  uint32_t result;

  switch (shiftOp) {
  case 0: // LSL
    if (shiftAmount == 0) {
      result = val;
    } else {
      carry = (val >> (32 - shiftAmount)) & 1;
      result = val << shiftAmount;
    }
    break;
  case 1: // LSR
    if (shiftAmount == 0) {
      carry = (val >> 31) & 1;
      result = 0;
    } else {
      carry = (val >> (shiftAmount - 1)) & 1;
      result = val >> shiftAmount;
    }
    break;
  case 2: // ASR
    if (shiftAmount == 0) {
      carry = (val >> 31) & 1;
      result = (val & 0x80000000u) ? 0xFFFFFFFFu : 0;
    } else {
      carry = (val >> (shiftAmount - 1)) & 1;
      result = static_cast<uint32_t>(static_cast<int32_t>(val) >> shiftAmount);
    }
    break;
  default:
    result = val;
    break;
  }

  registers[rd] = result;
  cpsr &= ~0xF0000000u;
  if (result == 0)
    cpsr |= (1u << 30);
  if (result & 0x80000000u)
    cpsr |= (1u << 31);
  if (carry)
    cpsr |= (1u << 29);
  lastCycles_ = 2;
}

void CPU::thumbFormat2(uint16_t opcode) {
  bool I = (opcode >> 10) & 1;
  bool sub = (opcode >> 9) & 1;
  uint8_t rs = (opcode >> 3) & 0x7;
  uint8_t rd = opcode & 0x7;
  uint32_t valS = registers[rs];
  uint32_t valN = I ? ((opcode >> 6) & 0x7) : registers[(opcode >> 6) & 0x7];
  uint32_t result;

  if (sub) {
    result = valS - valN;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    if (valS >= valN)
      cpsr |= (1u << 29);
    if (((valS ^ valN) & (valS ^ result)) & 0x80000000u)
      cpsr |= (1u << 28);
  } else {
    result = valS + valN;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    if (static_cast<uint64_t>(valS) + valN > 0xFFFFFFFFull)
      cpsr |= (1u << 29);
    if (~(valS ^ valN) & (valS ^ result) & 0x80000000u)
      cpsr |= (1u << 28);
  }
  registers[rd] = result;
  lastCycles_ = 1;
}

void CPU::thumbFormat3(uint16_t opcode) {
  uint8_t op = (opcode >> 11) & 0x3;
  uint8_t rd = (opcode >> 8) & 0x7;
  uint32_t imm = opcode & 0xFF;
  uint32_t val = registers[rd];
  uint32_t result;

  switch (op) {
  case 0: // MOV
    result = imm;
    registers[rd] = result;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    break;
  case 1: // CMP
    result = val - imm;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    if (val >= imm)
      cpsr |= (1u << 29);
    if (((val ^ imm) & (val ^ result)) & 0x80000000u)
      cpsr |= (1u << 28);
    break;
  case 2: // ADD
    result = val + imm;
    registers[rd] = result;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    if (static_cast<uint64_t>(val) + imm > 0xFFFFFFFFull)
      cpsr |= (1u << 29);
    if (~(val ^ imm) & (val ^ result) & 0x80000000u)
      cpsr |= (1u << 28);
    break;
  case 3: // SUB
    result = val - imm;
    registers[rd] = result;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    if (val >= imm)
      cpsr |= (1u << 29);
    if (((val ^ imm) & (val ^ result)) & 0x80000000u)
      cpsr |= (1u << 28);
    break;
  }
  lastCycles_ = 1;
}

void CPU::thumbFormat4(uint16_t opcode) {
  uint8_t op = (opcode >> 6) & 0xF;
  uint8_t rs = (opcode >> 3) & 0x7;
  uint8_t rd = opcode & 0x7;

  uint32_t valD = registers[rd];
  uint32_t valS = registers[rs];
  uint32_t result;
  bool carry = (cpsr >> 29) & 1;
  int cycles = 1;

  switch (op) {
  case 0x0: // AND
    result = valD & valS;
    registers[rd] = result;
    break;
  case 0x1: // EOR
    result = valD ^ valS;
    registers[rd] = result;
    break;
  case 0x2: // LSL
    cycles++;
    {
      uint8_t shift = valS & 0xFF;
      if (shift == 0) {
        result = valD;
      } else if (shift < 32) {
        carry = (valD >> (32 - shift)) & 1;
        result = valD << shift;
      } else if (shift == 32) {
        carry = valD & 1;
        result = 0;
      } else {
        carry = 0;
        result = 0;
      }
      registers[rd] = result;
    }
    break;
  case 0x3: // LSR
    cycles++;
    {
      uint8_t shift = valS & 0xFF;
      if (shift == 0) {
        result = valD;
      } else if (shift < 32) {
        carry = (valD >> (shift - 1)) & 1;
        result = valD >> shift;
      } else if (shift == 32) {
        carry = (valD >> 31) & 1;
        result = 0;
      } else {
        carry = 0;
        result = 0;
      }
      registers[rd] = result;
    }
    break;
  case 0x4: // ASR
    cycles++;
    {
      uint8_t shift = valS & 0xFF;
      if (shift == 0) {
        result = valD;
      } else if (shift < 32) {
        carry = (valD >> (shift - 1)) & 1;
        result = static_cast<uint32_t>(static_cast<int32_t>(valD) >> shift);
      } else {
        carry = (valD >> 31) & 1;
        result = (valD & 0x80000000u) ? 0xFFFFFFFFu : 0;
      }
      registers[rd] = result;
    }
    break;
  case 0x5: // ADC
  {
    bool oldC = (cpsr >> 29) & 1;
    uint64_t full = static_cast<uint64_t>(valD) + static_cast<uint64_t>(valS) +
                    (oldC ? 1ull : 0ull);
    result = static_cast<uint32_t>(full);
    carry = full > 0xFFFFFFFFull;
    registers[rd] = result;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    if (carry)
      cpsr |= (1u << 29);
    if (~(valD ^ valS) & (valD ^ result) & 0x80000000u)
      cpsr |= (1u << 28);
    lastCycles_ = 1;
    return;
  }
  case 0x6: // SBC
  {
    bool oldC = (cpsr >> 29) & 1;
    uint32_t sub = valS + (oldC ? 0u : 1u);
    result = valD - sub;
    registers[rd] = result;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    if (static_cast<uint64_t>(valD) >= static_cast<uint64_t>(sub))
      cpsr |= (1u << 29);
    if (((valD ^ valS) & (valD ^ result)) & 0x80000000u)
      cpsr |= (1u << 28);
    lastCycles_ = 1;
    return;
  }
  case 0x7: // ROR
    cycles++;
    {
      uint8_t shift = valS & 0xFF;
      if (shift == 0) {
        result = valD;
      } else {
        uint8_t rot = shift & 31;
        if (rot == 0) {
          carry = (valD >> 31) & 1;
          result = valD;
        } else {
          carry = (valD >> (rot - 1)) & 1;
          result = (valD >> rot) | (valD << (32 - rot));
        }
      }
      registers[rd] = result;
    }
    break;
  case 0x8: // TST
    result = valD & valS;
    break;
  case 0x9: // NEG
    result = 0 - valS;
    registers[rd] = result;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    if (valS == 0)
      cpsr |= (1u << 29);
    if ((valS & result) & 0x80000000u)
      cpsr |= (1u << 28);
    lastCycles_ = 1;
    return;
  case 0xA: // CMP
    result = valD - valS;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    if (valD >= valS)
      cpsr |= (1u << 29);
    if (((valD ^ valS) & (valD ^ result)) & 0x80000000u)
      cpsr |= (1u << 28);
    lastCycles_ = 1;
    return;
  case 0xB: // CMN
    result = valD + valS;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    if (static_cast<uint64_t>(valD) + valS > 0xFFFFFFFFull)
      cpsr |= (1u << 29);
    if (~(valD ^ valS) & (valD ^ result) & 0x80000000u)
      cpsr |= (1u << 28);
    lastCycles_ = 1;
    return;
  case 0xC: // ORR
    result = valD | valS;
    registers[rd] = result;
    break;
  case 0xD: // MUL
    cycles += 1;
    result = valD * valS;
    registers[rd] = result;
    cpsr &= ~0xF0000000u;
    if (result == 0)
      cpsr |= (1u << 30);
    if (result & 0x80000000u)
      cpsr |= (1u << 31);
    lastCycles_ = cycles;
    return;
  case 0xE: // BIC
    result = valD & (~valS);
    registers[rd] = result;
    break;
  case 0xF: // MVN
    result = ~valS;
    registers[rd] = result;
    break;
  default:
    result = 0;
    break;
  }

  cpsr &= ~0xF0000000u;
  if (result == 0)
    cpsr |= (1u << 30);
  if (result & 0x80000000u)
    cpsr |= (1u << 31);
  if (carry)
    cpsr |= (1u << 29);
  lastCycles_ = cycles;
}

void CPU::thumbFormat5(uint16_t opcode) {
  uint8_t op = (opcode >> 8) & 0x3;
  bool H1 = (opcode >> 7) & 1;
  bool H2 = (opcode >> 6) & 1;
  uint8_t rd = (opcode & 0x7) | (H1 << 3);
  uint8_t rs = ((opcode >> 3) & 0x7) | (H2 << 3);

  lastCycles_ = 1;
  switch (op) {
  case 0: // ADD
    registers[rd] += registers[rs];
    if (rd == 15) {
      registers[15] &= ~1u;
      reloadPipeline();
      lastCycles_ = 3;
    }
    break;
  case 1: // CMP
  {
    uint32_t val1 = registers[rd];
    uint32_t val2 = registers[rs];
    uint32_t res = val1 - val2;
    uint32_t N = (res >> 31) & 1u;
    uint32_t Z = (res == 0) ? 1u : 0u;
    uint32_t C = (val1 >= val2) ? 1u : 0u;
    uint32_t V = (((val1 ^ val2) & (val1 ^ res)) >> 31) & 1u;
    cpsr = (cpsr & 0x0FFFFFFFu) | (N << 31) | (Z << 30) | (C << 29) | (V << 28);
  } break;
  case 2: // MOV
    registers[rd] = registers[rs];
    if (rd == 15) {
      registers[15] &= ~1u;
      reloadPipeline();
      lastCycles_ = 3;
    }
    break;
  case 3: // BX
  {
    uint32_t target = registers[rs];
    if (target & 1u) {
      target &= ~1u;
      cpsr |= 0x20u;
      registers[15] = target;
    } else {
      target &= ~3u;
      cpsr &= ~0x20u;
      registers[15] = target;
    }
    reloadPipeline();
    lastCycles_ = 3;
  } break;
  }
}

void CPU::thumbFormat6(uint16_t opcode) {
  uint8_t rd = (opcode >> 8) & 0x7;
  uint32_t word8 = opcode & 0xFF;
  uint32_t pc = registers[15] & ~2u;
  uint32_t addr = pc + (word8 << 2);

  registers[rd] = bus->read32(addr);
  lastCycles_ = 3;
}

void CPU::thumbFormat78(uint16_t opcode) {
  uint8_t op = (opcode >> 9) & 0x7;
  uint8_t ro = (opcode >> 6) & 0x7;
  uint8_t rb = (opcode >> 3) & 0x7;
  uint8_t rd = opcode & 0x7;
  uint32_t addr = registers[rb] + registers[ro];

  lastCycles_ = 3;
  switch (op) {
  case 0:
    bus->write32(addr, registers[rd]);
    break;
  case 1:
    bus->write16(addr, registers[rd] & 0xFFFFu);
    break;
  case 2:
    bus->write8(addr, registers[rd] & 0xFFu);
    break;
  case 3:
    registers[rd] = static_cast<uint32_t>(static_cast<int32_t>(
        static_cast<int8_t>(bus->read8(addr))));
    break;
  case 4:
    registers[rd] = bus->read32(addr);
    break;
  case 5:
    registers[rd] = bus->read16(addr);
    break;
  case 6:
    registers[rd] = bus->read8(addr);
    break;
  case 7:
    registers[rd] = static_cast<uint32_t>(static_cast<int32_t>(
        static_cast<int16_t>(bus->read16(addr))));
    break;
  }
}

void CPU::thumbFormat9(uint16_t opcode) {
  bool B = (opcode >> 12) & 1;
  bool L = (opcode >> 11) & 1;
  uint8_t imm5 = (opcode >> 6) & 0x1F;
  uint8_t rb = (opcode >> 3) & 0x7;
  uint8_t rd = opcode & 0x7;

  uint32_t offset = imm5;
  if (!B)
    offset <<= 2;
  uint32_t addr = registers[rb] + offset;

  lastCycles_ = 3;
  if (L) {
    if (B)
      registers[rd] = bus->read8(addr);
    else
      registers[rd] = bus->read32(addr);
  } else {
    if (B)
      bus->write8(addr, registers[rd] & 0xFFu);
    else
      bus->write32(addr, registers[rd]);
  }
}

void CPU::thumbFormat10(uint16_t opcode) {
  bool L = (opcode >> 11) & 1;
  uint8_t imm5 = (opcode >> 6) & 0x1F;
  uint8_t rb = (opcode >> 3) & 0x7;
  uint8_t rd = opcode & 0x7;

  uint32_t addr = registers[rb] + (static_cast<uint32_t>(imm5) << 1);

  lastCycles_ = 3;
  if (L)
    registers[rd] = bus->read16(addr);
  else
    bus->write16(addr, registers[rd] & 0xFFFFu);
}

void CPU::thumbFormat11(uint16_t opcode) {
  bool L = (opcode >> 11) & 1;
  uint8_t rd = (opcode >> 8) & 0x7;
  uint32_t imm8 = opcode & 0xFF;
  uint32_t addr = registers[13] + (imm8 << 2);

  lastCycles_ = 3;
  if (L)
    registers[rd] = bus->read32(addr);
  else
    bus->write32(addr, registers[rd]);
}

void CPU::thumbFormat12(uint16_t opcode) {
  bool SP = (opcode >> 11) & 1;
  uint8_t rd = (opcode >> 8) & 0x7;
  uint32_t imm8 = opcode & 0xFF;
  uint32_t src = SP ? registers[13] : (registers[15] & ~2u);
  registers[rd] = src + (imm8 << 2);
  lastCycles_ = 1;
}

void CPU::thumbFormat13(uint16_t opcode) {
  bool S = (opcode >> 7) & 1;
  uint8_t imm7 = opcode & 0x7F;
  uint32_t val = static_cast<uint32_t>(imm7) * 4u;
  if (S)
    registers[13] -= val;
  else
    registers[13] += val;
  lastCycles_ = 1;
}

void CPU::thumbFormat14(uint16_t opcode) {
  uint32_t rlist = opcode & 0xFFu;
  int count = __builtin_popcount(rlist);
  lastCycles_ = 2 + count;

  if ((opcode >> 11) == 0x16) { // PUSH
    bool LR = (opcode >> 8) & 1;
    if (LR)
      count++;
    uint32_t startAddr = registers[13] - static_cast<uint32_t>(count * 4);
    uint32_t addr = startAddr;
    for (int i = 0; i < 8; i++) {
      if ((rlist >> i) & 1u) {
        bus->write32(addr, registers[i]);
        addr += 4;
      }
    }
    if (LR)
      bus->write32(addr, registers[14]);
    registers[13] = startAddr;
  } else { // POP
    bool PC = (opcode >> 8) & 1;
    if (PC)
      lastCycles_ = 2 + count + 3;
    uint32_t addr = registers[13];
    for (int i = 0; i < 8; i++) {
      if ((rlist >> i) & 1u) {
        registers[i] = bus->read32(addr);
        addr += 4;
      }
    }
    if (PC) {
      uint32_t newPC = bus->read32(addr);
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
  bool L = (opcode >> 11) & 1;
  uint8_t rn = (opcode >> 8) & 0x7;
  uint32_t rlist = opcode & 0xFFu;
  uint32_t addr = registers[rn];

  int count = __builtin_popcount(rlist);
  lastCycles_ = 2 + count;

  for (int i = 0; i < 8; i++) {
    if ((rlist >> i) & 1u) {
      if (L)
        registers[i] = bus->read32(addr);
      else
        bus->write32(addr, registers[i]);
      addr += 4;
    }
  }
  registers[rn] = addr;
}

void CPU::thumbFormat16(uint16_t opcode) {
  uint8_t cond = (opcode >> 8) & 0xF;
  int8_t offset = static_cast<int8_t>(opcode & 0xFF);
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
  bool H = (opcode >> 11) & 1;
  int32_t offset = opcode & 0x7FF;
  lastCycles_ = 1;

  if (!H) {
    if ((offset >> 10) & 1)
      offset |= static_cast<int32_t>(0xFFFFF800u);
    registers[14] = registers[15] + static_cast<uint32_t>(offset << 12);
  } else {
    uint32_t returnAddr = (registers[15] - 2) | 1u;
    uint32_t target = registers[14] + static_cast<uint32_t>(offset << 1);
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
}

void CPU::opDataProcessing(uint32_t opcode) {
  uint8_t op = (opcode >> 21) & 0xF;
  uint8_t rn = (opcode >> 16) & 0xF;
  uint8_t rd = (opcode >> 12) & 0xF;

  bool carryOut = (cpsr >> 29) & 1;
  bool I = (opcode >> 25) & 1;
  uint32_t op2 = 0;

  if (I) {
    uint32_t imm8 = opcode & 0xFF;
    uint32_t rotate = ((opcode >> 8) & 0xF) * 2;
    if (rotate > 0) {
      carryOut = (imm8 >> (rotate - 1)) & 1;
      op2 = (imm8 >> rotate) | (imm8 << (32 - rotate));
    } else {
      op2 = imm8;
    }
  } else {
    uint8_t shiftType = (opcode >> 5) & 0x3;
    uint8_t shiftAmt = 0;
    bool immediateShift = !((opcode >> 4) & 1);

    if (immediateShift) {
      shiftAmt = (opcode >> 7) & 0x1F;
    } else {
      uint8_t rs = (opcode >> 8) & 0xF;
      shiftAmt = registers[rs] & 0xFF;
    }

    op2 = barrelShifter(registers[opcode & 0xF], shiftType, shiftAmt, carryOut,
                        immediateShift);
  }

  bool S = (opcode >> 20) & 1;
  uint32_t res = 0;

  switch (op) {
  case 0x0: // AND
    res = registers[rn] & op2;
    break;
  case 0x1: // EOR
    res = registers[rn] ^ op2;
    break;
  case 0x2: // SUB
  {
    uint32_t op1 = registers[rn];
    res = op1 - op2;
    if (S) {
      uint32_t N = (res >> 31) & 1u;
      uint32_t Z = (res == 0) ? 1u : 0u;
      uint32_t C = (op1 >= op2) ? 1u : 0u;
      uint32_t V = (((op1 ^ op2) & (op1 ^ res)) >> 31) & 1u;
      cpsr =
          (cpsr & 0x0FFFFFFFu) | (N << 31) | (Z << 30) | (C << 29) | (V << 28);
    }
  } break;
  case 0x3: // RSB
  {
    uint32_t op1 = registers[rn];
    res = op2 - op1;
    if (S) {
      uint32_t N = (res >> 31) & 1u;
      uint32_t Z = (res == 0) ? 1u : 0u;
      uint32_t C = (op2 >= op1) ? 1u : 0u;
      uint32_t V = (((op2 ^ op1) & (op2 ^ res)) >> 31) & 1u;
      cpsr =
          (cpsr & 0x0FFFFFFFu) | (N << 31) | (Z << 30) | (C << 29) | (V << 28);
    }
  } break;
  case 0x4: // ADD
  {
    uint32_t op1 = registers[rn];
    res = op1 + op2;
    if (S) {
      uint32_t N = (res >> 31) & 1u;
      uint32_t Z = (res == 0) ? 1u : 0u;
      uint32_t C =
          ((static_cast<uint64_t>(op1) + static_cast<uint64_t>(op2)) >
           0xFFFFFFFFull)
              ? 1u
              : 0u;
      uint32_t V = ((~(op1 ^ op2) & (op1 ^ res)) >> 31) & 1u;
      cpsr =
          (cpsr & 0x0FFFFFFFu) | (N << 31) | (Z << 30) | (C << 29) | (V << 28);
    }
  } break;
  case 0x5: // ADC
  {
    uint32_t op1 = registers[rn];
    uint32_t carry = (cpsr >> 29) & 1u;
    uint64_t fullRes =
        static_cast<uint64_t>(op1) + static_cast<uint64_t>(op2) + carry;
    res = static_cast<uint32_t>(fullRes);
    if (S) {
      uint32_t N = (res >> 31) & 1u;
      uint32_t Z = (res == 0) ? 1u : 0u;
      uint32_t C = (fullRes > 0xFFFFFFFFull) ? 1u : 0u;
      uint32_t V = ((~(op1 ^ op2) & (op1 ^ res)) >> 31) & 1u;
      cpsr =
          (cpsr & 0x0FFFFFFFu) | (N << 31) | (Z << 30) | (C << 29) | (V << 28);
    }
  } break;
  case 0x6: // SBC
  {
    uint32_t op1 = registers[rn];
    uint32_t carry = (cpsr >> 29) & 1u;
    uint32_t sub = op2 + (carry ? 0u : 1u);
    res = op1 - sub;
    if (S) {
      uint32_t N = (res >> 31) & 1u;
      uint32_t Z = (res == 0) ? 1u : 0u;
      uint32_t C =
          (static_cast<uint64_t>(op1) >= static_cast<uint64_t>(sub)) ? 1u : 0u;
      uint32_t V = (((op1 ^ op2) & (op1 ^ res)) >> 31) & 1u;
      cpsr =
          (cpsr & 0x0FFFFFFFu) | (N << 31) | (Z << 30) | (C << 29) | (V << 28);
    }
  } break;
  case 0x7: // RSC
  {
    uint32_t op1 = registers[rn];
    uint32_t carry = (cpsr >> 29) & 1u;
    uint32_t sub = op1 + (carry ? 0u : 1u);
    res = op2 - sub;
    if (S) {
      uint32_t N = (res >> 31) & 1u;
      uint32_t Z = (res == 0) ? 1u : 0u;
      uint32_t C =
          (static_cast<uint64_t>(op2) >= static_cast<uint64_t>(sub)) ? 1u : 0u;
      uint32_t V = (((op2 ^ op1) & (op2 ^ res)) >> 31) & 1u;
      cpsr =
          (cpsr & 0x0FFFFFFFu) | (N << 31) | (Z << 30) | (C << 29) | (V << 28);
    }
  } break;
  case 0x8: // TST
    res = registers[rn] & op2;
    break;
  case 0x9: // TEQ
    res = registers[rn] ^ op2;
    break;
  case 0xA: // CMP
  {
    uint32_t op1 = registers[rn];
    res = op1 - op2;
    uint32_t N = (res >> 31) & 1u;
    uint32_t Z = (res == 0) ? 1u : 0u;
    uint32_t C = (op1 >= op2) ? 1u : 0u;
    uint32_t V = (((op1 ^ op2) & (op1 ^ res)) >> 31) & 1u;
    cpsr = (cpsr & 0x0FFFFFFFu) | (N << 31) | (Z << 30) | (C << 29) | (V << 28);
    return;
  }
  case 0xB: // CMN
  {
    uint32_t op1 = registers[rn];
    res = op1 + op2;
    uint32_t N = (res >> 31) & 1u;
    uint32_t Z = (res == 0) ? 1u : 0u;
    uint32_t C = ((static_cast<uint64_t>(op1) + static_cast<uint64_t>(op2)) >
                  0xFFFFFFFFull)
                     ? 1u
                     : 0u;
    uint32_t V = ((~(op1 ^ op2) & (op1 ^ res)) >> 31) & 1u;
    cpsr = (cpsr & 0x0FFFFFFFu) | (N << 31) | (Z << 30) | (C << 29) | (V << 28);
    return;
  }
  case 0xC: // ORR
    res = registers[rn] | op2;
    break;
  case 0xD: // MOV
    res = op2;
    break;
  case 0xE: // BIC
    res = registers[rn] & (~op2);
    break;
  case 0xF: // MVN
    res = ~op2;
    break;
  }

  if (S && op != 0xA && op != 0xB) {
    if (op == 0x8 || op == 0x9 || op == 0x0 || op == 0x1 || op == 0xC ||
        op == 0xD || op == 0xE || op == 0xF) {
      uint32_t N = (res >> 31) & 1u;
      uint32_t Z = (res == 0) ? 1u : 0u;
      uint32_t C = carryOut ? 1u : 0u;
      cpsr = (cpsr & 0x1FFFFFFFu) | (N << 31) | (Z << 30) | (C << 29);
    }
  }

  if (op != 0x8 && op != 0x9) {
    registers[rd] = res;
  }

  if (rd == 15) {
    if (S) {
      uint32_t oldCPSR = cpsr;
      uint32_t saved_spsr = spsr;
      switchMode(saved_spsr & 0x1Fu);
      cpsr = saved_spsr;
      if ((oldCPSR & 0x80u) && !(cpsr & 0x80u)) {
        requestBatchExit();
      }
    }
    reloadPipeline();
  }
}

void CPU::opLoadStore(uint32_t opcode) {
  bool I = (opcode >> 25) & 1;
  bool P = (opcode >> 24) & 1;
  bool U = (opcode >> 23) & 1;
  bool B = (opcode >> 22) & 1;
  bool W = (opcode >> 21) & 1;
  bool L = (opcode >> 20) & 1;

  uint8_t rn = (opcode >> 16) & 0xF;
  uint8_t rd = (opcode >> 12) & 0xF;

  uint32_t offset = 0;
  if (!I) {
    offset = opcode & 0xFFFu;
  } else {
    uint8_t rm = opcode & 0xF;
    uint8_t shiftType = (opcode >> 5) & 0x3;
    uint8_t shiftAmount = (opcode >> 7) & 0x1F;
    uint32_t rmVal = registers[rm];

    switch (shiftType) {
    case 0:
      offset = rmVal << shiftAmount;
      break;
    case 1:
      offset = shiftAmount ? (rmVal >> shiftAmount) : 0;
      break;
    case 2:
      if (shiftAmount)
        offset = static_cast<uint32_t>(static_cast<int32_t>(rmVal) >> shiftAmount);
      else
        offset = (rmVal & 0x80000000u) ? 0xFFFFFFFFu : 0;
      break;
    case 3:
      if (shiftAmount)
        offset = (rmVal >> shiftAmount) | (rmVal << (32 - shiftAmount));
      else
        offset = (((cpsr >> 29) & 1u) << 31) | (rmVal >> 1);
      break;
    }
  }

  uint32_t addr = registers[rn];
  if (P) {
    addr = U ? (addr + offset) : (addr - offset);
  }

  if (L) {
    if (B) {
      registers[rd] = bus->read8(addr);
    } else {
      registers[rd] = bus->read32(addr);
    }
    if (rd == 15) {
      if (cpsr & 0x20u)
        registers[15] &= ~1u;
      else
        registers[15] &= ~3u;
      reloadPipeline();
    }
  } else {
    uint32_t val = registers[rd];
    if (B) {
      bus->write8(addr, val & 0xFFu);
    } else {
      bus->write32(addr, val);
    }
  }

  if (!P) {
    registers[rn] = U ? (registers[rn] + offset) : (registers[rn] - offset);
  } else if (W) {
    registers[rn] = addr;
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
  uint32_t oldMode = cpsr & 0x1Fu;
  uint32_t newMode = val & 0x1Fu;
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
  uint32_t oldMode = cpsr & 0x1Fu;
  if (oldMode == newMode)
    return;

  int oldIdx = getBankIndex(oldMode);
  int newIdx = getBankIndex(newMode);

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
  uint32_t oldCPSR = cpsr;
  uint32_t oldPC = (cpsr & 0x20u) ? registers[15] : (registers[15] - 4);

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
      carryOut = (val >> (32 - shiftAmount)) & 1;
      val <<= shiftAmount;
    } else if (shiftAmount == 32) {
      carryOut = val & 1;
      val = 0;
    } else {
      carryOut = 0;
      val = 0;
    }
    break;

  case 1: // LSR
    if (shiftAmount == 0) {
      if (immediateShift) {
        carryOut = (val >> 31) & 1;
        val = 0;
      }
    } else if (shiftAmount < 32) {
      carryOut = (val >> (shiftAmount - 1)) & 1;
      val >>= shiftAmount;
    } else if (shiftAmount == 32) {
      carryOut = (val >> 31) & 1;
      val = 0;
    } else {
      carryOut = 0;
      val = 0;
    }
    break;

  case 2: // ASR
    if (shiftAmount == 0) {
      if (immediateShift) {
        carryOut = (val >> 31) & 1;
        val = static_cast<uint32_t>(static_cast<int32_t>(val) >> 31);
      }
    } else if (shiftAmount < 32) {
      carryOut = (val >> (shiftAmount - 1)) & 1;
      val = static_cast<uint32_t>(static_cast<int32_t>(val) >> shiftAmount);
    } else {
      carryOut = (val >> 31) & 1;
      val = static_cast<uint32_t>(static_cast<int32_t>(val) >> 31);
    }
    break;

  case 3: // ROR
    if (shiftAmount == 0) {
      if (immediateShift) {
        bool oldC = (cpsr >> 29) & 1;
        carryOut = val & 1;
        val = (val >> 1) | ((oldC ? 1u : 0u) << 31);
      }
    } else {
      shiftAmount &= 31;
      if (shiftAmount == 0) {
        carryOut = (val >> 31) & 1;
      } else {
        carryOut = (val >> (shiftAmount - 1)) & 1;
        val = (val >> shiftAmount) | (val << (32 - shiftAmount));
      }
    }
    break;
  }
  return val;
}

void CPU::opMultiply(uint32_t opcode) {
  bool L = (opcode >> 23) & 1;
  bool U = (opcode >> 22) & 1;
  bool A = (opcode >> 21) & 1;
  bool S = (opcode >> 20) & 1;

  uint8_t rdHi = (opcode >> 16) & 0xF;
  uint8_t rdLo = (opcode >> 12) & 0xF;
  uint8_t rs = (opcode >> 8) & 0xF;
  uint8_t rm = opcode & 0xF;

  if (!L) {
    uint32_t rd = rdHi;
    uint32_t rn = rdLo;
    uint32_t res = registers[rm] * registers[rs];
    if (A)
      res += registers[rn];
    registers[rd] = res;

    if (S) {
      cpsr = (cpsr & 0x3FFFFFFFu) | (((res >> 31) & 1u) << 31);
      if (res == 0)
        cpsr |= (1u << 30);
    }
  } else {
    uint64_t res = 0;
    if (U) {
      res = static_cast<uint64_t>(
          static_cast<int64_t>(static_cast<int32_t>(registers[rm])) *
          static_cast<int64_t>(static_cast<int32_t>(registers[rs])));
      if (A) {
        uint64_t accum =
            (static_cast<uint64_t>(registers[rdHi]) << 32) | registers[rdLo];
        res += accum;
      }
    } else {
      res = static_cast<uint64_t>(registers[rm]) *
            static_cast<uint64_t>(registers[rs]);
      if (A) {
        uint64_t accum =
            (static_cast<uint64_t>(registers[rdHi]) << 32) | registers[rdLo];
        res += accum;
      }
    }

    registers[rdHi] = static_cast<uint32_t>(res >> 32);
    registers[rdLo] = static_cast<uint32_t>(res & 0xFFFFFFFFu);

    if (S) {
      cpsr = (cpsr & 0x3FFFFFFFu) | (((res >> 63) & 1ull) << 31);
      if (res == 0)
        cpsr |= (1u << 30);
    }
  }
}

void CPU::opSWI(uint32_t opcode) {
  uint8_t swi = (cpsr & 0x20u) ? static_cast<uint8_t>(opcode & 0xFFu)
                               : static_cast<uint8_t>((opcode >> 16) & 0xFFu);

  if (hasBIOS_) {
    uint32_t oldCPSR = cpsr;
    uint32_t oldPC = (cpsr & 0x20u) ? (registers[15] - 2) : (registers[15] - 4);

    switchMode(0x13u);

    spsr = oldCPSR;
    registers[14] = oldPC;
    cpsr &= ~0x20u;
    cpsr |= 0x80u;

    registers[15] = 0x08u;
    reloadPipeline();
    return;
  }

  switch (swi) {
  case 0x01: // RegisterRamReset
    return;
  case 0x05: // VBlankIntrWait
  {
    uint16_t flags = bus->read16(0x03007FF8u);
    bus->write16(0x03007FF8u, flags & ~0x1u);
    halted = true;
    return;
  }
  case 0x04: // IntrWait
  {
    if (registers[0]) {
      uint16_t flags = bus->read16(0x03007FF8u);
      bus->write16(0x03007FF8u, flags & ~static_cast<uint16_t>(registers[1]));
    }
    halted = true;
    return;
  }
  case 0x06: // Div
  {
    int32_t num = static_cast<int32_t>(registers[0]);
    int32_t den = static_cast<int32_t>(registers[1]);
    if (den != 0) {
      registers[0] = static_cast<uint32_t>(num / den);
      registers[1] = static_cast<uint32_t>(num % den);
      registers[3] = static_cast<uint32_t>(std::abs(num / den));
    }
    return;
  }
  case 0x0B: // CpuSet
    hleCpuSet(registers[0], registers[1], registers[2]);
    return;
  case 0x0C: // CpuFastSet
    hleCpuFastSet(registers[0], registers[1], registers[2]);
    return;
  case 0x11: // LZ77UnComp
    hleLZ77UnComp(registers[0], registers[1]);
    return;
  }

  printf("Unhandled SWI %02X at %08X, ignoring...\n", swi, registers[15]);
}

void CPU::opMRS(uint32_t opcode) {
  if ((opcode & 0x0FBF0FFFu) != 0x010F0000u) {
    opDataProcessing(opcode);
    return;
  }

  bool R = (opcode >> 22) & 1;
  uint8_t rd = (opcode >> 12) & 0xF;
  registers[rd] = R ? spsr : cpsr;
}

void CPU::opMSR(uint32_t opcode) {
  bool I = (opcode >> 25) & 1;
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

  bool R = (opcode >> 22) & 1;
  uint32_t op2 = 0;

  if (I) {
    uint32_t imm8 = opcode & 0xFFu;
    uint32_t rotate = ((opcode >> 8) & 0xFu) * 2;
    if (rotate > 0) {
      op2 = (imm8 >> rotate) | (imm8 << (32 - rotate));
    } else {
      op2 = imm8;
    }
  } else {
    op2 = registers[opcode & 0xFu];
  }

  uint32_t mask = 0;
  if ((opcode >> 16) & 1)
    mask |= 0x000000FFu;
  if ((opcode >> 17) & 1)
    mask |= 0x0000FF00u;
  if ((opcode >> 18) & 1)
    mask |= 0x00FF0000u;
  if ((opcode >> 19) & 1)
    mask |= 0xFF000000u;

  if (R) {
    spsr = (spsr & ~mask) | (op2 & mask);
  } else {
    uint32_t oldCPSR = cpsr;
    uint32_t newVal = (cpsr & ~mask) | (op2 & mask);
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
}

void CPU::opBlockDataTransfer(uint32_t opcode) {
  bool P = (opcode >> 24) & 1;
  bool U = (opcode >> 23) & 1;
  bool S = (opcode >> 22) & 1;
  bool W = (opcode >> 21) & 1;
  bool L = (opcode >> 20) & 1;
  uint8_t rn = (opcode >> 16) & 0xF;
  uint32_t regList = opcode & 0xFFFFu;

  int distinctRegs = __builtin_popcount(regList);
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
        registers[i] = bus->read32(currentAddr);
      } else {
        bus->write32(currentAddr, registers[i]);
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

  if (S) {
    if (L && ((regList >> 15) & 1u)) {
      uint32_t oldCPSR = cpsr;
      uint32_t saved_spsr = spsr;
      switchMode(saved_spsr & 0x1Fu);
      cpsr = saved_spsr;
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
  }
}

// HLE Implementations
void CPU::hleCpuSet(uint32_t src, uint32_t dst, uint32_t control) {
  uint32_t count = control & 0x1FFFFFu;
  bool fixedSrc = (control >> 24) & 1;
  bool is32 = (control >> 26) & 1;

  if (count == 0)
    return;

  if (is32) {
    if (!fixedSrc && ((src | dst) & 3u) == 0) {
      uint32_t byteLen = count * 4u;
      bool dummyPal = false;
      bool hitsPalette = false;
      uint8_t *srcPtr = bus->getDMAPointer(src, byteLen, false, dummyPal);
      uint8_t *dstPtr = bus->getDMAPointer(dst, byteLen, true, hitsPalette);
      if (srcPtr && dstPtr &&
          (dstPtr + byteLen <= srcPtr || srcPtr + byteLen <= dstPtr)) {
        std::memcpy(dstPtr, srcPtr, byteLen);
        if (hitsPalette)
          bus->markPaletteDirty();
        return;
      }
    }

    uint32_t val = bus->read32(src);
    for (uint32_t i = 0; i < count; i++) {
      bus->write32(dst, val);
      dst += 4;
      if (!fixedSrc) {
        src += 4;
        val = bus->read32(src);
      }
    }
  } else {
    if (!fixedSrc && ((src | dst) & 1u) == 0) {
      uint32_t byteLen = count * 2u;
      bool dummyPal = false;
      bool hitsPalette = false;
      uint8_t *srcPtr = bus->getDMAPointer(src, byteLen, false, dummyPal);
      uint8_t *dstPtr = bus->getDMAPointer(dst, byteLen, true, hitsPalette);
      if (srcPtr && dstPtr &&
          (dstPtr + byteLen <= srcPtr || srcPtr + byteLen <= dstPtr)) {
        std::memcpy(dstPtr, srcPtr, byteLen);
        if (hitsPalette)
          bus->markPaletteDirty();
        return;
      }
    }

    uint16_t val = bus->read16(src);
    for (uint32_t i = 0; i < count; i++) {
      bus->write16(dst, val);
      dst += 2;
      if (!fixedSrc) {
        src += 2;
        val = bus->read16(src);
      }
    }
  }
}

void CPU::hleCpuFastSet(uint32_t src, uint32_t dst, uint32_t control) {
  uint32_t count = (control & 0x1FFFFFu) * 8u;
  bool fixedSrc = (control >> 24) & 1;

  if (count == 0)
    return;

  if (!fixedSrc && ((src | dst) & 3u) == 0) {
    uint32_t byteLen = count * 4u;
    bool dummyPal = false;
    bool hitsPalette = false;
    uint8_t *srcPtr = bus->getDMAPointer(src, byteLen, false, dummyPal);
    uint8_t *dstPtr = bus->getDMAPointer(dst, byteLen, true, hitsPalette);
    if (srcPtr && dstPtr &&
        (dstPtr + byteLen <= srcPtr || srcPtr + byteLen <= dstPtr)) {
      std::memcpy(dstPtr, srcPtr, byteLen);
      if (hitsPalette)
        bus->markPaletteDirty();
      return;
    }
  }

  uint32_t val = bus->read32(src);
  for (uint32_t i = 0; i < count; i++) {
    bus->write32(dst, val);
    dst += 4;
    if (!fixedSrc) {
      src += 4;
      val = bus->read32(src);
    }
  }
}

void CPU::hleLZ77UnComp(uint32_t src, uint32_t dst) {
  uint32_t header = bus->read32(src);
  src += 4;

  uint32_t decompressedSize = header >> 8;
  uint32_t currentDst = dst;
  uint32_t endDst = dst + decompressedSize;

  while (currentDst < endDst) {
    uint8_t flags = bus->read8(src++);

    for (int i = 0; i < 8; i++) {
      if (currentDst >= endDst)
        break;

      if (((flags >> (7 - i)) & 1) == 0) {
        uint8_t byte = bus->read8(src++);
        bus->write8(currentDst++, byte);
      } else {
        uint8_t byte1 = bus->read8(src++);
        uint8_t byte2 = bus->read8(src++);

        int disp = (((byte1 & 0xF) << 8) | byte2) + 1;
        int len = (byte1 >> 4) + 3;

        for (int j = 0; j < len; j++) {
          if (currentDst >= endDst)
            break;
          uint8_t val = bus->read8(currentDst - disp);
          bus->write8(currentDst++, val);
        }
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
}

bool CPU::deserialize(StateReader &r) {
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
  // 读档后失效取指页缓存，防止跨页取指错误
  codePagePtr_ = nullptr;
  codePageTag_ = 0xFFFFFFFFu;
  codePageMask_ = 0;
  batchCyclesAccum_ = 0;
  batchExitRequested_ = false;
  return r.ok();
}

} // namespace Core
