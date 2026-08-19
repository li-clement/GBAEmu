#include "APU.h"
#include "IORegisters.h"
#include <algorithm>

namespace Core {

APU::APU() { reset(); }

APU::~APU() {}

void APU::reset() {
  sound1cnt_l = 0;
  sound1cnt_h = 0;
  sound1cnt_x = 0;

  soundcnt_l = 0;
  soundcnt_h = 0;
  soundcnt_x = 0;
  fifoA.reset();
  fifoB.reset();

  square1.enabled = false;
  square1.envelopeStep = 0;
  square1.envelopeVolume = 0;
  square1.frequency = 0;
  square1.timer = 0;
  square1.duty = 0;
  square1.dutyStep = 0;

  sampleAccumulator = 0;
  outputBuffer.clear();
  outputBuffer.reserve(2048); // Pre-allocate for a frame
}

void APU::step(int cycles) {
  // Downsample from the 16.777216 MHz CPU clock to 44.1 kHz using a
  // fixed-point accumulator, avoiding the long-term drift of integer periods.
  sampleAccumulator += static_cast<uint32_t>(cycles) * SAMPLE_RATE_HZ;
  while (sampleAccumulator >= CPU_CLOCK_HZ) {
    sampleAccumulator -= CPU_CLOCK_HZ;

    int16_t l, r;
    getSamples(&l, &r);
    outputBuffer.push_back(l);
    outputBuffer.push_back(r);
  }

  if (!square1.enabled)
    return;

  // Channel 1 frequency is 131072 / (2048 - X).  At the GBA CPU clock
  // this means 128 * (2048 - X) CPU cycles per duty step.
  const int period = std::max(1, (2048 - square1.frequency) * 128);
  square1.timer -= cycles;
  while (square1.timer <= 0) {
    square1.timer += period;
    square1.dutyStep = (square1.dutyStep + 1) % 8;
  }
}

void APU::getSamples(int16_t *left, int16_t *right) {
  if ((soundcnt_x & 0x0080) == 0) {
    *left = 0;
    *right = 0;
    return;
  }

  int16_t sample = 0;

  if (square1.enabled) {
    // Duty Cycles:
    // 0: 12.5% (1 0 0 0 0 0 0 0)
    // 1: 25%   (1 1 0 0 0 0 0 0)
    // 2: 50%   (1 1 1 1 0 0 0 0)
    // 3: 75%   (1 1 1 1 1 1 0 0)

    int bit = 0;
    switch (square1.duty) {
    case 0:
      bit = (square1.dutyStep == 0);
      break;
    case 1:
      bit = (square1.dutyStep < 2);
      break;
    case 2:
      bit = (square1.dutyStep < 4);
      break;
    case 3:
      bit = (square1.dutyStep < 6);
      break;
    }

    if (bit) {
      sample = square1.envelopeVolume * 500; // Arbitrary amplification
    } else {
      sample = -square1.envelopeVolume * 500;
    }
  }

  *left = sample;
  *right = sample;

  // Mix DirectSound (FIFO A and B)
  int dsA = fifoA.lastSample;
  int dsB = fifoB.lastSample;

  int dsAVol = (soundcnt_h & 0x0004) ? 100 : 50; // Bit 2
  int dsBVol = (soundcnt_h & 0x0008) ? 100 : 50; // Bit 3

  dsA = (dsA * dsAVol) / 100;
  dsB = (dsB * dsBVol) / 100;

  int dsLeft = 0;
  int dsRight = 0;

  if (soundcnt_h & 0x0100)
    dsRight += dsA; // Bit 8
  if (soundcnt_h & 0x0200)
    dsLeft += dsA; // Bit 9
  if (soundcnt_h & 0x1000)
    dsRight += dsB; // Bit 12
  if (soundcnt_h & 0x2000)
    dsLeft += dsB; // Bit 13

  // Arbitrary scaling for 16-bit audio output
  int outL = *left + dsLeft * 64;
  int outR = *right + dsRight * 64;
  if (outL < -32768)
    outL = -32768;
  else if (outL > 32767)
    outL = 32767;
  if (outR < -32768)
    outR = -32768;
  else if (outR > 32767)
    outR = 32767;
  *left = outL;
  *right = outR;
}

uint8_t APU::read8(uint32_t addr) {
  const uint16_t value = read16(addr & ~1u);
  return (addr & 1u) ? static_cast<uint8_t>(value >> 8)
                     : static_cast<uint8_t>(value);
}

void APU::write8(uint32_t addr, uint8_t value) {
  const uint32_t aligned = addr & ~1u;
  uint16_t current = read16(aligned);
  if (addr & 1u)
    current = static_cast<uint16_t>((current & 0x00FFu) | (value << 8));
  else
    current = static_cast<uint16_t>((current & 0xFF00u) | value);
  write16(aligned, current);
}

uint16_t APU::read16(uint32_t addr) {
  const uint32_t offset = addr - 0x04000000;
  switch (offset & ~1u) {
  case IO::SOUND1CNT_L:
    return sound1cnt_l;
  case IO::SOUND1CNT_H:
    return sound1cnt_h;
  case IO::SOUND1CNT_X:
    return static_cast<uint16_t>(sound1cnt_x | (square1.enabled ? 0x8000 : 0));
  case IO::SOUNDCNT_L:
    return soundcnt_l;
  case IO::SOUNDCNT_H:
    return soundcnt_h;
  case IO::SOUNDCNT_X:
    return soundcnt_x;
  default:
    return 0;
  }
}

void APU::write16(uint32_t addr, uint16_t value) {
  uint32_t offset = addr - 0x04000000;

  switch (offset) {
  case IO::SOUND1CNT_L: // 0x60 Sweep
    sound1cnt_l = value;
    break;
  case IO::SOUND1CNT_H: // 0x62 Duty/Len/Env
    sound1cnt_h = value;
    square1.duty = (value >> 6) & 3;
    square1.envelopeVolume = (value >> 12) & 0xF;
    break;
  case IO::SOUND1CNT_X: // 0x64 Freq/Control
    sound1cnt_x = value;
    square1.frequency = value & 0x7FF;
    if (value & 0x8000) { // Initial
      square1.enabled = true;
      square1.timer = std::max(1, (2048 - square1.frequency) * 128);
      square1.dutyStep = 0;
      // Reload envelope, etc.
    }
    break;
  case IO::SOUNDCNT_L: // 0x80
    soundcnt_l = value;
    break;
  case IO::SOUNDCNT_H: // 0x82
    soundcnt_h = value;
    if (value & 0x0800)
      fifoA.reset();
    if (value & 0x8000)
      fifoB.reset();
    break;
  case IO::SOUNDCNT_X: // 0x84
    soundcnt_x = value;
    break;
  }
}

void APU::write32(uint32_t addr, uint32_t value) {
  uint32_t offset = addr - 0x04000000;
  if (offset == IO::FIFO_A) {
    fifoA.push32(value);
  } else if (offset == IO::FIFO_B) {
    fifoB.push32(value);
  } else {
    write16(addr, value & 0xFFFF);
    write16(addr + 2, (value >> 16) & 0xFFFF);
  }
}

void APU::onTimerOverflow(int timerId) {
  int dmaATimer = (soundcnt_h >> 10) & 1; // Bit 10
  int dmaBTimer = (soundcnt_h >> 14) & 1; // Bit 14

  if (timerId == dmaATimer && (soundcnt_h & 0x0300)) {
    fifoA.pop();
  }
  if (timerId == dmaBTimer && (soundcnt_h & 0x3000)) {
    fifoB.pop();
  }
}

} // namespace Core
