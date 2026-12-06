#include "AccelBackend.h"
#include <algorithm>
#include <cmath>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

namespace Core::Accel {

#ifdef __ARM_NEON

namespace {

void neonGenerateAffineGrid(int rows, int cols, const float *pa,
                            const float *pc, const float *refX,
                            const float *refY, int32_t *outTexX,
                            int32_t *outTexY) {
  static constexpr float kBaseIdx[16] = {0.0f, 1.0f, 2.0f,  3.0f,  4.0f,  5.0f,
                                         6.0f, 7.0f, 8.0f,  9.0f, 10.0f, 11.0f,
                                         12.0f, 13.0f, 14.0f, 15.0f};
  const float32x4_t vBase0 = vld1q_f32(kBaseIdx + 0);
  const float32x4_t vBase1 = vld1q_f32(kBaseIdx + 4);
  const float32x4_t vBase2 = vld1q_f32(kBaseIdx + 8);
  const float32x4_t vBase3 = vld1q_f32(kBaseIdx + 12);
  const float32x4_t vStep4 = vdupq_n_f32(4.0f);
  const float32x4_t vStep16 = vdupq_n_f32(16.0f);

  for (int r = 0; r < rows; ++r) {
    const float a = pa[r];
    const float cCoef = pc[r];
    const float rx = refX[r];
    const float ry = refY[r];
    const float32x4_t vA = vdupq_n_f32(a);
    const float32x4_t vC = vdupq_n_f32(cCoef);
    const float32x4_t vRx = vdupq_n_f32(rx);
    const float32x4_t vRy = vdupq_n_f32(ry);

    int32_t *dstX = outTexX + static_cast<size_t>(r) * cols;
    int32_t *dstY = outTexY + static_cast<size_t>(r) * cols;

    float32x4_t vCol0 = vBase0;
    float32x4_t vCol1 = vBase1;
    float32x4_t vCol2 = vBase2;
    float32x4_t vCol3 = vBase3;
    int col = 0;
    // 16 列四路展开以消除迭代间坐标累加的数据依赖延迟
    for (; col + 16 <= cols; col += 16) {
      vst1q_s32(dstX + col + 0, vcvtmq_s32_f32(vfmaq_f32(vRx, vA, vCol0)));
      vst1q_s32(dstX + col + 4, vcvtmq_s32_f32(vfmaq_f32(vRx, vA, vCol1)));
      vst1q_s32(dstX + col + 8, vcvtmq_s32_f32(vfmaq_f32(vRx, vA, vCol2)));
      vst1q_s32(dstX + col + 12, vcvtmq_s32_f32(vfmaq_f32(vRx, vA, vCol3)));
      vst1q_s32(dstY + col + 0, vcvtmq_s32_f32(vfmaq_f32(vRy, vC, vCol0)));
      vst1q_s32(dstY + col + 4, vcvtmq_s32_f32(vfmaq_f32(vRy, vC, vCol1)));
      vst1q_s32(dstY + col + 8, vcvtmq_s32_f32(vfmaq_f32(vRy, vC, vCol2)));
      vst1q_s32(dstY + col + 12, vcvtmq_s32_f32(vfmaq_f32(vRy, vC, vCol3)));
      vCol0 = vaddq_f32(vCol0, vStep16);
      vCol1 = vaddq_f32(vCol1, vStep16);
      vCol2 = vaddq_f32(vCol2, vStep16);
      vCol3 = vaddq_f32(vCol3, vStep16);
    }
    for (; col + 4 <= cols; col += 4) {
      vst1q_s32(dstX + col, vcvtmq_s32_f32(vfmaq_f32(vRx, vA, vCol0)));
      vst1q_s32(dstY + col, vcvtmq_s32_f32(vfmaq_f32(vRy, vC, vCol0)));
      vCol0 = vaddq_f32(vCol0, vStep4);
    }
    for (; col < cols; ++col) {
      const float fc = static_cast<float>(col);
      dstX[col] = static_cast<int32_t>(std::floor(std::fmaf(a, fc, rx)));
      dstY[col] = static_cast<int32_t>(std::floor(std::fmaf(cCoef, fc, ry)));
    }
  }
}

void neonBlendLayersAlpha(size_t count, const int16_t *top, const int16_t *bot,
                          const int16_t *eva, const int16_t *evb,
                          int16_t *out) {
  const int16x8_t vZero = vdupq_n_s16(0);
  const int16x8_t vMax = vdupq_n_s16(255);

  size_t i = 0;
  for (; i + 16 <= count; i += 16) {
    int16x8_t t0 = vld1q_s16(top + i);
    int16x8_t t1 = vld1q_s16(top + i + 8);
    int16x8_t b0 = vld1q_s16(bot + i);
    int16x8_t b1 = vld1q_s16(bot + i + 8);
    int16x8_t ea0 = vld1q_s16(eva + i);
    int16x8_t ea1 = vld1q_s16(eva + i + 8);
    int16x8_t eb0 = vld1q_s16(evb + i);
    int16x8_t eb1 = vld1q_s16(evb + i + 8);

    int16x8_t s0 = vmlaq_s16(vmulq_s16(t0, ea0), b0, eb0);
    int16x8_t s1 = vmlaq_s16(vmulq_s16(t1, ea1), b1, eb1);
    s0 = vminq_s16(vmaxq_s16(vshrq_n_s16(s0, 4), vZero), vMax);
    s1 = vminq_s16(vmaxq_s16(vshrq_n_s16(s1, 4), vZero), vMax);

    vst1q_s16(out + i, s0);
    vst1q_s16(out + i + 8, s1);
  }
  for (; i + 8 <= count; i += 8) {
    int16x8_t s0 = vmlaq_s16(vmulq_s16(vld1q_s16(top + i), vld1q_s16(eva + i)),
                             vld1q_s16(bot + i), vld1q_s16(evb + i));
    s0 = vminq_s16(vmaxq_s16(vshrq_n_s16(s0, 4), vZero), vMax);
    vst1q_s16(out + i, s0);
  }
  for (; i < count; ++i) {
    int32_t v = (static_cast<int32_t>(top[i]) * eva[i] +
                 static_cast<int32_t>(bot[i]) * evb[i]) >>
                4;
    out[i] = static_cast<int16_t>(std::clamp(v, 0, 255));
  }
}

void neonApplyColorMatrixSoA(size_t pixelCount, const float *inR,
                             const float *inG, const float *inB,
                             const float mat3x3[9], const float bias[3],
                             float *outR, float *outG, float *outB) {
  const float32x4_t m00 = vdupq_n_f32(mat3x3[0]), m01 = vdupq_n_f32(mat3x3[1]),
                    m02 = vdupq_n_f32(mat3x3[2]);
  const float32x4_t m10 = vdupq_n_f32(mat3x3[3]), m11 = vdupq_n_f32(mat3x3[4]),
                    m12 = vdupq_n_f32(mat3x3[5]);
  const float32x4_t m20 = vdupq_n_f32(mat3x3[6]), m21 = vdupq_n_f32(mat3x3[7]),
                    m22 = vdupq_n_f32(mat3x3[8]);
  const float32x4_t b0 = vdupq_n_f32(bias[0]), b1 = vdupq_n_f32(bias[1]),
                    b2 = vdupq_n_f32(bias[2]);
  const float32x4_t vZero = vdupq_n_f32(0.0f);
  const float32x4_t vOne = vdupq_n_f32(1.0f);

  size_t i = 0;
  for (; i + 8 <= pixelCount; i += 8) {
    float32x4_t r0 = vld1q_f32(inR + i), r1 = vld1q_f32(inR + i + 4);
    float32x4_t g0 = vld1q_f32(inG + i), g1 = vld1q_f32(inG + i + 4);
    float32x4_t bIn0 = vld1q_f32(inB + i), bIn1 = vld1q_f32(inB + i + 4);

    float32x4_t or0 = vfmaq_f32(vfmaq_f32(vfmaq_f32(b0, m00, r0), m01, g0), m02, bIn0);
    float32x4_t or1 = vfmaq_f32(vfmaq_f32(vfmaq_f32(b0, m00, r1), m01, g1), m02, bIn1);
    float32x4_t og0 = vfmaq_f32(vfmaq_f32(vfmaq_f32(b1, m10, r0), m11, g0), m12, bIn0);
    float32x4_t og1 = vfmaq_f32(vfmaq_f32(vfmaq_f32(b1, m10, r1), m11, g1), m12, bIn1);
    float32x4_t ob0 = vfmaq_f32(vfmaq_f32(vfmaq_f32(b2, m20, r0), m21, g0), m22, bIn0);
    float32x4_t ob1 = vfmaq_f32(vfmaq_f32(vfmaq_f32(b2, m20, r1), m21, g1), m22, bIn1);

    vst1q_f32(outR + i, vminq_f32(vmaxq_f32(or0, vZero), vOne));
    vst1q_f32(outR + i + 4, vminq_f32(vmaxq_f32(or1, vZero), vOne));
    vst1q_f32(outG + i, vminq_f32(vmaxq_f32(og0, vZero), vOne));
    vst1q_f32(outG + i + 4, vminq_f32(vmaxq_f32(og1, vZero), vOne));
    vst1q_f32(outB + i, vminq_f32(vmaxq_f32(ob0, vZero), vOne));
    vst1q_f32(outB + i + 4, vminq_f32(vmaxq_f32(ob1, vZero), vOne));
  }
  for (; i < pixelCount; ++i) {
    float r = inR[i], g = inG[i], b = inB[i];
    outR[i] = std::clamp(mat3x3[0] * r + mat3x3[1] * g + mat3x3[2] * b + bias[0], 0.0f, 1.0f);
    outG[i] = std::clamp(mat3x3[3] * r + mat3x3[4] * g + mat3x3[5] * b + bias[1], 0.0f, 1.0f);
    outB[i] = std::clamp(mat3x3[6] * r + mat3x3[7] * g + mat3x3[8] * b + bias[2], 0.0f, 1.0f);
  }
}

void neonGemmFP32(int M, int N, int K, const float *A, int lda, const float *B,
                  int ldb, float *C, int ldc) {
  for (int i = 0; i < M; ++i) {
    std::fill_n(C + static_cast<size_t>(i) * ldc, N, 0.0f);
  }

  constexpr int kTileK = 64;
  constexpr int kTileN = 64;

  for (int k0 = 0; k0 < K; k0 += kTileK) {
    const int kEnd = std::min(K, k0 + kTileK);
    for (int j0 = 0; j0 < N; j0 += kTileN) {
      const int jEnd = std::min(N, j0 + kTileN);

      int i = 0;
      // 4x8 NEON 微内核
      for (; i + 4 <= M; i += 4) {
        const float *a0 = A + static_cast<size_t>(i + 0) * lda;
        const float *a1 = A + static_cast<size_t>(i + 1) * lda;
        const float *a2 = A + static_cast<size_t>(i + 2) * lda;
        const float *a3 = A + static_cast<size_t>(i + 3) * lda;
        float *c0 = C + static_cast<size_t>(i + 0) * ldc;
        float *c1 = C + static_cast<size_t>(i + 1) * ldc;
        float *c2 = C + static_cast<size_t>(i + 2) * ldc;
        float *c3 = C + static_cast<size_t>(i + 3) * ldc;

        int j = j0;
        for (; j + 8 <= jEnd; j += 8) {
          float32x4_t c00 = vld1q_f32(c0 + j), c01 = vld1q_f32(c0 + j + 4);
          float32x4_t c10 = vld1q_f32(c1 + j), c11 = vld1q_f32(c1 + j + 4);
          float32x4_t c20 = vld1q_f32(c2 + j), c21 = vld1q_f32(c2 + j + 4);
          float32x4_t c30 = vld1q_f32(c3 + j), c31 = vld1q_f32(c3 + j + 4);

          for (int k = k0; k < kEnd; ++k) {
            const float *bPtr = B + static_cast<size_t>(k) * ldb + j;
            float32x4_t b0 = vld1q_f32(bPtr);
            float32x4_t b1 = vld1q_f32(bPtr + 4);

            c00 = vfmaq_n_f32(c00, b0, a0[k]);
            c01 = vfmaq_n_f32(c01, b1, a0[k]);
            c10 = vfmaq_n_f32(c10, b0, a1[k]);
            c11 = vfmaq_n_f32(c11, b1, a1[k]);
            c20 = vfmaq_n_f32(c20, b0, a2[k]);
            c21 = vfmaq_n_f32(c21, b1, a2[k]);
            c30 = vfmaq_n_f32(c30, b0, a3[k]);
            c31 = vfmaq_n_f32(c31, b1, a3[k]);
          }

          vst1q_f32(c0 + j, c00);
          vst1q_f32(c0 + j + 4, c01);
          vst1q_f32(c1 + j, c10);
          vst1q_f32(c1 + j + 4, c11);
          vst1q_f32(c2 + j, c20);
          vst1q_f32(c2 + j + 4, c21);
          vst1q_f32(c3 + j, c30);
          vst1q_f32(c3 + j + 4, c31);
        }

        // 尾部列（< 8 列）
        for (int k = k0; k < kEnd; ++k) {
          const float *bPtr = B + static_cast<size_t>(k) * ldb;
          const float av0 = a0[k], av1 = a1[k], av2 = a2[k], av3 = a3[k];
          for (int jj = j; jj < jEnd; ++jj) {
            const float bv = bPtr[jj];
            c0[jj] += av0 * bv;
            c1[jj] += av1 * bv;
            c2[jj] += av2 * bv;
            c3[jj] += av3 * bv;
          }
        }
      }

      // 尾部行（< 4 行）
      for (; i < M; ++i) {
        const float *aRow = A + static_cast<size_t>(i) * lda;
        float *cRow = C + static_cast<size_t>(i) * ldc;
        int j = j0;
        for (; j + 4 <= jEnd; j += 4) {
          float32x4_t acc = vld1q_f32(cRow + j);
          for (int k = k0; k < kEnd; ++k) {
            acc = vfmaq_n_f32(acc, vld1q_f32(B + static_cast<size_t>(k) * ldb + j),
                              aRow[k]);
          }
          vst1q_f32(cRow + j, acc);
        }
        for (int k = k0; k < kEnd; ++k) {
          const float aik = aRow[k];
          const float *bPtr = B + static_cast<size_t>(k) * ldb;
          for (int jj = j; jj < jEnd; ++jj) {
            cRow[jj] += aik * bPtr[jj];
          }
        }
      }
    }
  }
}

void neonMixAudioChannels(int inSamples, const float *channels6,
                          const float mixMatrix[12], float *outLeft,
                          float *outRight) {
  const float *ch0 = channels6 + static_cast<size_t>(0) * inSamples;
  const float *ch1 = channels6 + static_cast<size_t>(1) * inSamples;
  const float *ch2 = channels6 + static_cast<size_t>(2) * inSamples;
  const float *ch3 = channels6 + static_cast<size_t>(3) * inSamples;
  const float *ch4 = channels6 + static_cast<size_t>(4) * inSamples;
  const float *ch5 = channels6 + static_cast<size_t>(5) * inSamples;

  const float32x4_t l0 = vdupq_n_f32(mixMatrix[0]), l1 = vdupq_n_f32(mixMatrix[1]),
                    l2 = vdupq_n_f32(mixMatrix[2]), l3 = vdupq_n_f32(mixMatrix[3]),
                    l4 = vdupq_n_f32(mixMatrix[4]), l5 = vdupq_n_f32(mixMatrix[5]);
  const float32x4_t r0 = vdupq_n_f32(mixMatrix[6]), r1 = vdupq_n_f32(mixMatrix[7]),
                    r2 = vdupq_n_f32(mixMatrix[8]), r3 = vdupq_n_f32(mixMatrix[9]),
                    r4 = vdupq_n_f32(mixMatrix[10]), r5 = vdupq_n_f32(mixMatrix[11]);

  int i = 0;
  for (; i + 8 <= inSamples; i += 8) {
    float32x4_t s0a = vld1q_f32(ch0 + i), s0b = vld1q_f32(ch0 + i + 4);
    float32x4_t s1a = vld1q_f32(ch1 + i), s1b = vld1q_f32(ch1 + i + 4);
    float32x4_t s2a = vld1q_f32(ch2 + i), s2b = vld1q_f32(ch2 + i + 4);
    float32x4_t s3a = vld1q_f32(ch3 + i), s3b = vld1q_f32(ch3 + i + 4);
    float32x4_t s4a = vld1q_f32(ch4 + i), s4b = vld1q_f32(ch4 + i + 4);
    float32x4_t s5a = vld1q_f32(ch5 + i), s5b = vld1q_f32(ch5 + i + 4);

    float32x4_t accLa = vfmaq_f32(
        vfmaq_f32(vmulq_f32(l0, s0a), l1, s1a),
        l2, s2a);
    accLa = vfmaq_f32(vfmaq_f32(vfmaq_f32(accLa, l3, s3a), l4, s4a), l5, s5a);

    float32x4_t accLb = vfmaq_f32(
        vfmaq_f32(vmulq_f32(l0, s0b), l1, s1b),
        l2, s2b);
    accLb = vfmaq_f32(vfmaq_f32(vfmaq_f32(accLb, l3, s3b), l4, s4b), l5, s5b);

    float32x4_t accRa = vfmaq_f32(
        vfmaq_f32(vmulq_f32(r0, s0a), r1, s1a),
        r2, s2a);
    accRa = vfmaq_f32(vfmaq_f32(vfmaq_f32(accRa, r3, s3a), r4, s4a), r5, s5a);

    float32x4_t accRb = vfmaq_f32(
        vfmaq_f32(vmulq_f32(r0, s0b), r1, s1b),
        r2, s2b);
    accRb = vfmaq_f32(vfmaq_f32(vfmaq_f32(accRb, r3, s3b), r4, s4b), r5, s5b);

    vst1q_f32(outLeft + i, accLa);
    vst1q_f32(outLeft + i + 4, accLb);
    vst1q_f32(outRight + i, accRa);
    vst1q_f32(outRight + i + 4, accRb);
  }
  for (; i < inSamples; ++i) {
    outLeft[i] = mixMatrix[0] * ch0[i] + mixMatrix[1] * ch1[i] +
                 mixMatrix[2] * ch2[i] + mixMatrix[3] * ch3[i] +
                 mixMatrix[4] * ch4[i] + mixMatrix[5] * ch5[i];
    outRight[i] = mixMatrix[6] * ch0[i] + mixMatrix[7] * ch1[i] +
                  mixMatrix[8] * ch2[i] + mixMatrix[9] * ch3[i] +
                  mixMatrix[10] * ch4[i] + mixMatrix[11] * ch5[i];
  }
}

void neonResampleFIR(int outSamples, int taps, const float *inPadded,
                     const int *inOffsets, const float *coeffsPerOut,
                     float *out) {
  for (int i = 0; i < outSamples; ++i) {
    const float *x = inPadded + inOffsets[i];
    const float *w = coeffsPerOut + static_cast<size_t>(i) * taps;

    float32x4_t acc0 = vdupq_n_f32(0.0f);
    float32x4_t acc1 = vdupq_n_f32(0.0f);
    float32x4_t acc2 = vdupq_n_f32(0.0f);
    float32x4_t acc3 = vdupq_n_f32(0.0f);

    int t = 0;
    for (; t + 16 <= taps; t += 16) {
      acc0 = vfmaq_f32(acc0, vld1q_f32(x + t + 0), vld1q_f32(w + t + 0));
      acc1 = vfmaq_f32(acc1, vld1q_f32(x + t + 4), vld1q_f32(w + t + 4));
      acc2 = vfmaq_f32(acc2, vld1q_f32(x + t + 8), vld1q_f32(w + t + 8));
      acc3 = vfmaq_f32(acc3, vld1q_f32(x + t + 12), vld1q_f32(w + t + 12));
    }
    acc0 = vaddq_f32(vaddq_f32(acc0, acc1), vaddq_f32(acc2, acc3));
    for (; t + 4 <= taps; t += 4) {
      acc0 = vfmaq_f32(acc0, vld1q_f32(x + t), vld1q_f32(w + t));
    }
    float sum = vaddvq_f32(acc0);
    for (; t < taps; ++t) {
      sum += x[t] * w[t];
    }
    out[i] = sum;
  }
}

} // namespace

const AccelOps &getNEONOps() {
  static const AccelOps ops{
      neonGenerateAffineGrid, neonBlendLayersAlpha, neonApplyColorMatrixSoA,
      neonGemmFP32,           neonMixAudioChannels, neonResampleFIR,
  };
  return ops;
}

#else

const AccelOps &getNEONOps() { return getScalarOps(); }

#endif // __ARM_NEON

} // namespace Core::Accel
