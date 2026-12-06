#pragma once

#include "Bus.h"
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <vector>

namespace Core {

class PPU {
public:
  // 2D 可分离卷积缩放滤波模式
  enum class UpscaleFilter : uint8_t {
    PixelSharp = 0, // 默认：锐利像素对齐核（整数倍零模糊零振铃，非整数倍 Sharp-Box）
    LCDGrid = 1,    // 锐利像素 + GBA LCD 亚像素点阵微格
    Lanczos3 = 2    // 6-tap Lanczos-3 柔和抗锯齿插值
  };

  // 每条扫描线的硬件寄存器快照（16 字节对齐 80B，支持 HBlank 逐行特效、Metal GPU PPU 与仿射批处理）
  struct alignas(16) ScanlineState {
    uint16_t dispcnt = 0;
    uint16_t bldcnt = 0;
    uint16_t bldalpha = 0;
    uint16_t bldy = 0;
    uint16_t win0h = 0;
    uint16_t win1h = 0;
    uint16_t win0v = 0;
    uint16_t win1v = 0;
    uint16_t winin = 0;
    uint16_t winout = 0;
    uint16_t bgcnt[4] = {};
    uint16_t pad0 = 0;
    uint16_t pad1 = 0;
    uint16_t bghofs[4] = {};
    uint16_t bgvofs[4] = {};
    int16_t bg2pa = 0;
    int16_t bg2pb = 0;
    int16_t bg2pc = 0;
    int16_t bg2pd = 0;
    int16_t bg3pa = 0;
    int16_t bg3pb = 0;
    int16_t bg3pc = 0;
    int16_t bg3pd = 0;
    int32_t bg2x = 0;
    int32_t bg2y = 0;
    int32_t bg3x = 0;
    int32_t bg3y = 0;
  };
  static_assert(sizeof(ScanlineState) == 80, "ScanlineState 必须为 80 字节");

  // 每条扫描线的活跃 OAM 精灵预裁剪索引表（16 字节对齐 272B，供软件 PPU 与 Metal GPU 共用）
  struct alignas(16) LineOamList {
    uint16_t count = 0;          // 活跃可绘制精灵数 (gfxMode < 2, objMode != 2)
    uint16_t winCount = 0;       // 活跃 OBJ Window 遮罩精灵数 (gfxMode == 2)
    uint8_t hasSemiObj = 0;      // 本行是否存在半透明精灵 (gfxMode == 1)
    uint8_t pad[11] = {};
    uint8_t indices[128] = {};    // 按 OAM 0..127 递增排列的活跃绘制精灵索引
    uint8_t winIndices[128] = {}; // 按 OAM 0..127 递增排列的 OBJ Window 精灵索引
  };
  static_assert(sizeof(LineOamList) == 272, "LineOamList 必须为 272 字节");

  // GBA LCD 物理屏幕色彩校准 3x3 矩阵（每行系数和严格为 1.0，保持白点与黑点无偏色）
  static constexpr float kGbaLcdColorMatrix[9] = {
      0.82f, 0.12f, 0.06f,
      0.04f, 0.78f, 0.18f,
      0.06f, 0.14f, 0.80f,
  };
  static constexpr float kGbaLcdColorBias[3] = {0.0f, 0.0f, 0.0f};

  PPU(std::shared_ptr<Bus> bus);
  ~PPU();

  // 渲染单条扫描线 (0-159)
  void renderScanline(int line, uint32_t *buffer);

  // 仅捕获单条扫描线的完整 IO 寄存器快照（供纯 Metal GPU PPU 逐行特效使用）
  void captureScanlineState(int line);

  // 获取已捕获的扫描线寄存器快照
  const ScanlineState &getScanlineState(int line) const;
  const ScanlineState *getScanlineStatesPointer() const { return scanlines_; }

  // 刷新与读取每行活跃 OAM 精灵预裁剪索引表（借助 Bus::oamDirty_ 按需重建）
  void updateOamRowTable();
  const LineOamList *getOamRowTablePointer() const { return oamRows_; }
  static void buildOamRowTable(const uint8_t *oam, LineOamList outRows[160]);

  // 批量生成多行仿射背景采样纹理坐标（bgIndex 为 2 或 3）
  void generateAffineGridBatch(int bgIndex, int startLine, int lineCount,
                               int32_t *outTexX, int32_t *outTexY) const;

  // 对整帧 RGBA8888 图像原地应用 GBA LCD 色彩校准矩阵
  void applyColorCorrectionFrame(uint32_t *rgbaFrame, int width, int height,
                                 size_t pixelStride);

  // 融合后处理：可选 GBA LCD 色彩校准 + 2D 可分离卷积高质量缩放
  void postProcessAndUpscale(const uint32_t *src240x160, size_t srcPixelStride,
                             uint32_t *dstRGBA, int dstW, int dstH,
                             size_t dstPixelStride, bool applyLcdColor = false,
                             UpscaleFilter filter = UpscaleFilter::PixelSharp);

  // 预计算一维重采样权重矩阵
  // transposeForRightMul = false: 输出 [dstLen x srcLen]（用于左侧垂直卷积矩阵 W_V）
  // transposeForRightMul = true:  输出 [srcLen x dstLen]（用于右侧水平卷积矩阵 W_H）
  static void buildPixelSharpWeights(int srcLen, int dstLen,
                                     bool transposeForRightMul,
                                     float *outMatrix);
  static void buildLcdGridWeights(int srcLen, int dstLen,
                                  bool transposeForRightMul,
                                  float *outMatrix);
  static void buildLanczos3Weights(int srcLen, int dstLen,
                                   bool transposeForRightMul,
                                   float *outMatrix);

private:
  // 128 字节对齐的可复用工作缓冲（确保兼容 AMX pair / Accelerate / NEON 访问对齐）
  struct AlignedBuffer {
    float *ptr = nullptr;
    size_t capFloats = 0;

    ~AlignedBuffer() { std::free(ptr); }

    float *ensure(size_t count);
  };

  // 双层扫描线像素槽（记录最靠前 Top 与次靠前 Bottom 图层，用于硬件 Alpha/Brightness 混合）
  struct LayeredScanline {
    uint32_t topColor[240];
    uint32_t botColor[240];
    uint8_t topOrder[240];
    uint8_t botOrder[240];
    uint8_t topLayer[240];
    uint8_t botLayer[240];
    uint8_t topSemiObj[240];
  };

  std::shared_ptr<Bus> bus;

  // 512 项调色板 RGBA8888 缓存（0..255: BG, 256..511: OBJ），配合 Bus::paletteDirty_ 按需刷新
  alignas(64) uint32_t palCache32_[512];
  void updatePaletteCache();

  // 预解码 OAM 精灵缓存条目（随 oamDirty_ 按需重建，消除每行重复解码）
  struct DecodedObj {
    int16_t x = 0;
    int16_t y = 0;
    uint16_t tileIndex = 0;
    uint8_t width = 0;
    uint8_t height = 0;
    uint8_t boxW = 0;
    uint8_t boxH = 0;
    uint8_t objMode = 2;
    uint8_t gfxMode = 0;
    uint8_t colorMode = 0;
    uint8_t priority = 0;
    uint8_t paletteBank = 0;
    uint8_t hFlip = 0;
    uint8_t vFlip = 0;
    uint8_t affIdx = 0;
    uint8_t valid = 0;
  };

  // 每条扫描线寄存器状态快照、活跃 OAM 行表与预解码精灵数组
  ScanlineState scanlines_[160];
  alignas(16) LineOamList oamRows_[160];
  DecodedObj decodedObjs_[128];

  // 仿射背景硬件内部累加参考点追踪（支持 HBlank 逐行修改仿射矩阵与写入重载）
  int32_t bg2IntX_ = 0;
  int32_t bg2IntY_ = 0;
  int32_t bg3IntX_ = 0;
  int32_t bg3IntY_ = 0;
  int lastBg2Line_ = -2;
  int lastBg3Line_ = -2;

  // 行级仿射坐标生成复用缓冲
  alignas(64) int32_t affineTexX_[240];
  alignas(64) int32_t affineTexY_[240];

  // 帧级后处理与超分惰性缓存（仅在调用后处理/色彩矩阵时分配）
  AlignedBuffer srcPlaneR_;
  AlignedBuffer srcPlaneG_;
  AlignedBuffer srcPlaneB_;
  AlignedBuffer colorPlaneR_;
  AlignedBuffer colorPlaneG_;
  AlignedBuffer colorPlaneB_;
  AlignedBuffer weightV_;
  AlignedBuffer weightH_;
  AlignedBuffer convScratch_;
  AlignedBuffer dstPlaneR_;
  AlignedBuffer dstPlaneG_;
  AlignedBuffer dstPlaneB_;
  int cachedDstW_ = 0;
  int cachedDstH_ = 0;
  UpscaleFilter cachedFilter_ = UpscaleFilter::PixelSharp;

  // 带状 Lanczos-3 与原生流式 LCD 缓冲（消灭 99% 稀疏度稠密 GEMM 开销）
  struct BandedWeights1D {
    int srcLen = 0;
    int dstLen = 0;
    std::vector<int> starts;     // [dstLen] 每个目标像素的起始源索引
    std::vector<uint8_t> counts; // [dstLen] 有效非零抽头数 (<= 6)
    std::vector<float> weights;  // [dstLen * 6] 归一化权重
    void buildLanczos3(int sLen, int dLen);
  };
  alignas(64) uint32_t lcdNativeBuf_[240u * 160u];
  BandedWeights1D bandedLanczosH_;
  BandedWeights1D bandedLanczosV_;
  AlignedBuffer bandedMidR_;
  AlignedBuffer bandedMidG_;
  AlignedBuffer bandedMidB_;
  AlignedBuffer amxConcatSrc_;
  AlignedBuffer amxConcatScratch_;

  void ensureSourcePlanes(size_t pixelCount);
  void ensureScaleBuffers(int dstW, int dstH, UpscaleFilter filter);
  void upscaleBandedLanczos3(const uint32_t *srcRGBA, size_t srcPixelStride,
                             uint32_t *dstRGBA, int dstW, int dstH,
                             size_t dstPixelStride);
  static inline void pushLayeredPixel(LayeredScanline &ls, int x,
                                      uint32_t color, uint8_t order,
                                      uint8_t layerBit, uint8_t semiObj);

  void renderBackgroundLayer(int line, uint32_t *buffer, uint8_t *prioBuf,
                             int bgIndex, uint16_t bgcnt);
  void renderAffineBackgroundLayer(int line, uint32_t *buffer, uint8_t *prioBuf,
                                   int bgIndex, uint16_t bgcnt);
  void renderBitmapObjects(int line, uint32_t *buffer, int bgPriority);
  void renderSprites(int line, uint32_t *buffer, uint8_t *prioBuf,
                     uint16_t dispcnt);

  // 双层混合与硬件窗口裁剪辅助路径（在启用 BLDCNT / WIN0 / WIN1 / OBJWIN 或半透明 OBJ 时激活）
  bool hasSemiTransparentObjOnLine(int line, uint16_t dispcnt) const;
  void buildScanlineWindowMask(int line, uint16_t dispcnt,
                                uint8_t *winMask) const;
  void renderBackgroundLayerLayered(int line, LayeredScanline &ls, int bgIndex,
                                    uint16_t bgcnt, const uint8_t *winMask);
  void renderAffineBackgroundLayerLayered(int line, LayeredScanline &ls,
                                          int bgIndex, uint16_t bgcnt,
                                          const uint8_t *winMask);
  void renderSpritesLayered(int line, LayeredScanline &ls, uint16_t dispcnt,
                            bool limitBgPriority, int maxBgPriority,
                            const uint8_t *winMask);
  void resolveScanlineBlending(const LayeredScanline &ls, uint16_t bldcnt,
                               uint16_t bldalpha, uint16_t bldy,
                               const uint8_t *winMask, uint32_t *buffer) const;
};

} // namespace Core
