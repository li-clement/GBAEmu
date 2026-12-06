#include "../core/Accel/AccelBackend.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace Core::Accel;

namespace {

template <typename T> class AlignedVector {
public:
  explicit AlignedVector(size_t count, T initVal = T{}) : size_(count) {
    size_t bytes = std::max<size_t>(128, count * sizeof(T));
    void *p = nullptr;
    if (posix_memalign(&p, 128, bytes) == 0) {
      ptr_ = static_cast<T *>(p);
      std::fill_n(ptr_, count, initVal);
    }
  }
  ~AlignedVector() { std::free(ptr_); }
  AlignedVector(const AlignedVector &) = delete;
  AlignedVector &operator=(const AlignedVector &) = delete;

  T *data() { return ptr_; }
  const T *data() const { return ptr_; }
  size_t size() const { return size_; }

private:
  T *ptr_ = nullptr;
  size_t size_ = 0;
};

double elapsedMs(std::chrono::steady_clock::time_point t0,
                 std::chrono::steady_clock::time_point t1) {
  return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

volatile double gAccelSink = 0.0;

struct BenchResult {
  Backend backend;
  double totalMs;
  double perFrameUs;
  double gflops;
};

void printComparisonTable(const char *title, const std::vector<BenchResult> &res,
                          bool showGflops = false) {
  std::printf("\n=== %s ===\n", title);
  double scalarMs = res.front().totalMs;
  double neonMs = res.size() > 1 ? res[1].totalMs : scalarMs;
  for (const auto &r : res) {
    if (showGflops) {
      std::printf("  %-11s | 总耗时 = %8.2f ms | 单帧 = %7.2f us | "
                  "%6.2f GFLOPS | vs Scalar = %5.2fx | vs NEON = %5.2fx\n",
                  backendName(r.backend), r.totalMs, r.perFrameUs, r.gflops,
                  scalarMs / r.totalMs, neonMs / r.totalMs);
    } else {
      std::printf("  %-11s | 总耗时 = %8.2f ms | 单帧 = %7.2f us | "
                  "vs Scalar = %5.2fx | vs NEON = %5.2fx\n",
                  backendName(r.backend), r.totalMs, r.perFrameUs,
                  scalarMs / r.totalMs, neonMs / r.totalMs);
    }
  }
}

void benchAffineGrid(const std::vector<Backend> &backends) {
  constexpr int R = 160, C = 240, Iters = 1000;
  AlignedVector<float> pa(R), pc(R), rx(R), ry(R);
  AlignedVector<int32_t> outX(R * C), outY(R * C);
  for (int r = 0; r < R; ++r) {
    pa.data()[r] = 1.0f + 0.002f * r;
    pc.data()[r] = -0.15f + 0.001f * r;
    rx.data()[r] = 12.5f + r * 0.5f;
    ry.data()[r] = 4.25f + r * 0.75f;
  }

  std::vector<BenchResult> results;
  for (Backend b : backends) {
    const auto &ops = getOps(b);
    for (int w = 0; w < 20; ++w)
      ops.generateAffineGrid(R, C, pa.data(), pc.data(), rx.data(), ry.data(),
                             outX.data(), outY.data());
    auto t0 = std::chrono::steady_clock::now();
    for (int it = 0; it < Iters; ++it)
      ops.generateAffineGrid(R, C, pa.data(), pc.data(), rx.data(), ry.data(),
                             outX.data(), outY.data());
    auto t1 = std::chrono::steady_clock::now();
    double ms = elapsedMs(t0, t1);
    gAccelSink += outX.data()[R * C - 1] + outY.data()[0];
    results.push_back({b, ms, ms * 1000.0 / Iters, 0.0});
  }
  printComparisonTable("Bench A: PPU 仿射网格坐标生成 (160x240, 1000 帧)",
                       results);
}

void benchBlendAlpha(const std::vector<Backend> &backends) {
  constexpr size_t N = 3 * 38400; // RGB 3 平面整帧
  constexpr int Iters = 1000;
  AlignedVector<int16_t> top(N), bot(N), eva(N), evb(N), out(N);
  for (size_t i = 0; i < N; ++i) {
    top.data()[i] = static_cast<int16_t>((i * 7) & 0xFF);
    bot.data()[i] = static_cast<int16_t>((i * 13) & 0xFF);
    eva.data()[i] = static_cast<int16_t>(i % 17);
    evb.data()[i] = static_cast<int16_t>(16 - (i % 17));
  }

  std::vector<BenchResult> results;
  for (Backend b : backends) {
    const auto &ops = getOps(b);
    for (int w = 0; w < 20; ++w)
      ops.blendLayersAlpha(N, top.data(), bot.data(), eva.data(), evb.data(),
                           out.data());
    auto t0 = std::chrono::steady_clock::now();
    for (int it = 0; it < Iters; ++it)
      ops.blendLayersAlpha(N, top.data(), bot.data(), eva.data(), evb.data(),
                           out.data());
    auto t1 = std::chrono::steady_clock::now();
    double ms = elapsedMs(t0, t1);
    gAccelSink += out.data()[N - 1];
    results.push_back({b, ms, ms * 1000.0 / Iters, 0.0});
  }
  printComparisonTable("Bench B: PPU 图层 Alpha 混合 SoA (115,200 通道, 1000 帧)",
                       results);
}

void benchColorMatrix(const std::vector<Backend> &backends) {
  constexpr size_t N = 38400;
  constexpr int Iters = 1000;
  AlignedVector<float> inR(N), inG(N), inB(N), outR(N), outG(N), outB(N);
  for (size_t i = 0; i < N; ++i) {
    inR.data()[i] = static_cast<float>(i % 256) / 255.0f;
    inG.data()[i] = static_cast<float>((i * 3) % 256) / 255.0f;
    inB.data()[i] = static_cast<float>((i * 5) % 256) / 255.0f;
  }
  const float mat[9] = {0.82f, 0.14f, 0.04f, 0.07f, 0.76f,
                        0.17f, 0.03f, 0.15f, 0.82f};
  const float bias[3] = {0.01f, 0.005f, 0.01f};

  std::vector<BenchResult> results;
  for (Backend b : backends) {
    const auto &ops = getOps(b);
    for (int w = 0; w < 20; ++w)
      ops.applyColorMatrixSoA(N, inR.data(), inG.data(), inB.data(), mat, bias,
                              outR.data(), outG.data(), outB.data());
    auto t0 = std::chrono::steady_clock::now();
    for (int it = 0; it < Iters; ++it)
      ops.applyColorMatrixSoA(N, inR.data(), inG.data(), inB.data(), mat, bias,
                              outR.data(), outG.data(), outB.data());
    auto t1 = std::chrono::steady_clock::now();
    double ms = elapsedMs(t0, t1);
    gAccelSink += outR.data()[100] + outG.data()[200] + outB.data()[300];
    results.push_back({b, ms, ms * 1000.0 / Iters, 0.0});
  }
  printComparisonTable("Bench C: GBA LCD 3x3 色彩校正 SoA (38,400 像素, 1000 帧)",
                       results);
}

void benchSeparableConv(const std::vector<Backend> &backends) {
  constexpr int SH = 160, SW = 240, DH = 480, DW = 720;
  constexpr int Iters = 60;
  AlignedVector<float> src(3 * SH * SW), wV(DH * SH, 0.01f),
      wH(SW * DW, 0.01f), scratch(DH * SW), dst(3 * DH * DW);
  for (size_t i = 0; i < src.size(); ++i)
    src.data()[i] = static_cast<float>(i & 255) / 255.0f;

  // 单帧 3 通道 FLOPs: 3 * (2*DH*SW*SH + 2*DH*DW*SW)
  const double flopsPerFrame =
      3.0 * (2.0 * DH * SW * SH + 2.0 * DH * DW * SW);

  std::vector<BenchResult> results;
  for (Backend b : backends) {
    for (int w = 0; w < 3; ++w) {
      for (int ch = 0; ch < 3; ++ch) {
        separableConv2D(b, SH, SW, DH, DW, src.data() + ch * SH * SW, wV.data(),
                        wH.data(), scratch.data(), dst.data() + ch * DH * DW);
      }
    }
    auto t0 = std::chrono::steady_clock::now();
    for (int it = 0; it < Iters; ++it) {
      for (int ch = 0; ch < 3; ++ch) {
        separableConv2D(b, SH, SW, DH, DW, src.data() + ch * SH * SW, wV.data(),
                        wH.data(), scratch.data(), dst.data() + ch * DH * DW);
      }
    }
    auto t1 = std::chrono::steady_clock::now();
    double ms = elapsedMs(t0, t1);
    double gflops = (flopsPerFrame * Iters) / (ms * 1e6);
    gAccelSink += dst.data()[0] + dst.data()[DH * DW - 1];
    results.push_back({b, ms, ms * 1000.0 / Iters, gflops});
  }
  printComparisonTable(
      "Bench D: 2D 可分离卷积 3x 放大 (160x240 -> 480x720 RGB, 60 帧)", results,
      true);
}

void benchAudioMixAndFIR(const std::vector<Backend> &backends) {
  constexpr int InSamples = 2194, OutSamples = 735, Taps = 64, Iters = 1000;
  AlignedVector<float> ch6(6 * InSamples), outL(InSamples), outR(InSamples);
  AlignedVector<float> inPadL(InSamples + Taps + 64),
      inPadR(InSamples + Taps + 64), coeffs(OutSamples * Taps),
      firL(OutSamples), firR(OutSamples);
  std::vector<int> offsets(OutSamples);

  for (size_t i = 0; i < ch6.size(); ++i)
    ch6.data()[i] = static_cast<float>((i % 97) - 48) / 48.0f;
  for (size_t i = 0; i < coeffs.size(); ++i)
    coeffs.data()[i] = 1.0f / Taps;
  for (int i = 0; i < OutSamples; ++i)
    offsets[i] = (i * InSamples) / OutSamples;
  const float mix[12] = {0.25f, 0.25f, 0.25f, 0.25f, 0.5f, 0.0f,
                         0.25f, 0.25f, 0.25f, 0.25f, 0.0f, 0.5f};

  std::vector<BenchResult> results;
  for (Backend b : backends) {
    const auto &ops = getOps(b);
    for (int w = 0; w < 10; ++w) {
      ops.mixAudioChannels(InSamples, ch6.data(), mix, outL.data(),
                           outR.data());
      ops.resampleFIR(OutSamples, Taps, inPadL.data(), offsets.data(),
                      coeffs.data(), firL.data());
      ops.resampleFIR(OutSamples, Taps, inPadR.data(), offsets.data(),
                      coeffs.data(), firR.data());
    }
    auto t0 = std::chrono::steady_clock::now();
    for (int it = 0; it < Iters; ++it) {
      ops.mixAudioChannels(InSamples, ch6.data(), mix, outL.data(),
                           outR.data());
      ops.resampleFIR(OutSamples, Taps, inPadL.data(), offsets.data(),
                      coeffs.data(), firL.data());
      ops.resampleFIR(OutSamples, Taps, inPadR.data(), offsets.data(),
                      coeffs.data(), firR.data());
    }
    auto t1 = std::chrono::steady_clock::now();
    double ms = elapsedMs(t0, t1);
    gAccelSink += firL.data()[0] + firR.data()[OutSamples - 1];
    results.push_back({b, ms, ms * 1000.0 / Iters, 0.0});
  }
  printComparisonTable(
      "Bench E: APU 6声道混音 + 64-tap 多相 FIR 重采样 (2194->735x2, 1000 帧)",
      results);
}

} // namespace

int main() {
  std::vector<Backend> backends;
  for (Backend b : {Backend::Scalar, Backend::NEON, Backend::Accelerate,
                    Backend::AMXDirect, Backend::Auto}) {
    if (isBackendAvailable(b))
      backends.push_back(b);
  }

  std::printf("GBAEmu 硬件加速后端基准测试 (默认后端: %s)\n",
              backendName(getDefaultBackend()));
  benchAffineGrid(backends);
  benchBlendAlpha(backends);
  benchColorMatrix(backends);
  benchSeparableConv(backends);
  benchAudioMixAndFIR(backends);
  std::printf("\nSink checksum: %.6f\n", gAccelSink);
  return 0;
}
