#include "AccelBackend.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#ifdef __APPLE__
#include <Accelerate/Accelerate.h>
#endif
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

namespace Core::Accel {

#ifdef __APPLE__

namespace {

void accelGenerateAffineGrid(int rows, int cols, const float *pa,
                             const float *pc, const float *refX,
                             const float *refY, int32_t *outTexX,
                             int32_t *outTexY) {
  if (rows <= 0 || cols <= 0)
    return;

  thread_local std::vector<float> packA;
  thread_local std::vector<float> packB;
  thread_local std::vector<float> gridBuf;

  const size_t total = static_cast<size_t>(rows) * cols;
  packA.resize(static_cast<size_t>(rows) * 2u);
  packB.resize(2u * static_cast<size_t>(cols));
  gridBuf.resize(total);

  for (int c = 0; c < cols; ++c) {
    packB[c] = static_cast<float>(c);
    packB[static_cast<size_t>(cols) + c] = 1.0f;
  }

  auto convertToS32 = [&](const float *src, int32_t *dst) {
    size_t i = 0;
#ifdef __ARM_NEON
    for (; i + 4 <= total; i += 4) {
      vst1q_s32(dst + i, vcvtmq_s32_f32(vld1q_f32(src + i)));
    }
#endif
    for (; i < total; ++i) {
      dst[i] = static_cast<int32_t>(std::floor(src[i]));
    }
  };

  for (int r = 0; r < rows; ++r) {
    packA[static_cast<size_t>(r) * 2u + 0] = pa[r];
    packA[static_cast<size_t>(r) * 2u + 1] = refX[r];
  }
  cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, rows, cols, 2, 1.0f,
              packA.data(), 2, packB.data(), cols, 0.0f, gridBuf.data(), cols);
  convertToS32(gridBuf.data(), outTexX);

  for (int r = 0; r < rows; ++r) {
    packA[static_cast<size_t>(r) * 2u + 0] = pc[r];
    packA[static_cast<size_t>(r) * 2u + 1] = refY[r];
  }
  cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, rows, cols, 2, 1.0f,
              packA.data(), 2, packB.data(), cols, 0.0f, gridBuf.data(), cols);
  convertToS32(gridBuf.data(), outTexY);
}

void accelBlendLayersAlpha(size_t count, const int16_t *top, const int16_t *bot,
                           const int16_t *eva, const int16_t *evb,
                           int16_t *out) {
  if (count == 0)
    return;

  constexpr size_t kChunk = 4096;
  thread_local std::vector<float> fTop(kChunk), fBot(kChunk), fEa(kChunk),
      fEb(kChunk), fAcc(kChunk);

  const float inv16 = 0.0625f;
  const float minV = 0.0f;
  const float maxV = 255.0f;

  size_t offset = 0;
  while (offset < count) {
    size_t n = std::min(kChunk, count - offset);
    vDSP_Length len = static_cast<vDSP_Length>(n);

    vDSP_vflt16(top + offset, 1, fTop.data(), 1, len);
    vDSP_vflt16(bot + offset, 1, fBot.data(), 1, len);
    vDSP_vflt16(eva + offset, 1, fEa.data(), 1, len);
    vDSP_vflt16(evb + offset, 1, fEb.data(), 1, len);

    vDSP_vmul(fTop.data(), 1, fEa.data(), 1, fAcc.data(), 1, len);
    vDSP_vma(fBot.data(), 1, fEb.data(), 1, fAcc.data(), 1, fAcc.data(), 1,
             len);
    vDSP_vsmul(fAcc.data(), 1, &inv16, fAcc.data(), 1, len);
    vDSP_vclip(fAcc.data(), 1, &minV, &maxV, fAcc.data(), 1, len);
    vDSP_vfix16(fAcc.data(), 1, out + offset, 1, len);

    offset += n;
  }
}

void accelApplyColorMatrixSoA(size_t pixelCount, const float *inR,
                              const float *inG, const float *inB,
                              const float mat3x3[9], const float bias[3],
                              float *outR, float *outG, float *outB) {
  if (pixelCount == 0)
    return;

  constexpr size_t kChunk = 4096;
  thread_local std::vector<float> packIn(3u * kChunk);
  thread_local std::vector<float> packOut(3u * kChunk);
  const float minV = 0.0f;
  const float maxV = 1.0f;

  size_t offset = 0;
  while (offset < pixelCount) {
    size_t n = std::min(kChunk, pixelCount - offset);
    int nInt = static_cast<int>(n);

    std::memcpy(packIn.data() + 0 * n, inR + offset, n * sizeof(float));
    std::memcpy(packIn.data() + 1 * n, inG + offset, n * sizeof(float));
    std::memcpy(packIn.data() + 2 * n, inB + offset, n * sizeof(float));

    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, 3, nInt, 3, 1.0f,
                mat3x3, 3, packIn.data(), nInt, 0.0f, packOut.data(), nInt);

    vDSP_Length len = static_cast<vDSP_Length>(n);
    vDSP_vsadd(packOut.data() + 0 * n, 1, &bias[0], outR + offset, 1, len);
    vDSP_vsadd(packOut.data() + 1 * n, 1, &bias[1], outG + offset, 1, len);
    vDSP_vsadd(packOut.data() + 2 * n, 1, &bias[2], outB + offset, 1, len);

    vDSP_vclip(outR + offset, 1, &minV, &maxV, outR + offset, 1, len);
    vDSP_vclip(outG + offset, 1, &minV, &maxV, outG + offset, 1, len);
    vDSP_vclip(outB + offset, 1, &minV, &maxV, outB + offset, 1, len);

    offset += n;
  }
}

void accelGemmFP32(int M, int N, int K, const float *A, int lda, const float *B,
                   int ldb, float *C, int ldc) {
  if (M <= 0 || N <= 0 || K <= 0)
    return;
  cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, M, N, K, 1.0f, A, lda,
              B, ldb, 0.0f, C, ldc);
}

void accelMixAudioChannels(int inSamples, const float *channels6,
                           const float mixMatrix[12], float *outLeft,
                           float *outRight) {
  if (inSamples <= 0)
    return;
  thread_local std::vector<float> outBuf;
  outBuf.resize(2u * static_cast<size_t>(inSamples));

  cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, 2, inSamples, 6, 1.0f,
              mixMatrix, 6, channels6, inSamples, 0.0f, outBuf.data(),
              inSamples);

  std::memcpy(outLeft, outBuf.data(), static_cast<size_t>(inSamples) * sizeof(float));
  std::memcpy(outRight, outBuf.data() + inSamples,
              static_cast<size_t>(inSamples) * sizeof(float));
}

void accelResampleFIR(int outSamples, int taps, const float *inPadded,
                      const int *inOffsets, const float *coeffsPerOut,
                      float *out) {
  for (int i = 0; i < outSamples; ++i) {
    vDSP_dotpr(inPadded + inOffsets[i], 1,
               coeffsPerOut + static_cast<size_t>(i) * taps, 1, &out[i],
               static_cast<vDSP_Length>(taps));
  }
}

} // namespace

const AccelOps &getAccelerateOps() {
  static const AccelOps ops{
      accelGenerateAffineGrid, accelBlendLayersAlpha, accelApplyColorMatrixSoA,
      accelGemmFP32,           accelMixAudioChannels, accelResampleFIR,
  };
  return ops;
}

#else

const AccelOps &getAccelerateOps() { return getNEONOps(); }

#endif // __APPLE__

} // namespace Core::Accel
