#pragma once

#include <cstdint>

namespace Core::Accel {

#if defined(__APPLE__) && defined(__aarch64__)

// Apple Silicon AMX v2 指令最小封装（M1 Max 实测验证）
// 采用固定寄存器 x8 与 .word 编码，避免内联汇编模板在 LTO 下发生寻址解析问题

[[gnu::always_inline]] inline void amx_set() {
  __asm__ volatile("nop\n\tnop\n\tnop\n\t.word 0x00201220" ::: "memory");
}

[[gnu::always_inline]] inline void amx_clr() {
  __asm__ volatile("nop\n\tnop\n\tnop\n\t.word 0x00201221" ::: "memory");
}

// 访存类 AMX 指令（ld/st）：保留 "memory" clobber 保证内存读写序
#define GBA_DEFINE_AMX_MEM_OP(name, op)                                        \
  [[gnu::always_inline]] inline void name(uint64_t operand) {                  \
    register uint64_t x8 __asm__("x8") = operand;                              \
    __asm__ volatile(".word (0x00201000 | ((" #op ") << 5) | 8)"               \
                     :                                                         \
                     : "r"(x8)                                                 \
                     : "memory");                                              \
  }

// 计算类 AMX 指令（fma/mac）：仅读写隐式片上寄存器，不污染通用内存，免除循环变量 spill
#define GBA_DEFINE_AMX_ALU_OP(name, op)                                        \
  [[gnu::always_inline]] inline void name(uint64_t operand) {                  \
    register uint64_t x8 __asm__("x8") = operand;                              \
    __asm__ volatile(".word (0x00201000 | ((" #op ") << 5) | 8)"               \
                     :                                                         \
                     : "r"(x8));                                               \
  }

GBA_DEFINE_AMX_MEM_OP(amx_ldx, 0)
GBA_DEFINE_AMX_MEM_OP(amx_ldy, 1)
GBA_DEFINE_AMX_MEM_OP(amx_stx, 2)
GBA_DEFINE_AMX_MEM_OP(amx_sty, 3)
GBA_DEFINE_AMX_MEM_OP(amx_ldz, 4)
GBA_DEFINE_AMX_MEM_OP(amx_stz, 5)
GBA_DEFINE_AMX_ALU_OP(amx_fma32, 12)
GBA_DEFINE_AMX_ALU_OP(amx_mac16, 14)
GBA_DEFINE_AMX_ALU_OP(amx_fma16, 15)

#undef GBA_DEFINE_AMX_MEM_OP
#undef GBA_DEFINE_AMX_ALU_OP

// 构造 LDX/LDY/STX/STY 操作数（单寄存器需 64B 对齐；pair=true 时连续读写两个寄存器 128B，需 128B 对齐）
[[gnu::always_inline]] inline uint64_t
amx_ldst_xy(const void *ptr, uint32_t reg, bool pair = false) {
  return (pair ? (1ull << 62) : 0ull) |
         (static_cast<uint64_t>(reg & 7u) << 56) |
         (reinterpret_cast<uintptr_t>(ptr) & ((1ull << 56) - 1ull));
}

// 构造 LDZ/STZ 操作数（row 范围 0..63；pair=true 时读写 row 与 row+1 共 128B，要求 row 为偶数且 ptr 需 128B 对齐）
[[gnu::always_inline]] inline uint64_t
amx_ldst_z(const void *ptr, uint32_t row, bool pair = false) {
  return (pair ? (1ull << 62) : 0ull) |
         (static_cast<uint64_t>(row & 63u) << 56) |
         (reinterpret_cast<uintptr_t>(ptr) & ((1ull << 56) - 1ull));
}

// 构造 FMA32 / FMA16 指令操作数：
// - vectorMode=false: 外积矩阵模式 Z[r*stride + zRow][c] += y[r] * x[c]
// - vectorMode=true:  逐元素向量模式 Z[zRow][c] += y[c] * x[c]
// - skipZ=true: 覆写 Z 而不累加旧值
// - skipY=true: 将 Y 视作全 1（仅向量广播时使用）
// - skipX=true: 将 X 视作全 1（在矩阵/向量模式均可用作 Y 广播累加）
[[gnu::always_inline]] constexpr uint64_t
amx_fma_op(uint32_t zRow, uint32_t xByteOff, uint32_t yByteOff, bool vectorMode,
           bool skipZ = false, bool skipY = false, bool skipX = false) {
  return (vectorMode ? (1ull << 63) : 0ull) |
         (skipX ? (1ull << 29) : 0ull) |
         (skipY ? (1ull << 28) : 0ull) |
         (skipZ ? (1ull << 27) : 0ull) |
         (static_cast<uint64_t>(zRow & 0x3Fu) << 20) |
         (static_cast<uint64_t>(xByteOff & 0x3FFu) << 10) |
         static_cast<uint64_t>(yByteOff & 0x3FFu);
}

// 构造 MAC16 操作数（bit 62 固定为 0，即 int16 * int16 -> int16 累加）
[[gnu::always_inline]] constexpr uint64_t
amx_mac16_op(uint32_t zRow, uint32_t xByteOff, uint32_t yByteOff,
             bool vectorMode, bool skipZ = false, bool skipY = false,
             bool skipX = false) {
  return amx_fma_op(zRow, xByteOff, yByteOff, vectorMode, skipZ, skipY, skipX);
}

// RAII 短事务 AMX 上下文守卫：严禁在持有 AMX 状态期间执行锁、分配或系统调用
struct AMXScope {
  [[gnu::always_inline]] AMXScope() { amx_set(); }
  [[gnu::always_inline]] ~AMXScope() { amx_clr(); }
  AMXScope(const AMXScope &) = delete;
  AMXScope &operator=(const AMXScope &) = delete;
  AMXScope(AMXScope &&) = delete;
  AMXScope &operator=(AMXScope &&) = delete;
};

#endif // defined(__APPLE__) && defined(__aarch64__)

} // namespace Core::Accel
