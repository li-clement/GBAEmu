#include "AccelBackend.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>

namespace Core::Accel {

namespace {

void scalarGenerateAffineGrid(int rows, int cols, const float *pa,
                              const float *pc, const float *refX,
                              const float *refY, int32_t *outTexX,
                              int32_t *outTexY) {
  for (int r = 0; r < rows; ++r) {
    const float a = pa[r];
    const float cCoef = pc[r];
    const float rx = refX[r];
    const float ry = refY[r];
    int32_t *dstX = outTexX + static_cast<size_t>(r) * cols;
    int32_t *dstY = outTexY + static_cast<size_t>(r) * cols;
    for (int col = 0; col < cols; ++col) {
      const float fc = static_cast<float>(col);
      dstX[col] = static_cast<int32_t>(std::floor(std::fmaf(a, fc, rx)));
      dstY[col] = static_cast<int32_t>(std::floor(std::fmaf(cCoef, fc, ry)));
    }
  }
}

void scalarBlendLayersAlpha(size_t count, const int16_t *top,
                            const int16_t *bot, const int16_t *eva,
                            const int16_t *evb, int16_t *out) {
  for (size_t i = 0; i < count; ++i) {
    int32_t v = (static_cast<int32_t>(top[i]) * eva[i] +
                 static_cast<int32_t>(bot[i]) * evb[i]) >>
                4;
    if (v < 0)
      v = 0;
    else if (v > 255)
      v = 255;
    out[i] = static_cast<int16_t>(v);
  }
}

void scalarApplyColorMatrixSoA(size_t pixelCount, const float *inR,
                               const float *inG, const float *inB,
                               const float mat3x3[9], const float bias[3],
                               float *outR, float *outG, float *outB) {
  const float m00 = mat3x3[0], m01 = mat3x3[1], m02 = mat3x3[2];
  const float m10 = mat3x3[3], m11 = mat3x3[4], m12 = mat3x3[5];
  const float m20 = mat3x3[6], m21 = mat3x3[7], m22 = mat3x3[8];
  const float b0 = bias[0], b1 = bias[1], b2 = bias[2];

  for (size_t i = 0; i < pixelCount; ++i) {
    const float r = inR[i];
    const float g = inG[i];
    const float b = inB[i];
    float rr = m00 * r + m01 * g + m02 * b + b0;
    float gg = m10 * r + m11 * g + m12 * b + b1;
    float bb = m20 * r + m21 * g + m22 * b + b2;
    outR[i] = std::clamp(rr, 0.0f, 1.0f);
    outG[i] = std::clamp(gg, 0.0f, 1.0f);
    outB[i] = std::clamp(bb, 0.0f, 1.0f);
  }
}

void scalarGemmFP32(int M, int N, int K, const float *A, int lda,
                    const float *B, int ldb, float *C, int ldc) {
  for (int i = 0; i < M; ++i) {
    float *cRow = C + static_cast<size_t>(i) * ldc;
    std::fill_n(cRow, N, 0.0f);
    const float *aRow = A + static_cast<size_t>(i) * lda;
    for (int k = 0; k < K; ++k) {
      const float aik = aRow[k];
      const float *bRow = B + static_cast<size_t>(k) * ldb;
      for (int j = 0; j < N; ++j) {
        cRow[j] += aik * bRow[j];
      }
    }
  }
}

void scalarMixAudioChannels(int inSamples, const float *channels6,
                            const float mixMatrix[12], float *outLeft,
                            float *outRight) {
  const float *ch0 = channels6 + static_cast<size_t>(0) * inSamples;
  const float *ch1 = channels6 + static_cast<size_t>(1) * inSamples;
  const float *ch2 = channels6 + static_cast<size_t>(2) * inSamples;
  const float *ch3 = channels6 + static_cast<size_t>(3) * inSamples;
  const float *ch4 = channels6 + static_cast<size_t>(4) * inSamples;
  const float *ch5 = channels6 + static_cast<size_t>(5) * inSamples;

  for (int i = 0; i < inSamples; ++i) {
    const float s0 = ch0[i], s1 = ch1[i], s2 = ch2[i];
    const float s3 = ch3[i], s4 = ch4[i], s5 = ch5[i];
    outLeft[i] = mixMatrix[0] * s0 + mixMatrix[1] * s1 + mixMatrix[2] * s2 +
                 mixMatrix[3] * s3 + mixMatrix[4] * s4 + mixMatrix[5] * s5;
    outRight[i] = mixMatrix[6] * s0 + mixMatrix[7] * s1 + mixMatrix[8] * s2 +
                  mixMatrix[9] * s3 + mixMatrix[10] * s4 + mixMatrix[11] * s5;
  }
}

void scalarResampleFIR(int outSamples, int taps, const float *inPadded,
                       const int *inOffsets, const float *coeffsPerOut,
                       float *out) {
  for (int i = 0; i < outSamples; ++i) {
    const float *x = inPadded + inOffsets[i];
    const float *w = coeffsPerOut + static_cast<size_t>(i) * taps;
    float sum = 0.0f;
    for (int t = 0; t < taps; ++t) {
      sum += x[t] * w[t];
    }
    out[i] = sum;
  }
}

std::atomic<Backend> &activeBackendStorage() {
  static std::atomic<Backend> active{getDefaultBackend()};
  return active;
}

struct AtomicPerfCounters {
  std::atomic<uint64_t> amxTimeNs{0};
  std::atomic<uint64_t> amxCalls{0};
  std::atomic<uint64_t> neonTimeNs{0};
  std::atomic<uint64_t> neonCalls{0};
  std::atomic<uint64_t> scalarTimeNs{0};
  std::atomic<uint64_t> scalarCalls{0};
};

AtomicPerfCounters &perfCounters() {
  static AtomicPerfCounters counters;
  return counters;
}

} // namespace

const AccelOps &getScalarOps() {
  static const AccelOps ops{
      scalarGenerateAffineGrid, scalarBlendLayersAlpha,
      scalarApplyColorMatrixSoA, scalarGemmFP32,
      scalarMixAudioChannels,   scalarResampleFIR,
  };
  return ops;
}

void recordOpTime(Backend backend, bool isGemmOrConv, uint64_t elapsedNs) {
  if (!isBackendAvailable(backend)) {
    backend = getDefaultBackend();
  }
  auto &c = perfCounters();
  switch (backend) {
  case Backend::Scalar:
    c.scalarTimeNs.fetch_add(elapsedNs, std::memory_order_relaxed);
    c.scalarCalls.fetch_add(1, std::memory_order_relaxed);
    break;
  case Backend::NEON:
    c.neonTimeNs.fetch_add(elapsedNs, std::memory_order_relaxed);
    c.neonCalls.fetch_add(1, std::memory_order_relaxed);
    break;
  case Backend::Accelerate:
  case Backend::AMXDirect:
    c.amxTimeNs.fetch_add(elapsedNs, std::memory_order_relaxed);
    c.amxCalls.fetch_add(1, std::memory_order_relaxed);
    break;
  case Backend::Auto:
    if (isGemmOrConv && isBackendAvailable(Backend::Accelerate)) {
      c.amxTimeNs.fetch_add(elapsedNs, std::memory_order_relaxed);
      c.amxCalls.fetch_add(1, std::memory_order_relaxed);
    } else if (isBackendAvailable(Backend::NEON)) {
      c.neonTimeNs.fetch_add(elapsedNs, std::memory_order_relaxed);
      c.neonCalls.fetch_add(1, std::memory_order_relaxed);
    } else {
      c.scalarTimeNs.fetch_add(elapsedNs, std::memory_order_relaxed);
      c.scalarCalls.fetch_add(1, std::memory_order_relaxed);
    }
    break;
  }
}

PerfStats getPerfStats() {
  const auto &c = perfCounters();
  PerfStats stats;
  stats.amxTimeNs = c.amxTimeNs.load(std::memory_order_relaxed);
  stats.amxCalls = c.amxCalls.load(std::memory_order_relaxed);
  stats.neonTimeNs = c.neonTimeNs.load(std::memory_order_relaxed);
  stats.neonCalls = c.neonCalls.load(std::memory_order_relaxed);
  stats.scalarTimeNs = c.scalarTimeNs.load(std::memory_order_relaxed);
  stats.scalarCalls = c.scalarCalls.load(std::memory_order_relaxed);
  return stats;
}

void resetPerfStats() {
  auto &c = perfCounters();
  c.amxTimeNs.store(0, std::memory_order_relaxed);
  c.amxCalls.store(0, std::memory_order_relaxed);
  c.neonTimeNs.store(0, std::memory_order_relaxed);
  c.neonCalls.store(0, std::memory_order_relaxed);
  c.scalarTimeNs.store(0, std::memory_order_relaxed);
  c.scalarCalls.store(0, std::memory_order_relaxed);
}

void separableConv2D(Backend backend, int srcH, int srcW, int dstH, int dstW,
                     const float *src, const float *weightV,
                     const float *weightH, float *scratch, float *dst) {
  const AccelOps &ops = getOps(backend);
  const auto t0 = std::chrono::steady_clock::now();
  ops.gemmFP32(dstH, srcW, srcH, weightV, srcH, src, srcW, scratch, srcW);
  ops.gemmFP32(dstH, dstW, srcW, scratch, srcW, weightH, dstW, dst, dstW);
  const auto t1 = std::chrono::steady_clock::now();
  const uint64_t ns = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
  recordOpTime(backend, true, ns);
}

bool isBackendAvailable(Backend backend) {
  switch (backend) {
  case Backend::Scalar:
    return true;
  case Backend::NEON:
#ifdef __ARM_NEON
    return true;
#else
    return false;
#endif
  case Backend::Accelerate:
#ifdef __APPLE__
    return true;
#else
    return false;
#endif
  case Backend::AMXDirect:
#if defined(__APPLE__) && defined(__aarch64__)
    return true;
#else
    return false;
#endif
  case Backend::Auto:
    return true;
  }
  return false;
}

Backend getDefaultBackend() {
#if defined(__APPLE__) && defined(__aarch64__)
  return Backend::Auto;
#elif defined(__ARM_NEON)
  return Backend::NEON;
#else
  return Backend::Scalar;
#endif
}

Backend getActiveBackend() {
  return activeBackendStorage().load(std::memory_order_acquire);
}

void setActiveBackend(Backend backend) {
  if (!isBackendAvailable(backend)) {
    backend = getDefaultBackend();
  }
  activeBackendStorage().store(backend, std::memory_order_release);
}

const AccelOps &getAutoOps() {
  static const AccelOps ops = []() {
    const AccelOps &scalar = getScalarOps();
    const AccelOps &streamOps =
        isBackendAvailable(Backend::NEON) ? getNEONOps() : scalar;
    const AccelOps &gemmOps = isBackendAvailable(Backend::Accelerate)
                                  ? getAccelerateOps()
                                  : streamOps;
    AccelOps routed = streamOps;
    routed.gemmFP32 = gemmOps.gemmFP32;
    return routed;
  }();
  return ops;
}

const AccelOps &getOps(Backend backend) {
  if (!isBackendAvailable(backend)) {
    backend = getDefaultBackend();
  }
  switch (backend) {
  case Backend::Scalar:
    return getScalarOps();
  case Backend::NEON:
    return getNEONOps();
  case Backend::Accelerate:
    return getAccelerateOps();
  case Backend::AMXDirect:
    return getAMXDirectOps();
  case Backend::Auto:
    return getAutoOps();
  }
  return getScalarOps();
}

const AccelOps &getActiveOps() { return getOps(getActiveBackend()); }

const char *backendName(Backend backend) {
  switch (backend) {
  case Backend::Scalar:
    return "Scalar";
  case Backend::NEON:
    return "NEON";
  case Backend::Accelerate:
    return "Accelerate";
  case Backend::AMXDirect:
    return "AMXDirect";
  case Backend::Auto:
    return "Auto(AMX+NEON)";
  }
  return "Unknown";
}

} // namespace Core::Accel
