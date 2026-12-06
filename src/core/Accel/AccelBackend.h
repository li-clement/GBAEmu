#pragma once

#include <cstddef>
#include <cstdint>

namespace Core::Accel {

// 硬件加速后端枚举
enum class Backend : uint8_t {
  Scalar = 0,     // 纯标量 C++20 位精确参考实现
  NEON = 1,       // ARM64 NEON 128-bit SIMD 实现
  Accelerate = 2, // Apple Accelerate Framework（官方 BLAS / vDSP AMX 路径）
  AMXDirect = 3,  // Apple Silicon M1 Max 直接 AMX v2 零调度开销内核
  Auto = 4        // 异构最优路由：GEMM / 2D 卷积走 Accelerate AMX，流式算子走 NEON
};

// 统一算子函数指针表（覆盖 PPU 仿射网格、图层混合、LCD 色彩矩阵、2D 可分离卷积与 APU 混音/重采样）
struct AccelOps {
  // 1. PPU 仿射网格坐标批量生成：outTexX[r*cols+c] = floor(refX[r] + pa[r]*c)
  void (*generateAffineGrid)(int rows, int cols, const float *pa,
                             const float *pc, const float *refX,
                             const float *refY, int32_t *outTexX,
                             int32_t *outTexY);

  // 2. PPU 图层 Alpha 混合：out[i] = clamp((top[i]*eva[i] + bot[i]*evb[i]) >> 4, 0, 255)
  void (*blendLayersAlpha)(size_t count, const int16_t *top, const int16_t *bot,
                           const int16_t *eva, const int16_t *evb,
                           int16_t *out);

  // 3. PPU GBA LCD 3x3 色彩空间矩阵校正（SoA 平面布局，输出限制在 [0, 1]）
  void (*applyColorMatrixSoA)(size_t pixelCount, const float *inR,
                              const float *inG, const float *inB,
                              const float mat3x3[9], const float bias[3],
                              float *outR, float *outG, float *outB);

  // 4. 通用行主序 FP32 矩阵乘：C[M x N] = A[M x K] * B[K x N]
  void (*gemmFP32)(int M, int N, int K, const float *A, int lda, const float *B,
                   int ldb, float *C, int ldc);

  // 5. APU 多声道混音矩阵乘：channels6[6 x inSamples] -> outLeft/outRight[inSamples]
  void (*mixAudioChannels)(int inSamples, const float *channels6,
                           const float mixMatrix[12], float *outLeft,
                           float *outRight);

  // 6. APU 多相抗混叠 FIR 重采样：out[i] = sum_t inPadded[inOffsets[i] + t] * coeffsPerOut[i*taps + t]
  void (*resampleFIR)(int outSamples, int taps, const float *inPadded,
                      const int *inOffsets, const float *coeffsPerOut,
                      float *out);
};

// 2D 可分离卷积辅助接口：dst[dstH x dstW] = weightV[dstH x srcH] * src[srcH x srcW] * weightH[srcW x dstW]
// scratch 需至少容纳 dstH * srcW 个 float
void separableConv2D(Backend backend, int srcH, int srcW, int dstH, int dstW,
                     const float *src, const float *weightV,
                     const float *weightH, float *scratch, float *dst);

// 硬件加速单元运行统计快照（纳秒累计耗时与调用次数）
struct PerfStats {
  uint64_t amxTimeNs = 0;
  uint64_t amxCalls = 0;
  uint64_t neonTimeNs = 0;
  uint64_t neonCalls = 0;
  uint64_t scalarTimeNs = 0;
  uint64_t scalarCalls = 0;
};

// 按后端与算子类别记录真实耗时（isGemmOrConv=true 表示矩阵乘/2D卷积，false 表示流式算子）
void recordOpTime(Backend backend, bool isGemmOrConv, uint64_t elapsedNs);
PerfStats getPerfStats();
void resetPerfStats();

// 后端管理与查询接口
const AccelOps &getOps(Backend backend);
const AccelOps &getActiveOps();
Backend getDefaultBackend();
Backend getActiveBackend();
void setActiveBackend(Backend backend);
bool isBackendAvailable(Backend backend);
const char *backendName(Backend backend);

// 各后端算子表工厂函数
const AccelOps &getScalarOps();
const AccelOps &getNEONOps();
const AccelOps &getAccelerateOps();
const AccelOps &getAMXDirectOps();
const AccelOps &getAutoOps();

} // namespace Core::Accel
