#pragma once

// GBA Timing Constants
// Clock: 16.78 MHz (2^24)
// Screen Refresh: 59.73 Hz
// Cycles per dot: 4
// Dots per line: 308 (240 visible + 68 HBlank)
// Lines per frame: 228 (160 visible + 68 VBlank)
// Cycles per line: 308 * 4 = 1232
// Cycles per frame: 228 * 1232 = 280896

namespace Core {
constexpr int CYCLES_PER_DOT = 4;
constexpr int DOTS_PER_LINE = 308;
constexpr int CYCLES_PER_LINE = DOTS_PER_LINE * CYCLES_PER_DOT; // 1232
constexpr int CYCLES_HDRAW = 240 * CYCLES_PER_DOT;            // 960
constexpr int CYCLES_HBLANK = 68 * CYCLES_PER_DOT;            // 272
static_assert(CYCLES_HDRAW + CYCLES_HBLANK == CYCLES_PER_LINE,
              "HDraw 与 HBlank 周期之和必须等于单扫描线周期");
constexpr int VISIBLE_LINES = 160;
constexpr int VBLANK_LINES = 68;
constexpr int TOTAL_LINES = 228;
constexpr int CYCLES_PER_FRAME = TOTAL_LINES * CYCLES_PER_LINE; // 280896
} // namespace Core
