#include "APU.h"
#include "Accel/AccelBackend.h"
#include "IORegisters.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

namespace Core {

namespace {

constexpr int kDutyTable[4][8] = {
    {0, 0, 0, 0, 0, 0, 0, 1}, // 12.5%
    {1, 0, 0, 0, 0, 0, 0, 1}, // 25%
    {1, 0, 0, 0, 0, 1, 1, 1}, // 50%
    {0, 1, 1, 1, 1, 1, 1, 0}, // 75%
};

constexpr int kNoiseDivisors[8] = {8, 16, 32, 48, 64, 80, 96, 112};

// 256 相位 x 64 抽头 Windowed-Sinc (Blackman) 抗混叠低通 FIR 系数表
using PolyphaseTable =
    std::array<std::array<float, APU::FIR_TAPS>, APU::POLYPHASE_COUNT>;

const PolyphaseTable &getPolyphaseTable() {
  static const PolyphaseTable table = []() {
    PolyphaseTable t{};
    // 截止频率按 44.1 kHz 奈奎斯特的 0.9x（相对 131,072 Hz），保留 19.8 kHz 内有效信号，强抑混叠镜像
    const double fc =
        (0.45 * static_cast<double>(APU::SAMPLE_RATE_HZ)) /
        static_cast<double>(APU::INTERNAL_RATE_HZ);
    constexpr int half = (APU::FIR_TAPS / 2) - 1; // 31

    for (int p = 0; p < APU::POLYPHASE_COUNT; ++p) {
      const double mu =
          static_cast<double>(p) / static_cast<double>(APU::POLYPHASE_COUNT);
      double sum = 0.0;
      double tmp[APU::FIR_TAPS];

      for (int tap = 0; tap < APU::FIR_TAPS; ++tap) {
        const double d = static_cast<double>(tap - half) - mu;
        const double sincVal =
            (std::abs(d) < 1e-12)
                ? (2.0 * fc)
                : (std::sin(2.0 * M_PI * fc * d) / (M_PI * d));

        // 对称 Blackman 窗
        double u = (static_cast<double>(tap) - mu) /
                   static_cast<double>(APU::FIR_TAPS - 1);
        u = std::clamp(u, 0.0, 1.0);
        const double win = 0.42 - 0.5 * std::cos(2.0 * M_PI * u) +
                           0.08 * std::cos(4.0 * M_PI * u);
        tmp[tap] = sincVal * win;
        sum += tmp[tap];
      }

      const double invSum = (std::abs(sum) > 1e-12) ? (1.0 / sum) : 1.0;
      for (int tap = 0; tap < APU::FIR_TAPS; ++tap) {
        t[static_cast<size_t>(p)][static_cast<size_t>(tap)] =
            static_cast<float>(tmp[tap] * invSum);
      }
    }
    return t;
  }();
  return table;
}

template <typename ChanT> void stepEnvelope(ChanT &ch) {
  if (!ch.enabled || ch.envelopePeriod == 0)
    return;
  if (--ch.envelopeTimer <= 0) {
    ch.envelopeTimer = ch.envelopePeriod;
    if (ch.envelopeInc && ch.envelopeVolume < 15) {
      ++ch.envelopeVolume;
    } else if (!ch.envelopeInc && ch.envelopeVolume > 0) {
      --ch.envelopeVolume;
    }
  }
}

template <typename ChanT> void stepLength(ChanT &ch) {
  if (ch.lengthEnabled && ch.lengthCounter > 0) {
    if (--ch.lengthCounter == 0) {
      ch.enabled = false;
    }
  }
}

} // namespace

APU::APU() { reset(); }

APU::~APU() {}

void APU::reset() {
  sound1cnt_l = 0;
  sound1cnt_h = 0;
  sound1cnt_x = 0;
  sound2cnt_l = 0;
  sound2cnt_h = 0;
  sound3cnt_l = 0;
  sound3cnt_h = 0;
  sound3cnt_x = 0;
  sound4cnt_l = 0;
  sound4cnt_h = 0;

  soundcnt_l = 0;
  soundcnt_h = 0;
  soundcnt_x = 0;
  soundbias = 0x0200;

  fifoA.reset();
  fifoB.reset();

  square1 = SquareChannel{};
  square2 = SquareChannel{};
  wave3 = WaveChannel{};
  noise4 = NoiseChannel{};

  frameSeqCycles_ = 0;
  frameSeqStep_ = 0;
  internalCycleAccum_ = 0;
  segLen_ = 0;
  resamplePhaseNum_ = 0;
  dynamicRateRatio_ = 1.0;
  historyNonZero_ = false;

  mixedHistL_.assign(FIR_TAPS - 1, 0.0f);
  mixedHistR_.assign(FIR_TAPS - 1, 0.0f);
  mixedHistL_.reserve(4096);
  mixedHistR_.reserve(4096);

  inOffsets_.reserve(1024);
  phaseIndices_.reserve(1024);
  coeffsPerOut_.reserve(1024 * FIR_TAPS);
  outL_.reserve(1024);
  outR_.reserve(1024);

  dcPrevInL_ = 0.0f;
  dcPrevOutL_ = 0.0f;
  dcPrevInR_ = 0.0f;
  dcPrevOutR_ = 0.0f;

  outputBuffer.clear();
  outputBuffer.reserve(2048);
}

int APU::calcSweepFrequency() {
  const int delta = square1.sweepShadowFreq >> square1.sweepShift;
  const int newFreq = square1.sweepNegate ? (square1.sweepShadowFreq - delta)
                                          : (square1.sweepShadowFreq + delta);
  if (newFreq > 2047) {
    square1.enabled = false;
  }
  return newFreq;
}

void APU::stepSweep() {
  if (square1.sweepTimer > 0) {
    --square1.sweepTimer;
  }
  if (square1.sweepTimer == 0) {
    square1.sweepTimer = (square1.sweepPeriod > 0) ? square1.sweepPeriod : 8;
    if (square1.sweepEnabled && square1.sweepPeriod > 0) {
      const int newFreq = calcSweepFrequency();
      if (newFreq >= 0 && newFreq <= 2047 && square1.sweepShift > 0) {
        square1.sweepShadowFreq = newFreq;
        square1.frequency = newFreq;
        // 硬件规范：回写新频率后需以新基准再做一次溢出检查
        calcSweepFrequency();
      }
    }
  }
}

void APU::tickFrameSequencer() {
  // 512 Hz 帧序列器（每 32,768 CPU 周期步进 1 步，总周期 8 步）
  switch (frameSeqStep_ & 7) {
  case 0:
  case 4:
    stepLength(square1);
    stepLength(square2);
    stepLength(wave3);
    stepLength(noise4);
    break;
  case 2:
  case 6:
    stepLength(square1);
    stepLength(square2);
    stepLength(wave3);
    stepLength(noise4);
    stepSweep();
    break;
  case 7:
    stepEnvelope(square1);
    stepEnvelope(square2);
    stepEnvelope(noise4);
    break;
  default:
    break;
  }
  frameSeqStep_ = (frameSeqStep_ + 1) & 7;
}

void APU::stepPSGStep128(float &s1, float &s2, float &s3, float &s4) {
  // 固定步进 128 CPU 周期（对应 131,072 Hz 内部采样率）
  frameSeqCycles_ += CYCLES_PER_INTERNAL_SAMPLE;
  if (frameSeqCycles_ >= 32768) {
    frameSeqCycles_ -= 32768;
    tickFrameSequencer();
  }

  // 1. 方波 1
  if (square1.enabled) {
    const int period = std::max(1, (2048 - square1.frequency) * 128);
    square1.timer -= CYCLES_PER_INTERNAL_SAMPLE;
    while (square1.timer <= 0) {
      square1.timer += period;
      square1.dutyStep = (square1.dutyStep + 1) & 7;
    }
    const float amp = static_cast<float>(square1.envelopeVolume) / 15.0f;
    s1 = kDutyTable[square1.duty][square1.dutyStep] ? amp : -amp;
  } else {
    s1 = 0.0f;
  }

  // 2. 方波 2
  if (square2.enabled) {
    const int period = std::max(1, (2048 - square2.frequency) * 128);
    square2.timer -= CYCLES_PER_INTERNAL_SAMPLE;
    while (square2.timer <= 0) {
      square2.timer += period;
      square2.dutyStep = (square2.dutyStep + 1) & 7;
    }
    const float amp = static_cast<float>(square2.envelopeVolume) / 15.0f;
    s2 = kDutyTable[square2.duty][square2.dutyStep] ? amp : -amp;
  } else {
    s2 = 0.0f;
  }

  // 3. 波形通道 3（支持 32 步单 Bank 与 64 步双 Bank 自动翻转，仅在 SOUNDCNT3_L bit7 开启时输出）
  if (wave3.enabled && (sound3cnt_l & 0x0080)) {
    const int period = std::max(1, (2048 - wave3.frequency) * 64);
    wave3.timer -= CYCLES_PER_INTERNAL_SAMPLE;
    while (wave3.timer <= 0) {
      wave3.timer += period;
      wave3.pos++;
      if (wave3.pos >= 32) {
        wave3.pos = 0;
        if (wave3.dimension64) {
          wave3.playBank ^= 1;
        }
      }
    }
    const uint8_t byte = wave3.waveRam[wave3.playBank][wave3.pos >> 1];
    const int nibble = (wave3.pos & 1) ? (byte & 0x0F) : ((byte >> 4) & 0x0F);
    float centered = (static_cast<float>(nibble) - 7.5f) / 7.5f;
    float volMul = 0.0f;
    if (wave3.forceVolume75) {
      volMul = 0.75f;
    } else {
      static constexpr float kWaveVol[4] = {0.0f, 1.0f, 0.5f, 0.25f};
      volMul = kWaveVol[wave3.volumeCode & 3];
    }
    s3 = centered * volMul;
  } else {
    s3 = 0.0f;
  }

  // 4. 噪声通道 4
  if (noise4.enabled) {
    const int period = std::max(
        16, kNoiseDivisors[noise4.divisorCode & 7] << noise4.divisorShift);
    noise4.timer -= CYCLES_PER_INTERNAL_SAMPLE;
    while (noise4.timer <= 0) {
      noise4.timer += period;
      const uint16_t xorBit =
          static_cast<uint16_t>((noise4.lfsr ^ (noise4.lfsr >> 1)) & 1u);
      noise4.lfsr = static_cast<uint16_t>((noise4.lfsr >> 1) | (xorBit << 14));
      if (noise4.width7) {
        noise4.lfsr =
            static_cast<uint16_t>((noise4.lfsr & ~(1u << 6)) | (xorBit << 6));
      }
    }
    const float amp = static_cast<float>(noise4.envelopeVolume) / 15.0f;
    s4 = ((noise4.lfsr & 1u) == 0u) ? amp : -amp;
  } else {
    s4 = 0.0f;
  }
}

void APU::setDynamicRateRatio(double ratio) {
  dynamicRateRatio_ = std::clamp(ratio, 0.985, 1.015);
}

uint64_t APU::effectivePhaseStep() const {
  if (dynamicRateRatio_ == 1.0)
    return INTERNAL_RATE_HZ;
  return static_cast<uint64_t>(
      std::llround(static_cast<double>(INTERNAL_RATE_HZ) * dynamicRateRatio_));
}

void APU::step(int cycles) {
  if (cycles <= 0)
    return;

  internalCycleAccum_ += static_cast<uint32_t>(cycles);
  uint32_t newInternalSamples =
      internalCycleAccum_ / CYCLES_PER_INTERNAL_SAMPLE;
  if (newInternalSamples == 0)
    return;
  internalCycleAccum_ %= CYCLES_PER_INTERNAL_SAMPLE;

  const uint64_t phaseStep = effectivePhaseStep();

  // 静音快路径：主开关关闭且当前段与 FIR 重叠历史窗均为全零时直接按精确相位补零
  const bool masterOn = (soundcnt_x & 0x0080u) != 0;
  if (!masterOn && segLen_ == 0 && !historyNonZero_) {
    const uint64_t totalAvailable =
        mixedHistL_.size() + static_cast<uint64_t>(newInternalSamples);
    uint64_t outPairs = 0;
    while ((resamplePhaseNum_ / SAMPLE_RATE_HZ) + FIR_TAPS <= totalAvailable) {
      resamplePhaseNum_ += phaseStep;
      ++outPairs;
    }
    const uint64_t phaseSamples = resamplePhaseNum_ / SAMPLE_RATE_HZ;
    const uint64_t maxConsume =
        (totalAvailable >= static_cast<uint64_t>(FIR_TAPS - 1))
            ? (totalAvailable - static_cast<uint64_t>(FIR_TAPS - 1))
            : 0ull;
    const uint64_t consume = std::min(phaseSamples, maxConsume);
    resamplePhaseNum_ -= consume * SAMPLE_RATE_HZ;

    if (outPairs > 0) {
      outputBuffer.resize(outputBuffer.size() + static_cast<size_t>(outPairs) * 2u,
                          0);
    }
    return;
  }

  // PSG 全空闲快路径（DMA DirectSound 主导或纯等待区间）：按段批量填充避免逐样本虚耗
  if (!square1.enabled && !square2.enabled && !wave3.enabled && !noise4.enabled) {
    frameSeqCycles_ +=
        static_cast<int>(newInternalSamples) * CYCLES_PER_INTERNAL_SAMPLE;
    while (frameSeqCycles_ >= 32768) {
      frameSeqCycles_ -= 32768;
      tickFrameSequencer();
    }

    const float dsASample = static_cast<float>(fifoA.lastSample) / 128.0f;
    const float dsBSample = static_cast<float>(fifoB.lastSample) / 128.0f;
    uint32_t remaining = newInternalSamples;
    while (remaining > 0) {
      const int chunk = static_cast<int>(std::min<uint32_t>(
          remaining, static_cast<uint32_t>(kMaxSegmentSamples - segLen_)));
      for (int ch = 0; ch < 4; ++ch) {
        std::memset(segChannels_ +
                        static_cast<size_t>(ch) * kMaxSegmentSamples + segLen_,
                    0, static_cast<size_t>(chunk) * sizeof(float));
      }
      std::fill_n(segChannels_ + 4 * kMaxSegmentSamples + segLen_, chunk,
                  dsASample);
      std::fill_n(segChannels_ + 5 * kMaxSegmentSamples + segLen_, chunk,
                  dsBSample);
      segLen_ += chunk;
      remaining -= static_cast<uint32_t>(chunk);
      if (segLen_ == kMaxSegmentSamples) {
        mixSegment();
        processResample();
      }
    }
    return;
  }

  for (uint32_t i = 0; i < newInternalSamples; ++i) {
    float s1 = 0.0f, s2 = 0.0f, s3 = 0.0f, s4 = 0.0f;
    stepPSGStep128(s1, s2, s3, s4);

    segChannels_[0 * kMaxSegmentSamples + segLen_] = s1;
    segChannels_[1 * kMaxSegmentSamples + segLen_] = s2;
    segChannels_[2 * kMaxSegmentSamples + segLen_] = s3;
    segChannels_[3 * kMaxSegmentSamples + segLen_] = s4;
    segChannels_[4 * kMaxSegmentSamples + segLen_] =
        static_cast<float>(fifoA.lastSample) / 128.0f;
    segChannels_[5 * kMaxSegmentSamples + segLen_] =
        static_cast<float>(fifoB.lastSample) / 128.0f;
    ++segLen_;

    if (segLen_ == kMaxSegmentSamples) {
      mixSegment();
      processResample();
    }
  }
}

void APU::mixSegment() {
  if (segLen_ <= 0)
    return;

  float mixMatrix[12] = {};
  const bool masterOn = (soundcnt_x & 0x0080u) != 0;
  if (masterOn) {
    static constexpr float kPsgScale[4] = {0.25f, 0.5f, 1.0f, 1.0f};
    const float psgGlobal = kPsgScale[soundcnt_h & 3u];
    const float psgLeftVol =
        static_cast<float>(((soundcnt_l >> 4) & 7u) + 1u) / 8.0f;
    const float psgRightVol =
        static_cast<float>((soundcnt_l & 7u) + 1u) / 8.0f;
    constexpr float kPsgChannelWeight = 0.125f;

    for (int ch = 0; ch < 4; ++ch) {
      if (soundcnt_l & (1u << (12 + ch))) {
        mixMatrix[ch] = kPsgChannelWeight * psgGlobal * psgLeftVol;
      }
      if (soundcnt_l & (1u << (8 + ch))) {
        mixMatrix[6 + ch] = kPsgChannelWeight * psgGlobal * psgRightVol;
      }
    }

    const float dsAVol = (soundcnt_h & 0x0004u) ? 0.50f : 0.25f;
    const float dsBVol = (soundcnt_h & 0x0008u) ? 0.50f : 0.25f;
    if (soundcnt_h & 0x0200u)
      mixMatrix[4] = dsAVol; // FIFO A 左声道
    if (soundcnt_h & 0x0100u)
      mixMatrix[6 + 4] = dsAVol; // FIFO A 右声道
    if (soundcnt_h & 0x2000u)
      mixMatrix[5] = dsBVol; // FIFO B 左声道
    if (soundcnt_h & 0x1000u)
      mixMatrix[6 + 5] = dsBVol; // FIFO B 右声道
  }

  const auto backend = Core::Accel::getActiveBackend();
  const bool fastZeroCopy =
      (backend == Core::Accel::Backend::Auto ||
       backend == Core::Accel::Backend::NEON ||
       backend == Core::Accel::Backend::Scalar);

  const size_t oldSize = mixedHistL_.size();
  mixedHistL_.resize(oldSize + static_cast<size_t>(segLen_));
  mixedHistR_.resize(oldSize + static_cast<size_t>(segLen_));

  if (fastZeroCopy) {
    float *dstL = mixedHistL_.data() + oldSize;
    float *dstR = mixedHistR_.data() + oldSize;
    const auto t0 = std::chrono::steady_clock::now();

    if (!masterOn) {
      std::memset(dstL, 0, static_cast<size_t>(segLen_) * sizeof(float));
      std::memset(dstR, 0, static_cast<size_t>(segLen_) * sizeof(float));
    } else {
      bool anyNonZero = false;
      int i = 0;
#ifdef __ARM_NEON
      if (backend != Core::Accel::Backend::Scalar) {
        uint32x4_t nzMask = vdupq_n_u32(0);
        for (; i + 8 <= segLen_; i += 8) {
          float32x4_t accL0 = vdupq_n_f32(0.0f);
          float32x4_t accL1 = vdupq_n_f32(0.0f);
          float32x4_t accR0 = vdupq_n_f32(0.0f);
          float32x4_t accR1 = vdupq_n_f32(0.0f);
          for (int ch = 0; ch < 6; ++ch) {
            const float wL = mixMatrix[ch];
            const float wR = mixMatrix[6 + ch];
            if (wL == 0.0f && wR == 0.0f)
              continue;
            const float *src =
                segChannels_ + static_cast<size_t>(ch) * kMaxSegmentSamples + i;
            const float32x4_t s0 = vld1q_f32(src);
            const float32x4_t s1 = vld1q_f32(src + 4);
            if (wL != 0.0f) {
              accL0 = vfmaq_n_f32(accL0, s0, wL);
              accL1 = vfmaq_n_f32(accL1, s1, wL);
            }
            if (wR != 0.0f) {
              accR0 = vfmaq_n_f32(accR0, s0, wR);
              accR1 = vfmaq_n_f32(accR1, s1, wR);
            }
          }
          vst1q_f32(dstL + i, accL0);
          vst1q_f32(dstL + i + 4, accL1);
          vst1q_f32(dstR + i, accR0);
          vst1q_f32(dstR + i + 4, accR1);
          nzMask = vorrq_u32(nzMask, vmvnq_u32(vceqzq_f32(accL0)));
          nzMask = vorrq_u32(nzMask, vmvnq_u32(vceqzq_f32(accL1)));
          nzMask = vorrq_u32(nzMask, vmvnq_u32(vceqzq_f32(accR0)));
          nzMask = vorrq_u32(nzMask, vmvnq_u32(vceqzq_f32(accR1)));
        }
        if (vmaxvq_u32(nzMask) != 0u) {
          anyNonZero = true;
        }
      }
#endif
      for (; i < segLen_; ++i) {
        float l = 0.0f;
        float r = 0.0f;
        for (int ch = 0; ch < 6; ++ch) {
          const float s =
              segChannels_[static_cast<size_t>(ch) * kMaxSegmentSamples + i];
          l += s * mixMatrix[ch];
          r += s * mixMatrix[6 + ch];
        }
        dstL[i] = l;
        dstR[i] = r;
        if (l != 0.0f || r != 0.0f) {
          anyNonZero = true;
        }
      }
      if (anyNonZero) {
        historyNonZero_ = true;
      }
    }

    const auto t1 = std::chrono::steady_clock::now();
    Core::Accel::recordOpTime(
        backend, false,
        static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                .count()));
    segLen_ = 0;
    return;
  }

  const float *srcPtr = segChannels_;
  if (segLen_ < kMaxSegmentSamples) {
    // 紧密打包 6 x segLen_，确保与 AccelOps::mixAudioChannels 的步长契约严格一致
    for (int ch = 0; ch < 6; ++ch) {
      std::memcpy(packedSeg_ + static_cast<size_t>(ch) * segLen_,
                  segChannels_ + static_cast<size_t>(ch) * kMaxSegmentSamples,
                  static_cast<size_t>(segLen_) * sizeof(float));
    }
    srcPtr = packedSeg_;
  }

  const auto t0 = std::chrono::steady_clock::now();
  Core::Accel::getActiveOps().mixAudioChannels(segLen_, srcPtr, mixMatrix,
                                               tmpMixL_, tmpMixR_);
  const auto t1 = std::chrono::steady_clock::now();
  Core::Accel::recordOpTime(
      backend, false,
      static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));

  std::memcpy(mixedHistL_.data() + oldSize, tmpMixL_,
              static_cast<size_t>(segLen_) * sizeof(float));
  std::memcpy(mixedHistR_.data() + oldSize, tmpMixR_,
              static_cast<size_t>(segLen_) * sizeof(float));

  for (int i = 0; i < segLen_; ++i) {
    if (tmpMixL_[i] != 0.0f || tmpMixR_[i] != 0.0f) {
      historyNonZero_ = true;
      break;
    }
  }

  segLen_ = 0;
}

void APU::processResample() {
  const int total = static_cast<int>(mixedHistL_.size());
  if (total < FIR_TAPS)
    return;

  const auto &polyTable = getPolyphaseTable();
  const uint64_t phaseStep = effectivePhaseStep();

  int outCount = 0;
  uint64_t simPhase = resamplePhaseNum_;
  while ((simPhase / SAMPLE_RATE_HZ) + FIR_TAPS <=
         static_cast<uint64_t>(total)) {
    simPhase += phaseStep;
    ++outCount;
  }

  if (outCount > 0) {
    const auto backend = Core::Accel::getActiveBackend();
    const bool fastStereoFir =
        (backend == Core::Accel::Backend::Auto ||
         backend == Core::Accel::Backend::NEON ||
         backend == Core::Accel::Backend::Scalar);

    inOffsets_.resize(static_cast<size_t>(outCount));
    outL_.resize(static_cast<size_t>(outCount));
    outR_.resize(static_cast<size_t>(outCount));

    if (fastStereoFir) {
      phaseIndices_.resize(static_cast<size_t>(outCount));
      for (int i = 0; i < outCount; ++i) {
        const int base = static_cast<int>(resamplePhaseNum_ / SAMPLE_RATE_HZ);
        const uint64_t rem = resamplePhaseNum_ % SAMPLE_RATE_HZ;
        const int phase =
            static_cast<int>((rem * POLYPHASE_COUNT) / SAMPLE_RATE_HZ);
        inOffsets_[static_cast<size_t>(i)] = base;
        phaseIndices_[static_cast<size_t>(i)] = static_cast<uint8_t>(phase);
        resamplePhaseNum_ += phaseStep;
      }

      const float *histL = mixedHistL_.data();
      const float *histR = mixedHistR_.data();
      const auto t0 = std::chrono::steady_clock::now();
#ifdef __ARM_NEON
      if (backend != Core::Accel::Backend::Scalar) {
        // 左右声道耦合查表：每个输出样本仅读取一次 64 抽头系数并同时卷积 L/R
        for (int i = 0; i < outCount; ++i) {
          const int off = inOffsets_[static_cast<size_t>(i)];
          const float *c =
              polyTable[phaseIndices_[static_cast<size_t>(i)]].data();
          const float *xL = histL + off;
          const float *xR = histR + off;
          float32x4_t accL0 = vdupq_n_f32(0.0f), accL1 = vdupq_n_f32(0.0f);
          float32x4_t accL2 = vdupq_n_f32(0.0f), accL3 = vdupq_n_f32(0.0f);
          float32x4_t accR0 = vdupq_n_f32(0.0f), accR1 = vdupq_n_f32(0.0f);
          float32x4_t accR2 = vdupq_n_f32(0.0f), accR3 = vdupq_n_f32(0.0f);
          for (int k = 0; k < FIR_TAPS; k += 16) {
            const float32x4_t c0 = vld1q_f32(c + k);
            const float32x4_t c1 = vld1q_f32(c + k + 4);
            const float32x4_t c2 = vld1q_f32(c + k + 8);
            const float32x4_t c3 = vld1q_f32(c + k + 12);
            accL0 = vfmaq_f32(accL0, c0, vld1q_f32(xL + k));
            accR0 = vfmaq_f32(accR0, c0, vld1q_f32(xR + k));
            accL1 = vfmaq_f32(accL1, c1, vld1q_f32(xL + k + 4));
            accR1 = vfmaq_f32(accR1, c1, vld1q_f32(xR + k + 4));
            accL2 = vfmaq_f32(accL2, c2, vld1q_f32(xL + k + 8));
            accR2 = vfmaq_f32(accR2, c2, vld1q_f32(xR + k + 8));
            accL3 = vfmaq_f32(accL3, c3, vld1q_f32(xL + k + 12));
            accR3 = vfmaq_f32(accR3, c3, vld1q_f32(xR + k + 12));
          }
          const float32x4_t sumL =
              vaddq_f32(vaddq_f32(accL0, accL1), vaddq_f32(accL2, accL3));
          const float32x4_t sumR =
              vaddq_f32(vaddq_f32(accR0, accR1), vaddq_f32(accR2, accR3));
          outL_[static_cast<size_t>(i)] = vaddvq_f32(sumL);
          outR_[static_cast<size_t>(i)] = vaddvq_f32(sumR);
        }
      } else
#endif
      {
        for (int i = 0; i < outCount; ++i) {
          const int off = inOffsets_[static_cast<size_t>(i)];
          const float *c =
              polyTable[phaseIndices_[static_cast<size_t>(i)]].data();
          const float *xL = histL + off;
          const float *xR = histR + off;
          float sumL = 0.0f;
          float sumR = 0.0f;
          for (int k = 0; k < FIR_TAPS; ++k) {
            const float ck = c[k];
            sumL += ck * xL[k];
            sumR += ck * xR[k];
          }
          outL_[static_cast<size_t>(i)] = sumL;
          outR_[static_cast<size_t>(i)] = sumR;
        }
      }
      const auto t1 = std::chrono::steady_clock::now();
      Core::Accel::recordOpTime(
          backend, false,
          static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                  .count()));
    } else {
      coeffsPerOut_.resize(static_cast<size_t>(outCount) * FIR_TAPS);
      for (int i = 0; i < outCount; ++i) {
        const int base = static_cast<int>(resamplePhaseNum_ / SAMPLE_RATE_HZ);
        const uint64_t rem = resamplePhaseNum_ % SAMPLE_RATE_HZ;
        const int phase =
            static_cast<int>((rem * POLYPHASE_COUNT) / SAMPLE_RATE_HZ);
        inOffsets_[static_cast<size_t>(i)] = base;
        std::memcpy(coeffsPerOut_.data() + static_cast<size_t>(i) * FIR_TAPS,
                    polyTable[static_cast<size_t>(phase)].data(),
                    FIR_TAPS * sizeof(float));
        resamplePhaseNum_ += phaseStep;
      }

      const auto &ops = Core::Accel::getActiveOps();
      const auto t0 = std::chrono::steady_clock::now();
      ops.resampleFIR(outCount, FIR_TAPS, mixedHistL_.data(), inOffsets_.data(),
                      coeffsPerOut_.data(), outL_.data());
      ops.resampleFIR(outCount, FIR_TAPS, mixedHistR_.data(), inOffsets_.data(),
                      coeffsPerOut_.data(), outR_.data());
      const auto t1 = std::chrono::steady_clock::now();
      Core::Accel::recordOpTime(
          backend, false,
          static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                  .count()));
    }

    const size_t baseOut = outputBuffer.size();
    outputBuffer.resize(baseOut + static_cast<size_t>(outCount) * 2u);
    int16_t *dst = outputBuffer.data() + baseOut;

    if (dcBlockerEnabled_) {
      // 一阶高通隔直滤波：y[n] = x[n] - x[n-1] + 0.995 * y[n-1]
      constexpr float kDcR = 0.995f;
      for (int i = 0; i < outCount; ++i) {
        const float xL = outL_[static_cast<size_t>(i)];
        const float yL = xL - dcPrevInL_ + kDcR * dcPrevOutL_;
        dcPrevInL_ = xL;
        dcPrevOutL_ = yL;

        const float xR = outR_[static_cast<size_t>(i)];
        const float yR = xR - dcPrevInR_ + kDcR * dcPrevOutR_;
        dcPrevInR_ = xR;
        dcPrevOutR_ = yR;

        int32_t lVal =
            static_cast<int32_t>(std::lround(yL * 32767.0f));
        int32_t rVal =
            static_cast<int32_t>(std::lround(yR * 32767.0f));
        lVal = std::clamp<int32_t>(lVal, -32768, 32767);
        rVal = std::clamp<int32_t>(rVal, -32768, 32767);
        dst[i * 2 + 0] = static_cast<int16_t>(lVal);
        dst[i * 2 + 1] = static_cast<int16_t>(rVal);
      }
    } else {
      int i = 0;
#ifdef __ARM_NEON
      if (backend != Core::Accel::Backend::Scalar) {
        const float32x4_t scale = vdupq_n_f32(32767.0f);
        for (; i + 4 <= outCount; i += 4) {
          const float32x4_t fL =
              vmulq_f32(vld1q_f32(outL_.data() + i), scale);
          const float32x4_t fR =
              vmulq_f32(vld1q_f32(outR_.data() + i), scale);
          const int16x4_t iL = vqmovn_s32(vcvtnq_s32_f32(fL));
          const int16x4_t iR = vqmovn_s32(vcvtnq_s32_f32(fR));
          const int16x4x2_t pairs = {{iL, iR}};
          vst2_s16(dst + i * 2, pairs);
        }
      }
#endif
      for (; i < outCount; ++i) {
        int32_t lVal = static_cast<int32_t>(
            std::lround(outL_[static_cast<size_t>(i)] * 32767.0f));
        int32_t rVal = static_cast<int32_t>(
            std::lround(outR_[static_cast<size_t>(i)] * 32767.0f));
        lVal = std::clamp<int32_t>(lVal, -32768, 32767);
        rVal = std::clamp<int32_t>(rVal, -32768, 32767);
        dst[i * 2 + 0] = static_cast<int16_t>(lVal);
        dst[i * 2 + 1] = static_cast<int16_t>(rVal);
      }
    }
  }

  // 滑动历史窗口，始终保留至少 FIR_TAPS - 1 = 63 个重叠样本
  int consume = static_cast<int>(resamplePhaseNum_ / SAMPLE_RATE_HZ);
  const int maxConsume = std::max(0, total - (FIR_TAPS - 1));
  if (consume > maxConsume)
    consume = maxConsume;

  if (consume > 0) {
    const int remain = total - consume;
    std::memmove(mixedHistL_.data(), mixedHistL_.data() + consume,
                 static_cast<size_t>(remain) * sizeof(float));
    std::memmove(mixedHistR_.data(), mixedHistR_.data() + consume,
                 static_cast<size_t>(remain) * sizeof(float));
    mixedHistL_.resize(static_cast<size_t>(remain));
    mixedHistR_.resize(static_cast<size_t>(remain));
    resamplePhaseNum_ -= static_cast<uint64_t>(consume) * SAMPLE_RATE_HZ;
  }

  // 检查剩余历史窗口是否已回归全零，便于重新进入静音快路径
  if (historyNonZero_ && (soundcnt_x & 0x0080u) == 0) {
    bool any = false;
    for (size_t i = 0; i < mixedHistL_.size(); ++i) {
      if (mixedHistL_[i] != 0.0f || mixedHistR_[i] != 0.0f) {
        any = true;
        break;
      }
    }
    historyNonZero_ = any;
  }
}

void APU::flushFrame() {
  if (segLen_ > 0) {
    mixSegment();
  }
  processResample();
}

void APU::getSamples(int16_t *left, int16_t *right) {
  if ((soundcnt_x & 0x0080u) == 0) {
    *left = 0;
    *right = 0;
    return;
  }

  float psgL = 0.0f, psgR = 0.0f;
  const float s1 = square1.enabled
                       ? (kDutyTable[square1.duty][square1.dutyStep]
                              ? square1.envelopeVolume / 15.0f
                              : -square1.envelopeVolume / 15.0f)
                       : 0.0f;
  const float s2 = square2.enabled
                       ? (kDutyTable[square2.duty][square2.dutyStep]
                              ? square2.envelopeVolume / 15.0f
                              : -square2.envelopeVolume / 15.0f)
                       : 0.0f;
  const float s4 = noise4.enabled
                       ? (((noise4.lfsr & 1u) == 0u)
                              ? noise4.envelopeVolume / 15.0f
                              : -noise4.envelopeVolume / 15.0f)
                       : 0.0f;

  float s3 = 0.0f;
  if (wave3.enabled && (sound3cnt_l & 0x0080)) {
    const uint8_t byte = wave3.waveRam[wave3.playBank][wave3.pos >> 1];
    const int nibble = (wave3.pos & 1) ? (byte & 0x0F) : ((byte >> 4) & 0x0F);
    s3 = (static_cast<float>(nibble) - 7.5f) / 7.5f;
  }

  static constexpr float kPsgScale[4] = {0.25f, 0.5f, 1.0f, 1.0f};
  const float psgGlobal = kPsgScale[soundcnt_h & 3u];
  const float psgLeftVol =
      static_cast<float>(((soundcnt_l >> 4) & 7u) + 1u) / 8.0f;
  const float psgRightVol = static_cast<float>((soundcnt_l & 7u) + 1u) / 8.0f;
  const float vals[4] = {s1, s2, s3, s4};
  for (int ch = 0; ch < 4; ++ch) {
    if (soundcnt_l & (1u << (12 + ch)))
      psgL += vals[ch] * 0.125f * psgGlobal * psgLeftVol;
    if (soundcnt_l & (1u << (8 + ch)))
      psgR += vals[ch] * 0.125f * psgGlobal * psgRightVol;
  }

  float l = psgL;
  float r = psgR;
  const float dsA = (static_cast<float>(fifoA.lastSample) / 128.0f) *
                    ((soundcnt_h & 0x0004u) ? 0.50f : 0.25f);
  const float dsB = (static_cast<float>(fifoB.lastSample) / 128.0f) *
                    ((soundcnt_h & 0x0008u) ? 0.50f : 0.25f);
  if (soundcnt_h & 0x0200u)
    l += dsA;
  if (soundcnt_h & 0x0100u)
    r += dsA;
  if (soundcnt_h & 0x2000u)
    l += dsB;
  if (soundcnt_h & 0x1000u)
    r += dsB;

  *left = static_cast<int16_t>(
      std::clamp<int32_t>(static_cast<int32_t>(std::lround(l * 32767.0f)),
                          -32768, 32767));
  *right = static_cast<int16_t>(
      std::clamp<int32_t>(static_cast<int32_t>(std::lround(r * 32767.0f)),
                          -32768, 32767));
}

uint8_t APU::read8(uint32_t addr) {
  const uint32_t offset = addr - 0x04000000u;
  if (offset >= IO::WAVE_RAM && offset < IO::WAVE_RAM + 16u) {
    // CPU 始终访问非当前播放的另一个 Wave Bank
    const int cpuBank = wave3.playBank ^ 1;
    return wave3.waveRam[cpuBank][offset - IO::WAVE_RAM];
  }
  const uint16_t value = read16(addr & ~1u);
  return (addr & 1u) ? static_cast<uint8_t>(value >> 8)
                     : static_cast<uint8_t>(value);
}

void APU::write8(uint32_t addr, uint8_t value) {
  const uint32_t offset = addr - 0x04000000u;
  if (offset >= IO::WAVE_RAM && offset < IO::WAVE_RAM + 16u) {
    const int cpuBank = wave3.playBank ^ 1;
    wave3.waveRam[cpuBank][offset - IO::WAVE_RAM] = value;
    return;
  }
  const uint32_t aligned = addr & ~1u;
  uint16_t current = read16(aligned);
  if (addr & 1u)
    current = static_cast<uint16_t>((current & 0x00FFu) | (value << 8));
  else
    current = static_cast<uint16_t>((current & 0xFF00u) | value);
  write16(aligned, current);
}

uint16_t APU::read16(uint32_t addr) {
  const uint32_t offset = (addr - 0x04000000u) & ~1u;
  if (offset >= IO::WAVE_RAM && offset < IO::WAVE_RAM + 16u) {
    const uint32_t idx = offset - IO::WAVE_RAM;
    const int cpuBank = wave3.playBank ^ 1;
    return static_cast<uint16_t>(wave3.waveRam[cpuBank][idx]) |
           (static_cast<uint16_t>(wave3.waveRam[cpuBank][idx + 1]) << 8);
  }

  switch (offset) {
  case IO::SOUND1CNT_L:
    return sound1cnt_l;
  case IO::SOUND1CNT_H:
    return sound1cnt_h;
  case IO::SOUND1CNT_X:
    return static_cast<uint16_t>(sound1cnt_x |
                                 (square1.enabled ? 0x8000u : 0u));
  case IO::SOUND2CNT_L:
    return sound2cnt_l;
  case IO::SOUND2CNT_H:
    return static_cast<uint16_t>(sound2cnt_h |
                                 (square2.enabled ? 0x8000u : 0u));
  case IO::SOUND3CNT_L:
    return sound3cnt_l;
  case IO::SOUND3CNT_H:
    return sound3cnt_h;
  case IO::SOUND3CNT_X:
    return static_cast<uint16_t>(sound3cnt_x | (wave3.enabled ? 0x8000u : 0u));
  case IO::SOUND4CNT_L:
    return sound4cnt_l;
  case IO::SOUND4CNT_H:
    return static_cast<uint16_t>(sound4cnt_h | (noise4.enabled ? 0x8000u : 0u));
  case IO::SOUNDCNT_L:
    return soundcnt_l;
  case IO::SOUNDCNT_H:
    return soundcnt_h;
  case IO::SOUNDCNT_X: {
    uint16_t st = static_cast<uint16_t>(soundcnt_x & 0x0080u);
    if (square1.enabled)
      st |= 0x0001u;
    if (square2.enabled)
      st |= 0x0002u;
    if (wave3.enabled)
      st |= 0x0004u;
    if (noise4.enabled)
      st |= 0x0008u;
    return st;
  }
  case IO::SOUNDBIAS:
    return soundbias;
  default:
    return 0;
  }
}

void APU::write16(uint32_t addr, uint16_t value) {
  const uint32_t offset = (addr - 0x04000000u) & ~1u;
  if (offset >= IO::WAVE_RAM && offset < IO::WAVE_RAM + 16u) {
    const uint32_t idx = offset - IO::WAVE_RAM;
    const int cpuBank = wave3.playBank ^ 1;
    wave3.waveRam[cpuBank][idx] = static_cast<uint8_t>(value & 0xFFu);
    wave3.waveRam[cpuBank][idx + 1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    return;
  }

  switch (offset) {
  case IO::SOUND1CNT_L:
    sound1cnt_l = value;
    square1.sweepPeriod = (value >> 4) & 7;
    square1.sweepNegate = ((value >> 3) & 1) != 0;
    square1.sweepShift = value & 7;
    break;
  case IO::SOUND1CNT_H:
    sound1cnt_h = value;
    square1.duty = (value >> 6) & 3;
    square1.lengthCounter = 64 - (value & 0x3F);
    square1.envelopeVolume = (value >> 12) & 0xF;
    square1.envelopeInc = ((value >> 11) & 1) != 0;
    square1.envelopePeriod = (value >> 8) & 7;
    square1.dacEnabled = (value & 0xF800u) != 0;
    if (!square1.dacEnabled) {
      square1.enabled = false;
    }
    break;
  case IO::SOUND1CNT_X:
    sound1cnt_x = value;
    square1.frequency = value & 0x7FF;
    square1.lengthEnabled = ((value >> 14) & 1) != 0;
    if (value & 0x8000u) {
      square1.enabled = square1.dacEnabled;
      if (square1.lengthCounter == 0)
        square1.lengthCounter = 64;
      square1.timer = std::max(1, (2048 - square1.frequency) * 128);
      square1.dutyStep = 0;
      square1.envelopeVolume = (sound1cnt_h >> 12) & 0xF;
      square1.envelopeTimer = square1.envelopePeriod;
      square1.sweepShadowFreq = square1.frequency;
      square1.sweepTimer = (square1.sweepPeriod > 0) ? square1.sweepPeriod : 8;
      square1.sweepEnabled =
          (square1.sweepPeriod != 0 || square1.sweepShift != 0);
      if (square1.sweepShift != 0) {
        calcSweepFrequency();
      }
    }
    break;
  case IO::SOUND2CNT_L:
    sound2cnt_l = value;
    square2.duty = (value >> 6) & 3;
    square2.lengthCounter = 64 - (value & 0x3F);
    square2.envelopeVolume = (value >> 12) & 0xF;
    square2.envelopeInc = ((value >> 11) & 1) != 0;
    square2.envelopePeriod = (value >> 8) & 7;
    square2.dacEnabled = (value & 0xF800u) != 0;
    if (!square2.dacEnabled) {
      square2.enabled = false;
    }
    break;
  case IO::SOUND2CNT_H:
    sound2cnt_h = value;
    square2.frequency = value & 0x7FF;
    square2.lengthEnabled = ((value >> 14) & 1) != 0;
    if (value & 0x8000u) {
      square2.enabled = square2.dacEnabled;
      if (square2.lengthCounter == 0)
        square2.lengthCounter = 64;
      square2.timer = std::max(1, (2048 - square2.frequency) * 128);
      square2.dutyStep = 0;
      square2.envelopeVolume = (sound2cnt_l >> 12) & 0xF;
      square2.envelopeTimer = square2.envelopePeriod;
    }
    break;
  case IO::SOUND3CNT_L:
    sound3cnt_l = value;
    wave3.dimension64 = ((value >> 5) & 1) != 0;
    wave3.playBank = (value >> 6) & 1;
    if ((value & 0x0080u) == 0)
      wave3.enabled = false;
    break;
  case IO::SOUND3CNT_H:
    sound3cnt_h = value;
    wave3.lengthCounter = 256 - (value & 0xFF);
    wave3.volumeCode = (value >> 13) & 3;
    wave3.forceVolume75 = ((value >> 15) & 1) != 0;
    break;
  case IO::SOUND3CNT_X:
    sound3cnt_x = value;
    wave3.frequency = value & 0x7FF;
    wave3.lengthEnabled = ((value >> 14) & 1) != 0;
    if (value & 0x8000u) {
      wave3.enabled = (sound3cnt_l & 0x0080u) != 0;
      if (wave3.lengthCounter == 0)
        wave3.lengthCounter = 256;
      wave3.timer = std::max(1, (2048 - wave3.frequency) * 64);
      wave3.pos = 0;
      wave3.playBank = (sound3cnt_l >> 6) & 1;
    }
    break;
  case IO::SOUND4CNT_L:
    sound4cnt_l = value;
    noise4.lengthCounter = 64 - (value & 0x3F);
    noise4.envelopeVolume = (value >> 12) & 0xF;
    noise4.envelopeInc = ((value >> 11) & 1) != 0;
    noise4.envelopePeriod = (value >> 8) & 7;
    noise4.dacEnabled = (value & 0xF800u) != 0;
    if (!noise4.dacEnabled) {
      noise4.enabled = false;
    }
    break;
  case IO::SOUND4CNT_H:
    sound4cnt_h = value;
    noise4.divisorCode = value & 7;
    noise4.width7 = ((value >> 3) & 1) != 0;
    noise4.divisorShift = (value >> 4) & 0xF;
    noise4.lengthEnabled = ((value >> 14) & 1) != 0;
    if (value & 0x8000u) {
      noise4.enabled = noise4.dacEnabled;
      if (noise4.lengthCounter == 0)
        noise4.lengthCounter = 64;
      noise4.lfsr = 0x7FFFu;
      noise4.timer =
          std::max(16, kNoiseDivisors[noise4.divisorCode] << noise4.divisorShift);
      noise4.envelopeVolume = (sound4cnt_l >> 12) & 0xF;
      noise4.envelopeTimer = noise4.envelopePeriod;
    }
    break;
  case IO::SOUNDCNT_L:
    // 路由或音量变更前先用旧配置结算当前内部段样本
    if (value != soundcnt_l && segLen_ > 0)
      mixSegment();
    soundcnt_l = value;
    break;
  case IO::SOUNDCNT_H:
    if (value != soundcnt_h && segLen_ > 0)
      mixSegment();
    soundcnt_h = value;
    if (value & 0x0800u)
      fifoA.reset();
    if (value & 0x8000u)
      fifoB.reset();
    break;
  case IO::SOUNDCNT_X:
    if ((value & 0x0080u) != (soundcnt_x & 0x0080u) && segLen_ > 0)
      mixSegment();
    soundcnt_x = value & 0x0080u;
    if ((soundcnt_x & 0x0080u) == 0) {
      square1.enabled = false;
      square2.enabled = false;
      wave3.enabled = false;
      noise4.enabled = false;
    }
    break;
  case IO::SOUNDBIAS:
    soundbias = value;
    break;
  default:
    break;
  }
}

void APU::write32(uint32_t addr, uint32_t value) {
  uint32_t offset = addr - 0x04000000u;
  if (offset == IO::FIFO_A) {
    fifoA.push32(value);
  } else if (offset == IO::FIFO_B) {
    fifoB.push32(value);
  } else {
    write16(addr, static_cast<uint16_t>(value & 0xFFFFu));
    write16(addr + 2, static_cast<uint16_t>((value >> 16) & 0xFFFFu));
  }
}

void APU::onTimerOverflow(int timerId) {
  int dmaATimer = (soundcnt_h >> 10) & 1; // Bit 10
  int dmaBTimer = (soundcnt_h >> 14) & 1; // Bit 14

  if (timerId == dmaATimer && (soundcnt_h & 0x0300u)) {
    fifoA.pop();
  }
  if (timerId == dmaBTimer && (soundcnt_h & 0x3000u)) {
    fifoB.pop();
  }
}

void APU::serialize(StateWriter &w) const {
  w.writePod(sound1cnt_l);
  w.writePod(sound1cnt_h);
  w.writePod(sound1cnt_x);
  w.writePod(sound2cnt_l);
  w.writePod(sound2cnt_h);
  w.writePod(sound3cnt_l);
  w.writePod(sound3cnt_h);
  w.writePod(sound3cnt_x);
  w.writePod(sound4cnt_l);
  w.writePod(sound4cnt_h);
  w.writePod(soundcnt_l);
  w.writePod(soundcnt_h);
  w.writePod(soundcnt_x);
  w.writePod(soundbias);

  auto writeFifo = [&](const AudioFIFO &f) {
    w.writePod(f.data);
    w.writePod(f.readPos);
    w.writePod(f.writePos);
    w.writePod(f.count);
    w.writePod(f.lastSample);
  };
  writeFifo(fifoA);
  writeFifo(fifoB);

  w.writePod(square1);
  w.writePod(square2);
  w.writePod(wave3);
  w.writePod(noise4);
  w.writePod(frameSeqCycles_);
  w.writePod(frameSeqStep_);
  w.writePod(internalCycleAccum_);
}

bool APU::deserialize(StateReader &r, uint32_t version) {
  if (!r.readPod(sound1cnt_l) || !r.readPod(sound1cnt_h) ||
      !r.readPod(sound1cnt_x) || !r.readPod(sound2cnt_l) ||
      !r.readPod(sound2cnt_h) || !r.readPod(sound3cnt_l) ||
      !r.readPod(sound3cnt_h) || !r.readPod(sound3cnt_x) ||
      !r.readPod(sound4cnt_l) || !r.readPod(sound4cnt_h) ||
      !r.readPod(soundcnt_l) || !r.readPod(soundcnt_h) ||
      !r.readPod(soundcnt_x) || !r.readPod(soundbias)) {
    return false;
  }

  auto readFifo = [&](AudioFIFO &f) -> bool {
    if (!r.readPod(f.data) || !r.readPod(f.readPos) ||
        !r.readPod(f.writePos) || !r.readPod(f.count) ||
        !r.readPod(f.lastSample)) {
      return false;
    }
    f.readPos &= 31;
    f.writePos &= 31;
    f.count = std::clamp(f.count, 0, 32);
    return true;
  };
  if (!readFifo(fifoA) || !readFifo(fifoB))
    return false;

  if (version < 3) {
    // 兼容旧版 v1/v2 存档格式
    struct LegacySquareChannel {
      bool enabled = false;
      bool lengthEnabled = false;
      int lengthCounter = 0;
      int envelopeVolume = 0;
      int envelopePeriod = 0;
      int envelopeTimer = 0;
      bool envelopeInc = false;
      int frequency = 0;
      int timer = 0;
      int dutyStep = 0;
      int duty = 0;
    };
    struct LegacyWaveChannel {
      bool enabled = false;
      bool lengthEnabled = false;
      int lengthCounter = 0;
      int frequency = 0;
      int timer = 0;
      int pos = 0;
      int volumeCode = 0;
      bool forceVolume75 = false;
      uint8_t waveRam[16] = {};
    };
    struct LegacyNoiseChannel {
      bool enabled = false;
      bool lengthEnabled = false;
      bool width7 = false;
      int lengthCounter = 0;
      int envelopeVolume = 0;
      int envelopePeriod = 0;
      int envelopeTimer = 0;
      bool envelopeInc = false;
      int timer = 0;
      uint16_t lfsr = 0x7FFF;
      int divisorShift = 0;
      int divisorCode = 0;
    };

    LegacySquareChannel leg1{}, leg2{};
    LegacyWaveChannel leg3{};
    LegacyNoiseChannel leg4{};
    if (!r.readPod(leg1) || !r.readPod(leg2) || !r.readPod(leg3) ||
        !r.readPod(leg4)) {
      return false;
    }

    auto assignSquare = [](SquareChannel &dst, const LegacySquareChannel &src) {
      dst = SquareChannel{};
      dst.enabled = src.enabled;
      dst.lengthEnabled = src.lengthEnabled;
      dst.lengthCounter = src.lengthCounter;
      dst.envelopeVolume = src.envelopeVolume;
      dst.envelopePeriod = src.envelopePeriod;
      dst.envelopeTimer = src.envelopeTimer;
      dst.envelopeInc = src.envelopeInc;
      dst.frequency = src.frequency;
      dst.timer = src.timer;
      dst.dutyStep = src.dutyStep;
      dst.duty = src.duty;
      dst.dacEnabled = true;
    };
    assignSquare(square1, leg1);
    square1.sweepPeriod = (sound1cnt_l >> 4) & 7;
    square1.sweepNegate = ((sound1cnt_l >> 3) & 1) != 0;
    square1.sweepShift = sound1cnt_l & 7;
    square1.sweepShadowFreq = square1.frequency;

    assignSquare(square2, leg2);

    wave3 = WaveChannel{};
    wave3.enabled = leg3.enabled;
    wave3.lengthEnabled = leg3.lengthEnabled;
    wave3.lengthCounter = leg3.lengthCounter;
    wave3.frequency = leg3.frequency;
    wave3.timer = leg3.timer;
    wave3.pos = leg3.pos;
    wave3.volumeCode = leg3.volumeCode;
    wave3.forceVolume75 = leg3.forceVolume75;
    wave3.dimension64 = ((sound3cnt_l >> 5) & 1) != 0;
    wave3.playBank = (sound3cnt_l >> 6) & 1;
    std::memcpy(wave3.waveRam[0], leg3.waveRam, 16);

    noise4 = NoiseChannel{};
    noise4.enabled = leg4.enabled;
    noise4.lengthEnabled = leg4.lengthEnabled;
    noise4.width7 = leg4.width7;
    noise4.lengthCounter = leg4.lengthCounter;
    noise4.envelopeVolume = leg4.envelopeVolume;
    noise4.envelopePeriod = leg4.envelopePeriod;
    noise4.envelopeTimer = leg4.envelopeTimer;
    noise4.envelopeInc = leg4.envelopeInc;
    noise4.timer = leg4.timer;
    noise4.lfsr = leg4.lfsr;
    noise4.divisorShift = leg4.divisorShift;
    noise4.divisorCode = leg4.divisorCode;
    noise4.dacEnabled = true;

    if (!r.readPod(frameSeqCycles_) || !r.readPod(frameSeqStep_) ||
        !r.readPod(internalCycleAccum_)) {
      return false;
    }
  } else {
    if (!r.readPod(square1) || !r.readPod(square2) || !r.readPod(wave3) ||
        !r.readPod(noise4) || !r.readPod(frameSeqCycles_) ||
        !r.readPod(frameSeqStep_) || !r.readPod(internalCycleAccum_)) {
      return false;
    }
  }

  // 读档后清空 FIR 重叠历史窗与当前帧缓冲，避免产生切换时刻爆音
  segLen_ = 0;
  resamplePhaseNum_ = 0;
  historyNonZero_ = false;
  mixedHistL_.assign(FIR_TAPS - 1, 0.0f);
  mixedHistR_.assign(FIR_TAPS - 1, 0.0f);
  dcPrevInL_ = 0.0f;
  dcPrevOutL_ = 0.0f;
  dcPrevInR_ = 0.0f;
  dcPrevOutR_ = 0.0f;
  outputBuffer.clear();
  return r.ok();
}

} // namespace Core
