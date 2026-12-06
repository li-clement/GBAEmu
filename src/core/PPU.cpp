#include "PPU.h"
#include "Accel/AccelBackend.h"
#include "IORegisters.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

namespace Core {

namespace {

inline uint8_t expand5to8(uint8_t c) { return (c << 3) | (c >> 2); }

inline uint32_t expand15to32(uint16_t color15) {
  uint8_t r = expand5to8(color15 & 0x1Fu);
  uint8_t g = expand5to8((color15 >> 5) & 0x1Fu);
  uint8_t b = expand5to8((color15 >> 10) & 0x1Fu);
  return (0xFFu << 24) | (static_cast<uint32_t>(b) << 16) |
         (static_cast<uint32_t>(g) << 8) | r;
}

#ifdef __ARM_NEON
inline void expand5to8_neon_8pixels(const uint16_t *src15, uint32_t *dst32) {
  uint16x8_t color16 = vld1q_u16(src15);

  uint16x8_t r_mask = vdupq_n_u16(0x001F);
  uint16x8_t g_mask = vdupq_n_u16(0x03E0);
  uint16x8_t b_mask = vdupq_n_u16(0x7C00);

  uint16x8_t r16 = vandq_u16(color16, r_mask);
  uint16x8_t g16 = vshrq_n_u16(vandq_u16(color16, g_mask), 5);
  uint16x8_t b16 = vshrq_n_u16(vandq_u16(color16, b_mask), 10);

  uint8x8_t r8 = vmovn_u16(r16);
  uint8x8_t g8 = vmovn_u16(g16);
  uint8x8_t b8 = vmovn_u16(b16);

  uint8x8_t r_final = vorr_u8(vshl_n_u8(r8, 3), vshr_n_u8(r8, 2));
  uint8x8_t g_final = vorr_u8(vshl_n_u8(g8, 3), vshr_n_u8(g8, 2));
  uint8x8_t b_final = vorr_u8(vshl_n_u8(b8, 3), vshr_n_u8(b8, 2));
  uint8x8_t alpha = vdup_n_u8(0xFF);

  uint8x8x4_t rgba;
  rgba.val[0] = r_final;
  rgba.val[1] = g_final;
  rgba.val[2] = b_final;
  rgba.val[3] = alpha;

  vst4_u8(reinterpret_cast<uint8_t *>(dst32), rgba);
}
#endif

// 将 RGBA8888 行解包到连续 SoA FP32 平面（范围 [0.0, 1.0]）
void unpackRGBA8888ToSoA(const uint32_t *srcRGBA, int width, int height,
                         size_t pixelStride, float *dstR, float *dstG,
                         float *dstB) {
  const float inv255 = 1.0f / 255.0f;
#ifdef __ARM_NEON
  const float32x4_t vInv255 = vdupq_n_f32(inv255);
#endif
  for (int y = 0; y < height; ++y) {
    const uint32_t *srcRow = srcRGBA + static_cast<size_t>(y) * pixelStride;
    float *rRow = dstR + static_cast<size_t>(y) * width;
    float *gRow = dstG + static_cast<size_t>(y) * width;
    float *bRow = dstB + static_cast<size_t>(y) * width;
    int x = 0;
#ifdef __ARM_NEON
    for (; x <= width - 8; x += 8) {
      uint8x8x4_t px = vld4_u8(reinterpret_cast<const uint8_t *>(srcRow + x));
      uint16x8_t r16 = vmovl_u8(px.val[0]);
      uint16x8_t g16 = vmovl_u8(px.val[1]);
      uint16x8_t b16 = vmovl_u8(px.val[2]);

      float32x4_t rfLo =
          vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(r16))), vInv255);
      float32x4_t rfHi =
          vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(r16))), vInv255);
      float32x4_t gfLo =
          vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(g16))), vInv255);
      float32x4_t gfHi =
          vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(g16))), vInv255);
      float32x4_t bfLo =
          vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(b16))), vInv255);
      float32x4_t bfHi =
          vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(b16))), vInv255);

      vst1q_f32(rRow + x + 0, rfLo);
      vst1q_f32(rRow + x + 4, rfHi);
      vst1q_f32(gRow + x + 0, gfLo);
      vst1q_f32(gRow + x + 4, gfHi);
      vst1q_f32(bRow + x + 0, bfLo);
      vst1q_f32(bRow + x + 4, bfHi);
    }
#endif
    for (; x < width; ++x) {
      uint32_t c = srcRow[x];
      rRow[x] = static_cast<float>(c & 0xFFu) * inv255;
      gRow[x] = static_cast<float>((c >> 8) & 0xFFu) * inv255;
      bRow[x] = static_cast<float>((c >> 16) & 0xFFu) * inv255;
    }
  }
}

// 将连续 SoA FP32 平面钳位 [0.0, 1.0] 并打包写回 RGBA8888（Alpha 固定为 0xFF）
void packSoAToRGBA8888(const float *srcR, const float *srcG, const float *srcB,
                       int width, int height, uint32_t *dstRGBA,
                       size_t dstPixelStride) {
#ifdef __ARM_NEON
  const float32x4_t vZero = vdupq_n_f32(0.0f);
  const float32x4_t vOne = vdupq_n_f32(1.0f);
  const float32x4_t v255 = vdupq_n_f32(255.0f);
  const uint8x8_t vAlpha = vdup_n_u8(0xFFu);
#endif
  for (int y = 0; y < height; ++y) {
    const float *rRow = srcR + static_cast<size_t>(y) * width;
    const float *gRow = srcG + static_cast<size_t>(y) * width;
    const float *bRow = srcB + static_cast<size_t>(y) * width;
    uint32_t *dstRow = dstRGBA + static_cast<size_t>(y) * dstPixelStride;
    int x = 0;
#ifdef __ARM_NEON
    auto toU8x8 = [&](const float *p) -> uint8x8_t {
      float32x4_t vLo = vminq_f32(vmaxq_f32(vld1q_f32(p + 0), vZero), vOne);
      float32x4_t vHi = vminq_f32(vmaxq_f32(vld1q_f32(p + 4), vZero), vOne);
      uint32x4_t uLo = vcvtnq_u32_f32(vmulq_f32(vLo, v255));
      uint32x4_t uHi = vcvtnq_u32_f32(vmulq_f32(vHi, v255));
      uint16x4_t nLo = vqmovn_u32(uLo);
      uint16x4_t nHi = vqmovn_u32(uHi);
      return vqmovn_u16(vcombine_u16(nLo, nHi));
    };

    for (; x <= width - 8; x += 8) {
      uint8x8x4_t rgba;
      rgba.val[0] = toU8x8(rRow + x);
      rgba.val[1] = toU8x8(gRow + x);
      rgba.val[2] = toU8x8(bRow + x);
      rgba.val[3] = vAlpha;
      vst4_u8(reinterpret_cast<uint8_t *>(dstRow + x), rgba);
    }
#endif
    for (; x < width; ++x) {
      auto toByte = [](float v) -> uint32_t {
        float c = std::clamp(v, 0.0f, 1.0f);
        return static_cast<uint32_t>(std::lround(c * 255.0f)) & 0xFFu;
      };
      uint32_t r = toByte(rRow[x]);
      uint32_t g = toByte(gRow[x]);
      uint32_t b = toByte(bRow[x]);
      dstRow[x] = (0xFFu << 24) | (b << 16) | (g << 8) | r;
    }
  }
}

inline double sincPi(double x) {
  if (std::abs(x) < 1e-12)
    return 1.0;
  double px = M_PI * x;
  return std::sin(px) / px;
}

inline double lanczos3Kernel(double x) {
  double ax = std::abs(x);
  if (ax >= 3.0)
    return 0.0;
  return sincPi(x) * sincPi(x / 3.0);
}

// 统一构造 OAM 尺寸查表
constexpr int kObjSizes[3][4][2] = {
    {{8, 8}, {16, 16}, {32, 32}, {64, 64}},
    {{16, 8}, {32, 8}, {32, 16}, {64, 32}},
    {{8, 16}, {8, 32}, {16, 32}, {32, 64}}};

} // namespace

float *PPU::AlignedBuffer::ensure(size_t count) {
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

PPU::PPU(std::shared_ptr<Bus> bus) : bus(bus) {
  std::fill_n(palCache32_, 512, 0xFF000000u);
  std::memset(scanlines_, 0, sizeof(scanlines_));
  std::memset(oamRows_, 0, sizeof(oamRows_));
}

PPU::~PPU() {}

void PPU::updatePaletteCache() {
  if (!bus->isPaletteDirty())
    return;

  const uint8_t *pal = bus->getPalettePointer();
#ifdef __ARM_NEON
  for (int i = 0; i < 512; i += 8) {
    expand5to8_neon_8pixels(reinterpret_cast<const uint16_t *>(&pal[i * 2]),
                            &palCache32_[i]);
  }
#else
  for (int i = 0; i < 512; ++i) {
    palCache32_[i] = expand15to32(Bus::load16LE(&pal[i * 2]));
  }
#endif
  bus->clearPaletteDirty();
}

const PPU::ScanlineState &PPU::getScanlineState(int line) const {
  int clamped = std::clamp(line, 0, 159);
  return scanlines_[clamped];
}

void PPU::buildOamRowTable(const uint8_t *oam, LineOamList outRows[160]) {
  for (int l = 0; l < 160; ++l) {
    outRows[l].count = 0;
    outRows[l].winCount = 0;
    outRows[l].hasSemiObj = 0;
  }
  if (!oam)
    return;

  for (int i = 0; i < 128; ++i) {
    const int off = i * 8;
    const uint16_t attr0 = Bus::load16LE(&oam[off]);
    const int objMode = (attr0 >> 8) & 0x3;
    const int gfxMode = (attr0 >> 10) & 0x3;
    // objMode == 2 为隐藏精灵，gfxMode == 3 为硬件禁用
    if (objMode == 2 || gfxMode == 3)
      continue;

    const int shape = (attr0 >> 14) & 0x3;
    if (shape == 3)
      continue;

    const uint16_t attr1 = Bus::load16LE(&oam[off + 2]);
    const int size = (attr1 >> 14) & 0x3;
    const int width = kObjSizes[shape][size][0];
    const int height = kObjSizes[shape][size][1];
    const bool isDoubleSize = (objMode == 3);
    const int boxW = isDoubleSize ? (width * 2) : width;
    const int boxH = isDoubleSize ? (height * 2) : height;

    int x = attr1 & 0x1FF;
    if (x >= 256)
      x -= 512;
    if (x + boxW <= 0 || x >= 240)
      continue;

    int y = attr0 & 0xFF;
    if (y >= 160)
      y -= 256;
    const int yStart = std::max(0, y);
    const int yEnd = std::min(160, y + boxH);
    if (yStart >= yEnd)
      continue;

    const uint8_t idx = static_cast<uint8_t>(i);
    if (gfxMode == 2) {
      for (int l = yStart; l < yEnd; ++l) {
        LineOamList &row = outRows[l];
        if (row.winCount < 128)
          row.winIndices[row.winCount++] = idx;
      }
    } else {
      const uint8_t semiFlag = (gfxMode == 1) ? 1u : 0u;
      for (int l = yStart; l < yEnd; ++l) {
        LineOamList &row = outRows[l];
        if (row.count < 128)
          row.indices[row.count++] = idx;
        row.hasSemiObj |= semiFlag;
      }
    }
  }
}

void PPU::updateOamRowTable() {
  if (!bus->isOamDirty())
    return;
  buildOamRowTable(bus->getOAMPointer(), oamRows_);
  bus->clearOamDirty();
}

void PPU::captureScanlineState(int line) {
  if (line < 0 || line >= 160)
    return;

  ScanlineState &st = scanlines_[line];
  const uint16_t dispcnt = bus->readIO16Direct(IO::DISPCNT);
  st.dispcnt = dispcnt;
  st.bldcnt = bus->readIO16Direct(IO::BLDCNT);
  st.bldalpha = bus->readIO16Direct(IO::BLDALPHA);
  st.bldy = bus->readIO16Direct(IO::BLDY);

  if (dispcnt & 0xE000u) {
    st.win0h = bus->readIO16Direct(IO::WIN0H);
    st.win1h = bus->readIO16Direct(IO::WIN1H);
    st.win0v = bus->readIO16Direct(IO::WIN0V);
    st.win1v = bus->readIO16Direct(IO::WIN1V);
    st.winin = bus->readIO16Direct(IO::WININ);
    st.winout = bus->readIO16Direct(IO::WINOUT);
  }

  static constexpr uint16_t BGCNT_OFFS[4] = {IO::BG0CNT, IO::BG1CNT,
                                             IO::BG2CNT, IO::BG3CNT};
  static constexpr uint16_t BGHOFS_OFFS[4] = {IO::BG0HOFS, IO::BG1HOFS,
                                              IO::BG2HOFS, IO::BG3HOFS};
  static constexpr uint16_t BGVOFS_OFFS[4] = {IO::BG0VOFS, IO::BG1VOFS,
                                              IO::BG2VOFS, IO::BG3VOFS};
  for (int bg = 0; bg < 4; ++bg) {
    st.bgcnt[bg] = bus->readIO16Direct(BGCNT_OFFS[bg]);
    st.bghofs[bg] = bus->readIO16Direct(BGHOFS_OFFS[bg]) & 0x1FFu;
    st.bgvofs[bg] = bus->readIO16Direct(BGVOFS_OFFS[bg]) & 0x1FFu;
  }

  const int mode = dispcnt & IO::DISPCNT_MODE_MASK;
  if (mode == 1 || mode == 2) {
    st.bg2pa = static_cast<int16_t>(bus->readIO16Direct(IO::BG2PA));
    st.bg2pb = static_cast<int16_t>(bus->readIO16Direct(IO::BG2PB));
    st.bg2pc = static_cast<int16_t>(bus->readIO16Direct(IO::BG2PC));
    st.bg2pd = static_cast<int16_t>(bus->readIO16Direct(IO::BG2PD));
    int32_t x2 = static_cast<int32_t>(bus->readIO32Direct(IO::BG2X_L));
    int32_t y2 = static_cast<int32_t>(bus->readIO32Direct(IO::BG2Y_L));
    st.bg2x = (x2 << 4) >> 4;
    st.bg2y = (y2 << 4) >> 4;
  }
  if (mode == 2) {
    st.bg3pa = static_cast<int16_t>(bus->readIO16Direct(IO::BG3PA));
    st.bg3pb = static_cast<int16_t>(bus->readIO16Direct(IO::BG3PB));
    st.bg3pc = static_cast<int16_t>(bus->readIO16Direct(IO::BG3PC));
    st.bg3pd = static_cast<int16_t>(bus->readIO16Direct(IO::BG3PD));
    int32_t x3 = static_cast<int32_t>(bus->readIO32Direct(IO::BG3X_L));
    int32_t y3 = static_cast<int32_t>(bus->readIO32Direct(IO::BG3Y_L));
    st.bg3x = (x3 << 4) >> 4;
    st.bg3y = (y3 << 4) >> 4;
  }
}

void PPU::ensureSourcePlanes(size_t pixelCount) {
  srcPlaneR_.ensure(pixelCount);
  srcPlaneG_.ensure(pixelCount);
  srcPlaneB_.ensure(pixelCount);
  colorPlaneR_.ensure(pixelCount);
  colorPlaneG_.ensure(pixelCount);
  colorPlaneB_.ensure(pixelCount);
}

void PPU::ensureScaleBuffers(int dstW, int dstH, UpscaleFilter filter) {
  const size_t dstPixels = static_cast<size_t>(dstW) * dstH;
  convScratch_.ensure(static_cast<size_t>(dstH) * 240u);
  dstPlaneR_.ensure(dstPixels);
  dstPlaneG_.ensure(dstPixels);
  dstPlaneB_.ensure(dstPixels);

  if (dstW != cachedDstW_ || dstH != cachedDstH_ || filter != cachedFilter_) {
    float *wV = weightV_.ensure(static_cast<size_t>(dstH) * 160u);
    float *wH = weightH_.ensure(static_cast<size_t>(240u) * dstW);
    switch (filter) {
    case UpscaleFilter::PixelSharp:
      buildPixelSharpWeights(160, dstH, false, wV);
      buildPixelSharpWeights(240, dstW, true, wH);
      break;
    case UpscaleFilter::LCDGrid:
      buildLcdGridWeights(160, dstH, false, wV);
      buildLcdGridWeights(240, dstW, true, wH);
      break;
    case UpscaleFilter::Lanczos3:
      buildLanczos3Weights(160, dstH, false, wV);
      buildLanczos3Weights(240, dstW, true, wH);
      break;
    }
    cachedDstW_ = dstW;
    cachedDstH_ = dstH;
    cachedFilter_ = filter;
  }
}

void PPU::buildPixelSharpWeights(int srcLen, int dstLen,
                                 bool transposeForRightMul, float *outMatrix) {
  if (srcLen <= 0 || dstLen <= 0 || !outMatrix)
    return;

  const size_t total = static_cast<size_t>(srcLen) * dstLen;
  std::fill_n(outMatrix, total, 0.0f);

  auto setWeight = [&](int d, int s, float w) {
    if (!transposeForRightMul) {
      outMatrix[static_cast<size_t>(d) * srcLen + s] = w;
    } else {
      outMatrix[static_cast<size_t>(s) * dstLen + d] = w;
    }
  };

  // 整数倍放大：每个目标像素精确对齐所属源像素，做到 100% 锐利零模糊零振铃
  if (dstLen >= srcLen && (dstLen % srcLen) == 0) {
    const int scale = dstLen / srcLen;
    for (int d = 0; d < dstLen; ++d) {
      setWeight(d, d / scale, 1.0f);
    }
    return;
  }

  // 非整数倍缩放：计算目标像素覆盖区间与源像素区域的精确交集面积（Sharp-Box）
  const double step = static_cast<double>(srcLen) / dstLen;
  for (int d = 0; d < dstLen; ++d) {
    const double left = d * step;
    const double right = (d + 1) * step;
    const int sStart = std::max(0, static_cast<int>(std::floor(left)));
    const int sEnd = std::min(srcLen - 1, static_cast<int>(std::ceil(right)) - 1);
    double sum = 0.0;
    for (int s = sStart; s <= sEnd; ++s) {
      double overlap =
          std::min(right, static_cast<double>(s + 1)) -
          std::max(left, static_cast<double>(s));
      if (overlap > 0.0)
        sum += overlap;
    }
    if (sum <= 1e-12) {
      int nearest = std::clamp(static_cast<int>(std::floor((left + right) * 0.5)),
                               0, srcLen - 1);
      setWeight(d, nearest, 1.0f);
      continue;
    }
    const double invSum = 1.0 / sum;
    for (int s = sStart; s <= sEnd; ++s) {
      double overlap =
          std::min(right, static_cast<double>(s + 1)) -
          std::max(left, static_cast<double>(s));
      if (overlap > 0.0) {
        setWeight(d, s, static_cast<float>(overlap * invSum));
      }
    }
  }
}

void PPU::buildLcdGridWeights(int srcLen, int dstLen,
                              bool transposeForRightMul, float *outMatrix) {
  buildPixelSharpWeights(srcLen, dstLen, transposeForRightMul, outMatrix);
  if (dstLen < srcLen || (dstLen % srcLen) != 0)
    return;

  const int scale = dstLen / srcLen;
  if (scale < 3)
    return;

  // 在锐利像素内部边缘施加轻微点阵轮廓，保留干净掌机颗粒感而不糊边
  for (int d = 0; d < dstLen; ++d) {
    const int sub = d % scale;
    const int s = d / scale;
    float gain = 1.0f;
    if (scale == 3) {
      static constexpr float kProfile3x[3] = {0.93f, 1.04f, 0.93f};
      gain = kProfile3x[sub];
    } else {
      gain = (sub == 0 || sub == scale - 1) ? 0.93f : 1.03f;
    }
    if (!transposeForRightMul) {
      outMatrix[static_cast<size_t>(d) * srcLen + s] *= gain;
    } else {
      outMatrix[static_cast<size_t>(s) * dstLen + d] *= gain;
    }
  }
}

void PPU::buildLanczos3Weights(int srcLen, int dstLen,
                               bool transposeForRightMul, float *outMatrix) {
  if (srcLen <= 0 || dstLen <= 0 || !outMatrix)
    return;

  std::vector<double> row(static_cast<size_t>(srcLen), 0.0);
  // 下采样时等比例展宽支持域以提供抗混叠低通效果
  const double scale =
      (dstLen < srcLen) ? (static_cast<double>(srcLen) / dstLen) : 1.0;

  for (int d = 0; d < dstLen; ++d) {
    const double center =
        (d + 0.5) * (static_cast<double>(srcLen) / dstLen) - 0.5;
    double sum = 0.0;
    for (int s = 0; s < srcLen; ++s) {
      double w = lanczos3Kernel((s - center) / scale);
      row[static_cast<size_t>(s)] = w;
      sum += w;
    }
    const double invSum = (std::abs(sum) > 1e-12) ? (1.0 / sum) : 1.0;
    if (!transposeForRightMul) {
      float *dstRow = outMatrix + static_cast<size_t>(d) * srcLen;
      for (int s = 0; s < srcLen; ++s) {
        dstRow[s] = static_cast<float>(row[static_cast<size_t>(s)] * invSum);
      }
    } else {
      for (int s = 0; s < srcLen; ++s) {
        outMatrix[static_cast<size_t>(s) * dstLen + d] =
            static_cast<float>(row[static_cast<size_t>(s)] * invSum);
      }
    }
  }
}

void PPU::generateAffineGridBatch(int bgIndex, int startLine, int lineCount,
                                  int32_t *outTexX, int32_t *outTexY) const {
  if (lineCount <= 0 || startLine < 0 || startLine + lineCount > 160 ||
      !outTexX || !outTexY || (bgIndex != 2 && bgIndex != 3)) {
    return;
  }

  float pa[160], pc[160], rx[160], ry[160];
  const float inv256 = 1.0f / 256.0f;

  for (int i = 0; i < lineCount; ++i) {
    const int line = startLine + i;
    const ScanlineState &st = scanlines_[line];
    const int16_t rawPa = (bgIndex == 2) ? st.bg2pa : st.bg3pa;
    const int16_t rawPb = (bgIndex == 2) ? st.bg2pb : st.bg3pb;
    const int16_t rawPc = (bgIndex == 2) ? st.bg2pc : st.bg3pc;
    const int16_t rawPd = (bgIndex == 2) ? st.bg2pd : st.bg3pd;
    const int32_t refX = (bgIndex == 2) ? st.bg2x : st.bg3x;
    const int32_t refY = (bgIndex == 2) ? st.bg2y : st.bg3y;

    const int32_t curX = refX + static_cast<int32_t>(rawPb) * line;
    const int32_t curY = refY + static_cast<int32_t>(rawPd) * line;

    pa[i] = static_cast<float>(rawPa) * inv256;
    pc[i] = static_cast<float>(rawPc) * inv256;
    rx[i] = static_cast<float>(curX) * inv256;
    ry[i] = static_cast<float>(curY) * inv256;
  }

  Core::Accel::getActiveOps().generateAffineGrid(lineCount, 240, pa, pc, rx, ry,
                                                 outTexX, outTexY);
}

void PPU::applyColorCorrectionFrame(uint32_t *rgbaFrame, int width, int height,
                                    size_t pixelStride) {
  if (!rgbaFrame || width <= 0 || height <= 0)
    return;
  const size_t totalPixels = static_cast<size_t>(width) * height;
  ensureSourcePlanes(totalPixels);

  unpackRGBA8888ToSoA(rgbaFrame, width, height, pixelStride, srcPlaneR_.ptr,
                      srcPlaneG_.ptr, srcPlaneB_.ptr);
  const auto t0 = std::chrono::steady_clock::now();
  Core::Accel::getActiveOps().applyColorMatrixSoA(
      totalPixels, srcPlaneR_.ptr, srcPlaneG_.ptr, srcPlaneB_.ptr,
      kGbaLcdColorMatrix, kGbaLcdColorBias, colorPlaneR_.ptr, colorPlaneG_.ptr,
      colorPlaneB_.ptr);
  const auto t1 = std::chrono::steady_clock::now();
  Core::Accel::recordOpTime(
      Core::Accel::getActiveBackend(), false,
      static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));
  packSoAToRGBA8888(colorPlaneR_.ptr, colorPlaneG_.ptr, colorPlaneB_.ptr, width,
                    height, rgbaFrame, pixelStride);
}

void PPU::postProcessAndUpscale(const uint32_t *src240x160,
                                size_t srcPixelStride, uint32_t *dstRGBA,
                                int dstW, int dstH, size_t dstPixelStride,
                                bool applyLcdColor, UpscaleFilter filter) {
  if (!src240x160 || !dstRGBA || dstW <= 0 || dstH <= 0)
    return;

  constexpr size_t kSrcPixels = 240u * 160u;
  ensureSourcePlanes(kSrcPixels);

  unpackRGBA8888ToSoA(src240x160, 240, 160, srcPixelStride, srcPlaneR_.ptr,
                      srcPlaneG_.ptr, srcPlaneB_.ptr);

  const float *workR = srcPlaneR_.ptr;
  const float *workG = srcPlaneG_.ptr;
  const float *workB = srcPlaneB_.ptr;

  if (applyLcdColor) {
    const auto t0 = std::chrono::steady_clock::now();
    Core::Accel::getActiveOps().applyColorMatrixSoA(
        kSrcPixels, srcPlaneR_.ptr, srcPlaneG_.ptr, srcPlaneB_.ptr,
        kGbaLcdColorMatrix, kGbaLcdColorBias, colorPlaneR_.ptr,
        colorPlaneG_.ptr, colorPlaneB_.ptr);
    const auto t1 = std::chrono::steady_clock::now();
    Core::Accel::recordOpTime(
        Core::Accel::getActiveBackend(), false,
        static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                .count()));
    workR = colorPlaneR_.ptr;
    workG = colorPlaneG_.ptr;
    workB = colorPlaneB_.ptr;
  }

  if (dstW == 240 && dstH == 160) {
    packSoAToRGBA8888(workR, workG, workB, 240, 160, dstRGBA, dstPixelStride);
    return;
  }

  ensureScaleBuffers(dstW, dstH, filter);

  const Core::Accel::Backend backend = Core::Accel::getActiveBackend();
  Core::Accel::separableConv2D(backend, 160, 240, dstH, dstW, workR,
                               weightV_.ptr, weightH_.ptr, convScratch_.ptr,
                               dstPlaneR_.ptr);
  Core::Accel::separableConv2D(backend, 160, 240, dstH, dstW, workG,
                               weightV_.ptr, weightH_.ptr, convScratch_.ptr,
                               dstPlaneG_.ptr);
  Core::Accel::separableConv2D(backend, 160, 240, dstH, dstW, workB,
                               weightV_.ptr, weightH_.ptr, convScratch_.ptr,
                               dstPlaneB_.ptr);

  packSoAToRGBA8888(dstPlaneR_.ptr, dstPlaneG_.ptr, dstPlaneB_.ptr, dstW, dstH,
                    dstRGBA, dstPixelStride);
}

bool PPU::hasSemiTransparentObjOnLine(int line, uint16_t dispcnt) const {
  if (!(dispcnt & IO::DISPCNT_OBJ_ENABLE) || line < 0 || line >= 160)
    return false;
  return oamRows_[line].hasSemiObj != 0;
}

namespace {

// 读取一个精灵像素的调色板索引（0 表示透明）
inline uint8_t sampleObjPixel(const uint8_t *vram, int spriteCol, int spriteRow,
                              int width, int tileIndex, int colorMode,
                              bool mapping1D) {
  constexpr uint32_t kObjVramBase = 0x10000u;
  const int tx = spriteCol >> 3;
  const int lx = spriteCol & 7;
  const int ty = spriteRow >> 3;
  const int ly = spriteRow & 7;
  const int tileStride = colorMode ? 2 : 1;
  const int baseTile = (colorMode && !mapping1D) ? (tileIndex & ~1) : tileIndex;
  const int rowTileBase =
      mapping1D ? (ty * (width >> 3) * tileStride) : (ty * 32);
  const int currentTileIndex = (baseTile + rowTileBase + tx * tileStride) & 0x3FF;

  if (colorMode == 0) {
    uint32_t pixelOffset = kObjVramBase +
                           static_cast<uint32_t>(currentTileIndex) * 32u +
                           static_cast<uint32_t>(ly) * 4u +
                           static_cast<uint32_t>(lx >> 1);
    uint8_t byte = vram[pixelOffset];
    return (lx & 1) ? ((byte >> 4) & 0xFu) : (byte & 0xFu);
  } else {
    uint32_t pixelOffset = kObjVramBase +
                           static_cast<uint32_t>(currentTileIndex) * 32u +
                           static_cast<uint32_t>(ly) * 8u +
                           static_cast<uint32_t>(lx);
    return vram[pixelOffset];
  }
}

inline bool hitWindowRange(int pos, uint16_t reg, bool isVertical) {
  const int v1 = (reg >> 8) & 0xFF;
  const int v2 = reg & 0xFF;
  if (v1 == v2)
    return false;
  if (!isVertical) {
    // 水平边界 [x1, x2)，若 x1 > x2 则环绕两侧
    if (v1 < v2)
      return pos >= v1 && pos < v2;
    return pos >= v1 || pos < v2;
  } else {
    if (v1 < v2)
      return pos >= v1 && pos < v2;
    return pos >= v1 || pos < v2;
  }
}

} // namespace

void PPU::buildScanlineWindowMask(int line, uint16_t dispcnt,
                                   uint8_t *winMask) const {
  const uint16_t winin = bus->readIO16Direct(IO::WININ);
  const uint16_t winout = bus->readIO16Direct(IO::WINOUT);
  const uint8_t outCtrl = static_cast<uint8_t>(winout & 0x3Fu);
  std::memset(winMask, outCtrl, 240);

  // 1. OBJ Window（仅遍历本行活跃 OBJ Window 精灵，优先级高于 WINOUT）
  if ((dispcnt & 0x8000u) && (dispcnt & IO::DISPCNT_OBJ_ENABLE)) {
    const LineOamList &rowOam = oamRows_[line];
    const uint8_t objWinCtrl = static_cast<uint8_t>((winout >> 8) & 0x3Fu);
    const uint8_t *oam = bus->getOAMPointer();
    const uint8_t *vram = bus->getVRAMPointer();
    const bool mapping1D = (dispcnt & IO::DISPCNT_OBJ_1D_MAP) != 0;

    for (uint16_t wIdx = 0; wIdx < rowOam.winCount; ++wIdx) {
      const int i = rowOam.winIndices[wIdx];
      const int off = i * 8;
      const uint16_t attr0 = Bus::load16LE(&oam[off]);
      const int objMode = (attr0 >> 8) & 0x3;
      const int shape = (attr0 >> 14) & 0x3;

      const uint16_t attr1 = Bus::load16LE(&oam[off + 2]);
      const int size = (attr1 >> 14) & 0x3;
      const int width = kObjSizes[shape][size][0];
      const int height = kObjSizes[shape][size][1];
      const bool isAffine = (objMode == 1 || objMode == 3);
      const bool isDoubleSize = (objMode == 3);
      const int boxW = isDoubleSize ? (width * 2) : width;
      const int boxH = isDoubleSize ? (height * 2) : height;

      int y = attr0 & 0xFF;
      if (y >= 160)
        y -= 256;
      if (line < y || line >= y + boxH)
        continue;

      int x = attr1 & 0x1FF;
      if (x >= 256)
        x -= 512;
      const int colStart = std::max(0, -x);
      const int colEnd = std::min(boxW, 240 - x);
      if (colStart >= colEnd)
        continue;

      const uint16_t attr2 = Bus::load16LE(&oam[off + 4]);
      const int colorMode = (attr0 >> 13) & 1;
      const int tileIndex = attr2 & 0x3FF;

      if (!isAffine) {
        const int hFlip = (attr1 >> 12) & 1;
        const int vFlip = (attr1 >> 13) & 1;
        const int spriteRow = vFlip ? (height - 1 - (line - y)) : (line - y);
        for (int col = colStart; col < colEnd; ++col) {
          const int spriteCol = hFlip ? (width - 1 - col) : col;
          if (sampleObjPixel(vram, spriteCol, spriteRow, width, tileIndex,
                             colorMode, mapping1D) != 0) {
            winMask[x + col] = objWinCtrl;
          }
        }
      } else {
        const int affIdx = (attr1 >> 9) & 0x1F;
        const int32_t pa =
            static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 6]));
        const int32_t pb =
            static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 14]));
        const int32_t pc =
            static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 22]));
        const int32_t pd =
            static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 30]));

        const int dy = (line - y) - (boxH >> 1);
        int32_t fx = pa * (colStart - (boxW >> 1)) + pb * dy + (width << 7);
        int32_t fy = pc * (colStart - (boxW >> 1)) + pd * dy + (height << 7);

        for (int col = colStart; col < colEnd; ++col, fx += pa, fy += pc) {
          const int spriteCol = fx >> 8;
          const int spriteRow = fy >> 8;
          if (static_cast<uint32_t>(spriteCol) >= static_cast<uint32_t>(width) ||
              static_cast<uint32_t>(spriteRow) >= static_cast<uint32_t>(height))
            continue;
          if (sampleObjPixel(vram, spriteCol, spriteRow, width, tileIndex,
                             colorMode, mapping1D) != 0) {
            winMask[x + col] = objWinCtrl;
          }
        }
      }
    }
  }

  // 2. WIN1（优先级高于 OBJ Window，低于 WIN0）
  if (dispcnt & 0x4000u) {
    const uint16_t win1v = bus->readIO16Direct(IO::WIN1V);
    if (hitWindowRange(line, win1v, true)) {
      const uint16_t win1h = bus->readIO16Direct(IO::WIN1H);
      const uint8_t win1Ctrl = static_cast<uint8_t>((winin >> 8) & 0x3Fu);
      for (int x = 0; x < 240; ++x) {
        if (hitWindowRange(x, win1h, false))
          winMask[x] = win1Ctrl;
      }
    }
  }

  // 3. WIN0（最高窗口优先级）
  if (dispcnt & 0x2000u) {
    const uint16_t win0v = bus->readIO16Direct(IO::WIN0V);
    if (hitWindowRange(line, win0v, true)) {
      const uint16_t win0h = bus->readIO16Direct(IO::WIN0H);
      const uint8_t win0Ctrl = static_cast<uint8_t>(winin & 0x3Fu);
      for (int x = 0; x < 240; ++x) {
        if (hitWindowRange(x, win0h, false))
          winMask[x] = win0Ctrl;
      }
    }
  }
}

inline void PPU::pushLayeredPixel(PPU::LayeredScanline &ls, int x, uint32_t color,
                                  uint8_t order, uint8_t layerBit,
                                  uint8_t semiObj) {
  if (order < ls.topOrder[x]) {
    ls.botColor[x] = ls.topColor[x];
    ls.botOrder[x] = ls.topOrder[x];
    ls.botLayer[x] = ls.topLayer[x];

    ls.topColor[x] = color;
    ls.topOrder[x] = order;
    ls.topLayer[x] = layerBit;
    ls.topSemiObj[x] = semiObj;
  } else if (order < ls.botOrder[x]) {
    ls.botColor[x] = color;
    ls.botOrder[x] = order;
    ls.botLayer[x] = layerBit;
  }
}

void PPU::resolveScanlineBlending(const LayeredScanline &ls, uint16_t bldcnt,
                                  uint16_t bldalpha, uint16_t bldy,
                                  const uint8_t *winMask,
                                  uint32_t *buffer) const {
  const int bldMode = (bldcnt >> 6) & 3;
  const uint8_t target1 = static_cast<uint8_t>(bldcnt & 0x3Fu);
  const uint8_t target2 = static_cast<uint8_t>((bldcnt >> 8) & 0x3Fu);
  const int16_t evaReg = static_cast<int16_t>(std::min(16, bldalpha & 0x1F));
  const int16_t evbReg =
      static_cast<int16_t>(std::min(16, (bldalpha >> 8) & 0x1F));
  const int16_t evyReg = static_cast<int16_t>(std::min(16, bldy & 0x1F));

  alignas(64) int16_t topCh[720];
  alignas(64) int16_t botCh[720];
  alignas(64) int16_t evaCh[720];
  alignas(64) int16_t evbCh[720];
  alignas(64) int16_t outCh[720];

  for (int x = 0; x < 240; ++x) {
    const uint32_t tc = ls.topColor[x];
    const uint32_t bc = ls.botColor[x];
    const int16_t tr = static_cast<int16_t>(tc & 0xFFu);
    const int16_t tg = static_cast<int16_t>((tc >> 8) & 0xFFu);
    const int16_t tb = static_cast<int16_t>((tc >> 16) & 0xFFu);

    int16_t br = 0, bg = 0, bb = 0;
    int16_t eva = 16, evb = 0;

    // 检查当前像素所在窗口是否允许颜色特殊效果（bit 5）
    const bool allowEffect = !winMask || ((winMask[x] & 0x20u) != 0);
    // 硬件优先级规则：半透明 OBJ + 2nd Target 优先于 BLDCNT 其他特殊效果（且即使窗口禁用特效也强制半透明混合）
    const bool semiHit = ls.topSemiObj[x] && ((ls.botLayer[x] & target2) != 0);
    if (semiHit ||
        (allowEffect && bldMode == 1 && ((ls.topLayer[x] & target1) != 0) &&
         ((ls.botLayer[x] & target2) != 0))) {
      br = static_cast<int16_t>(bc & 0xFFu);
      bg = static_cast<int16_t>((bc >> 8) & 0xFFu);
      bb = static_cast<int16_t>((bc >> 16) & 0xFFu);
      eva = evaReg;
      evb = evbReg;
    } else if (allowEffect && bldMode == 2 &&
               ((ls.topLayer[x] & target1) != 0)) {
      br = 255;
      bg = 255;
      bb = 255;
      eva = static_cast<int16_t>(16 - evyReg);
      evb = evyReg;
    } else if (allowEffect && bldMode == 3 &&
               ((ls.topLayer[x] & target1) != 0)) {
      eva = static_cast<int16_t>(16 - evyReg);
      evb = 0;
    }

    const int base = x * 3;
    topCh[base + 0] = tr;
    topCh[base + 1] = tg;
    topCh[base + 2] = tb;
    botCh[base + 0] = br;
    botCh[base + 1] = bg;
    botCh[base + 2] = bb;
    evaCh[base + 0] = eva;
    evaCh[base + 1] = eva;
    evaCh[base + 2] = eva;
    evbCh[base + 0] = evb;
    evbCh[base + 1] = evb;
    evbCh[base + 2] = evb;
  }

  const auto t0 = std::chrono::steady_clock::now();
  Core::Accel::getActiveOps().blendLayersAlpha(720, topCh, botCh, evaCh, evbCh,
                                               outCh);
  const auto t1 = std::chrono::steady_clock::now();
  Core::Accel::recordOpTime(
      Core::Accel::getActiveBackend(), false,
      static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
              .count()));

  for (int x = 0; x < 240; ++x) {
    const int base = x * 3;
    const uint32_t r = static_cast<uint32_t>(outCh[base + 0]) & 0xFFu;
    const uint32_t g = static_cast<uint32_t>(outCh[base + 1]) & 0xFFu;
    const uint32_t b = static_cast<uint32_t>(outCh[base + 2]) & 0xFFu;
    buffer[x] = (0xFFu << 24) | (b << 16) | (g << 8) | r;
  }
}

void PPU::renderScanline(int line, uint32_t *buffer) {
  if (!buffer || line < 0 || line >= 160)
    return;

  updatePaletteCache();
  updateOamRowTable();

  const uint16_t dispcnt = bus->readIO16Direct(IO::DISPCNT);
  const int mode = dispcnt & IO::DISPCNT_MODE_MASK;
  const uint16_t bldcnt = bus->readIO16Direct(IO::BLDCNT);
  const int bldMode = (bldcnt >> 6) & 3;

  // 记录基础扫描线状态快照
  ScanlineState &st = scanlines_[line];
  st.dispcnt = dispcnt;
  st.bldcnt = bldcnt;

  const bool needBlending =
      (bldMode != 0) || hasSemiTransparentObjOnLine(line, dispcnt);
  const bool anyWinEnabled = (dispcnt & 0xE000u) != 0;
  const bool needLayered = needBlending || anyWinEnabled;

  const uint8_t *vram = bus->getVRAMPointer();
  const uint32_t backdrop = palCache32_[0];

  if (!needLayered) {
    std::fill_n(buffer, 240, backdrop);

    if (mode == 0 || mode == 1 || mode == 2) {
      // 优先级编码：(priority << 1) | (isSprite ? 0 : 1)，Backdrop = 8
      uint8_t prioBuf[240];
      std::memset(prioBuf, 8, sizeof(prioBuf));

      static constexpr uint16_t BGCNT_OFFS[4] = {IO::BG0CNT, IO::BG1CNT,
                                                 IO::BG2CNT, IO::BG3CNT};
      uint16_t bgcnts[4] = {0, 0, 0, 0};
      for (int bg = 0; bg < 4; ++bg) {
        if (dispcnt & (1 << (8 + bg))) {
          bgcnts[bg] = bus->readIO16Direct(BGCNT_OFFS[bg]);
          st.bgcnt[bg] = bgcnts[bg];
        }
      }

      for (int p = 3; p >= 0; p--) {
        for (int bg = 3; bg >= 0; bg--) {
          if ((dispcnt & (1 << (8 + bg))) == 0)
            continue;
          uint16_t bgcnt = bgcnts[bg];
          if ((bgcnt & 0x3) != p)
            continue;

          bool affine = (mode == 2 && bg >= 2) || (mode == 1 && bg == 2);
          if (affine)
            renderAffineBackgroundLayer(line, buffer, prioBuf, bg, bgcnt);
          else if (mode != 2)
            renderBackgroundLayer(line, buffer, prioBuf, bg, bgcnt);
        }
      }

      if (dispcnt & IO::DISPCNT_OBJ_ENABLE) {
        renderSprites(line, buffer, prioBuf, dispcnt);
      }
    } else if (mode == 3) {
      uint32_t lineOffset = static_cast<uint32_t>(line) * 240u * 2u;
      int x = 0;
#ifdef __ARM_NEON
      for (; x <= 240 - 8; x += 8) {
        expand5to8_neon_8pixels(
            reinterpret_cast<const uint16_t *>(&vram[lineOffset + x * 2]),
            &buffer[x]);
      }
#endif
      for (; x < 240; x++) {
        uint16_t color15 = Bus::load16LE(&vram[lineOffset + x * 2]);
        buffer[x] = expand15to32(color15);
      }
    } else if (mode == 4) {
      uint32_t frameOffset = (dispcnt & 0x10u) ? 0xA000u : 0x0000u;
      uint32_t lineOffset = frameOffset + (static_cast<uint32_t>(line) * 240u);
      for (int x = 0; x < 240; x++) {
        uint8_t index = vram[lineOffset + x];
        buffer[x] = palCache32_[index];
      }
    } else if (mode == 5) {
      uint32_t frameOffset = (dispcnt & 0x10u) ? 0xA000u : 0x0000u;
      if (line >= 16 && line < 144) {
        uint32_t lineOffset =
            frameOffset + (static_cast<uint32_t>(line - 16) * 160u * 2u);
        int srcX = 0;
#ifdef __ARM_NEON
        for (; srcX <= 160 - 8; srcX += 8) {
          expand5to8_neon_8pixels(
              reinterpret_cast<const uint16_t *>(&vram[lineOffset + srcX * 2]),
              &buffer[40 + srcX]);
        }
#endif
        for (; srcX < 160; srcX++) {
          uint16_t color15 = Bus::load16LE(&vram[lineOffset + srcX * 2]);
          buffer[40 + srcX] = expand15to32(color15);
        }
      }
    }

    if (mode >= 3 && mode <= 5 && (dispcnt & IO::DISPCNT_OBJ_ENABLE)) {
      renderBitmapObjects(line, buffer, 0);
    }
    return;
  }

  // 双层混合 / 窗口裁剪路径：完整记录 Top/Bottom 图层并调度 accel alpha/brightness 混合
  uint8_t winMaskBuf[240];
  const uint8_t *winMask = nullptr;
  if (anyWinEnabled) {
    buildScanlineWindowMask(line, dispcnt, winMaskBuf);
    winMask = winMaskBuf;
  }

  const uint16_t bldalpha = bus->readIO16Direct(IO::BLDALPHA);
  const uint16_t bldy = bus->readIO16Direct(IO::BLDY);
  st.bldalpha = bldalpha;
  st.bldy = bldy;

  LayeredScanline ls;
  std::fill_n(ls.topColor, 240, backdrop);
  std::fill_n(ls.botColor, 240, backdrop);
  std::memset(ls.topOrder, 32, sizeof(ls.topOrder));
  std::memset(ls.botOrder, 32, sizeof(ls.botOrder));
  std::memset(ls.topLayer, 1u << 5, sizeof(ls.topLayer));
  std::memset(ls.botLayer, 1u << 5, sizeof(ls.botLayer));
  std::memset(ls.topSemiObj, 0, sizeof(ls.topSemiObj));

  if (mode == 0 || mode == 1 || mode == 2) {
    static constexpr uint16_t BGCNT_OFFS[4] = {IO::BG0CNT, IO::BG1CNT,
                                               IO::BG2CNT, IO::BG3CNT};
    for (int bg = 0; bg < 4; ++bg) {
      if ((dispcnt & (1 << (8 + bg))) == 0)
        continue;
      uint16_t bgcnt = bus->readIO16Direct(BGCNT_OFFS[bg]);
      st.bgcnt[bg] = bgcnt;
      bool affine = (mode == 2 && bg >= 2) || (mode == 1 && bg == 2);
      if (affine)
        renderAffineBackgroundLayerLayered(line, ls, bg, bgcnt, winMask);
      else if (mode != 2)
        renderBackgroundLayerLayered(line, ls, bg, bgcnt, winMask);
    }

    if (dispcnt & IO::DISPCNT_OBJ_ENABLE) {
      renderSpritesLayered(line, ls, dispcnt, false, 3, winMask);
    }
  } else {
    // Bitmap Modes (3/4/5)：位图视作 BG2（1 << 2）
    const uint16_t bg2cnt = bus->readIO16Direct(IO::BG2CNT);
    st.bgcnt[2] = bg2cnt;
    const int bg2Prio = bg2cnt & 0x3;
    const uint8_t bg2Order = static_cast<uint8_t>((bg2Prio << 3) + 3);

    if (dispcnt & IO::DISPCNT_BG2_ENABLE) {
      alignas(64) uint32_t bmpLine[240];
      if (mode == 3) {
        uint32_t lineOffset = static_cast<uint32_t>(line) * 240u * 2u;
        int x = 0;
#ifdef __ARM_NEON
        for (; x <= 240 - 8; x += 8) {
          expand5to8_neon_8pixels(
              reinterpret_cast<const uint16_t *>(&vram[lineOffset + x * 2]),
              &bmpLine[x]);
        }
#endif
        for (; x < 240; ++x) {
          bmpLine[x] =
              expand15to32(Bus::load16LE(&vram[lineOffset + x * 2]));
        }
        for (int i = 0; i < 240; ++i) {
          if (winMask && ((winMask[i] & (1u << 2)) == 0))
            continue;
          pushLayeredPixel(ls, i, bmpLine[i], bg2Order, 1u << 2, 0);
        }
      } else if (mode == 4) {
        uint32_t frameOffset = (dispcnt & 0x10u) ? 0xA000u : 0x0000u;
        uint32_t lineOffset = frameOffset + static_cast<uint32_t>(line) * 240u;
        for (int x = 0; x < 240; ++x) {
          if (winMask && ((winMask[x] & (1u << 2)) == 0))
            continue;
          uint8_t idx = vram[lineOffset + x];
          pushLayeredPixel(ls, x, palCache32_[idx], bg2Order, 1u << 2, 0);
        }
      } else if (mode == 5 && line >= 16 && line < 144) {
        uint32_t frameOffset = (dispcnt & 0x10u) ? 0xA000u : 0x0000u;
        uint32_t lineOffset =
            frameOffset + static_cast<uint32_t>(line - 16) * 160u * 2u;
        int srcX = 0;
#ifdef __ARM_NEON
        for (; srcX <= 160 - 8; srcX += 8) {
          expand5to8_neon_8pixels(
              reinterpret_cast<const uint16_t *>(&vram[lineOffset + srcX * 2]),
              &bmpLine[srcX]);
        }
#endif
        for (; srcX < 160; ++srcX) {
          bmpLine[srcX] =
              expand15to32(Bus::load16LE(&vram[lineOffset + srcX * 2]));
        }
        for (int x = 0; x < 160; ++x) {
          if (winMask && ((winMask[40 + x] & (1u << 2)) == 0))
            continue;
          pushLayeredPixel(ls, 40 + x, bmpLine[x], bg2Order, 1u << 2, 0);
        }
      }
    }

    if (dispcnt & IO::DISPCNT_OBJ_ENABLE) {
      renderSpritesLayered(line, ls, dispcnt, true, 0, winMask);
    }
  }

  resolveScanlineBlending(ls, bldcnt, bldalpha, bldy, winMask, buffer);
}

void PPU::renderAffineBackgroundLayer(int line, uint32_t *buffer,
                                      uint8_t *prioBuf, int bgIndex,
                                      uint16_t bgcnt) {
  const uint8_t *vram = bus->getVRAMPointer();
  const uint16_t paOffset = bgIndex == 2 ? IO::BG2PA : IO::BG3PA;
  const uint16_t pbOffset = bgIndex == 2 ? IO::BG2PB : IO::BG3PB;
  const uint16_t pcOffset = bgIndex == 2 ? IO::BG2PC : IO::BG3PC;
  const uint16_t pdOffset = bgIndex == 2 ? IO::BG2PD : IO::BG3PD;
  const uint16_t refXOffset = bgIndex == 2 ? IO::BG2X_L : IO::BG3X_L;
  const uint16_t refYOffset = bgIndex == 2 ? IO::BG2Y_L : IO::BG3Y_L;

  const int sizeCode = (bgcnt >> 14) & 3;
  const int size = 128 << sizeCode; // 128, 256, 512, 1024 px
  const int sizeMask = size - 1;
  const int tilesPerRow = size >> 3;
  const uint32_t mapOffset = static_cast<uint32_t>((bgcnt >> 8) & 0x1F) * 2048u;
  const uint32_t tileBase = static_cast<uint32_t>((bgcnt >> 2) & 3) * 16384u;
  const bool wrap = (bgcnt & 0x2000) != 0;
  const uint8_t myCode = static_cast<uint8_t>(((bgcnt & 3u) << 1) | 1u);

  const int16_t rawPa = static_cast<int16_t>(bus->readIO16Direct(paOffset));
  const int16_t rawPb = static_cast<int16_t>(bus->readIO16Direct(pbOffset));
  const int16_t rawPc = static_cast<int16_t>(bus->readIO16Direct(pcOffset));
  const int16_t rawPd = static_cast<int16_t>(bus->readIO16Direct(pdOffset));

  // 28-bit 有符号定点数参考坐标（20.8）
  int32_t refX = static_cast<int32_t>(bus->readIO32Direct(refXOffset));
  refX = (refX << 4) >> 4;
  int32_t refY = static_cast<int32_t>(bus->readIO32Direct(refYOffset));
  refY = (refY << 4) >> 4;

  // 保存到扫描线快照供批处理仿射网格接口读取
  ScanlineState &st = scanlines_[line];
  if (bgIndex == 2) {
    st.bg2pa = rawPa;
    st.bg2pb = rawPb;
    st.bg2pc = rawPc;
    st.bg2pd = rawPd;
    st.bg2x = refX;
    st.bg2y = refY;
  } else {
    st.bg3pa = rawPa;
    st.bg3pb = rawPb;
    st.bg3pc = rawPc;
    st.bg3pd = rawPd;
    st.bg3x = refX;
    st.bg3y = refY;
  }

  int32_t curX = refX + static_cast<int32_t>(rawPb) * line;
  int32_t curY = refY + static_cast<int32_t>(rawPd) * line;

  // 若启用环绕则提前对 20.8 定点数取模，确保后续浮点坐标处于 [0, 1024) 精确范围
  if (wrap) {
    const int32_t fixedMask = (size << 8) - 1;
    curX &= fixedMask;
    curY &= fixedMask;
  }

  const bool useAccelGrid =
      wrap || (std::abs(curX) < (1 << 22) && std::abs(curY) < (1 << 22));
  if (useAccelGrid) {
    const float inv256 = 1.0f / 256.0f;
    const float paF = static_cast<float>(rawPa) * inv256;
    const float pcF = static_cast<float>(rawPc) * inv256;
    const float rxF = static_cast<float>(curX) * inv256;
    const float ryF = static_cast<float>(curY) * inv256;
    Core::Accel::getActiveOps().generateAffineGrid(
        1, 240, &paF, &pcF, &rxF, &ryF, affineTexX_, affineTexY_);

    for (int x = 0; x < 240; ++x) {
      int texX = affineTexX_[x];
      int texY = affineTexY_[x];
      if (wrap) {
        texX &= sizeMask;
        texY &= sizeMask;
      } else if (static_cast<uint32_t>(texX) >= static_cast<uint32_t>(size) ||
                 static_cast<uint32_t>(texY) >= static_cast<uint32_t>(size)) {
        continue;
      }
      if (prioBuf[x] <= myCode)
        continue;

      const int tileX = texX >> 3;
      const int tileY = texY >> 3;
      const uint32_t mapIndex =
          mapOffset + static_cast<uint32_t>(tileY * tilesPerRow + tileX);
      const uint8_t tile = vram[mapIndex];
      const uint8_t index =
          vram[tileBase + static_cast<uint32_t>(tile) * 64u +
               static_cast<uint32_t>((texY & 7) * 8 + (texX & 7))];
      if (index == 0)
        continue;

      buffer[x] = palCache32_[index];
      prioBuf[x] = myCode;
    }
    return;
  }

  // 极端越界坐标整数回退
  const int32_t pa = rawPa;
  const int32_t pc = rawPc;
  for (int x = 0; x < 240; ++x) {
    int texX = curX >> 8;
    int texY = curY >> 8;
    curX += pa;
    curY += pc;
    if (static_cast<uint32_t>(texX) >= static_cast<uint32_t>(size) ||
        static_cast<uint32_t>(texY) >= static_cast<uint32_t>(size)) {
      continue;
    }
    if (prioBuf[x] <= myCode)
      continue;
    const int tileX = texX >> 3;
    const int tileY = texY >> 3;
    const uint32_t mapIndex =
        mapOffset + static_cast<uint32_t>(tileY * tilesPerRow + tileX);
    const uint8_t tile = vram[mapIndex];
    const uint8_t index =
        vram[tileBase + static_cast<uint32_t>(tile) * 64u +
             static_cast<uint32_t>((texY & 7) * 8 + (texX & 7))];
    if (index == 0)
      continue;
    buffer[x] = palCache32_[index];
    prioBuf[x] = myCode;
  }
}

void PPU::renderAffineBackgroundLayerLayered(int line, LayeredScanline &ls,
                                             int bgIndex, uint16_t bgcnt,
                                             const uint8_t *winMask) {
  const uint8_t *vram = bus->getVRAMPointer();
  const uint16_t paOffset = bgIndex == 2 ? IO::BG2PA : IO::BG3PA;
  const uint16_t pbOffset = bgIndex == 2 ? IO::BG2PB : IO::BG3PB;
  const uint16_t pcOffset = bgIndex == 2 ? IO::BG2PC : IO::BG3PC;
  const uint16_t pdOffset = bgIndex == 2 ? IO::BG2PD : IO::BG3PD;
  const uint16_t refXOffset = bgIndex == 2 ? IO::BG2X_L : IO::BG3X_L;
  const uint16_t refYOffset = bgIndex == 2 ? IO::BG2Y_L : IO::BG3Y_L;

  const int sizeCode = (bgcnt >> 14) & 3;
  const int size = 128 << sizeCode;
  const int sizeMask = size - 1;
  const int tilesPerRow = size >> 3;
  const uint32_t mapOffset = static_cast<uint32_t>((bgcnt >> 8) & 0x1F) * 2048u;
  const uint32_t tileBase = static_cast<uint32_t>((bgcnt >> 2) & 3) * 16384u;
  const bool wrap = (bgcnt & 0x2000) != 0;
  const uint8_t myOrder =
      static_cast<uint8_t>(((bgcnt & 3u) << 3) + 1u + static_cast<uint8_t>(bgIndex));
  const uint8_t layerBit = static_cast<uint8_t>(1u << bgIndex);

  const int16_t rawPa = static_cast<int16_t>(bus->readIO16Direct(paOffset));
  const int16_t rawPb = static_cast<int16_t>(bus->readIO16Direct(pbOffset));
  const int16_t rawPc = static_cast<int16_t>(bus->readIO16Direct(pcOffset));
  const int16_t rawPd = static_cast<int16_t>(bus->readIO16Direct(pdOffset));

  int32_t refX = static_cast<int32_t>(bus->readIO32Direct(refXOffset));
  refX = (refX << 4) >> 4;
  int32_t refY = static_cast<int32_t>(bus->readIO32Direct(refYOffset));
  refY = (refY << 4) >> 4;

  ScanlineState &st = scanlines_[line];
  if (bgIndex == 2) {
    st.bg2pa = rawPa;
    st.bg2pb = rawPb;
    st.bg2pc = rawPc;
    st.bg2pd = rawPd;
    st.bg2x = refX;
    st.bg2y = refY;
  } else {
    st.bg3pa = rawPa;
    st.bg3pb = rawPb;
    st.bg3pc = rawPc;
    st.bg3pd = rawPd;
    st.bg3x = refX;
    st.bg3y = refY;
  }

  int32_t curX = refX + static_cast<int32_t>(rawPb) * line;
  int32_t curY = refY + static_cast<int32_t>(rawPd) * line;
  if (wrap) {
    const int32_t fixedMask = (size << 8) - 1;
    curX &= fixedMask;
    curY &= fixedMask;
  }

  const bool useAccelGrid =
      wrap || (std::abs(curX) < (1 << 22) && std::abs(curY) < (1 << 22));
  if (useAccelGrid) {
    const float inv256 = 1.0f / 256.0f;
    const float paF = static_cast<float>(rawPa) * inv256;
    const float pcF = static_cast<float>(rawPc) * inv256;
    const float rxF = static_cast<float>(curX) * inv256;
    const float ryF = static_cast<float>(curY) * inv256;
    Core::Accel::getActiveOps().generateAffineGrid(
        1, 240, &paF, &pcF, &rxF, &ryF, affineTexX_, affineTexY_);
  } else {
    int32_t tx = curX, ty = curY;
    for (int x = 0; x < 240; ++x) {
      affineTexX_[x] = tx >> 8;
      affineTexY_[x] = ty >> 8;
      tx += rawPa;
      ty += rawPc;
    }
  }

  for (int x = 0; x < 240; ++x) {
    if (winMask && ((winMask[x] & layerBit) == 0))
      continue;
    if (ls.botOrder[x] <= myOrder)
      continue;
    int texX = affineTexX_[x];
    int texY = affineTexY_[x];
    if (wrap) {
      texX &= sizeMask;
      texY &= sizeMask;
    } else if (static_cast<uint32_t>(texX) >= static_cast<uint32_t>(size) ||
               static_cast<uint32_t>(texY) >= static_cast<uint32_t>(size)) {
      continue;
    }
    const int tileX = texX >> 3;
    const int tileY = texY >> 3;
    const uint32_t mapIndex =
        mapOffset + static_cast<uint32_t>(tileY * tilesPerRow + tileX);
    const uint8_t tile = vram[mapIndex];
    const uint8_t index =
        vram[tileBase + static_cast<uint32_t>(tile) * 64u +
             static_cast<uint32_t>((texY & 7) * 8 + (texX & 7))];
    if (index == 0)
      continue;

    pushLayeredPixel(ls, x, palCache32_[index], myOrder, layerBit, 0);
  }
}

void PPU::renderBitmapObjects(int line, uint32_t *buffer, int bgPriority) {
  uint8_t prioBuf[240];
  std::memset(prioBuf, static_cast<uint8_t>(((bgPriority & 3) << 1) | 1),
              sizeof(prioBuf));
  uint16_t dispcnt = bus->readIO16Direct(IO::DISPCNT);
  renderSprites(line, buffer, prioBuf, dispcnt);
}

void PPU::renderBackgroundLayer(int line, uint32_t *buffer, uint8_t *prioBuf,
                                int bgIndex, uint16_t bgcnt) {
  static constexpr uint16_t BGHOFS_OFFS[4] = {IO::BG0HOFS, IO::BG1HOFS,
                                              IO::BG2HOFS, IO::BG3HOFS};
  static constexpr uint16_t BGVOFS_OFFS[4] = {IO::BG0VOFS, IO::BG1VOFS,
                                              IO::BG2VOFS, IO::BG3VOFS};

  const int charBaseBlock = (bgcnt >> 2) & 0x3;
  const int colorMode = (bgcnt >> 7) & 1;
  const int screenBaseBlock = (bgcnt >> 8) & 0x1F;
  const int scx = bus->readIO16Direct(BGHOFS_OFFS[bgIndex]) & 0x1FF;
  const int scy = bus->readIO16Direct(BGVOFS_OFFS[bgIndex]) & 0x1FF;

  const uint32_t mapOffsetBase = static_cast<uint32_t>(screenBaseBlock) * 2048u;
  const uint32_t tileOffsetBase = static_cast<uint32_t>(charBaseBlock) * 16384u;

  const uint8_t *vram = bus->getVRAMPointer();
  const int screenSize = (bgcnt >> 14) & 3;
  const int widthMask = (screenSize & 1) ? 511 : 255;
  const int heightMask = (screenSize & 2) ? 511 : 255;
  const uint8_t myCode = static_cast<uint8_t>(((bgcnt & 3u) << 1) | 1u);

  const int effectiveY = (line + scy) & heightMask;
  const int tileY = effectiveY >> 3;
  const int blockY = tileY >> 5;
  const int localTileY = tileY & 31;
  const int localY = effectiveY & 7;
  const int sbbYBase = (screenSize == 2) ? blockY : (screenSize == 3 ? blockY * 2 : 0);
  const bool hasWideSBB = (screenSize & 1) != 0;

  int x = 0;
  while (x < 240) {
    const int effectiveX = (x + scx) & widthMask;
    const int tileX = effectiveX >> 3;
    const int blockX = hasWideSBB ? (tileX >> 5) : 0;
    const int sbbOffset = sbbYBase + blockX;
    const int localTileX = tileX & 31;
    const int mapIndex = (localTileY << 5) | localTileX;

    const uint32_t currentMapOffset =
        mapOffsetBase + static_cast<uint32_t>(sbbOffset) * 2048u;
    const uint16_t tileInfo =
        Bus::load16LE(&vram[currentMapOffset + static_cast<uint32_t>(mapIndex) * 2u]);

    const int tileIndex = tileInfo & 0x3FF;
    const int hFlip = (tileInfo >> 10) & 1;
    const int vFlip = (tileInfo >> 11) & 1;
    const int paletteBank = (tileInfo >> 12) & 0xF;

    const int ty = vFlip ? (7 - localY) : localY;
    const int startLocalX = effectiveX & 7;
    const int count = std::min(8 - startLocalX, 240 - x);

    int lx = hFlip ? (7 - startLocalX) : startLocalX;
    const int lxStep = hFlip ? -1 : 1;

    if (colorMode == 0) {
      const uint32_t rowOffset =
          tileOffsetBase + static_cast<uint32_t>(tileIndex) * 32u +
          static_cast<uint32_t>(ty) * 4u;
      const uint32_t *palBank = &palCache32_[paletteBank * 16];

      for (int k = 0; k < count; ++k, ++x, lx += lxStep) {
        if (prioBuf[x] <= myCode)
          continue;
        uint8_t byte = vram[rowOffset + (lx >> 1)];
        uint8_t index = (lx & 1) ? ((byte >> 4) & 0xFu) : (byte & 0xFu);
        if (index != 0) {
          buffer[x] = palBank[index];
          prioBuf[x] = myCode;
        }
      }
    } else {
      const uint32_t rowOffset =
          tileOffsetBase + static_cast<uint32_t>(tileIndex) * 64u +
          static_cast<uint32_t>(ty) * 8u;

      for (int k = 0; k < count; ++k, ++x, lx += lxStep) {
        if (prioBuf[x] <= myCode)
          continue;
        uint8_t index = vram[rowOffset + lx];
        if (index != 0) {
          buffer[x] = palCache32_[index];
          prioBuf[x] = myCode;
        }
      }
    }
  }
}

void PPU::renderBackgroundLayerLayered(int line, LayeredScanline &ls,
                                       int bgIndex, uint16_t bgcnt,
                                       const uint8_t *winMask) {
  static constexpr uint16_t BGHOFS_OFFS[4] = {IO::BG0HOFS, IO::BG1HOFS,
                                              IO::BG2HOFS, IO::BG3HOFS};
  static constexpr uint16_t BGVOFS_OFFS[4] = {IO::BG0VOFS, IO::BG1VOFS,
                                              IO::BG2VOFS, IO::BG3VOFS};

  const int charBaseBlock = (bgcnt >> 2) & 0x3;
  const int colorMode = (bgcnt >> 7) & 1;
  const int screenBaseBlock = (bgcnt >> 8) & 0x1F;
  const uint16_t hofs = bus->readIO16Direct(BGHOFS_OFFS[bgIndex]);
  const uint16_t vofs = bus->readIO16Direct(BGVOFS_OFFS[bgIndex]);
  scanlines_[line].bghofs[bgIndex] = hofs;
  scanlines_[line].bgvofs[bgIndex] = vofs;

  const int scx = hofs & 0x1FF;
  const int scy = vofs & 0x1FF;

  const uint32_t mapOffsetBase = static_cast<uint32_t>(screenBaseBlock) * 2048u;
  const uint32_t tileOffsetBase = static_cast<uint32_t>(charBaseBlock) * 16384u;

  const uint8_t *vram = bus->getVRAMPointer();
  const int screenSize = (bgcnt >> 14) & 3;
  const int widthMask = (screenSize & 1) ? 511 : 255;
  const int heightMask = (screenSize & 2) ? 511 : 255;
  const uint8_t myOrder =
      static_cast<uint8_t>(((bgcnt & 3u) << 3) + 1u + static_cast<uint8_t>(bgIndex));
  const uint8_t layerBit = static_cast<uint8_t>(1u << bgIndex);

  const int effectiveY = (line + scy) & heightMask;
  const int tileY = effectiveY >> 3;
  const int blockY = tileY >> 5;
  const int localTileY = tileY & 31;
  const int localY = effectiveY & 7;
  const int sbbYBase = (screenSize == 2) ? blockY : (screenSize == 3 ? blockY * 2 : 0);
  const bool hasWideSBB = (screenSize & 1) != 0;

  int x = 0;
  while (x < 240) {
    const int effectiveX = (x + scx) & widthMask;
    const int tileX = effectiveX >> 3;
    const int blockX = hasWideSBB ? (tileX >> 5) : 0;
    const int sbbOffset = sbbYBase + blockX;
    const int localTileX = tileX & 31;
    const int mapIndex = (localTileY << 5) | localTileX;

    const uint32_t currentMapOffset =
        mapOffsetBase + static_cast<uint32_t>(sbbOffset) * 2048u;
    const uint16_t tileInfo =
        Bus::load16LE(&vram[currentMapOffset + static_cast<uint32_t>(mapIndex) * 2u]);

    const int tileIndex = tileInfo & 0x3FF;
    const int hFlip = (tileInfo >> 10) & 1;
    const int vFlip = (tileInfo >> 11) & 1;
    const int paletteBank = (tileInfo >> 12) & 0xF;

    const int ty = vFlip ? (7 - localY) : localY;
    const int startLocalX = effectiveX & 7;
    const int count = std::min(8 - startLocalX, 240 - x);

    int lx = hFlip ? (7 - startLocalX) : startLocalX;
    const int lxStep = hFlip ? -1 : 1;

    if (colorMode == 0) {
      const uint32_t rowOffset =
          tileOffsetBase + static_cast<uint32_t>(tileIndex) * 32u +
          static_cast<uint32_t>(ty) * 4u;
      const uint32_t *palBank = &palCache32_[paletteBank * 16];

      for (int k = 0; k < count; ++k, ++x, lx += lxStep) {
        if (winMask && ((winMask[x] & layerBit) == 0))
          continue;
        if (ls.botOrder[x] <= myOrder)
          continue;
        uint8_t byte = vram[rowOffset + (lx >> 1)];
        uint8_t index = (lx & 1) ? ((byte >> 4) & 0xFu) : (byte & 0xFu);
        if (index != 0) {
          pushLayeredPixel(ls, x, palBank[index], myOrder, layerBit, 0);
        }
      }
    } else {
      const uint32_t rowOffset =
          tileOffsetBase + static_cast<uint32_t>(tileIndex) * 64u +
          static_cast<uint32_t>(ty) * 8u;

      for (int k = 0; k < count; ++k, ++x, lx += lxStep) {
        if (winMask && ((winMask[x] & layerBit) == 0))
          continue;
        if (ls.botOrder[x] <= myOrder)
          continue;
        uint8_t index = vram[rowOffset + lx];
        if (index != 0) {
          pushLayeredPixel(ls, x, palCache32_[index], myOrder, layerBit, 0);
        }
      }
    }
  }
}

void PPU::renderSprites(int line, uint32_t *buffer, uint8_t *prioBuf,
                        uint16_t dispcnt) {
  // 仅遍历本行预裁剪活跃 OAM 精灵列表
  if (!(dispcnt & IO::DISPCNT_OBJ_ENABLE) || line < 0 || line >= 160)
    return;

  const LineOamList &rowOam = oamRows_[line];
  if (rowOam.count == 0)
    return;

  const uint8_t *oam = bus->getOAMPointer();
  const uint8_t *vram = bus->getVRAMPointer();
  const bool mapping1D = (dispcnt & IO::DISPCNT_OBJ_1D_MAP) != 0;

  for (uint16_t idx = 0; idx < rowOam.count; idx++) {
    const int i = rowOam.indices[idx];
    int oamOffset = i * 8;
    uint16_t attr0 = Bus::load16LE(&oam[oamOffset]);
    int objMode = (attr0 >> 8) & 0x3;
    int gfxMode = (attr0 >> 10) & 0x3;
    // 防御性校验（行索引表已排除隐藏和遮罩精灵）
    if (objMode == 2 || gfxMode >= 2)
      continue;

    int shape = (attr0 >> 14) & 0x3;
    if (shape == 3)
      continue;

    uint16_t attr1 = Bus::load16LE(&oam[oamOffset + 2]);
    int size = (attr1 >> 14) & 0x3;
    int width = kObjSizes[shape][size][0];
    int height = kObjSizes[shape][size][1];
    const bool isAffine = (objMode == 1 || objMode == 3);
    const bool isDoubleSize = (objMode == 3);
    const int boxW = isDoubleSize ? (width * 2) : width;
    const int boxH = isDoubleSize ? (height * 2) : height;

    int y = attr0 & 0xFF;
    if (y >= 160)
      y -= 256;
    if (line < y || line >= y + boxH)
      continue;

    int x = attr1 & 0x1FF;
    if (x >= 256)
      x -= 512;
    int colStart = std::max(0, -x);
    int colEnd = std::min(boxW, 240 - x);
    if (colStart >= colEnd)
      continue;

    uint16_t attr2 = Bus::load16LE(&oam[oamOffset + 4]);
    int priority = (attr2 >> 10) & 0x3;
    uint8_t myCode = static_cast<uint8_t>(priority << 1);

    int colorMode = (attr0 >> 13) & 1;
    int tileIndex = attr2 & 0x3FF;
    int paletteBank = (attr2 >> 12) & 0xF;
    const uint32_t *objPal =
        colorMode ? &palCache32_[256] : &palCache32_[256 + paletteBank * 16];

    if (!isAffine) {
      int horizontalFlip = (attr1 >> 12) & 1;
      int verticalFlip = (attr1 >> 13) & 1;
      int spriteRow = line - y;
      if (verticalFlip)
        spriteRow = height - 1 - spriteRow;

      for (int col = colStart; col < colEnd; col++) {
        int screenX = x + col;
        if (prioBuf[screenX] <= myCode)
          continue;

        int spriteCol = horizontalFlip ? (width - 1 - col) : col;
        uint8_t index = sampleObjPixel(vram, spriteCol, spriteRow, width,
                                       tileIndex, colorMode, mapping1D);
        if (index != 0) {
          buffer[screenX] = objPal[index];
          prioBuf[screenX] = myCode;
        }
      }
    } else {
      // 仿射模式下 attr1[13:9] 为 5-bit 矩阵索引，绝不可误读为 hFlip/vFlip
      const int affIdx = (attr1 >> 9) & 0x1F;
      const int32_t pa =
          static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 6]));
      const int32_t pb =
          static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 14]));
      const int32_t pc =
          static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 22]));
      const int32_t pd =
          static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 30]));

      const int dy = (line - y) - (boxH >> 1);
      int32_t fx = pa * (colStart - (boxW >> 1)) + pb * dy + (width << 7);
      int32_t fy = pc * (colStart - (boxW >> 1)) + pd * dy + (height << 7);

      for (int col = colStart; col < colEnd; col++, fx += pa, fy += pc) {
        int screenX = x + col;
        if (prioBuf[screenX] <= myCode)
          continue;

        const int spriteCol = fx >> 8;
        const int spriteRow = fy >> 8;
        if (static_cast<uint32_t>(spriteCol) >= static_cast<uint32_t>(width) ||
            static_cast<uint32_t>(spriteRow) >= static_cast<uint32_t>(height))
          continue;

        uint8_t index = sampleObjPixel(vram, spriteCol, spriteRow, width,
                                       tileIndex, colorMode, mapping1D);
        if (index != 0) {
          buffer[screenX] = objPal[index];
          prioBuf[screenX] = myCode;
        }
      }
    }
  }
}

void PPU::renderSpritesLayered(int line, LayeredScanline &ls, uint16_t dispcnt,
                               bool limitBgPriority, int maxBgPriority,
                               const uint8_t *winMask) {
  if (!(dispcnt & IO::DISPCNT_OBJ_ENABLE) || line < 0 || line >= 160)
    return;

  const LineOamList &rowOam = oamRows_[line];
  if (rowOam.count == 0)
    return;

  // 第一阶段：在局部 OBJ 行缓冲选出每列获胜的单个精灵，防止同层精灵互为 Bottom 导致错误自混合
  uint32_t objColor[240];
  uint8_t objOrder[240];
  uint8_t objSemi[240];
  std::memset(objOrder, 255, sizeof(objOrder));
  std::memset(objSemi, 0, sizeof(objSemi));

  const uint8_t *oam = bus->getOAMPointer();
  const uint8_t *vram = bus->getVRAMPointer();
  const bool mapping1D = (dispcnt & IO::DISPCNT_OBJ_1D_MAP) != 0;

  for (uint16_t idx = 0; idx < rowOam.count; idx++) {
    const int i = rowOam.indices[idx];
    int oamOffset = i * 8;
    uint16_t attr0 = Bus::load16LE(&oam[oamOffset]);
    int objMode = (attr0 >> 8) & 0x3;
    int gfxMode = (attr0 >> 10) & 0x3;
    // 防御性校验（行索引表已排除 objMode == 2 与 gfxMode >= 2）
    if (objMode == 2 || gfxMode >= 2)
      continue;

    int shape = (attr0 >> 14) & 0x3;
    if (shape == 3)
      continue;

    uint16_t attr1 = Bus::load16LE(&oam[oamOffset + 2]);
    int size = (attr1 >> 14) & 0x3;
    int width = kObjSizes[shape][size][0];
    int height = kObjSizes[shape][size][1];
    const bool isAffine = (objMode == 1 || objMode == 3);
    const bool isDoubleSize = (objMode == 3);
    const int boxW = isDoubleSize ? (width * 2) : width;
    const int boxH = isDoubleSize ? (height * 2) : height;

    int y = attr0 & 0xFF;
    if (y >= 160)
      y -= 256;
    if (line < y || line >= y + boxH)
      continue;

    int x = attr1 & 0x1FF;
    if (x >= 256)
      x -= 512;
    int colStart = std::max(0, -x);
    int colEnd = std::min(boxW, 240 - x);
    if (colStart >= colEnd)
      continue;

    uint16_t attr2 = Bus::load16LE(&oam[oamOffset + 4]);
    int priority = (attr2 >> 10) & 0x3;
    if (limitBgPriority && priority > maxBgPriority)
      continue;

    uint8_t myOrder = static_cast<uint8_t>(priority << 3);
    const uint8_t isSemi = (gfxMode == 1) ? 1u : 0u;

    int colorMode = (attr0 >> 13) & 1;
    int tileIndex = attr2 & 0x3FF;
    int paletteBank = (attr2 >> 12) & 0xF;
    const uint32_t *objPal =
        colorMode ? &palCache32_[256] : &palCache32_[256 + paletteBank * 16];

    if (!isAffine) {
      int horizontalFlip = (attr1 >> 12) & 1;
      int verticalFlip = (attr1 >> 13) & 1;
      int spriteRow = line - y;
      if (verticalFlip)
        spriteRow = height - 1 - spriteRow;

      for (int col = colStart; col < colEnd; col++) {
        int screenX = x + col;
        // 同优先级先出现的 OAM 序号更小者优先
        if (objOrder[screenX] <= myOrder)
          continue;

        int spriteCol = horizontalFlip ? (width - 1 - col) : col;
        uint8_t index = sampleObjPixel(vram, spriteCol, spriteRow, width,
                                       tileIndex, colorMode, mapping1D);
        if (index != 0) {
          objColor[screenX] = objPal[index];
          objOrder[screenX] = myOrder;
          objSemi[screenX] = isSemi;
        }
      }
    } else {
      // 仿射模式读取 OAM 仿射矩阵（attr1[13:9]），禁用翻转标志
      const int affIdx = (attr1 >> 9) & 0x1F;
      const int32_t pa =
          static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 6]));
      const int32_t pb =
          static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 14]));
      const int32_t pc =
          static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 22]));
      const int32_t pd =
          static_cast<int16_t>(Bus::load16LE(&oam[affIdx * 32 + 30]));

      const int dy = (line - y) - (boxH >> 1);
      int32_t fx = pa * (colStart - (boxW >> 1)) + pb * dy + (width << 7);
      int32_t fy = pc * (colStart - (boxW >> 1)) + pd * dy + (height << 7);

      for (int col = colStart; col < colEnd; col++, fx += pa, fy += pc) {
        int screenX = x + col;
        if (objOrder[screenX] <= myOrder)
          continue;

        const int spriteCol = fx >> 8;
        const int spriteRow = fy >> 8;
        if (static_cast<uint32_t>(spriteCol) >= static_cast<uint32_t>(width) ||
            static_cast<uint32_t>(spriteRow) >= static_cast<uint32_t>(height))
          continue;

        uint8_t index = sampleObjPixel(vram, spriteCol, spriteRow, width,
                                       tileIndex, colorMode, mapping1D);
        if (index != 0) {
          objColor[screenX] = objPal[index];
          objOrder[screenX] = myOrder;
          objSemi[screenX] = isSemi;
        }
      }
    }
  }

  // 第二阶段：根据窗口掩码把获胜的 OBJ 统一写入双层排序槽
  for (int x = 0; x < 240; ++x) {
    if (winMask && ((winMask[x] & 0x10u) == 0))
      continue;
    if (objOrder[x] < 32) {
      pushLayeredPixel(ls, x, objColor[x], objOrder[x], 1u << 4, objSemi[x]);
    }
  }
}

} // namespace Core
