#pragma once
#include "Bus.h"
#include "SaveState.h"
#include <cstdint>
#include <vector>

namespace Core {

class APU {
public:
  APU();
  ~APU();

  void reset();
  void step(int cycles); // 步进音频状态（131,072 Hz 内部采样与分段混音）
  void flushFrame();     // 帧末把当前段样本完成混音与 64-tap 多相 FIR 重采样输出

  // 寄存器读写接口
  uint8_t read8(uint32_t addr);
  void write8(uint32_t addr, uint8_t value);
  uint16_t read16(uint32_t addr);
  void write16(uint32_t addr, uint16_t value);
  void write32(uint32_t addr, uint32_t value);

  // 音频输出缓冲（44.1 kHz 交错 int16_t 立体声）
  std::vector<int16_t> outputBuffer;
  void clearBuffer() { outputBuffer.clear(); }
  const std::vector<int16_t> &getBuffer() const { return outputBuffer; }

  // 即时采样接口（供兼容调试读取）
  void getSamples(int16_t *left, int16_t *right);

  // 定时器和 FIFO 状态接口
  void onTimerOverflow(int timerId);
  int fifoA_count() const { return fifoA.count; }
  int fifoB_count() const { return fifoB.count; }
  int timerForFifoA() const { return (soundcnt_h >> 10) & 1; }
  int timerForFifoB() const { return (soundcnt_h >> 14) & 1; }

  // 动态速率与隔直高通滤波控制（隔直默认关闭以保证直流单测精确，GUI 实时播放开启）
  void setDynamicRateRatio(double ratio);
  double getDynamicRateRatio() const { return dynamicRateRatio_; }
  void setDcBlockerEnabled(bool enabled) { dcBlockerEnabled_ = enabled; }
  bool isDcBlockerEnabled() const { return dcBlockerEnabled_; }

  // 即时存档序列化与反序列化
  void serialize(StateWriter &w) const;
  bool deserialize(StateReader &r, uint32_t version = kSaveStateVersion);

  // 调试/测试用：向内部高采样率环形段直接注入一帧前的测试配置并刷新
  static constexpr uint32_t CPU_CLOCK_HZ = 16'777'216;
  static constexpr uint32_t SAMPLE_RATE_HZ = 44'100;
  static constexpr uint32_t INTERNAL_RATE_HZ = 131'072; // 16,777,216 / 128
  static constexpr int CYCLES_PER_INTERNAL_SAMPLE = 128;
  static constexpr int FIR_TAPS = 64;
  static constexpr int POLYPHASE_COUNT = 256;

private:
  // PSG 寄存器
  uint16_t sound1cnt_l = 0;
  uint16_t sound1cnt_h = 0;
  uint16_t sound1cnt_x = 0;
  uint16_t sound2cnt_l = 0;
  uint16_t sound2cnt_h = 0;
  uint16_t sound3cnt_l = 0;
  uint16_t sound3cnt_h = 0;
  uint16_t sound3cnt_x = 0;
  uint16_t sound4cnt_l = 0;
  uint16_t sound4cnt_h = 0;

  // 主控与 DirectSound 寄存器
  uint16_t soundcnt_l = 0; // 0x080: PSG 主音量与左右开关
  uint16_t soundcnt_h = 0; // 0x082: DirectSound 与 PSG 混音控制
  uint16_t soundcnt_x = 0; // 0x084: Sound 主开关与各声道状态
  uint16_t soundbias = 0x0200;

  // DirectSound FIFO 结构
  struct AudioFIFO {
    int8_t data[32] = {};
    int readPos = 0;
    int writePos = 0;
    int count = 0;
    int8_t lastSample = 0;

    void push32(uint32_t val) {
      for (int i = 0; i < 4; i++) {
        if (count < 32) {
          data[writePos] = static_cast<int8_t>((val >> (i * 8)) & 0xFF);
          writePos = (writePos + 1) & 31;
          count++;
        }
      }
    }

    int8_t pop() {
      if (count > 0) {
        lastSample = data[readPos];
        readPos = (readPos + 1) & 31;
        count--;
      }
      return lastSample;
    }

    void reset() {
      readPos = 0;
      writePos = 0;
      count = 0;
      lastSample = 0;
    }
  };

  AudioFIFO fifoA;
  AudioFIFO fifoB;

  // 声道 1 & 2（方波 + 包络/长度 + Channel 1 扫频与 DAC 状态）
  struct SquareChannel {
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
    int sweepPeriod = 0;
    int sweepTimer = 0;
    int sweepShift = 0;
    bool sweepNegate = false;
    bool sweepEnabled = false;
    int sweepShadowFreq = 0;
    bool dacEnabled = true;
  } square1, square2;

  // 声道 3（可编程波形 RAM：支持 32 步单 Bank 与 64 步双 Bank 模式）
  struct WaveChannel {
    bool enabled = false;
    bool lengthEnabled = false;
    int lengthCounter = 0;
    int frequency = 0;
    int timer = 0;
    int pos = 0;
    int volumeCode = 0;
    bool forceVolume75 = false;
    bool dimension64 = false; // SOUND3CNT_L bit5: 0=32步单Bank, 1=64步双Bank
    int playBank = 0;         // SOUND3CNT_L bit6: 当前播放 Bank (0 或 1)
    uint8_t waveRam[2][16] = {};
  } wave3;

  // 声道 4（LFSR 噪声）
  struct NoiseChannel {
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
    bool dacEnabled = true;
  } noise4;

  // 512 Hz 帧序列器分频计时
  int frameSeqCycles_ = 0;
  int frameSeqStep_ = 0;

  // 131,072 Hz 内部采样累计与 SoA 分段工作区
  static constexpr int kMaxSegmentSamples = 2048;
  uint32_t internalCycleAccum_ = 0;
  int segLen_ = 0;
  alignas(64) float segChannels_[6 * kMaxSegmentSamples];
  alignas(64) float packedSeg_[6 * kMaxSegmentSamples];
  alignas(64) float tmpMixL_[kMaxSegmentSamples];
  alignas(64) float tmpMixR_[kMaxSegmentSamples];

  // 跨帧无缝重叠历史窗口（前 FIR_TAPS - 1 = 63 个元素始终保存历史重叠尾部）
  std::vector<float> mixedHistL_;
  std::vector<float> mixedHistR_;
  uint64_t resamplePhaseNum_ = 0;
  double dynamicRateRatio_ = 1.0;
  bool historyNonZero_ = false;

  uint64_t effectivePhaseStep() const;

  // 预分配的多相重采样工作数组
  std::vector<int> inOffsets_;
  std::vector<uint8_t> phaseIndices_;
  std::vector<float> coeffsPerOut_;
  std::vector<float> outL_;
  std::vector<float> outR_;

  // 可选一阶隔直高通滤波器状态
  bool dcBlockerEnabled_ = false;
  float dcPrevInL_ = 0.0f;
  float dcPrevOutL_ = 0.0f;
  float dcPrevInR_ = 0.0f;
  float dcPrevOutR_ = 0.0f;

  int calcSweepFrequency();
  void stepSweep();
  void tickFrameSequencer();
  void stepPSGStep128(float &s1, float &s2, float &s3, float &s4);
  void mixSegment();
  void processResample();
};

} // namespace Core
