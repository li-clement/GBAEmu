#include <metal_stdlib>

using namespace metal;

struct VertexIn {
    float2 position;
    float2 textureCoordinate;
};

struct VertexOut {
    float4 position [[ position ]];
    float2 textureCoordinate;
};

// 简单的顶点着色器
vertex VertexOut vertexShader(uint vertexID [[ vertex_id ]],
                              constant VertexIn *vertices [[ buffer(0) ]]) {
    VertexOut out;
    out.position = float4(vertices[vertexID].position, 0.0, 1.0);
    out.textureCoordinate = vertices[vertexID].textureCoordinate;
    return out;
}

// 颜色解包：15 位色（5-5-5）映射至归一化 rgba
inline float4 expandColor5(uint16_t color15) {
    float r = float(color15 & 0x1F) / 31.0f;
    float g = float((color15 >> 5) & 0x1F) / 31.0f;
    float b = float((color15 >> 10) & 0x1F) / 31.0f;
    return float4(r, g, b, 1.0f);
}

// 整数 8-bit 精确解包，与软件 PPU expand5to8((c << 3) | (c >> 2)) 完全一致
inline uint3 expandColor5u8(uint16_t color15) {
    uint r5 = uint(color15 & 0x1Fu);
    uint g5 = uint((color15 >> 5) & 0x1Fu);
    uint b5 = uint((color15 >> 10) & 0x1Fu);
    return uint3((r5 << 3) | (r5 >> 2),
                 (g5 << 3) | (g5 >> 2),
                 (b5 << 3) | (b5 >> 2));
}

struct FragmentParams {
    uint casScale;
    uint lcdColorEnabled;
    uint pad0;
    uint pad1;
};

// 片段着色器：按需单点/CAS 锐化采样 + GPU 侧 LCD 色彩矩阵校准
fragment float4 fragmentShader(VertexOut in [[ stage_in ]],
                              texture2d<float> colorTexture [[ texture(0) ]],
                              constant FragmentParams &params [[buffer(1)]]) {
    constexpr sampler textureSampler (mag_filter::nearest,
                                      min_filter::nearest,
                                      address::clamp_to_edge);

    float2 uv = in.textureCoordinate;
    // 先仅采样中心像素：当 CAS 关闭时省去 4 次邻域纹理读取与对比度计算
    float3 e = colorTexture.sample(textureSampler, uv).rgb;

    if (params.casScale < 16u) {
        float2 texSize = float2(colorTexture.get_width(),
                                colorTexture.get_height());
        float2 stepUV = 1.0 / texSize;

        float3 b = colorTexture.sample(textureSampler, uv + float2( 0.0, -stepUV.y)).rgb;
        float3 d = colorTexture.sample(textureSampler, uv + float2(-stepUV.x,  0.0)).rgb;
        float3 f = colorTexture.sample(textureSampler, uv + float2( stepUV.x,  0.0)).rgb;
        float3 h = colorTexture.sample(textureSampler, uv + float2( 0.0,  stepUV.y)).rgb;

        // Luma 用绿色通道近似（GBA 调色盘图像绿色通道对比度最佳）
        float bL = b.g, dL = d.g, eL = e.g, fL = f.g, hL = h.g;

        // 对比度检测（噪声/细节感知）
        float nz = 0.25 * (bL + dL + fL + hL) - eL;
        float con = abs(nz) * rsqrt(
            max(max(max(bL, dL), max(eL, fL)), max(hL, 1e-10f)) -
            min(min(min(bL, dL), min(eL, fL)), hL));
        nz = 1.0 - 0.5 * saturate(con);

        // Ring min/max（用于 lobe 限制）
        half3 mn4 = min(min(half3(b), half3(d)), min(half3(f), half3(h)));
        half3 mx4 = max(max(half3(b), half3(d)), max(half3(f), half3(h)));

        // CAS sharpness：0 = 最大锐化，N = 降低 N 档
        half sharp = exp2(-half(params.casScale));

        // lobe 限制计算
        half hitMin = min(mn4.g, half(e.g)) / max(mx4.g * 4.0h, 1e-10h);
        half hitMax = (1.0h - max(mx4.g, half(e.g))) / max(mn4.g * 4.0h, 1e-10h);
        half lobe = max(-hitMin, hitMax);
        lobe = clamp(lobe, -0.2h, 0.0h) * sharp;
        lobe *= half(nz);

        half3 outRGB = (lobe * (half3(b) + half3(d) + half3(f) + half3(h)) + half3(e))
                       / (1.0h + 4.0h * lobe);
        e = float3(clamp(outRGB, 0.0h, 1.0h));
    }

    if (params.lcdColorEnabled != 0u) {
        // 与 PPU::kGbaLcdColorMatrix 完全一致的 GBA 物理屏幕色彩矩阵
        float r = e.r, g = e.g, b = e.b;
        e = clamp(float3(
            0.82f * r + 0.12f * g + 0.06f * b,
            0.04f * r + 0.78f * g + 0.18f * b,
            0.06f * r + 0.14f * g + 0.80f * b
        ), 0.0f, 1.0f);
    }

    return float4(e, 1.0);
}

// 获取精灵尺寸查找结果（Metal 端辅助内联函数）
inline int2 getObjBaseSize(int shape, int sizeType) {
    if (shape == 0) {
        if (sizeType == 1) return int2(16, 16);
        if (sizeType == 2) return int2(32, 32);
        if (sizeType == 3) return int2(64, 64);
        return int2(8, 8);
    } else if (shape == 1) {
        if (sizeType == 0) return int2(16, 8);
        if (sizeType == 1) return int2(32, 8);
        if (sizeType == 2) return int2(32, 16);
        return int2(64, 32);
    } else {
        if (sizeType == 0) return int2(8, 16);
        if (sizeType == 1) return int2(8, 32);
        if (sizeType == 2) return int2(16, 32);
        return int2(32, 64);
    }
}

// 统一计算精灵纹理局部坐标（支持普通 hFlip/vFlip 与 8.8 仿射旋转缩放），越界返回 false
inline bool mapObjTexel(constant uint8_t *oam, uint16_t attr0, uint16_t attr1,
                        int2 baseSize, int2 boxSize, int ox, int oy,
                        int localX, int localY, thread int &outTexX, thread int &outTexY) {
    (void)ox;
    (void)oy;
    int objMode = (attr0 >> 8) & 3;
    bool isAffine = (objMode == 1 || objMode == 3);
    if (!isAffine) {
        int hFlip = (attr1 >> 12) & 1;
        int vFlip = (attr1 >> 13) & 1;
        outTexX = hFlip ? (baseSize.x - 1 - localX) : localX;
        outTexY = vFlip ? (baseSize.y - 1 - localY) : localY;
        return (outTexX >= 0 && outTexX < baseSize.x && outTexY >= 0 && outTexY < baseSize.y);
    }
    int affIdx = (attr1 >> 9) & 0x1F;
    int32_t pa = *(constant int16_t*)(&oam[affIdx * 32 + 6]);
    int32_t pb = *(constant int16_t*)(&oam[affIdx * 32 + 14]);
    int32_t pc = *(constant int16_t*)(&oam[affIdx * 32 + 22]);
    int32_t pd = *(constant int16_t*)(&oam[affIdx * 32 + 30]);
    int dx = localX - (boxSize.x >> 1);
    int dy = localY - (boxSize.y >> 1);
    int32_t fx = pa * dx + pb * dy + (baseSize.x << 7);
    int32_t fy = pc * dx + pd * dy + (baseSize.y << 7);
    outTexX = fx >> 8;
    outTexY = fy >> 8;
    return (outTexX >= 0 && outTexX < baseSize.x && outTexY >= 0 && outTexY < baseSize.y);
}

inline uint8_t sampleObjTileIndex(constant uint8_t *vram, int tileIndex, int colorMode,
                                  bool mapping1D, int baseWidth, int texX, int texY) {
    int tx = texX >> 3;
    int lx = texX & 7;
    int ty = texY >> 3;
    int ly = texY & 7;
    int tileStride = colorMode ? 2 : 1;
    int baseTile = (colorMode && !mapping1D) ? (tileIndex & ~1) : tileIndex;
    int rowTileBase = mapping1D ? (ty * (baseWidth >> 3) * tileStride) : (ty * 32);
    int curTile = (baseTile + rowTileBase + tx * tileStride) & 0x3FF;
    uint32_t objVramBase = 0x10000;
    if (colorMode == 0) {
        uint8_t byteChunk = vram[objVramBase + (curTile * 32) + (ly * 4) + (lx >> 1)];
        return (lx & 1) ? ((byteChunk >> 4) & 0xF) : (byteChunk & 0xF);
    } else {
        return vram[objVramBase + (curTile * 32) + (ly * 8) + lx];
    }
}

inline bool hitWinAxis(int pos, uint16_t reg) {
    int v1 = (reg >> 8) & 0xFF;
    int v2 = reg & 0xFF;
    if (v1 == v2) return false;
    if (v1 < v2) return pos >= v1 && pos < v2;
    return pos >= v1 || pos < v2;
}

// 扫描线硬件寄存器快照（80 字节，与 Core::PPU::ScanlineState 逐字节一致）
struct ScanlineState {
    uint16_t dispcnt;
    uint16_t bldcnt;
    uint16_t bldalpha;
    uint16_t bldy;
    uint16_t win0h;
    uint16_t win1h;
    uint16_t win0v;
    uint16_t win1v;
    uint16_t winin;
    uint16_t winout;
    uint16_t bgcnt[4];
    uint16_t pad0;
    uint16_t pad1;
    uint16_t bghofs[4];
    uint16_t bgvofs[4];
    int16_t bg2pa;
    int16_t bg2pb;
    int16_t bg2pc;
    int16_t bg2pd;
    int16_t bg3pa;
    int16_t bg3pb;
    int16_t bg3pc;
    int16_t bg3pd;
    int32_t bg2x;
    int32_t bg2y;
    int32_t bg3x;
    int32_t bg3y;
};

// 每条扫描线活跃 OAM 精灵预裁剪索引表（272 字节，与 Core::PPU::LineOamList 逐字节一致）
struct LineOamList {
    uint16_t count;
    uint16_t winCount;
    uint8_t hasSemiObj;
    uint8_t pad[11];
    uint8_t indices[128];
    uint8_t winIndices[128];
};

// 双层像素优先级插入，维护 Top（最靠前）与 Bottom（次靠前）用于硬件混合
inline void pushLayered(thread uint3 &topRGB, thread uint8_t &topOrder,
                        thread uint8_t &topLayer, thread uint8_t &topSemi,
                        thread uint3 &botRGB, thread uint8_t &botOrder,
                        thread uint8_t &botLayer,
                        uint3 color, uint8_t order, uint8_t layerBit, uint8_t semiObj) {
    if (order < topOrder) {
        botRGB = topRGB;
        botOrder = topOrder;
        botLayer = topLayer;

        topRGB = color;
        topOrder = order;
        topLayer = layerBit;
        topSemi = semiObj;
    } else if (order < botOrder) {
        botRGB = color;
        botOrder = order;
        botLayer = layerBit;
    }
}

// ======================================
// 【核心 GPU PPU 模块 (Compute shader)】
// 支持逐行 HBlank 寄存器快照、每行活跃 OAM 预裁剪表、硬件窗口与双层 Alpha/Brightness 混合
// ======================================
kernel void ppg_compute_shader(texture2d<float, access::write> outTexture [[texture(0)]],
                               constant uint8_t *vram [[buffer(0)]],
                               constant uint8_t *pal [[buffer(1)]],
                               constant uint8_t *oam [[buffer(2)]],
                               constant ScanlineState *scanlines [[buffer(3)]],
                               constant LineOamList *oamRows [[buffer(4)]],
                               uint2 gridPos [[thread_position_in_grid]]) {
    
    // Bounds check
    if (gridPos.x >= 240 || gridPos.y >= 160) return;

    constant ScanlineState &st = scanlines[gridPos.y];
    constant LineOamList &oamRow = oamRows[gridPos.y];
    
    // 获取当前扫描线的全局显示控制寄存器
    uint16_t dispcnt = st.dispcnt;
    if ((dispcnt & 0x0080u) != 0u) {
        // DISPCNT bit7: Forced Blank 直接输出纯白
        outTexture.write(float4(1.0f), gridPos);
        return;
    }
    int mode = dispcnt & 0x7;
    bool mapping1D = (dispcnt & (1 << 6)) != 0;

    // 计算当前像素的 6-bit GBA 硬件窗口可见性掩码（WIN0 > WIN1 > OBJWIN > WINOUT）
    uint8_t winMask = 0x3F;
    if ((dispcnt & 0xE000u) != 0) {
        winMask = uint8_t(st.winout & 0x3Fu);

        // 先检查 OBJ Window（仅遍历本行活跃 OBJ Window 精灵）
        if ((dispcnt & 0x8000u) && (dispcnt & (1 << 12)) && oamRow.winCount > 0) {
            uint8_t objWinCtrl = uint8_t((st.winout >> 8) & 0x3Fu);
            for (uint16_t wIdx = 0; wIdx < oamRow.winCount; ++wIdx) {
                int i = int(oamRow.winIndices[wIdx]);
                uint16_t attr0 = *(constant uint16_t*)(&oam[i * 8 + 0]);
                int objMode = (attr0 >> 8) & 3;
                int shape = (attr0 >> 14) & 3;
                if (objMode == 2 || shape == 3) continue;

                uint16_t attr1 = *(constant uint16_t*)(&oam[i * 8 + 2]);
                uint16_t attr2 = *(constant uint16_t*)(&oam[i * 8 + 4]);
                int y = attr0 & 0xFF; if (y >= 160) y -= 256;
                int x = attr1 & 0x1FF; if (x >= 256) x -= 512;

                int2 baseSize = getObjBaseSize(shape, (attr1 >> 14) & 3);
                int2 boxSize = (objMode == 3) ? (baseSize * 2) : baseSize;
                int gx = int(gridPos.x), gy = int(gridPos.y);
                if (gx < x || gx >= x + boxSize.x || gy < y || gy >= y + boxSize.y) continue;

                int texX = 0, texY = 0;
                if (!mapObjTexel(oam, attr0, attr1, baseSize, boxSize, x, y,
                                 gx - x, gy - y, texX, texY)) {
                    continue;
                }
                if (sampleObjTileIndex(vram, attr2 & 0x3FF, (attr0 >> 13) & 1,
                                       mapping1D, baseSize.x, texX, texY) != 0) {
                    winMask = objWinCtrl;
                    break;
                }
            }
        }
        // WIN1 优先级高于 OBJ Window
        if (dispcnt & 0x4000u) {
            if (hitWinAxis(int(gridPos.x), st.win1h) && hitWinAxis(int(gridPos.y), st.win1v)) {
                winMask = uint8_t((st.winin >> 8) & 0x3Fu);
            }
        }
        // WIN0 优先级最高
        if (dispcnt & 0x2000u) {
            if (hitWinAxis(int(gridPos.x), st.win0h) && hitWinAxis(int(gridPos.y), st.win0v)) {
                winMask = uint8_t(st.winin & 0x3Fu);
            }
        }
    }
    
    // 双层像素排序槽，以 Backdrop 调色板 [0] 初始化
    uint16_t backdrop15 = *(constant uint16_t*)(&pal[0]);
    uint3 backdropRGB = expandColor5u8(backdrop15);
    uint3 topRGB = backdropRGB;
    uint3 botRGB = backdropRGB;
    uint8_t topOrder = 32;
    uint8_t botOrder = 32;
    uint8_t topLayer = uint8_t(1u << 5);
    uint8_t botLayer = uint8_t(1u << 5);
    uint8_t topSemi = 0;
    
    // ----- 【图层 1：Tile Background (Mode 0, 1, 2)】 -----
    if (mode == 0 || mode == 1 || mode == 2) {
        for (int bg = 0; bg < 4; bg++) {
            bool enable = false;
            bool isAffine = false;
            
            if (bg == 0 && mode < 2) enable = (dispcnt & (1 << 8)) != 0;
            if (bg == 1 && mode < 2) enable = (dispcnt & (1 << 9)) != 0;
            if (bg == 2) { enable = (dispcnt & (1 << 10)) != 0; isAffine = (mode > 0); }
            if (bg == 3 && mode != 1) { enable = (dispcnt & (1 << 11)) != 0; isAffine = (mode == 2); }
            
            if (!enable || ((winMask & uint8_t(1u << bg)) == 0)) continue;
            
            uint16_t bgcnt = st.bgcnt[bg];
            int prio = bgcnt & 3;
            uint8_t myOrder = uint8_t((prio << 3) + 1 + bg);
            if (myOrder >= botOrder) continue;
            
            uint8_t layerBit = uint8_t(1u << bg);
            int charBaseBlock = (bgcnt >> 2) & 0x3;
            int screenBaseBlock = (bgcnt >> 8) & 0x1F;
            int screenSize = (bgcnt >> 14) & 0x3;
            
            if (!isAffine) {
                // =============== TEXT BACKGROUND ===============
                uint16_t hofs = st.bghofs[bg] & 0x1FFu;
                uint16_t vofs = st.bgvofs[bg] & 0x1FFu;
                int colorMode = (bgcnt >> 7) & 1; // 0 = 4BPP, 1 = 8BPP
                
                int width = (screenSize & 1) ? 512 : 256;
                int height = (screenSize & 2) ? 512 : 256;
                
                int effectiveX = (int(gridPos.x) + int(hofs)) & (width - 1);
                int effectiveY = (int(gridPos.y) + int(vofs)) & (height - 1);
                int tileX = effectiveX >> 3;
                int tileY = effectiveY >> 3;
                
                int blockX = tileX >> 5;
                int blockY = tileY >> 5;
                int sbbOffset = 0;
                if (screenSize == 1) sbbOffset = blockX;
                else if (screenSize == 2) sbbOffset = blockY;
                else if (screenSize == 3) sbbOffset = blockY * 2 + blockX;
                
                int localTileX = tileX & 31;
                int localTileY = tileY & 31;
                int mapIndex = (localTileY << 5) | localTileX;
                
                uint32_t mapOffsetBase = uint32_t(screenBaseBlock) * 2048u;
                uint32_t currentMapOffset = mapOffsetBase + uint32_t(sbbOffset) * 2048u;
                uint16_t tileInfo = *(constant uint16_t*)(&vram[currentMapOffset + uint32_t(mapIndex) * 2u]);
                
                int tileIndex = tileInfo & 0x3FF;
                int hFlip = (tileInfo >> 10) & 1;
                int vFlip = (tileInfo >> 11) & 1;
                int paletteBank = (tileInfo >> 12) & 0xF;
                
                int localX = effectiveX & 7;
                int localY = effectiveY & 7;
                if (hFlip) localX = 7 - localX;
                if (vFlip) localY = 7 - localY;
                
                uint32_t tileOffsetBase = uint32_t(charBaseBlock) * 16384u;
                if (colorMode == 0) { // 4 BPP
                    uint32_t tileDataOffset = tileOffsetBase + uint32_t(tileIndex) * 32u;
                    uint8_t byteChunk = vram[tileDataOffset + uint32_t(localY) * 4u + uint32_t(localX >> 1)];
                    uint8_t colorIndex = (localX & 1) ? ((byteChunk >> 4) & 0xFu) : (byteChunk & 0xFu);
                    if (colorIndex != 0) {
                        uint16_t bgC15 = *(constant uint16_t*)(&pal[paletteBank * 32 + colorIndex * 2]);
                        pushLayered(topRGB, topOrder, topLayer, topSemi,
                                    botRGB, botOrder, botLayer,
                                    expandColor5u8(bgC15), myOrder, layerBit, 0);
                    }
                } else { // 8 BPP
                    uint32_t tileDataOffset = tileOffsetBase + uint32_t(tileIndex) * 64u;
                    uint8_t colorIndex = vram[tileDataOffset + uint32_t(localY) * 8u + uint32_t(localX)];
                    if (colorIndex != 0) {
                        uint16_t bgC15 = *(constant uint16_t*)(&pal[colorIndex * 2]);
                        pushLayered(topRGB, topOrder, topLayer, topSemi,
                                    botRGB, botOrder, botLayer,
                                    expandColor5u8(bgC15), myOrder, layerBit, 0);
                    }
                }
            } else {
                // =============== AFFINE BACKGROUND ===============
                int32_t PA = (bg == 2) ? int32_t(st.bg2pa) : int32_t(st.bg3pa);
                int32_t PB = (bg == 2) ? int32_t(st.bg2pb) : int32_t(st.bg3pb);
                int32_t PC = (bg == 2) ? int32_t(st.bg2pc) : int32_t(st.bg3pc);
                int32_t PD = (bg == 2) ? int32_t(st.bg2pd) : int32_t(st.bg3pd);
                int32_t refX = (bg == 2) ? st.bg2x : st.bg3x;
                int32_t refY = (bg == 2) ? st.bg2y : st.bg3y;
                
                int32_t texX = refX + int32_t(gridPos.x) * PA + int32_t(gridPos.y) * PB;
                int32_t texY = refY + int32_t(gridPos.x) * PC + int32_t(gridPos.y) * PD;
                texX >>= 8;
                texY >>= 8;
                
                int width = 128 << screenSize;
                int height = width;
                bool wraparound = (bgcnt & 0x2000u) != 0;
                if (wraparound) {
                    texX &= (width - 1);
                    texY &= (height - 1);
                } else {
                    if (texX < 0 || texX >= width || texY < 0 || texY >= height) continue;
                }
                
                int tileX = texX >> 3;
                int tileY = texY >> 3;
                int localX = texX & 7;
                int localY = texY & 7;
                
                int mapIndex = tileY * (width >> 3) + tileX;
                uint32_t mapOffsetBase = uint32_t(screenBaseBlock) * 2048u;
                uint8_t tileIndex = vram[mapOffsetBase + uint32_t(mapIndex)];
                
                uint32_t tileOffsetBase = uint32_t(charBaseBlock) * 16384u;
                uint32_t tileDataOffset = tileOffsetBase + uint32_t(tileIndex) * 64u;
                uint8_t colorIndex = vram[tileDataOffset + uint32_t(localY) * 8u + uint32_t(localX)];
                
                if (colorIndex != 0) {
                    uint16_t bgC15 = *(constant uint16_t*)(&pal[colorIndex * 2]);
                    pushLayered(topRGB, topOrder, topLayer, topSemi,
                                botRGB, botOrder, botLayer,
                                expandColor5u8(bgC15), myOrder, layerBit, 0);
                }
            }
        }
    } 
    // ----- 【图层 2：Bitmap FrameBuffer Mode 3/4/5】 -----
    else if (mode == 3) {
        if ((dispcnt & (1 << 10)) && (winMask & 0x04u)) { 
            uint16_t bgcnt = st.bgcnt[2];
            uint8_t myOrder = uint8_t(((bgcnt & 3) << 3) + 3);
            uint32_t lineOffset = gridPos.y * 240u * 2u;
            uint16_t color15 = *(constant uint16_t*)(&vram[lineOffset + gridPos.x * 2u]);
            pushLayered(topRGB, topOrder, topLayer, topSemi,
                        botRGB, botOrder, botLayer,
                        expandColor5u8(color15), myOrder, uint8_t(1u << 2), 0);
        }
    } else if (mode == 4) {
        if ((dispcnt & (1 << 10)) && (winMask & 0x04u)) { 
            uint16_t bgcnt = st.bgcnt[2];
            uint8_t myOrder = uint8_t(((bgcnt & 3) << 3) + 3);
            uint32_t frameOffset = (dispcnt & 0x10u) ? 0xA000u : 0x0000u;
            uint32_t lineOffset = frameOffset + (gridPos.y * 240u);
            uint8_t index = vram[lineOffset + gridPos.x];
            uint16_t color15 = *(constant uint16_t*)(&pal[index * 2u]);
            pushLayered(topRGB, topOrder, topLayer, topSemi,
                        botRGB, botOrder, botLayer,
                        expandColor5u8(color15), myOrder, uint8_t(1u << 2), 0);
        }
    } else if (mode == 5) {
        if ((dispcnt & (1 << 10)) && (winMask & 0x04u)) {
            uint16_t bgcnt = st.bgcnt[2];
            uint8_t myOrder = uint8_t(((bgcnt & 3) << 3) + 3);
            if (gridPos.x >= 40 && gridPos.x < 200 && gridPos.y >= 16 && gridPos.y < 144) {
                uint32_t frameOffset = (dispcnt & 0x10u) ? 0xA000u : 0x0000u;
                uint32_t lineOffset = frameOffset + ((gridPos.y - 16u) * 160u * 2u);
                uint16_t color15 = *(constant uint16_t*)(&vram[lineOffset + (gridPos.x - 40u) * 2u]);
                pushLayered(topRGB, topOrder, topLayer, topSemi,
                            botRGB, botOrder, botLayer,
                            expandColor5u8(color15), myOrder, uint8_t(1u << 2), 0);
            }
        }
    }
    
    // ----- 【图层 3：Sprites (OAM) 行预裁剪两阶段合成（防止同层精灵误自混合）】 -----
    if ((dispcnt & (1 << 12)) && ((winMask & 0x10u) != 0) && oamRow.count > 0) {
        uint3 objRGB = uint3(0, 0, 0);
        uint8_t objOrder = 255;
        uint8_t objSemi = 0;

        for (uint16_t idx = 0; idx < oamRow.count; ++idx) {
            int i = int(oamRow.indices[idx]);
            uint16_t attr0 = *(constant uint16_t*)(&oam[i * 8 + 0]);
            uint16_t attr1 = *(constant uint16_t*)(&oam[i * 8 + 2]);
            uint16_t attr2 = *(constant uint16_t*)(&oam[i * 8 + 4]);
            
            int prio = (attr2 >> 10) & 3;
            if (mode >= 3 && mode <= 5 && prio > 0) continue;
            uint8_t myOrder = uint8_t(prio << 3);
            if (objOrder <= myOrder) continue;
            
            int objMode = (attr0 >> 8) & 3;
            int gfxMode = (attr0 >> 10) & 3;
            if (objMode == 2 || gfxMode >= 2) continue;

            int shape = (attr0 >> 14) & 3;
            if (shape == 3) continue;
            
            int y = attr0 & 0xFF;
            if (y >= 160) y -= 256;
            int x = attr1 & 0x1FF;
            if (x >= 256) x -= 512;

            int2 baseSize = getObjBaseSize(shape, (attr1 >> 14) & 3);
            int2 boxSize = (objMode == 3) ? (baseSize * 2) : baseSize;
            int gx = int(gridPos.x), gy = int(gridPos.y);
            
            if (gx >= x && gx < x + boxSize.x &&
                gy >= y && gy < y + boxSize.y) {
                int texX = 0, texY = 0;
                if (!mapObjTexel(oam, attr0, attr1, baseSize, boxSize, x, y,
                                 gx - x, gy - y, texX, texY)) {
                    continue;
                }
                int colorMode = (attr0 >> 13) & 1;
                uint8_t colorIndex = sampleObjTileIndex(
                    vram, attr2 & 0x3FF, colorMode, mapping1D, baseSize.x, texX, texY);
                if (colorIndex != 0) {
                    objOrder = myOrder;
                    objSemi = (gfxMode == 1) ? 1 : 0;
                    uint32_t objPalBase = 0x200;
                    uint16_t c15 = colorMode == 0
                        ? *(constant uint16_t*)(&pal[objPalBase + ((attr2 >> 12) & 0xF) * 32 + colorIndex * 2])
                        : *(constant uint16_t*)(&pal[objPalBase + colorIndex * 2]);
                    objRGB = expandColor5u8(c15);
                }
            }
        }

        if (objOrder < 32) {
            pushLayered(topRGB, topOrder, topLayer, topSemi,
                        botRGB, botOrder, botLayer,
                        objRGB, objOrder, uint8_t(1u << 4), objSemi);
        }
    }

    // ----- 【阶段 4：硬件 BLDCNT / BLDALPHA / BLDY 颜色混合】 -----
    uint16_t bldcnt = st.bldcnt;
    uint3 outRGB = topRGB;
    int bldMode = (bldcnt >> 6) & 3;
    uint8_t target1 = uint8_t(bldcnt & 0x3Fu);
    uint8_t target2 = uint8_t((bldcnt >> 8) & 0x3Fu);
    bool allowEffect = (winMask & 0x20u) != 0;
    bool semiHit = (topSemi != 0) && ((botLayer & target2) != 0);

    if (semiHit ||
        (allowEffect && bldMode == 1 && ((topLayer & target1) != 0) && ((botLayer & target2) != 0))) {
        int eva = min(16, int(st.bldalpha & 0x1Fu));
        int evb = min(16, int((st.bldalpha >> 8) & 0x1Fu));
        int3 blended = (int3(topRGB) * eva + int3(botRGB) * evb) >> 4;
        outRGB = uint3(clamp(blended, 0, 255));
    } else if (allowEffect && bldMode == 2 && ((topLayer & target1) != 0)) {
        int evy = min(16, int(st.bldy & 0x1Fu));
        int eva = 16 - evy;
        int3 blended = (int3(topRGB) * eva + int3(255) * evy) >> 4;
        outRGB = uint3(clamp(blended, 0, 255));
    } else if (allowEffect && bldMode == 3 && ((topLayer & target1) != 0)) {
        int evy = min(16, int(st.bldy & 0x1Fu));
        int eva = 16 - evy;
        int3 blended = (int3(topRGB) * eva) >> 4;
        outRGB = uint3(clamp(blended, 0, 255));
    }
    
    outTexture.write(float4(float3(outRGB) / 255.0f, 1.0f), gridPos);
}
