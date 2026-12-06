#include "AMXIntrinsics.h"
#include "AccelBackend.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

namespace Core::Accel {

#if defined(__APPLE__) && defined(__aarch64__)

namespace {

// 128 字节对齐的可复用工作缓冲（确保 AMX pair 128B 与单寄存器 64B 均满足硬件对齐要求）
struct AlignedFloatBuffer {
  float *ptr = nullptr;
  size_t capFloats = 0;

  ~AlignedFloatBuffer() { std::free(ptr); }

  float *ensure(size_t count) {
    if (count > capFloats) {
      size_t newCap = std::max(count, capFloats * 2u);
      newCap = (newCap + 31u) & ~size_t(31u);
      void *mem = nullptr;
      if (posix_memalign(&mem, 128, newCap * sizeof(float)) == 0) {
        std::free(ptr);
        ptr = static_cast<float *>(mem);
        capFloats = newCap;
      }
    }
    return ptr;
  }
};

inline bool isAligned128(const void *p) {
  return (reinterpret_cast<uintptr_t>(p) & 127u) == 0;
}

void amxGenerateAffineGrid(int rows, int cols, const float *pa, const float *pc,
                           const float *refX, const float *refY,
                           int32_t *outTexX, int32_t *outTexY) {
  if (rows <= 0 || cols <= 0)
    return;
  if (rows < 16) {
    getNEONOps().generateAffineGrid(rows, cols, pa, pc, refX, refY, outTexX,
                                    outTexY);
    return;
  }

  static constexpr float kColBase[16] = {
      0.0f, 1.0f, 2.0f,  3.0f,  4.0f,  5.0f,  6.0f,  7.0f,
      8.0f, 9.0f, 10.0f, 11.0f, 12.0f, 13.0f, 14.0f, 15.0f};
  const float32x4_t vStep16 = vdupq_n_f32(16.0f);

  alignas(64) float yPa[16];
  alignas(64) float yRefX[16];
  alignas(64) float yPc[16];
  alignas(64) float yRefY[16];
  alignas(64) float xCol[16];
  alignas(64) float zRowBuf[16];

  AMXScope scope;

  for (int r0 = 0; r0 < rows; r0 += 16) {
    const int mr = std::min(16, rows - r0);
    for (int i = 0; i < mr; ++i) {
      yPa[i] = pa[r0 + i];
      yRefX[i] = refX[r0 + i];
      yPc[i] = pc[r0 + i];
      yRefY[i] = refY[r0 + i];
    }
    for (int i = mr; i < 16; ++i) {
      yPa[i] = yRefX[i] = yPc[i] = yRefY[i] = 0.0f;
    }

    amx_ldy(amx_ldst_xy(yPa, 0));
    amx_ldy(amx_ldst_xy(yRefX, 1));
    amx_ldy(amx_ldst_xy(yPc, 2));
    amx_ldy(amx_ldst_xy(yRefY, 3));

    float32x4_t vc0 = vld1q_f32(kColBase + 0);
    float32x4_t vc1 = vld1q_f32(kColBase + 4);
    float32x4_t vc2 = vld1q_f32(kColBase + 8);
    float32x4_t vc3 = vld1q_f32(kColBase + 12);

    for (int c0 = 0; c0 < cols; c0 += 16) {
      const int nc = std::min(16, cols - c0);
      vst1q_f32(xCol + 0, vc0);
      vst1q_f32(xCol + 4, vc1);
      vst1q_f32(xCol + 8, vc2);
      vst1q_f32(xCol + 12, vc3);
      vc0 = vaddq_f32(vc0, vStep16);
      vc1 = vaddq_f32(vc1, vStep16);
      vc2 = vaddq_f32(vc2, vStep16);
      vc3 = vaddq_f32(vc3, vStep16);

      amx_ldx(amx_ldst_xy(xCol, 0));

      // Z[r*4 + 0] = pa * col + refX
      amx_fma32(amx_fma_op(0, 0, 0, false, true));
      amx_fma32(amx_fma_op(0, 0, 64, false, false, false, true));

      // Z[r*4 + 1] = pc * col + refY
      amx_fma32(amx_fma_op(1, 0, 128, false, true));
      amx_fma32(amx_fma_op(1, 0, 192, false, false, false, true));

      for (int rr = 0; rr < mr; ++rr) {
        amx_stz(amx_ldst_z(zRowBuf, static_cast<uint32_t>(rr * 4)));
        int32_t *dstX = outTexX + static_cast<size_t>(r0 + rr) * cols + c0;
        if (nc == 16) {
          vst1q_s32(dstX + 0, vcvtmq_s32_f32(vld1q_f32(zRowBuf + 0)));
          vst1q_s32(dstX + 4, vcvtmq_s32_f32(vld1q_f32(zRowBuf + 4)));
          vst1q_s32(dstX + 8, vcvtmq_s32_f32(vld1q_f32(zRowBuf + 8)));
          vst1q_s32(dstX + 12, vcvtmq_s32_f32(vld1q_f32(zRowBuf + 12)));
        } else {
          for (int k = 0; k < nc; ++k) {
            dstX[k] = static_cast<int32_t>(std::floor(zRowBuf[k]));
          }
        }

        amx_stz(amx_ldst_z(zRowBuf, static_cast<uint32_t>(rr * 4 + 1)));
        int32_t *dstY = outTexY + static_cast<size_t>(r0 + rr) * cols + c0;
        if (nc == 16) {
          vst1q_s32(dstY + 0, vcvtmq_s32_f32(vld1q_f32(zRowBuf + 0)));
          vst1q_s32(dstY + 4, vcvtmq_s32_f32(vld1q_f32(zRowBuf + 4)));
          vst1q_s32(dstY + 8, vcvtmq_s32_f32(vld1q_f32(zRowBuf + 8)));
          vst1q_s32(dstY + 12, vcvtmq_s32_f32(vld1q_f32(zRowBuf + 12)));
        } else {
          for (int k = 0; k < nc; ++k) {
            dstY[k] = static_cast<int32_t>(std::floor(zRowBuf[k]));
          }
        }
      }
    }
  }
}

void amxBlendLayersAlpha(size_t count, const int16_t *top, const int16_t *bot,
                         const int16_t *eva, const int16_t *evb, int16_t *out) {
  if (count == 0)
    return;
  if (count < 4096) {
    getNEONOps().blendLayersAlpha(count, top, bot, eva, evb, out);
    return;
  }

  alignas(128) int16_t tmpOut[128];
  alignas(128) int16_t stageTop[128], stageBot[128], stageEa[128], stageEb[128];
  const int16x8_t vZero = vdupq_n_s16(0);
  const int16x8_t vMax = vdupq_n_s16(255);

  const bool allAligned128 = isAligned128(top) && isAligned128(bot) &&
                             isAligned128(eva) && isAligned128(evb);

  size_t i = 0;
  {
    AMXScope scope;
    for (; i + 128 <= count; i += 128) {
      const int16_t *pTop = top + i;
      const int16_t *pBot = bot + i;
      const int16_t *pEa = eva + i;
      const int16_t *pEb = evb + i;

      if (!allAligned128) {
        std::memcpy(stageTop, pTop, 128 * sizeof(int16_t));
        std::memcpy(stageBot, pBot, 128 * sizeof(int16_t));
        std::memcpy(stageEa, pEa, 128 * sizeof(int16_t));
        std::memcpy(stageEb, pEb, 128 * sizeof(int16_t));
        pTop = stageTop;
        pBot = stageBot;
        pEa = stageEa;
        pEb = stageEb;
      }

      // 加载 top * eva 到 Z[0..3]
      amx_ldx(amx_ldst_xy(pTop + 0, 0, true));
      amx_ldx(amx_ldst_xy(pTop + 64, 2, true));
      amx_ldy(amx_ldst_xy(pEa + 0, 0, true));
      amx_ldy(amx_ldst_xy(pEa + 64, 2, true));

      amx_mac16(amx_mac16_op(0, 0, 0, true, true));
      amx_mac16(amx_mac16_op(1, 64, 64, true, true));
      amx_mac16(amx_mac16_op(2, 128, 128, true, true));
      amx_mac16(amx_mac16_op(3, 192, 192, true, true));

      // 累加 bot * evb 到 Z[0..3]
      amx_ldx(amx_ldst_xy(pBot + 0, 0, true));
      amx_ldx(amx_ldst_xy(pBot + 64, 2, true));
      amx_ldy(amx_ldst_xy(pEb + 0, 0, true));
      amx_ldy(amx_ldst_xy(pEb + 64, 2, true));

      amx_mac16(amx_mac16_op(0, 0, 0, true, false));
      amx_mac16(amx_mac16_op(1, 64, 64, true, false));
      amx_mac16(amx_mac16_op(2, 128, 128, true, false));
      amx_mac16(amx_mac16_op(3, 192, 192, true, false));

      amx_stz(amx_ldst_z(tmpOut + 0, 0, true));
      amx_stz(amx_ldst_z(tmpOut + 64, 2, true));

      for (int k = 0; k < 128; k += 8) {
        int16x8_t v = vshrq_n_s16(vld1q_s16(tmpOut + k), 4);
        v = vminq_s16(vmaxq_s16(v, vZero), vMax);
        vst1q_s16(out + i + k, v);
      }
    }

    // 32 元素段处理
    for (; i + 32 <= count; i += 32) {
      std::memcpy(stageTop, top + i, 32 * sizeof(int16_t));
      std::memcpy(stageBot, bot + i, 32 * sizeof(int16_t));
      std::memcpy(stageEa, eva + i, 32 * sizeof(int16_t));
      std::memcpy(stageEb, evb + i, 32 * sizeof(int16_t));

      amx_ldx(amx_ldst_xy(stageTop, 0));
      amx_ldy(amx_ldst_xy(stageEa, 0));
      amx_mac16(amx_mac16_op(0, 0, 0, true, true));

      amx_ldx(amx_ldst_xy(stageBot, 0));
      amx_ldy(amx_ldst_xy(stageEb, 0));
      amx_mac16(amx_mac16_op(0, 0, 0, true, false));

      amx_stz(amx_ldst_z(tmpOut, 0));
      for (int k = 0; k < 32; k += 8) {
        int16x8_t v = vshrq_n_s16(vld1q_s16(tmpOut + k), 4);
        v = vminq_s16(vmaxq_s16(v, vZero), vMax);
        vst1q_s16(out + i + k, v);
      }
    }
  }

  for (; i + 8 <= count; i += 8) {
    int16x8_t v = vmlaq_s16(vmulq_s16(vld1q_s16(top + i), vld1q_s16(eva + i)),
                            vld1q_s16(bot + i), vld1q_s16(evb + i));
    v = vminq_s16(vmaxq_s16(vshrq_n_s16(v, 4), vZero), vMax);
    vst1q_s16(out + i, v);
  }
  for (; i < count; ++i) {
    int32_t v = (static_cast<int32_t>(top[i]) * eva[i] +
                 static_cast<int32_t>(bot[i]) * evb[i]) >>
                4;
    out[i] = static_cast<int16_t>(std::clamp(v, 0, 255));
  }
}

void amxApplyColorMatrixSoA(size_t pixelCount, const float *inR,
                            const float *inG, const float *inB,
                            const float mat3x3[9], const float bias[3],
                            float *outR, float *outG, float *outB) {
  if (pixelCount == 0)
    return;

  alignas(64) float yCol0[16] = {mat3x3[0], mat3x3[3], mat3x3[6]};
  alignas(64) float yCol1[16] = {mat3x3[1], mat3x3[4], mat3x3[7]};
  alignas(64) float yCol2[16] = {mat3x3[2], mat3x3[5], mat3x3[8]};
  alignas(64) float yBias[16] = {bias[0], bias[1], bias[2]};

  alignas(128) float stageR[32], stageG[32], stageB[32];
  alignas(128) float tmpR[32], tmpG[32], tmpB[32];

  const float32x4_t vZero = vdupq_n_f32(0.0f);
  const float32x4_t vOne = vdupq_n_f32(1.0f);
  const bool inAligned =
      isAligned128(inR) && isAligned128(inG) && isAligned128(inB);

  size_t i = 0;
  {
    AMXScope scope;
    amx_ldy(amx_ldst_xy(yCol0, 0));
    amx_ldy(amx_ldst_xy(yCol1, 1));
    amx_ldy(amx_ldst_xy(yCol2, 2));
    amx_ldy(amx_ldst_xy(yBias, 3));

    for (; i + 32 <= pixelCount; i += 32) {
      const float *pR = inR + i;
      const float *pG = inG + i;
      const float *pB = inB + i;
      if (!inAligned) {
        std::memcpy(stageR, pR, 32 * sizeof(float));
        std::memcpy(stageG, pG, 32 * sizeof(float));
        std::memcpy(stageB, pB, 32 * sizeof(float));
        pR = stageR;
        pG = stageG;
        pB = stageB;
      }

      amx_ldx(amx_ldst_xy(pR, 0, true));
      amx_ldx(amx_ldst_xy(pG, 2, true));
      amx_ldx(amx_ldst_xy(pB, 4, true));

      // 前 16 像素 (zRow=0 -> Z 行 0,4,8)
      amx_fma32(amx_fma_op(0, 0, 0, false, true));
      amx_fma32(amx_fma_op(0, 128, 64, false, false));
      amx_fma32(amx_fma_op(0, 256, 128, false, false));
      amx_fma32(amx_fma_op(0, 0, 192, false, false, false, true));

      // 后 16 像素 (zRow=1 -> Z 行 1,5,9)
      amx_fma32(amx_fma_op(1, 64, 0, false, true));
      amx_fma32(amx_fma_op(1, 192, 64, false, false));
      amx_fma32(amx_fma_op(1, 320, 128, false, false));
      amx_fma32(amx_fma_op(1, 0, 192, false, false, false, true));

      amx_stz(amx_ldst_z(tmpR, 0, true));
      amx_stz(amx_ldst_z(tmpG, 4, true));
      amx_stz(amx_ldst_z(tmpB, 8, true));

      for (int k = 0; k < 32; k += 4) {
        vst1q_f32(outR + i + k,
                  vminq_f32(vmaxq_f32(vld1q_f32(tmpR + k), vZero), vOne));
        vst1q_f32(outG + i + k,
                  vminq_f32(vmaxq_f32(vld1q_f32(tmpG + k), vZero), vOne));
        vst1q_f32(outB + i + k,
                  vminq_f32(vmaxq_f32(vld1q_f32(tmpB + k), vZero), vOne));
      }
    }
  }

  for (; i < pixelCount; ++i) {
    const float r = inR[i], g = inG[i], b = inB[i];
    outR[i] = std::clamp(
        mat3x3[0] * r + mat3x3[1] * g + mat3x3[2] * b + bias[0], 0.0f, 1.0f);
    outG[i] = std::clamp(
        mat3x3[3] * r + mat3x3[4] * g + mat3x3[5] * b + bias[1], 0.0f, 1.0f);
    outB[i] = std::clamp(
        mat3x3[6] * r + mat3x3[7] * g + mat3x3[8] * b + bias[2], 0.0f, 1.0f);
  }
}

// 打包 A 的 mr x kc 子面板为列主序条带 packA[kk][0..31]（mr <= 32）
inline void packPanelA32(int mr, int kc, const float *A, int lda,
                         float *packA) {
  if (mr == 32) {
    int kk = 0;
    // NEON 4x4 块转置：一次将 4 列 x 32 行向量化写入列主序条带，消除大跨步单点加载开销
    for (; kk + 4 <= kc; kk += 4) {
      const float *srcBase = A + kk;
      float *dstBase = packA + static_cast<size_t>(kk) * 32u;
      for (int r = 0; r < 32; r += 4) {
        const float *rp = srcBase + static_cast<size_t>(r) * lda;
        const float32x4_t r0 = vld1q_f32(rp + 0 * lda);
        const float32x4_t r1 = vld1q_f32(rp + 1 * lda);
        const float32x4_t r2 = vld1q_f32(rp + 2 * lda);
        const float32x4_t r3 = vld1q_f32(rp + 3 * lda);

        const float32x4_t t0 = vtrn1q_f32(r0, r1);
        const float32x4_t t1 = vtrn2q_f32(r0, r1);
        const float32x4_t t2 = vtrn1q_f32(r2, r3);
        const float32x4_t t3 = vtrn2q_f32(r2, r3);

        const float32x4_t c0 = vcombine_f32(vget_low_f32(t0), vget_low_f32(t2));
        const float32x4_t c1 = vcombine_f32(vget_low_f32(t1), vget_low_f32(t3));
        const float32x4_t c2 =
            vcombine_f32(vget_high_f32(t0), vget_high_f32(t2));
        const float32x4_t c3 =
            vcombine_f32(vget_high_f32(t1), vget_high_f32(t3));

        vst1q_f32(dstBase + 0 * 32u + r, c0);
        vst1q_f32(dstBase + 1 * 32u + r, c1);
        vst1q_f32(dstBase + 2 * 32u + r, c2);
        vst1q_f32(dstBase + 3 * 32u + r, c3);
      }
    }
    for (; kk < kc; ++kk) {
      float *dst = packA + static_cast<size_t>(kk) * 32u;
      const float *src = A + kk;
      for (int r = 0; r < 32; ++r) {
        dst[r] = src[static_cast<size_t>(r) * lda];
      }
    }
  } else {
    for (int kk = 0; kk < kc; ++kk) {
      float *dst = packA + static_cast<size_t>(kk) * 32u;
      const float *src = A + kk;
      for (int r = 0; r < mr; ++r) {
        dst[r] = src[static_cast<size_t>(r) * lda];
      }
      for (int r = mr; r < 32; ++r) {
        dst[r] = 0.0f;
      }
    }
  }
}

// 打包 B 的 kc x nr 子面板为行主序条带 packB[kk][0..31]（nr <= 32）
inline void packPanelB32(int kc, int nr, const float *B, int ldb,
                         float *packB) {
  if (nr == 32) {
    for (int kk = 0; kk < kc; ++kk) {
      std::memcpy(packB + static_cast<size_t>(kk) * 32u,
                  B + static_cast<size_t>(kk) * ldb, 32u * sizeof(float));
    }
  } else {
    for (int kk = 0; kk < kc; ++kk) {
      float *dst = packB + static_cast<size_t>(kk) * 32u;
      std::memcpy(dst, B + static_cast<size_t>(kk) * ldb,
                  static_cast<size_t>(nr) * sizeof(float));
      for (int c = nr; c < 32; ++c) {
        dst[c] = 0.0f;
      }
    }
  }
}

void amxGemmFP32(int M, int N, int K, const float *A, int lda, const float *B,
                 int ldb, float *C, int ldc) {
  if (M <= 0 || N <= 0 || K <= 0)
    return;

  // 若 K 较大则分块为 kChunk=256；通常 2D 卷积 (K=160/240) 单轮即覆盖全 K，Z 寄存器零退出重加载
  constexpr int kChunkK = 256;
  const int nTiles = (N + 31) / 32;
  const int mTiles = (M + 31) / 32;
  const int kcMax = std::min(K, kChunkK);

  thread_local AlignedFloatBuffer packedABuf, packedBBuf;
  float *packAAll = packedABuf.ensure(static_cast<size_t>(mTiles) * kcMax * 32u);
  float *packBAll = packedBBuf.ensure(static_cast<size_t>(nTiles) * kcMax * 32u);

  alignas(128) float zRowPair[32];
  AMXScope scope;

  for (int k0 = 0; k0 < K; k0 += kChunkK) {
    const int kc = std::min(kChunkK, K - k0);
    const bool firstKBlock = (k0 == 0);

    // 预打包当前 K 切片的 A 面板与 B 面板（各自只打包一次）
    for (int mt = 0; mt < mTiles; ++mt) {
      int m0 = mt * 32;
      int mr = std::min(32, M - m0);
      packPanelA32(mr, kc, A + static_cast<size_t>(m0) * lda + k0, lda,
                   packAAll + static_cast<size_t>(mt) * kc * 32u);
    }
    for (int nt = 0; nt < nTiles; ++nt) {
      int n0 = nt * 32;
      int nr = std::min(32, N - n0);
      packPanelB32(kc, nr, B + static_cast<size_t>(k0) * ldb + n0, ldb,
                   packBAll + static_cast<size_t>(nt) * kc * 32u);
    }

    for (int mt = 0; mt < mTiles; ++mt) {
      const int m0 = mt * 32;
      const int mr = std::min(32, M - m0);
      const float *pA = packAAll + static_cast<size_t>(mt) * kc * 32u;

      for (int nt = 0; nt < nTiles; ++nt) {
        const int n0 = nt * 32;
        const int nr = std::min(32, N - n0);
        const float *pB = packBAll + static_cast<size_t>(nt) * kc * 32u;

        // 若是后续 K 块，先把 C 中旧块加载进 Z[0..3]
        if (!firstKBlock) {
          const int topRows = std::min(16, mr);
          for (int rr = 0; rr < topRows; ++rr) {
            const float *cPtr = C + static_cast<size_t>(m0 + rr) * ldc + n0;
            if (nr == 32 && isAligned128(cPtr)) {
              amx_ldz(amx_ldst_z(cPtr, static_cast<uint32_t>(rr * 4), true));
            } else {
              std::memcpy(zRowPair, cPtr, static_cast<size_t>(nr) * sizeof(float));
              amx_ldz(amx_ldst_z(zRowPair, static_cast<uint32_t>(rr * 4), true));
            }
          }
          for (int rr = 16; rr < mr; ++rr) {
            const float *cPtr = C + static_cast<size_t>(m0 + rr) * ldc + n0;
            if (nr == 32 && isAligned128(cPtr)) {
              amx_ldz(amx_ldst_z(cPtr, static_cast<uint32_t>((rr - 16) * 4 + 2), true));
            } else {
              std::memcpy(zRowPair, cPtr, static_cast<size_t>(nr) * sizeof(float));
              amx_ldz(amx_ldst_z(zRowPair, static_cast<uint32_t>((rr - 16) * 4 + 2), true));
            }
          }
        }

        // 微内核核心循环：4 个 16x16 Z-tile 同步外积，4 路 K 展开用满 X[0..7]/Y[0..7] 寄存器池
        {
          amx_ldy(amx_ldst_xy(pA, 0, true));
          amx_ldx(amx_ldst_xy(pB, 0, true));
          amx_fma32(amx_fma_op(0, 0, 0, false, firstKBlock));
          amx_fma32(amx_fma_op(1, 64, 0, false, firstKBlock));
          amx_fma32(amx_fma_op(2, 0, 64, false, firstKBlock));
          amx_fma32(amx_fma_op(3, 64, 64, false, firstKBlock));
        }

        int kk = 1;
        for (; kk + 4 <= kc; kk += 4) {
          const float *pa0 = pA + static_cast<size_t>(kk) * 32u;
          const float *pb0 = pB + static_cast<size_t>(kk) * 32u;

          amx_ldy(amx_ldst_xy(pa0 + 0 * 32u, 0, true));
          amx_ldy(amx_ldst_xy(pa0 + 1 * 32u, 2, true));
          amx_ldy(amx_ldst_xy(pa0 + 2 * 32u, 4, true));
          amx_ldy(amx_ldst_xy(pa0 + 3 * 32u, 6, true));
          amx_ldx(amx_ldst_xy(pb0 + 0 * 32u, 0, true));
          amx_ldx(amx_ldst_xy(pb0 + 1 * 32u, 2, true));
          amx_ldx(amx_ldst_xy(pb0 + 2 * 32u, 4, true));
          amx_ldx(amx_ldst_xy(pb0 + 3 * 32u, 6, true));

          amx_fma32(amx_fma_op(0, 0, 0, false, false));
          amx_fma32(amx_fma_op(1, 64, 0, false, false));
          amx_fma32(amx_fma_op(2, 0, 64, false, false));
          amx_fma32(amx_fma_op(3, 64, 64, false, false));

          amx_fma32(amx_fma_op(0, 128, 128, false, false));
          amx_fma32(amx_fma_op(1, 192, 128, false, false));
          amx_fma32(amx_fma_op(2, 128, 192, false, false));
          amx_fma32(amx_fma_op(3, 192, 192, false, false));

          amx_fma32(amx_fma_op(0, 256, 256, false, false));
          amx_fma32(amx_fma_op(1, 320, 256, false, false));
          amx_fma32(amx_fma_op(2, 256, 320, false, false));
          amx_fma32(amx_fma_op(3, 320, 320, false, false));

          amx_fma32(amx_fma_op(0, 384, 384, false, false));
          amx_fma32(amx_fma_op(1, 448, 384, false, false));
          amx_fma32(amx_fma_op(2, 384, 448, false, false));
          amx_fma32(amx_fma_op(3, 448, 448, false, false));
        }

        for (; kk < kc; ++kk) {
          amx_ldy(amx_ldst_xy(pA + static_cast<size_t>(kk) * 32u, 0, true));
          amx_ldx(amx_ldst_xy(pB + static_cast<size_t>(kk) * 32u, 0, true));
          amx_fma32(amx_fma_op(0, 0, 0, false, false));
          amx_fma32(amx_fma_op(1, 64, 0, false, false));
          amx_fma32(amx_fma_op(2, 0, 64, false, false));
          amx_fma32(amx_fma_op(3, 64, 64, false, false));
        }

        // 将 Z 中 32x32 结果写回 C
        const int topRows = std::min(16, mr);
        for (int rr = 0; rr < topRows; ++rr) {
          float *cPtr = C + static_cast<size_t>(m0 + rr) * ldc + n0;
          if (nr == 32 && isAligned128(cPtr)) {
            amx_stz(amx_ldst_z(cPtr, static_cast<uint32_t>(rr * 4), true));
          } else {
            amx_stz(amx_ldst_z(zRowPair, static_cast<uint32_t>(rr * 4), true));
            std::memcpy(cPtr, zRowPair, static_cast<size_t>(nr) * sizeof(float));
          }
        }
        for (int rr = 16; rr < mr; ++rr) {
          float *cPtr = C + static_cast<size_t>(m0 + rr) * ldc + n0;
          if (nr == 32 && isAligned128(cPtr)) {
            amx_stz(amx_ldst_z(cPtr, static_cast<uint32_t>((rr - 16) * 4 + 2), true));
          } else {
            amx_stz(amx_ldst_z(zRowPair, static_cast<uint32_t>((rr - 16) * 4 + 2), true));
            std::memcpy(cPtr, zRowPair, static_cast<size_t>(nr) * sizeof(float));
          }
        }
      }
    }
  }
}

void amxMixAudioChannels(int inSamples, const float *channels6,
                         const float mixMatrix[12], float *outLeft,
                         float *outRight) {
  if (inSamples <= 0)
    return;
  if (inSamples < 4096) {
    getNEONOps().mixAudioChannels(inSamples, channels6, mixMatrix, outLeft,
                                  outRight);
    return;
  }

  alignas(64) float yCh[6][16]{};
  for (int ch = 0; ch < 6; ++ch) {
    yCh[ch][0] = mixMatrix[ch];
    yCh[ch][1] = mixMatrix[6 + ch];
  }

  alignas(128) float stageX[32];
  alignas(128) float tmpL[32], tmpR[32];

  const float *chs[6];
  for (int c = 0; c < 6; ++c) {
    chs[c] = channels6 + static_cast<size_t>(c) * inSamples;
  }

  int i = 0;
  {
    AMXScope scope;
    for (int c = 0; c < 6; ++c) {
      amx_ldy(amx_ldst_xy(yCh[c], static_cast<uint32_t>(c)));
    }

    for (; i + 32 <= inSamples; i += 32) {
      for (int c = 0; c < 6; ++c) {
        const float *p = chs[c] + i;
        if (!isAligned128(p)) {
          std::memcpy(stageX, p, 32 * sizeof(float));
          p = stageX;
        }
        amx_ldx(amx_ldst_xy(p, 0, true));
        uint32_t yOff = static_cast<uint32_t>(c) * 64u;
        bool skipZ = (c == 0);
        amx_fma32(amx_fma_op(0, 0, yOff, false, skipZ));
        amx_fma32(amx_fma_op(1, 64, yOff, false, skipZ));
      }

      if (isAligned128(outLeft + i)) {
        amx_stz(amx_ldst_z(outLeft + i, 0, true));
      } else {
        amx_stz(amx_ldst_z(tmpL, 0, true));
        std::memcpy(outLeft + i, tmpL, 32 * sizeof(float));
      }
      if (isAligned128(outRight + i)) {
        amx_stz(amx_ldst_z(outRight + i, 4, true));
      } else {
        amx_stz(amx_ldst_z(tmpR, 4, true));
        std::memcpy(outRight + i, tmpR, 32 * sizeof(float));
      }
    }
  }

  for (; i < inSamples; ++i) {
    outLeft[i] = mixMatrix[0] * chs[0][i] + mixMatrix[1] * chs[1][i] +
                 mixMatrix[2] * chs[2][i] + mixMatrix[3] * chs[3][i] +
                 mixMatrix[4] * chs[4][i] + mixMatrix[5] * chs[5][i];
    outRight[i] = mixMatrix[6] * chs[0][i] + mixMatrix[7] * chs[1][i] +
                  mixMatrix[8] * chs[2][i] + mixMatrix[9] * chs[3][i] +
                  mixMatrix[10] * chs[4][i] + mixMatrix[11] * chs[5][i];
  }
}

void amxResampleFIR(int outSamples, int taps, const float *inPadded,
                    const int *inOffsets, const float *coeffsPerOut,
                    float *out) {
  if (outSamples <= 0 || taps <= 0)
    return;
  if (static_cast<size_t>(outSamples) * static_cast<size_t>(taps) < 65536u) {
    getNEONOps().resampleFIR(outSamples, taps, inPadded, inOffsets,
                             coeffsPerOut, out);
    return;
  }

  alignas(128) float xBuf[64], wBuf[64];
  alignas(128) float zOut[4][16];

  int i = 0;
  if (taps >= 16) {
    AMXScope scope;

    // 4 输出样本交错入 Z[0..3]
    for (; i + 4 <= outSamples; i += 4) {
      int t = 0;
      bool first16 = true;
      for (; t + 16 <= taps; t += 16) {
        for (int s = 0; s < 4; ++s) {
          const float *px = inPadded + inOffsets[i + s] + t;
          const float *pw =
              coeffsPerOut + static_cast<size_t>(i + s) * taps + t;
          float *xb = xBuf + s * 16;
          float *wb = wBuf + s * 16;
          vst1q_f32(xb + 0, vld1q_f32(px + 0));
          vst1q_f32(xb + 4, vld1q_f32(px + 4));
          vst1q_f32(xb + 8, vld1q_f32(px + 8));
          vst1q_f32(xb + 12, vld1q_f32(px + 12));
          vst1q_f32(wb + 0, vld1q_f32(pw + 0));
          vst1q_f32(wb + 4, vld1q_f32(pw + 4));
          vst1q_f32(wb + 8, vld1q_f32(pw + 8));
          vst1q_f32(wb + 12, vld1q_f32(pw + 12));
        }

        amx_ldx(amx_ldst_xy(xBuf + 0, 0, true));
        amx_ldx(amx_ldst_xy(xBuf + 32, 2, true));
        amx_ldy(amx_ldst_xy(wBuf + 0, 0, true));
        amx_ldy(amx_ldst_xy(wBuf + 32, 2, true));

        amx_fma32(amx_fma_op(0, 0, 0, true, first16));
        amx_fma32(amx_fma_op(1, 64, 64, true, first16));
        amx_fma32(amx_fma_op(2, 128, 128, true, first16));
        amx_fma32(amx_fma_op(3, 192, 192, true, first16));
        first16 = false;
      }

      amx_stz(amx_ldst_z(zOut[0], 0, true));
      amx_stz(amx_ldst_z(zOut[2], 2, true));

      for (int s = 0; s < 4; ++s) {
        float32x4_t acc = vaddq_f32(vaddq_f32(vld1q_f32(zOut[s] + 0),
                                              vld1q_f32(zOut[s] + 4)),
                                    vaddq_f32(vld1q_f32(zOut[s] + 8),
                                              vld1q_f32(zOut[s] + 12)));
        float sum = vaddvq_f32(acc);
        const float *px = inPadded + inOffsets[i + s];
        const float *pw = coeffsPerOut + static_cast<size_t>(i + s) * taps;
        for (int tt = t; tt < taps; ++tt) {
          sum += px[tt] * pw[tt];
        }
        out[i + s] = sum;
      }
    }
  }

  for (; i < outSamples; ++i) {
    const float *px = inPadded + inOffsets[i];
    const float *pw = coeffsPerOut + static_cast<size_t>(i) * taps;
    float32x4_t acc = vdupq_n_f32(0.0f);
    int t = 0;
    for (; t + 4 <= taps; t += 4) {
      acc = vfmaq_f32(acc, vld1q_f32(px + t), vld1q_f32(pw + t));
    }
    float sum = vaddvq_f32(acc);
    for (; t < taps; ++t) {
      sum += px[t] * pw[t];
    }
    out[i] = sum;
  }
}

} // namespace

const AccelOps &getAMXDirectOps() {
  static const AccelOps ops{
      amxGenerateAffineGrid, amxBlendLayersAlpha, amxApplyColorMatrixSoA,
      amxGemmFP32,           amxMixAudioChannels, amxResampleFIR,
  };
  return ops;
}

#else

const AccelOps &getAMXDirectOps() { return getNEONOps(); }

#endif // defined(__APPLE__) && defined(__aarch64__)

} // namespace Core::Accel
