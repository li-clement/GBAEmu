#include "CheatEngine.h"
#include "Bus.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <sstream>

namespace Core {

namespace {

// --- 常用十六进制与字符串处理辅助 ---

inline bool isHexChar(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F');
}

inline bool isAllHex(const std::string &s) {
  if (s.empty())
    return false;
  for (char c : s) {
    if (!isHexChar(c))
      return false;
  }
  return true;
}

inline uint32_t parseHexU32(const std::string &s) {
  return static_cast<uint32_t>(std::strtoul(s.c_str(), nullptr, 16));
}

inline uint16_t parseHexU16(const std::string &s) {
  return static_cast<uint16_t>(std::strtoul(s.c_str(), nullptr, 16));
}

std::string trimCopy(const std::string &s) {
  size_t b = 0;
  while (b < s.size() &&
         std::isspace(static_cast<unsigned char>(s[b])) != 0) {
    ++b;
  }
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])) != 0) {
    --e;
  }
  return s.substr(b, e - b);
}

std::string toLowerAscii(const std::string &s) {
  std::string out = s;
  for (char &c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

// 剥离每行中 // 或 # 之后的注释内容
std::string stripComments(const std::string &code) {
  std::string result;
  result.reserve(code.size());
  std::istringstream iss(code);
  std::string line;
  while (std::getline(iss, line)) {
    size_t posSlash = line.find("//");
    size_t posHash = line.find('#');
    size_t cut = std::min(posSlash, posHash);
    if (cut != std::string::npos) {
      line.resize(cut);
    }
    result.append(line);
    result.push_back('\n');
  }
  return result;
}

// 按空白与常见分隔符拆分，保留 ':' 供 Raw 格式识别
std::vector<std::string> splitTokens(const std::string &cleaned,
                                     bool splitColon) {
  std::vector<std::string> tokens;
  std::string cur;
  for (char c : cleaned) {
    const bool isDelim =
        std::isspace(static_cast<unsigned char>(c)) != 0 || c == '+' ||
        c == ',' || c == ';' || c == '-' || (splitColon && c == ':');
    if (isDelim) {
      if (!cur.empty()) {
        tokens.push_back(cur);
        cur.clear();
      }
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) {
    tokens.push_back(cur);
  }
  return tokens;
}

// --- GBA 安全内存访问控制（禁止通过 RAM 写入越权改写 BIOS 或 ROM） ---

inline bool isWritableRamOrIoPage(uint32_t addr) {
  const uint32_t page = addr >> 24;
  return (page >= 0x02u && page <= 0x07u) || page == 0x0Eu;
}

inline bool isReadableGbaPage(uint32_t addr) {
  const uint32_t page = addr >> 24;
  return (page >= 0x02u && page <= 0x0Eu);
}

inline void writeRam8(Bus &bus, uint32_t addr, uint8_t v) {
  if (isWritableRamOrIoPage(addr)) {
    bus.write8(addr, v);
  }
}

inline void writeRam16(Bus &bus, uint32_t addr, uint16_t v) {
  if (isWritableRamOrIoPage(addr)) {
    bus.write16(addr & ~1u, v);
  }
}

inline void writeRam32(Bus &bus, uint32_t addr, uint32_t v) {
  if (isWritableRamOrIoPage(addr)) {
    bus.write32(addr & ~3u, v);
  }
}

inline uint8_t readSafe8(Bus &bus, uint32_t addr) {
  return isReadableGbaPage(addr) ? bus.read8(addr) : 0u;
}

inline uint16_t readSafe16(Bus &bus, uint32_t addr) {
  return isReadableGbaPage(addr) ? bus.read16(addr & ~1u) : 0u;
}

inline uint32_t readSafe32(Bus &bus, uint32_t addr) {
  return isReadableGbaPage(addr) ? bus.read32(addr & ~3u) : 0u;
}

inline bool isValidRomAddr(uint32_t addr) {
  const uint32_t page = addr >> 24;
  return page >= 0x08u && page <= 0x0Du;
}

inline bool isReasonableRamOffset(uint32_t addr) {
  const uint32_t page = addr >> 24;
  const uint32_t off = addr & 0x00FFFFFFu;
  switch (page) {
  case 0x02u:
    return off < 0x40000u;
  case 0x03u:
    return off < 0x8000u;
  case 0x04u:
    return off < 0x400u;
  case 0x05u:
    return off < 0x400u;
  case 0x06u:
    return off < 0x20000u;
  case 0x07u:
    return off < 0x400u;
  case 0x0Eu:
    return off < 0x10000u;
  default:
    return false;
  }
}

// --- TEA 加解密与 DEADFACE 密钥重设表 (源自 GBATEK / mGBA 规范) ---

constexpr uint32_t kGsa1InitSeeds[4] = {0x09F4FBBDu, 0x9681884Au, 0x352027E9u,
                                        0xF3DEE5A7u};
constexpr uint32_t kPar3InitSeeds[4] = {0x7AA9648Fu, 0x7FAE6994u, 0xC0EFAAD5u,
                                        0x42712C57u};

constexpr uint8_t kGsa1T1[256] = {
    0x31, 0x1C, 0x23, 0xE5, 0x89, 0x8E, 0xA1, 0x37, 0x74, 0x6D, 0x67, 0xFC,
    0x1F, 0xC0, 0xB1, 0x94, 0x3B, 0x05, 0x56, 0x86, 0x00, 0x24, 0xF0, 0x17,
    0x72, 0xA2, 0x3D, 0x1B, 0xE3, 0x17, 0xC5, 0x0B, 0xB9, 0xE2, 0xBD, 0x58,
    0x71, 0x1B, 0x2C, 0xFF, 0xE4, 0xC9, 0x4C, 0x5E, 0xC9, 0x55, 0x33, 0x45,
    0x7C, 0x3F, 0xB2, 0x51, 0xFE, 0x10, 0x7E, 0x75, 0x3C, 0x90, 0x8D, 0xDA,
    0x94, 0x38, 0xC3, 0xE9, 0x95, 0xEA, 0xCE, 0xA6, 0x06, 0xE0, 0x4F, 0x3F,
    0x2A, 0xE3, 0x3A, 0xE4, 0x43, 0xBD, 0x7F, 0xDA, 0x55, 0xF0, 0xEA, 0xCB,
    0x2C, 0xA8, 0x47, 0x61, 0xA0, 0xEF, 0xCB, 0x13, 0x18, 0x20, 0xAF, 0x3E,
    0x4D, 0x9E, 0x1E, 0x77, 0x51, 0xC5, 0x51, 0x20, 0xCF, 0x21, 0xF9, 0x39,
    0x94, 0xDE, 0xDD, 0x79, 0x4E, 0x80, 0xC4, 0x9D, 0x94, 0xD5, 0x95, 0x01,
    0x27, 0x27, 0xBD, 0x6D, 0x78, 0xB5, 0xD1, 0x31, 0x6A, 0x65, 0x74, 0x74,
    0x58, 0xB3, 0x7C, 0xC9, 0x5A, 0xED, 0x50, 0x03, 0xC4, 0xA2, 0x94, 0x4B,
    0xF0, 0x58, 0x09, 0x6F, 0x3E, 0x7D, 0xAE, 0x7D, 0x58, 0xA0, 0x2C, 0x91,
    0xBB, 0xE1, 0x70, 0xEB, 0x73, 0xA6, 0x9A, 0x44, 0x25, 0x90, 0x16, 0x62,
    0x53, 0xAE, 0x08, 0xEB, 0xDC, 0xF0, 0xEE, 0x77, 0xC2, 0xDE, 0x81, 0xE8,
    0x30, 0x89, 0xDB, 0xFE, 0xBC, 0xC2, 0xDF, 0x26, 0xE9, 0x8B, 0xD6, 0x93,
    0xF0, 0xCB, 0x56, 0x90, 0xC0, 0x46, 0x68, 0x15, 0x43, 0xCB, 0xE9, 0x98,
    0xE3, 0xAF, 0x31, 0x25, 0x4D, 0x7B, 0xF3, 0xB1, 0x74, 0xE2, 0x64, 0xAC,
    0xD9, 0xF6, 0xA0, 0xD5, 0x0B, 0x9B, 0x49, 0x52, 0x69, 0x3B, 0x71, 0x00,
    0x2F, 0xBB, 0xBA, 0x08, 0xB1, 0xAE, 0xBB, 0xB3, 0xE1, 0xC9, 0xA6, 0x7F,
    0x17, 0x97, 0x28, 0x72, 0x12, 0x6E, 0x91, 0xAE, 0x3A, 0xA2, 0x35, 0x46,
    0x27, 0xF8, 0x12, 0x50};

constexpr uint8_t kGsa1T2[256] = {
    0xD8, 0x65, 0x04, 0xC2, 0x65, 0xD5, 0xB0, 0x0C, 0xDF, 0x9D, 0xF0, 0xC3,
    0x9A, 0x17, 0xC9, 0xA6, 0xE1, 0xAC, 0x0D, 0x14, 0x2F, 0x3C, 0x2C, 0x87,
    0xA2, 0xBF, 0x4D, 0x5F, 0xAC, 0x2D, 0x9D, 0xE1, 0x0C, 0x9C, 0xE7, 0x7F,
    0xFC, 0xA8, 0x66, 0x59, 0xAC, 0x18, 0xD7, 0x05, 0xF0, 0xBF, 0xD1, 0x8B,
    0x35, 0x9F, 0x59, 0xB4, 0xBA, 0x55, 0xB2, 0x85, 0xFD, 0xB1, 0x72, 0x06,
    0x73, 0xA4, 0xDB, 0x48, 0x7B, 0x5F, 0x67, 0xA5, 0x95, 0xB9, 0xA5, 0x4A,
    0xCF, 0xD1, 0x44, 0xF3, 0x81, 0xF5, 0x6D, 0xF6, 0x3A, 0xC3, 0x57, 0x83,
    0xFA, 0x8E, 0x15, 0x2A, 0xA2, 0x04, 0xB2, 0x9D, 0xA8, 0x0D, 0x7F, 0xB8,
    0x0F, 0xF6, 0xAC, 0xBE, 0x97, 0xCE, 0x16, 0xE6, 0x31, 0x10, 0x60, 0x16,
    0xB5, 0x83, 0x45, 0xEE, 0xD7, 0x5F, 0x2C, 0x08, 0x58, 0xB1, 0xFD, 0x7E,
    0x79, 0x00, 0x34, 0xAD, 0xB5, 0x31, 0x34, 0x39, 0xAF, 0xA8, 0xDD, 0x52,
    0x6A, 0xB0, 0x60, 0x35, 0xB8, 0x1D, 0x52, 0xF5, 0xF5, 0x30, 0x00, 0x7B,
    0xF4, 0xBA, 0x03, 0xCB, 0x3A, 0x84, 0x14, 0x8A, 0x6A, 0xEF, 0x21, 0xBD,
    0x01, 0xD8, 0xA0, 0xD4, 0x43, 0xBE, 0x23, 0xE7, 0x76, 0x27, 0x2C, 0x3F,
    0x4D, 0x3F, 0x43, 0x18, 0xA7, 0xC3, 0x47, 0xA5, 0x7A, 0x1D, 0x02, 0x55,
    0x09, 0xD1, 0xFF, 0x55, 0x5E, 0x17, 0xA0, 0x56, 0xF4, 0xC9, 0x6B, 0x90,
    0xB4, 0x80, 0xA5, 0x07, 0x22, 0xFB, 0x22, 0x0D, 0xD9, 0xC0, 0x5B, 0x08,
    0x35, 0x05, 0xC1, 0x75, 0x4F, 0xD0, 0x51, 0x2D, 0x2E, 0x5E, 0x69, 0xE7,
    0x3B, 0xC2, 0xDA, 0xFF, 0xF6, 0xCE, 0x3E, 0x76, 0xE8, 0x36, 0x8C, 0x39,
    0xD8, 0xF3, 0xE9, 0xA6, 0x42, 0xE6, 0xC1, 0x4C, 0x05, 0xBE, 0x17, 0xF2,
    0x5C, 0x1B, 0x19, 0xDB, 0x0F, 0xF3, 0xF8, 0x49, 0xEB, 0x36, 0xF6, 0x40,
    0x6F, 0xAD, 0xC1, 0x8C};

constexpr uint8_t kPar3T1[256] = {
    0xD0, 0xFF, 0xBA, 0xE5, 0xC1, 0xC7, 0xDB, 0x5B, 0x16, 0xE3, 0x6E, 0x26,
    0x62, 0x31, 0x2E, 0x2A, 0xD1, 0xBB, 0x4A, 0xE6, 0xAE, 0x2F, 0x0A, 0x90,
    0x29, 0x90, 0xB6, 0x67, 0x58, 0x2A, 0xB4, 0x45, 0x7B, 0xCB, 0xF0, 0x73,
    0x84, 0x30, 0x81, 0xC2, 0xD7, 0xBE, 0x89, 0xD7, 0x4E, 0x73, 0x5C, 0xC7,
    0x80, 0x1B, 0xE5, 0xE4, 0x43, 0xC7, 0x46, 0xD6, 0x6F, 0x7B, 0xBF, 0xED,
    0xE5, 0x27, 0xD1, 0xB5, 0xD0, 0xD8, 0xA3, 0xCB, 0x2B, 0x30, 0xA4, 0xF0,
    0x84, 0x14, 0x72, 0x5C, 0xFF, 0xA4, 0xFB, 0x54, 0x9D, 0x70, 0xE2, 0xFF,
    0xBE, 0xE8, 0x24, 0x76, 0xE5, 0x15, 0xFB, 0x1A, 0xBC, 0x87, 0x02, 0x2A,
    0x58, 0x8F, 0x9A, 0x95, 0xBD, 0xAE, 0x8D, 0x0C, 0xA5, 0x4C, 0xF2, 0x5C,
    0x7D, 0xAD, 0x51, 0xFB, 0xB1, 0x22, 0x07, 0xE0, 0x29, 0x7C, 0xEB, 0x98,
    0x14, 0xC6, 0x31, 0x97, 0xE4, 0x34, 0x8F, 0xCC, 0x99, 0x56, 0x9F, 0x78,
    0x43, 0x91, 0x85, 0x3F, 0xC2, 0xD0, 0xD1, 0x80, 0xD1, 0x77, 0xA7, 0xE2,
    0x43, 0x99, 0x1D, 0x2F, 0x8B, 0x6A, 0xE4, 0x66, 0x82, 0xF7, 0x2B, 0x0B,
    0x65, 0x14, 0xC0, 0xC2, 0x1D, 0x96, 0x78, 0x1C, 0xC4, 0xC3, 0xD2, 0xB1,
    0x64, 0x07, 0xD7, 0x6F, 0x02, 0xE9, 0x44, 0x31, 0xDB, 0x3C, 0xEB, 0x93,
    0xED, 0x9A, 0x57, 0x05, 0xB9, 0x0E, 0xAF, 0x1F, 0x48, 0x11, 0xDC, 0x35,
    0x6C, 0xB8, 0xEE, 0x2A, 0x48, 0x2B, 0xBC, 0x89, 0x12, 0x59, 0xCB, 0xD1,
    0x18, 0xEA, 0x72, 0x11, 0x01, 0x75, 0x3B, 0xB5, 0x56, 0xF4, 0x8B, 0xA0,
    0x41, 0x75, 0x86, 0x7B, 0x94, 0x12, 0x2D, 0x4C, 0x0C, 0x22, 0xC9, 0x4A,
    0xD8, 0xB1, 0x8D, 0xF0, 0x55, 0x2E, 0x77, 0x50, 0x1C, 0x64, 0x77, 0xAA,
    0x3E, 0xAC, 0xD3, 0x3D, 0xCE, 0x60, 0xCA, 0x5D, 0xA0, 0x92, 0x78, 0xC6,
    0x51, 0xFE, 0xF9, 0x30};

constexpr uint8_t kPar3T2[256] = {
    0xAA, 0xAF, 0xF0, 0x72, 0x90, 0xF7, 0x71, 0x27, 0x06, 0x11, 0xEB, 0x9C,
    0x37, 0x12, 0x72, 0xAA, 0x65, 0xBC, 0x0D, 0x4A, 0x76, 0xF6, 0x5C, 0xAA,
    0xB0, 0x7A, 0x7D, 0x81, 0xC1, 0xCE, 0x2F, 0x9F, 0x02, 0x75, 0x38, 0xC8,
    0xFC, 0x66, 0x05, 0xC2, 0x2C, 0xBD, 0x91, 0xAD, 0x03, 0xB1, 0x88, 0x93,
    0x31, 0xC6, 0xAB, 0x40, 0x23, 0x43, 0x76, 0x54, 0xCA, 0xE7, 0x00, 0x96,
    0x9F, 0xD8, 0x24, 0x8B, 0xE4, 0xDC, 0xDE, 0x48, 0x2C, 0xCB, 0xF7, 0x84,
    0x1D, 0x45, 0xE5, 0xF1, 0x75, 0xA0, 0xED, 0xCD, 0x4B, 0x24, 0x8A, 0xB3,
    0x98, 0x7B, 0x12, 0xB8, 0xF5, 0x63, 0x97, 0xB3, 0xA6, 0xA6, 0x0B, 0xDC,
    0xD8, 0x4C, 0xA8, 0x99, 0x27, 0x0F, 0x8F, 0x94, 0x63, 0x0F, 0xB0, 0x11,
    0x94, 0xC7, 0xE9, 0x7F, 0x3B, 0x40, 0x72, 0x4C, 0xDB, 0x84, 0x78, 0xFE,
    0xB8, 0x56, 0x08, 0x80, 0xDF, 0x20, 0x2F, 0xB9, 0x66, 0x2D, 0x60, 0x63,
    0xF5, 0x18, 0x15, 0x1B, 0x86, 0x85, 0xB9, 0xB4, 0x68, 0x0E, 0xC6, 0xD1,
    0x8A, 0x81, 0x2B, 0xB3, 0xF6, 0x48, 0xF0, 0x4F, 0x9C, 0x28, 0x1C, 0xA4,
    0x51, 0x2F, 0xD7, 0x4B, 0x17, 0xE7, 0xCC, 0x50, 0x9F, 0xD0, 0xD1, 0x40,
    0x0C, 0x0D, 0xCA, 0x83, 0xFA, 0x5E, 0xCA, 0xEC, 0xBF, 0x4E, 0x7C, 0x8F,
    0xF0, 0xAE, 0xC2, 0xD3, 0x28, 0x41, 0x9B, 0xC8, 0x04, 0xB9, 0x4A, 0xBA,
    0x72, 0xE2, 0xB5, 0x06, 0x2C, 0x1E, 0x0B, 0x2C, 0x7F, 0x11, 0xA9, 0x26,
    0x51, 0x9D, 0x3F, 0xF8, 0x62, 0x11, 0x2E, 0x89, 0xD2, 0x9D, 0x35, 0xB1,
    0xE4, 0x0A, 0x4D, 0x93, 0x01, 0xA7, 0xD1, 0x2D, 0x00, 0x87, 0xE2, 0x2D,
    0xA4, 0xE9, 0x0A, 0x06, 0x66, 0xF8, 0x1F, 0x44, 0x75, 0xB5, 0x6B, 0x1C,
    0xFC, 0x31, 0x09, 0x48, 0xA3, 0xFF, 0x92, 0x12, 0x58, 0xE9, 0xFA, 0xAE,
    0x4F, 0xE2, 0xB4, 0xCC};

void teaDecrypt(uint32_t &op1, uint32_t &op2, const uint32_t seeds[4]) {
  uint32_t sum = 0xC6EF3720u;
  constexpr uint32_t kDelta = 0x9E3779B9u;
  for (int i = 0; i < 32; ++i) {
    op2 -= ((op1 << 4) + seeds[2]) ^ (op1 + sum) ^ ((op1 >> 5) + seeds[3]);
    op1 -= ((op2 << 4) + seeds[0]) ^ (op2 + sum) ^ ((op2 >> 5) + seeds[1]);
    sum -= kDelta;
  }
}

void reseedDeadface(uint32_t seeds[4], uint16_t params, const uint8_t t1[256],
                    const uint8_t t2[256]) {
  const uint32_t s0 = (params >> 8) & 0xFFu;
  const uint32_t s1 = params & 0xFFu;
  for (uint32_t y = 0; y < 4u; ++y) {
    for (uint32_t x = 0; x < 4u; ++x) {
      uint8_t z = static_cast<uint8_t>(t1[(s0 + x) & 0xFFu] +
                                       t2[(s1 + y) & 0xFFu]);
      seeds[y] = (seeds[y] << 8) | z;
    }
  }
}

// --- CodeBreaker CBACrypt 加密状态机 (严格对照 GBATEK 与 mGBA codebreaker.c) ---

struct CbCryptState {
  uint32_t master = 0;
  uint32_t rngState = 0;
  uint8_t table[48] = {};
  uint32_t seeds[4] = {};

  static inline uint32_t ror32(uint32_t val, int bits) {
    return (val >> bits) | (val << (32 - bits));
  }

  uint32_t randNext() {
    uint32_t r1 = rngState * 0x41C64E6Du + 0x3039u;
    uint32_t r2 = r1 * 0x41C64E6Du + 0x3039u;
    uint32_t r3 = r2 * 0x41C64E6Du + 0x3039u;
    uint32_t mix = ((r1 << 14) & 0xC0000000u) |
                   ((r2 >> 1) & 0x3FFF8000u) |
                   ((r3 >> 16) & 0x00007FFFu);
    rngState = r3;
    return mix;
  }

  static void loadBytes(uint8_t buf[6], uint32_t op1, uint16_t op2) {
    buf[0] = static_cast<uint8_t>(op1 >> 24);
    buf[1] = static_cast<uint8_t>(op1 >> 16);
    buf[2] = static_cast<uint8_t>(op1 >> 8);
    buf[3] = static_cast<uint8_t>(op1);
    buf[4] = static_cast<uint8_t>(op2 >> 8);
    buf[5] = static_cast<uint8_t>(op2);
  }

  static void storeBytes(const uint8_t buf[6], uint32_t &op1, uint16_t &op2) {
    op1 = (static_cast<uint32_t>(buf[0]) << 24) |
          (static_cast<uint32_t>(buf[1]) << 16) |
          (static_cast<uint32_t>(buf[2]) << 8) |
          static_cast<uint32_t>(buf[3]);
    op2 = static_cast<uint16_t>((static_cast<uint16_t>(buf[4]) << 8) | buf[5]);
  }

  void decrypt(uint32_t &op1, uint16_t &op2) const {
    if (master == 0u)
      return;
    uint8_t buf[6];
    loadBytes(buf, op1, op2);
    for (int i = 47; i >= 0; --i) {
      const size_t ox = static_cast<size_t>(i) >> 3;
      const size_t oy = static_cast<size_t>(table[i]) >> 3;
      const int bx = i & 7;
      const int by = table[i] & 7;
      const uint8_t x = (buf[ox] >> bx) & 1u;
      const uint8_t y = (buf[oy] >> by) & 1u;
      uint8_t x2 = static_cast<uint8_t>(buf[ox] & ~(1u << bx));
      if (y)
        x2 |= static_cast<uint8_t>(1u << bx);
      buf[ox] = x2;
      uint8_t y2 = static_cast<uint8_t>(buf[oy] & ~(1u << by));
      if (x)
        y2 |= static_cast<uint8_t>(1u << by);
      buf[oy] = y2;
    }
    storeBytes(buf, op1, op2);

    op1 ^= seeds[0];
    op2 ^= static_cast<uint16_t>(seeds[1] & 0xFFFFu);

    loadBytes(buf, op1, op2);
    for (int i = 0; i < 5; ++i) {
      buf[i] ^= static_cast<uint8_t>((master >> 8) ^ buf[i + 1]);
    }
    buf[5] ^= static_cast<uint8_t>(master >> 8);
    for (int i = 5; i > 0; --i) {
      buf[i] ^= static_cast<uint8_t>(master ^ buf[i - 1]);
    }
    buf[0] ^= static_cast<uint8_t>(master);
    storeBytes(buf, op1, op2);

    op1 ^= seeds[2];
    op2 ^= static_cast<uint16_t>(seeds[3] & 0xFFFFu);
  }
};

// 修正后的 CBACrypt swapIndex 精确版本（保证保留掩码跟踪位）
size_t cbSwapIndexExact(CbCryptState &st) {
  uint32_t roll = st.randNext();
  uint32_t count = sizeof(st.table);
  if (roll == count) {
    roll = 0;
  }
  if (roll < count) {
    return roll;
  }
  uint32_t bit = 1;
  while (count < 0x10000000u && count < roll) {
    count <<= 4;
    bit <<= 4;
  }
  while (count < 0x80000000u && count < roll) {
    count <<= 1;
    bit <<= 1;
  }
  uint32_t mask = 0;
  while (true) {
    mask = 0;
    if (roll >= count) {
      roll -= count;
    }
    if (roll >= (count >> 1)) {
      roll -= (count >> 1);
      mask |= CbCryptState::ror32(bit, 1);
    }
    if (roll >= (count >> 2)) {
      roll -= (count >> 2);
      mask |= CbCryptState::ror32(bit, 2);
    }
    if (roll >= (count >> 3)) {
      roll -= (count >> 3);
      mask |= CbCryptState::ror32(bit, 3);
    }
    if (roll == 0 || (bit >> 4) == 0) {
      break;
    }
    bit >>= 4;
    count >>= 4;
  }
  mask &= 0xE0000000u;
  if (mask == 0 || (bit & 7u) == 0) {
    return std::min<size_t>(roll, sizeof(st.table) - 1u);
  }
  if (mask & CbCryptState::ror32(bit, 3)) {
    roll += count >> 3;
  }
  if (mask & CbCryptState::ror32(bit, 2)) {
    roll += count >> 2;
  }
  if (mask & CbCryptState::ror32(bit, 1)) {
    roll += count >> 1;
  }
  return std::min<size_t>(roll, sizeof(st.table) - 1u);
}

void cbReseedExact(CbCryptState &st, uint32_t op1, uint16_t op2) {
  st.rngState = (op2 & 0xFFu) ^ 0x1111u;
  for (size_t i = 0; i < sizeof(st.table); ++i) {
    st.table[i] = static_cast<uint8_t>(i);
  }
  for (size_t i = 0; i < 0x50u; ++i) {
    size_t x = cbSwapIndexExact(st);
    size_t y = cbSwapIndexExact(st);
    std::swap(st.table[x], st.table[y]);
  }
  st.rngState = 0x4EFAD1C3u;
  for (uint32_t i = 0; i < ((op1 >> 24) & 0xFu); ++i) {
    st.rngState = st.randNext();
  }
  st.seeds[2] = st.randNext();
  st.seeds[3] = st.randNext();

  st.rngState = (op2 >> 8) ^ 0xF254u;
  for (uint32_t i = 0; i < (op2 >> 8); ++i) {
    st.rngState = st.randNext();
  }
  st.seeds[0] = st.randNext();
  st.seeds[1] = st.randNext();
  st.master = op1;
}

// --- PARv3 24-bit 地址扩展 ---
inline uint32_t decodePar3Addr(uint32_t raw) {
  return (raw & 0xFFFFFu) | ((raw << 4) & 0x0F000000u);
}

// --- 对 8+8 密文与明文进行可行性评分（用于 Auto 格式高精度分派） ---

int scorePar3Pair(uint32_t op1, uint32_t op2) {
  if (op2 == 0x001DC0DEu || (op1 == 0xDEADFACEu && (op2 >> 16) == 0u)) {
    return 60;
  }
  if (op1 == 0u) {
    const uint32_t hi = op2 & 0xFF000000u;
    if (hi == 0x18000000u || hi == 0x1A000000u || hi == 0x1C000000u ||
        hi == 0x1E000000u || hi == 0x40000000u || hi == 0x60000000u ||
        hi == 0x80000000u || hi == 0x82000000u || hi == 0x84000000u ||
        hi == 0x10000000u || hi == 0x12000000u || hi == 0x14000000u) {
      return 50;
    }
    if (op2 == 0u)
      return 10;
    return -15;
  }
  if ((op1 >> 24) == 0xC4u) {
    return 40;
  }
  if ((op1 >> 24) == 0xC6u || (op1 >> 24) == 0xC7u) {
    return ((op1 & 0xFFFFFFu) < 0x400u) ? 20 : -15;
  }
  const uint32_t addr = decodePar3Addr(op1);
  if (isReasonableRamOffset(addr)) {
    const uint32_t widthBits = (op1 >> 25) & 3u;
    const uint32_t baseType = op1 & 0xC0000000u;
    if (baseType == 0u && (op1 & 0x38000000u) == 0u) {
      if (widthBits == 0u && (op2 >> 8) > 0x4000u)
        return -5;
      if (widthBits == 1u && (op2 >> 16) > 0x4000u)
        return -5;
    }
    return 15;
  }
  return -20;
}

int scoreGs1Pair(uint32_t op1, uint32_t op2) {
  if (op2 == 0x001DC0DEu || (op1 == 0xDEADFACEu && (op2 >> 16) == 0u)) {
    return 60;
  }
  const uint32_t type = op1 >> 28;
  const uint32_t addr = op1 & 0x0FFFFFFFu;
  switch (type) {
  case 0x0u: // 8-bit
    return (isReasonableRamOffset(addr) && (op2 >> 8) == 0u) ? 18 : -18;
  case 0x1u: // 16-bit
    return (isReasonableRamOffset(addr) && (op2 >> 16) == 0u) ? 18 : -18;
  case 0x2u: // 32-bit
    return isReasonableRamOffset(addr) ? 18 : -18;
  case 0x6u: // ROM Patch
    return ((op2 >> 16) <= 0x2000u) ? 25 : -15;
  case 0x8u: {
    const uint32_t sub = (op1 >> 20) & 0xFu;
    if (sub == 1u || sub == 2u) {
      return isReasonableRamOffset(op1 & 0x0F0FFFFFu) ? 15 : -15;
    }
    return -10;
  }
  case 0xDu:
    return (isReasonableRamOffset(addr) && (op2 >> 16) <= 3u) ? 16 : -18;
  case 0xEu:
    return isReasonableRamOffset(op2 & 0x0FFFFFFFu) ? 16 : -18;
  case 0xFu:
    return ((op1 & 0x0FFFFFFFu) >= 0x08000000u && (op2 & 0xFFF0u) == 0u) ? 25
                                                                         : -15;
  default:
    return -20;
  }
}

struct Pair64 {
  uint32_t op1 = 0;
  uint32_t op2 = 0;
};

// 解析 Raw ADDR:VAL 格式条目
bool compileRawFormat(const std::vector<std::string> &tokens,
                      std::vector<CheatEngine::CompiledOp> &ops,
                      std::vector<CheatEngine::RomPatch> &patches,
                      std::string &errOut) {
  for (const std::string &tok : tokens) {
    const size_t colon = tok.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= tok.size()) {
      errOut = "Raw 格式必须为 地址:数值（例如 0201327A:270F）";
      return false;
    }
    const std::string addrStr = tok.substr(0, colon);
    const std::string valStr = tok.substr(colon + 1);
    if (!isAllHex(addrStr) || !isAllHex(valStr) || addrStr.size() > 8 ||
        valStr.size() > 8) {
      errOut = "Raw 地址或数值包含非法十六进制字符";
      return false;
    }
    const uint32_t addr = parseHexU32(addrStr);
    const uint32_t val = parseHexU32(valStr);
    if (isValidRomAddr(addr)) {
      patches.push_back({addr & ~1u, static_cast<uint16_t>(val & 0xFFFFu)});
    } else if (isWritableRamOrIoPage(addr)) {
      CheatEngine::CompiledOp op;
      op.addr = addr;
      op.value = val;
      if (valStr.size() <= 2) {
        op.kind = CheatEngine::CompiledOp::Kind::Write8;
        op.width = 1;
      } else if (valStr.size() <= 4) {
        op.kind = CheatEngine::CompiledOp::Kind::Write16;
        op.width = 2;
      } else {
        op.kind = CheatEngine::CompiledOp::Kind::Write32;
        op.width = 4;
      }
      ops.push_back(std::move(op));
    } else {
      errOut = "Raw 目标地址不在合法的 GBA RAM/I/O/ROM 区间";
      return false;
    }
  }
  return true;
}

// 解析 CodeBreaker (8+4) 成对指令
bool compileCodeBreakerPairs(
    const std::vector<std::pair<uint32_t, uint16_t>> &pairs,
    std::vector<CheatEngine::CompiledOp> &ops,
    std::string &errOut) {
  struct PendingSkip {
    size_t condOpIdx;
    int remainLogicalOps;
  };
  std::vector<PendingSkip> pendingSkips;
  CbCryptState cbCrypt;

  auto advanceLogical = [&]() {
    for (auto it = pendingSkips.begin(); it != pendingSkips.end();) {
      it->remainLogicalOps -= 1;
      if (it->remainLogicalOps <= 0) {
        ops[it->condOpIdx].skipOps =
            static_cast<uint32_t>(ops.size() - it->condOpIdx - 1u);
        it = pendingSkips.erase(it);
      } else {
        ++it;
      }
    }
  };

  size_t idx = 0;
  while (idx < pairs.size()) {
    uint32_t op1 = pairs[idx].first;
    uint16_t op2 = pairs[idx].second;
    ++idx;

    if (cbCrypt.master != 0u) {
      cbCrypt.decrypt(op1, op2);
    }

    const uint32_t type = op1 >> 28;
    const uint32_t addr = op1 & 0x0FFFFFFFu;

    if (type == 0x9u) {
      cbReseedExact(cbCrypt, op1, op2);
      continue;
    }
    if (type == 0x0u || type == 0x1u) {
      // Enable Code (Game ID / Hook)，在模拟器内无需打 ROM Hook，直接放行
      continue;
    }

    if (type == 0x4u) {
      // Slide Code 需要紧随其后 1 条参数行: iiiicccc ssss
      if (idx >= pairs.size()) {
        errOut = "CodeBreaker Slide (4) 缺少第二行步进参数";
        return false;
      }
      uint32_t p1 = pairs[idx].first;
      uint16_t p2 = pairs[idx].second;
      ++idx;
      if (cbCrypt.master != 0u) {
        cbCrypt.decrypt(p1, p2);
      }
      CheatEngine::CompiledOp op;
      op.kind = CheatEngine::CompiledOp::Kind::Slide16;
      op.addr = addr;
      op.value = op2;
      op.valInc = static_cast<int32_t>(static_cast<int16_t>(p1 >> 16));
      op.repeat = std::min<uint32_t>(p1 & 0xFFFFu, 0x4000u);
      op.step = p2; // 字节步长
      op.width = 2;
      ops.push_back(std::move(op));
      advanceLogical();
      continue;
    }

    if (type == 0x5u) {
      // Super Code: op2 指定写入的 16-bit 半字数，后续每行提供 3 个大端半字
      const uint32_t hwCount = std::min<uint32_t>(op2, 0x4000u);
      CheatEngine::CompiledOp op;
      op.kind = CheatEngine::CompiledOp::Kind::SuperWrite16;
      op.addr = addr;
      op.width = 1;
      op.blockBytes.reserve(hwCount * 2u);
      uint32_t rem = hwCount;
      while (rem > 0u) {
        if (idx >= pairs.size()) {
          errOut = "CodeBreaker Super (5) 参数行数不足";
          return false;
        }
        uint32_t p1 = pairs[idx].first;
        uint16_t p2 = pairs[idx].second;
        ++idx;
        if (cbCrypt.master != 0u) {
          cbCrypt.decrypt(p1, p2);
        }
        auto pushHw = [&](uint16_t hw) {
          if (rem == 0u)
            return;
          op.blockBytes.push_back(static_cast<uint8_t>((hw >> 8) & 0xFFu));
          op.blockBytes.push_back(static_cast<uint8_t>(hw & 0xFFu));
          --rem;
        };
        pushHw(static_cast<uint16_t>((p1 >> 16) & 0xFFFFu));
        pushHw(static_cast<uint16_t>(p1 & 0xFFFFu));
        pushHw(p2);
      }
      ops.push_back(std::move(op));
      advanceLogical();
      continue;
    }

    CheatEngine::CompiledOp op;
    bool isCond = false;
    switch (type) {
    case 0x2u:
      op.kind = CheatEngine::CompiledOp::Kind::Or16;
      op.addr = addr;
      op.value = op2;
      op.width = 2;
      break;
    case 0x3u:
      op.kind = CheatEngine::CompiledOp::Kind::Write8;
      op.addr = addr;
      op.value = op2 & 0xFFu;
      op.width = 1;
      break;
    case 0x6u:
      op.kind = CheatEngine::CompiledOp::Kind::And16;
      op.addr = addr;
      op.value = op2;
      op.width = 2;
      break;
    case 0x8u:
      op.kind = CheatEngine::CompiledOp::Kind::Write16;
      op.addr = addr;
      op.value = op2;
      op.width = 2;
      break;
    case 0xEu:
      op.kind = CheatEngine::CompiledOp::Kind::Add16;
      op.addr = addr;
      op.value = op2;
      op.width = 2;
      break;
    case 0x7u:
      isCond = true;
      op.kind = CheatEngine::CompiledOp::Kind::CondIf;
      op.cond = CheatEngine::CompiledOp::CondOp::Eq;
      op.addr = addr;
      op.value = op2;
      op.width = 2;
      break;
    case 0xAu:
      isCond = true;
      op.kind = CheatEngine::CompiledOp::Kind::CondIf;
      op.cond = CheatEngine::CompiledOp::CondOp::Ne;
      op.addr = addr;
      op.value = op2;
      op.width = 2;
      break;
    case 0xBu:
      isCond = true;
      op.kind = CheatEngine::CompiledOp::Kind::CondIf;
      op.cond = CheatEngine::CompiledOp::CondOp::SignedGt;
      op.addr = addr;
      op.value = op2;
      op.width = 2;
      break;
    case 0xCu:
      isCond = true;
      op.kind = CheatEngine::CompiledOp::Kind::CondIf;
      op.cond = CheatEngine::CompiledOp::CondOp::SignedLt;
      op.addr = addr;
      op.value = op2;
      op.width = 2;
      break;
    case 0xDu:
      isCond = true;
      op.kind = CheatEngine::CompiledOp::Kind::CondIf;
      if (addr == 0x20u) {
        op.cond = CheatEngine::CompiledOp::CondOp::KeyMask;
        op.addr = 0x04000130u;
        op.value = op2;
        op.width = 2;
      } else {
        op.cond = CheatEngine::CompiledOp::CondOp::AlwaysFalse;
      }
      break;
    case 0xFu:
      isCond = true;
      op.kind = CheatEngine::CompiledOp::Kind::CondIf;
      op.cond = CheatEngine::CompiledOp::CondOp::BitAnd;
      op.addr = addr;
      op.value = op2;
      op.width = 2;
      break;
    default:
      errOut = "未知 CodeBreaker 操作码";
      return false;
    }

    const size_t pushedIdx = ops.size();
    ops.push_back(std::move(op));
    advanceLogical();
    if (isCond) {
      pendingSkips.push_back({pushedIdx, 1});
    }
  }

  for (const auto &ps : pendingSkips) {
    ops[ps.condOpIdx].skipOps =
        static_cast<uint32_t>(ops.size() - ps.condOpIdx - 1u);
  }
  return true;
}

// 解析 PARv3 (明文或 TEA 密文) 8+8 成对指令
bool compilePar3Pairs(const std::vector<Pair64> &rawPairs, bool decryptTea,
                      std::vector<CheatEngine::CompiledOp> &ops,
                      std::vector<CheatEngine::RomPatch> &patches,
                      std::string &errOut) {
  uint32_t seeds[4] = {kPar3InitSeeds[0], kPar3InitSeeds[1], kPar3InitSeeds[2],
                       kPar3InitSeeds[3]};

  struct PendingSkip {
    size_t condOpIdx;
    int remainLogicalOps;
  };
  std::vector<PendingSkip> pendingSkips;
  std::vector<size_t> openBlocks;
  std::vector<size_t> openElseJumps;

  auto advanceLogical = [&]() {
    for (auto it = pendingSkips.begin(); it != pendingSkips.end();) {
      it->remainLogicalOps -= 1;
      if (it->remainLogicalOps <= 0) {
        ops[it->condOpIdx].skipOps =
            static_cast<uint32_t>(ops.size() - it->condOpIdx - 1u);
        it = pendingSkips.erase(it);
      } else {
        ++it;
      }
    }
  };

  auto nextDecrypted = [&](size_t &idx, uint32_t &o1, uint32_t &o2) -> bool {
    if (idx >= rawPairs.size())
      return false;
    o1 = rawPairs[idx].op1;
    o2 = rawPairs[idx].op2;
    ++idx;
    if (decryptTea) {
      teaDecrypt(o1, o2, seeds);
    }
    return true;
  };

  size_t idx = 0;
  while (idx < rawPairs.size()) {
    uint32_t op1 = 0, op2 = 0;
    nextDecrypted(idx, op1, op2);

    if (op2 == 0x001DC0DEu) {
      continue;
    }
    if (op1 == 0xDEADFACEu) {
      reseedDeadface(seeds, static_cast<uint16_t>(op2 & 0xFFFFu), kPar3T1,
                     kPar3T2);
      continue;
    }
    if ((op1 >> 24) == 0xC4u) {
      // Enable Hook Code
      continue;
    }

    if (op1 == 0u) {
      if (op2 == 0u) {
        continue;
      }
      const uint32_t sub = op2 & 0xFF000000u;
      if (sub == 0x18000000u || sub == 0x1A000000u || sub == 0x1C000000u ||
          sub == 0x1E000000u) {
        uint32_t p1 = 0, p2 = 0;
        if (!nextDecrypted(idx, p1, p2)) {
          errOut = "PARv3 ROM Patch 缺少第二行补丁数值";
          return false;
        }
        const uint32_t romAddr = 0x08000000u | ((op2 & 0x00FFFFFFu) << 1);
        patches.push_back({romAddr, static_cast<uint16_t>(p1 & 0xFFFFu)});
        continue;
      }
      if (sub == 0x10000000u || sub == 0x12000000u || sub == 0x14000000u) {
        uint32_t p1 = 0, p2 = 0;
        if (!nextDecrypted(idx, p1, p2)) {
          errOut = "PARv3 按键写入缺少第二行数值";
          return false;
        }
        const uint8_t width =
            (sub == 0x10000000u) ? 1 : ((sub == 0x12000000u) ? 2 : 4);
        CheatEngine::CompiledOp cond;
        cond.kind = CheatEngine::CompiledOp::Kind::CondIf;
        cond.cond = CheatEngine::CompiledOp::CondOp::ArButton;
        cond.skipOps = 1;
        ops.push_back(cond);

        CheatEngine::CompiledOp wr;
        wr.addr = decodePar3Addr(op2);
        wr.width = width;
        if (width == 1) {
          wr.kind = CheatEngine::CompiledOp::Kind::Write8;
          wr.value = p1 & 0xFFu;
        } else if (width == 2) {
          wr.kind = CheatEngine::CompiledOp::Kind::Write16;
          wr.value = p1 & 0xFFFFu;
        } else {
          wr.kind = CheatEngine::CompiledOp::Kind::Write32;
          wr.value = p1;
        }
        ops.push_back(std::move(wr));
        advanceLogical();
        continue;
      }
      if (sub == 0x80000000u || sub == 0x82000000u || sub == 0x84000000u) {
        uint32_t p1 = 0, p2 = 0;
        if (!nextDecrypted(idx, p1, p2)) {
          errOut = "PARv3 Slide 增量写入缺少第二行参数";
          return false;
        }
        const uint8_t width =
            (sub == 0x80000000u) ? 1 : ((sub == 0x82000000u) ? 2 : 4);
        CheatEngine::CompiledOp op;
        op.kind = CheatEngine::CompiledOp::Kind::ArSlide;
        op.addr = decodePar3Addr(op2);
        op.width = width;
        op.value =
            (width == 1) ? (p1 & 0xFFu) : ((width == 2) ? (p1 & 0xFFFFu) : p1);
        op.valInc = static_cast<int32_t>((p2 >> 24) & 0xFFu);
        op.repeat = std::min<uint32_t>((p2 >> 16) & 0xFFu, 0x4000u);
        op.step = (p2 & 0xFFFFu) * width;
        ops.push_back(std::move(op));
        advanceLogical();
        continue;
      }
      if (sub == 0x60000000u) {
        // ELSE
        if (!openBlocks.empty()) {
          const size_t condIdx = openBlocks.back();
          CheatEngine::CompiledOp jmp;
          jmp.kind = CheatEngine::CompiledOp::Kind::Jump;
          jmp.skipOps = 0;
          const size_t jmpIdx = ops.size();
          ops.push_back(jmp);
          ops[condIdx].skipOps = static_cast<uint32_t>(jmpIdx - condIdx);
          openElseJumps.push_back(jmpIdx);
        }
        continue;
      }
      if (sub == 0x40000000u) {
        // ENDIF
        if (!openElseJumps.empty()) {
          const size_t jmpIdx = openElseJumps.back();
          openElseJumps.pop_back();
          ops[jmpIdx].skipOps = static_cast<uint32_t>(ops.size() - jmpIdx - 1u);
          if (!openBlocks.empty())
            openBlocks.pop_back();
        } else if (!openBlocks.empty()) {
          const size_t condIdx = openBlocks.back();
          openBlocks.pop_back();
          ops[condIdx].skipOps =
              static_cast<uint32_t>(ops.size() - condIdx - 1u);
        }
        continue;
      }
      if (sub == 0x08000000u) {
        // Slowdown 无操作
        continue;
      }
      continue;
    }

    const uint32_t condBits = op1 & 0x38000000u;
    if (condBits != 0u) {
      // PARv3 条件代码 iiaaaaaa yyyyyyyy
      const uint32_t widthBits = (op1 >> 25) & 3u;
      const uint32_t action = op1 & 0xC0000000u;
      const uint8_t width = (widthBits == 0u) ? 1 : ((widthBits == 1u) ? 2 : 4);
      CheatEngine::CompiledOp cond;
      cond.kind = CheatEngine::CompiledOp::Kind::CondIf;
      cond.addr = decodePar3Addr(op1);
      cond.width = width;
      if (widthBits == 3u) {
        cond.cond = CheatEngine::CompiledOp::CondOp::AlwaysFalse;
      } else {
        cond.value = (width == 1) ? (op2 & 0xFFu)
                                  : ((width == 2) ? (op2 & 0xFFFFu) : op2);
        switch (condBits) {
        case 0x08000000u:
          cond.cond = CheatEngine::CompiledOp::CondOp::Eq;
          break;
        case 0x10000000u:
          cond.cond = CheatEngine::CompiledOp::CondOp::Ne;
          break;
        case 0x18000000u:
          cond.cond = CheatEngine::CompiledOp::CondOp::SignedLt;
          break;
        case 0x20000000u:
          cond.cond = CheatEngine::CompiledOp::CondOp::SignedGt;
          break;
        case 0x28000000u:
          cond.cond = CheatEngine::CompiledOp::CondOp::UnsignedLt;
          break;
        case 0x30000000u:
          cond.cond = CheatEngine::CompiledOp::CondOp::UnsignedGt;
          break;
        case 0x38000000u:
          cond.cond = CheatEngine::CompiledOp::CondOp::BitAnd;
          break;
        }
      }

      const size_t condIdx = ops.size();
      ops.push_back(std::move(cond));
      advanceLogical();

      if (action == 0x00000000u) {
        pendingSkips.push_back({condIdx, 1});
      } else if (action == 0x40000000u) {
        pendingSkips.push_back({condIdx, 2});
      } else if (action == 0x80000000u) {
        openBlocks.push_back(condIdx);
      } else {
        // action == 0xC0000000u: 条件真跳过 Halt，条件假落入 HaltRest 停止本条剩余指令
        ops[condIdx].skipOps = 1u;
        CheatEngine::CompiledOp haltOp;
        haltOp.kind = CheatEngine::CompiledOp::Kind::HaltRest;
        ops.push_back(haltOp);
      }
      continue;
    }

    // 非条件写操作：0x00000000 直接写/填充, 0x40000000 间接写, 0x80000000 加法, 0xC6/C7 IO 写
    const uint32_t baseType = op1 & 0xC0000000u;
    const uint32_t widthBits = (op1 >> 25) & 3u;
    const uint8_t width = (widthBits == 0u) ? 1 : ((widthBits == 1u) ? 2 : 4);
    CheatEngine::CompiledOp op;
    op.addr = decodePar3Addr(op1);
    op.width = width;

    if (baseType == 0x00000000u) {
      if (width == 1) {
        uint32_t cnt = (op2 >> 8) + 1u;
        if (cnt <= 1u) {
          op.kind = CheatEngine::CompiledOp::Kind::Write8;
          op.value = op2 & 0xFFu;
        } else {
          op.kind = CheatEngine::CompiledOp::Kind::RangeWrite8;
          op.value = op2 & 0xFFu;
          op.repeat = std::min<uint32_t>(cnt, 0x4000u);
          op.step = 1u;
        }
      } else if (width == 2) {
        uint32_t cnt = (op2 >> 16) + 1u;
        if (cnt <= 1u) {
          op.kind = CheatEngine::CompiledOp::Kind::Write16;
          op.value = op2 & 0xFFFFu;
        } else {
          op.kind = CheatEngine::CompiledOp::Kind::RangeWrite16;
          op.value = op2 & 0xFFFFu;
          op.repeat = std::min<uint32_t>(cnt, 0x4000u);
          op.step = 2u;
        }
      } else {
        op.kind = CheatEngine::CompiledOp::Kind::Write32;
        op.value = op2;
      }
    } else if (baseType == 0x40000000u) {
      if (width == 1) {
        op.kind = CheatEngine::CompiledOp::Kind::IndirectWrite8;
        op.value = op2 & 0xFFu;
        op.valInc = static_cast<int32_t>((op2 >> 8) * 1u);
      } else if (width == 2) {
        op.kind = CheatEngine::CompiledOp::Kind::IndirectWrite16;
        op.value = op2 & 0xFFFFu;
        op.valInc = static_cast<int32_t>((op2 >> 16) * 2u);
      } else {
        op.kind = CheatEngine::CompiledOp::Kind::IndirectWrite32;
        op.value = op2;
        op.valInc = 0;
      }
    } else if (baseType == 0x80000000u) {
      if (width == 1) {
        op.kind = CheatEngine::CompiledOp::Kind::Add8;
        op.value = op2 & 0xFFu;
      } else if (width == 2) {
        op.kind = CheatEngine::CompiledOp::Kind::Add16;
        op.value = op2 & 0xFFFFu;
      } else {
        op.kind = CheatEngine::CompiledOp::Kind::Add32;
        op.value = op2;
      }
    } else {
      if ((op1 >> 24) == 0xC6u) {
        op.kind = CheatEngine::CompiledOp::Kind::IoWrite16;
        op.addr = 0x04000000u | (op1 & 0xFFFFFFu);
        op.value = op2 & 0xFFFFu;
        op.width = 2;
      } else if ((op1 >> 24) == 0xC7u) {
        op.kind = CheatEngine::CompiledOp::Kind::IoWrite32;
        op.addr = 0x04000000u | (op1 & 0xFFFFFFu);
        op.value = op2;
        op.width = 4;
      } else {
        errOut = "不受支持的 PARv3 保留操作码";
        return false;
      }
    }

    ops.push_back(std::move(op));
    advanceLogical();
  }

  for (const auto &ps : pendingSkips) {
    ops[ps.condOpIdx].skipOps =
        static_cast<uint32_t>(ops.size() - ps.condOpIdx - 1u);
  }
  for (size_t condIdx : openBlocks) {
    ops[condIdx].skipOps = static_cast<uint32_t>(ops.size() - condIdx - 1u);
  }
  for (size_t jmpIdx : openElseJumps) {
    ops[jmpIdx].skipOps = static_cast<uint32_t>(ops.size() - jmpIdx - 1u);
  }
  return true;
}

// 解析 GameShark v1/v2 (TEA 密文或 Raw)
bool compileGameSharkV1Pairs(const std::vector<Pair64> &rawPairs,
                             bool decryptTea,
                             std::vector<CheatEngine::CompiledOp> &ops,
                             std::vector<CheatEngine::RomPatch> &patches,
                             std::string &errOut) {
  uint32_t seeds[4] = {kGsa1InitSeeds[0], kGsa1InitSeeds[1], kGsa1InitSeeds[2],
                       kGsa1InitSeeds[3]};

  struct PendingSkip {
    size_t condOpIdx;
    int remainLogicalOps;
  };
  std::vector<PendingSkip> pendingSkips;

  auto advanceLogical = [&]() {
    for (auto it = pendingSkips.begin(); it != pendingSkips.end();) {
      it->remainLogicalOps -= 1;
      if (it->remainLogicalOps <= 0) {
        ops[it->condOpIdx].skipOps =
            static_cast<uint32_t>(ops.size() - it->condOpIdx - 1u);
        it = pendingSkips.erase(it);
      } else {
        ++it;
      }
    }
  };

  size_t idx = 0;
  while (idx < rawPairs.size()) {
    uint32_t op1 = rawPairs[idx].op1;
    uint32_t op2 = rawPairs[idx].op2;
    ++idx;
    if (decryptTea) {
      teaDecrypt(op1, op2, seeds);
    }

    if (op2 == 0x001DC0DEu) {
      continue;
    }
    if (op1 == 0xDEADFACEu) {
      reseedDeadface(seeds, static_cast<uint16_t>(op2 & 0xFFFFu), kGsa1T1,
                     kGsa1T2);
      continue;
    }

    const uint32_t type = op1 >> 28;
    const uint32_t addr = op1 & 0x0FFFFFFFu;

    if (type == 0xFu) {
      // Enable Hook Code
      continue;
    }
    if (type == 0x6u) {
      const uint32_t romAddr = 0x08000000u | ((op1 & 0x00FFFFFFu) << 1);
      patches.push_back({romAddr, static_cast<uint16_t>(op2 & 0xFFFFu)});
      continue;
    }

    if (type == 0x3u) {
      // 3000cccc xxxxxxxx 写多地址列表：op2 为写入值，后续每行含最多 2 个目标地址
      uint32_t rem = std::min<uint32_t>(op1 & 0xFFFFu, 0x4000u);
      auto pushWrite32 = [&](uint32_t a) {
        CheatEngine::CompiledOp op;
        op.kind = CheatEngine::CompiledOp::Kind::Write32;
        op.addr = a;
        op.value = op2;
        op.width = 4;
        ops.push_back(std::move(op));
        advanceLogical();
      };
      while (rem > 0u) {
        if (idx >= rawPairs.size()) {
          errOut = "GameShark 列表写 (3) 参数行不足";
          return false;
        }
        uint32_t a1 = rawPairs[idx].op1;
        uint32_t a2 = rawPairs[idx].op2;
        ++idx;
        if (decryptTea) {
          teaDecrypt(a1, a2, seeds);
        }
        if (rem > 0u && a1 != 0u) {
          pushWrite32(a1);
          --rem;
        }
        if (rem > 0u && a2 != 0u) {
          pushWrite32(a2);
          --rem;
        }
        if (a1 == 0u || a2 == 0u)
          break;
      }
      continue;
    }

    CheatEngine::CompiledOp op;
    switch (type) {
    case 0x0u:
      op.kind = CheatEngine::CompiledOp::Kind::Write8;
      op.addr = addr;
      op.value = op2 & 0xFFu;
      op.width = 1;
      ops.push_back(std::move(op));
      advanceLogical();
      break;
    case 0x1u:
      op.kind = CheatEngine::CompiledOp::Kind::Write16;
      op.addr = addr;
      op.value = op2 & 0xFFFFu;
      op.width = 2;
      ops.push_back(std::move(op));
      advanceLogical();
      break;
    case 0x2u:
      op.kind = CheatEngine::CompiledOp::Kind::Write32;
      op.addr = addr;
      op.value = op2;
      op.width = 4;
      ops.push_back(std::move(op));
      advanceLogical();
      break;
    case 0x8u: {
      const uint32_t sub = (op1 >> 20) & 0xFu;
      if (sub == 1u || sub == 2u) {
        CheatEngine::CompiledOp cond;
        cond.kind = CheatEngine::CompiledOp::Kind::CondIf;
        cond.cond = CheatEngine::CompiledOp::CondOp::ArButton;
        cond.skipOps = 1;
        ops.push_back(cond);

        op.kind = (sub == 1u) ? CheatEngine::CompiledOp::Kind::Write8
                              : CheatEngine::CompiledOp::Kind::Write16;
        op.addr = op1 & 0x0F0FFFFFu;
        op.value = (sub == 1u) ? (op2 & 0xFFu) : (op2 & 0xFFFFu);
        op.width = static_cast<uint8_t>(sub);
        ops.push_back(std::move(op));
        advanceLogical();
      } else {
        continue;
      }
      break;
    }
    case 0xDu: {
      op.kind = CheatEngine::CompiledOp::Kind::CondIf;
      op.addr = addr;
      op.value = op2 & 0xFFFFu;
      op.width = 2;
      switch (op2 >> 20) {
      case 0u:
        op.cond = CheatEngine::CompiledOp::CondOp::Eq;
        break;
      case 1u:
        op.cond = CheatEngine::CompiledOp::CondOp::Ne;
        break;
      case 2u:
        op.cond = CheatEngine::CompiledOp::CondOp::SignedLt;
        break;
      case 3u:
        op.cond = CheatEngine::CompiledOp::CondOp::SignedGt;
        break;
      default:
        op.cond = CheatEngine::CompiledOp::CondOp::AlwaysFalse;
        break;
      }
      const size_t cIdx = ops.size();
      ops.push_back(std::move(op));
      advanceLogical();
      pendingSkips.push_back({cIdx, 1});
      break;
    }
    case 0xEu: {
      op.kind = CheatEngine::CompiledOp::Kind::CondIf;
      op.cond = CheatEngine::CompiledOp::CondOp::Eq;
      op.addr = op2 & 0x0FFFFFFFu;
      op.value = op1 & 0xFFFFu;
      op.width = 2;
      const int repeat = static_cast<int>((op1 >> 16) & 0xFFu);
      const size_t cIdx = ops.size();
      ops.push_back(std::move(op));
      advanceLogical();
      if (repeat > 0) {
        pendingSkips.push_back({cIdx, repeat});
      }
      break;
    }
    default:
      errOut = "未知 GameShark v1 操作码";
      return false;
    }
  }

  for (const auto &ps : pendingSkips) {
    ops[ps.condOpIdx].skipOps =
        static_cast<uint32_t>(ops.size() - ps.condOpIdx - 1u);
  }
  return true;
}

// 评估单条编译后条件指令
bool evaluateCond(Bus &bus, const CheatEngine::CompiledOp &op) {
  if (op.cond == CheatEngine::CompiledOp::CondOp::AlwaysFalse) {
    return false;
  }
  if (op.cond == CheatEngine::CompiledOp::CondOp::KeyMask) {
    if (op.value == 0u)
      return false;
    const uint16_t keys = bus.readIO16Direct(0x130u);
    return (keys & static_cast<uint16_t>(op.value)) == 0u;
  }
  if (op.cond == CheatEngine::CompiledOp::CondOp::ArButton) {
    // 使用 L + R (0x0300) 作为模拟器内的物理激活按钮映射
    const uint16_t keys = bus.readIO16Direct(0x130u);
    return (keys & 0x0300u) == 0u;
  }

  uint32_t mem = 0u;
  if (op.width == 1) {
    mem = readSafe8(bus, op.addr);
  } else if (op.width == 2) {
    mem = readSafe16(bus, op.addr);
  } else {
    mem = readSafe32(bus, op.addr);
  }

  switch (op.cond) {
  case CheatEngine::CompiledOp::CondOp::Eq:
    return mem == op.value;
  case CheatEngine::CompiledOp::CondOp::Ne:
    return mem != op.value;
  case CheatEngine::CompiledOp::CondOp::UnsignedLt:
    return mem < op.value;
  case CheatEngine::CompiledOp::CondOp::UnsignedGt:
    return mem > op.value;
  case CheatEngine::CompiledOp::CondOp::BitAnd:
    return (mem & op.value) != 0u;
  case CheatEngine::CompiledOp::CondOp::SignedLt:
    if (op.width == 1) {
      return static_cast<int8_t>(mem) < static_cast<int8_t>(op.value);
    } else if (op.width == 2) {
      return static_cast<int16_t>(mem) < static_cast<int16_t>(op.value);
    }
    return static_cast<int32_t>(mem) < static_cast<int32_t>(op.value);
  case CheatEngine::CompiledOp::CondOp::SignedGt:
    if (op.width == 1) {
      return static_cast<int8_t>(mem) > static_cast<int8_t>(op.value);
    } else if (op.width == 2) {
      return static_cast<int16_t>(mem) > static_cast<int16_t>(op.value);
    }
    return static_cast<int32_t>(mem) > static_cast<int32_t>(op.value);
  default:
    return false;
  }
}

void executeCompiledOps(Bus &bus,
                        const std::vector<CheatEngine::CompiledOp> &ops) {
  size_t i = 0;
  while (i < ops.size()) {
    const auto &op = ops[i];
    switch (op.kind) {
    case CheatEngine::CompiledOp::Kind::Write8:
      writeRam8(bus, op.addr, static_cast<uint8_t>(op.value));
      break;
    case CheatEngine::CompiledOp::Kind::Write16:
      writeRam16(bus, op.addr, static_cast<uint16_t>(op.value));
      break;
    case CheatEngine::CompiledOp::Kind::Write32:
      writeRam32(bus, op.addr, op.value);
      break;
    case CheatEngine::CompiledOp::Kind::Or16: {
      const uint16_t cur = readSafe16(bus, op.addr);
      writeRam16(bus, op.addr, cur | static_cast<uint16_t>(op.value));
      break;
    }
    case CheatEngine::CompiledOp::Kind::And16: {
      const uint16_t cur = readSafe16(bus, op.addr);
      writeRam16(bus, op.addr, cur & static_cast<uint16_t>(op.value));
      break;
    }
    case CheatEngine::CompiledOp::Kind::Add8: {
      const uint8_t cur = readSafe8(bus, op.addr);
      writeRam8(bus, op.addr,
                static_cast<uint8_t>(cur + static_cast<uint8_t>(op.value)));
      break;
    }
    case CheatEngine::CompiledOp::Kind::Add16: {
      const uint16_t cur = readSafe16(bus, op.addr);
      writeRam16(bus, op.addr,
                 static_cast<uint16_t>(cur + static_cast<uint16_t>(op.value)));
      break;
    }
    case CheatEngine::CompiledOp::Kind::Add32: {
      const uint32_t cur = readSafe32(bus, op.addr);
      writeRam32(bus, op.addr, cur + op.value);
      break;
    }
    case CheatEngine::CompiledOp::Kind::RangeWrite8:
      for (uint32_t k = 0; k < op.repeat; ++k) {
        writeRam8(bus, op.addr + k * op.step, static_cast<uint8_t>(op.value));
      }
      break;
    case CheatEngine::CompiledOp::Kind::RangeWrite16:
      for (uint32_t k = 0; k < op.repeat; ++k) {
        writeRam16(bus, op.addr + k * op.step,
                   static_cast<uint16_t>(op.value));
      }
      break;
    case CheatEngine::CompiledOp::Kind::IndirectWrite8: {
      const uint32_t base = readSafe32(bus, op.addr);
      if (base != 0u) {
        writeRam8(bus, base + static_cast<uint32_t>(op.valInc),
                  static_cast<uint8_t>(op.value));
      }
      break;
    }
    case CheatEngine::CompiledOp::Kind::IndirectWrite16: {
      const uint32_t base = readSafe32(bus, op.addr);
      if (base != 0u) {
        writeRam16(bus, base + static_cast<uint32_t>(op.valInc),
                   static_cast<uint16_t>(op.value));
      }
      break;
    }
    case CheatEngine::CompiledOp::Kind::IndirectWrite32: {
      const uint32_t base = readSafe32(bus, op.addr);
      if (base != 0u) {
        writeRam32(bus, base, op.value);
      }
      break;
    }
    case CheatEngine::CompiledOp::Kind::Slide16:
      for (uint32_t k = 0; k < op.repeat; ++k) {
        const uint32_t target = op.addr + k * op.step;
        const uint16_t val =
            static_cast<uint16_t>(op.value + static_cast<uint32_t>(op.valInc) * k);
        writeRam16(bus, target, val);
      }
      break;
    case CheatEngine::CompiledOp::Kind::SuperWrite16:
      for (size_t b = 0; b < op.blockBytes.size(); ++b) {
        writeRam8(bus, op.addr + static_cast<uint32_t>(b), op.blockBytes[b]);
      }
      break;
    case CheatEngine::CompiledOp::Kind::ArSlide:
      for (uint32_t k = 0; k < op.repeat; ++k) {
        const uint32_t target = op.addr + k * op.step;
        const uint32_t val = op.value + static_cast<uint32_t>(op.valInc) * k;
        if (op.width == 1)
          writeRam8(bus, target, static_cast<uint8_t>(val));
        else if (op.width == 2)
          writeRam16(bus, target, static_cast<uint16_t>(val));
        else
          writeRam32(bus, target, val);
      }
      break;
    case CheatEngine::CompiledOp::Kind::IoWrite16:
      writeRam16(bus, op.addr, static_cast<uint16_t>(op.value));
      break;
    case CheatEngine::CompiledOp::Kind::IoWrite32:
      writeRam32(bus, op.addr, op.value);
      break;
    case CheatEngine::CompiledOp::Kind::CondIf:
      if (!evaluateCond(bus, op)) {
        i += static_cast<size_t>(op.skipOps);
      }
      break;
    case CheatEngine::CompiledOp::Kind::Jump:
      i += static_cast<size_t>(op.skipOps);
      break;
    case CheatEngine::CompiledOp::Kind::HaltRest:
      return;
    }
    ++i;
  }
}

std::string unescapeChtValue(const std::string &raw) {
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '\\' && i + 1 < raw.size()) {
      char nxt = raw[i + 1];
      if (nxt == '"' || nxt == '\\') {
        out.push_back(nxt);
        ++i;
        continue;
      }
    }
    out.push_back(raw[i]);
  }
  return out;
}

std::string escapeChtValue(const std::string &val) {
  std::string out;
  out.reserve(val.size());
  for (char c : val) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n' || c == '\r') {
      out.push_back('+');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::vector<std::string> extractParenTags(const std::string &name) {
  std::vector<std::string> tags;
  size_t pos = 0;
  while (pos < name.size()) {
    size_t l = name.find_first_of("([", pos);
    if (l == std::string::npos)
      break;
    char close = (name[l] == '(') ? ')' : ']';
    size_t r = name.find(close, l + 1);
    if (r == std::string::npos)
      break;
    std::string inner = toLowerAscii(name.substr(l + 1, r - l - 1));
    std::string cur;
    for (char c : inner) {
      if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
        cur.push_back(c);
      } else if (!cur.empty()) {
        tags.push_back(cur);
        cur.clear();
      }
    }
    if (!cur.empty())
      tags.push_back(cur);
    pos = r + 1;
  }
  return tags;
}

std::vector<std::string> splitWords(const std::string &s) {
  std::vector<std::string> words;
  std::istringstream iss(s);
  std::string w;
  while (iss >> w) {
    words.push_back(w);
  }
  return words;
}

} // namespace

// --- CheatEngine 公开实现 ---

void CheatEngine::setEnabled(bool enabled) {
  enabled_ = enabled;
  rebuildActiveCache();
}

void CheatEngine::setEntries(const std::vector<CheatEntry> &entries) {
  entries_ = entries;
  compiledEntries_.clear();
  compiledEntries_.resize(entries_.size());
  for (size_t i = 0; i < entries_.size(); ++i) {
    CheatParseResult info;
    if (!compileCheatInternal(entries_[i].code, entries_[i].format,
                              compiledEntries_[i], info)) {
      compiledEntries_[i].ops.clear();
      compiledEntries_[i].romPatches.clear();
    } else if (entries_[i].format == CheatFormat::Auto) {
      entries_[i].format = info.detectedFormat;
    }
  }
  rebuildActiveCache();
}

size_t CheatEngine::enabledCount() const {
  size_t cnt = 0;
  for (const auto &e : entries_) {
    if (e.enabled)
      ++cnt;
  }
  return cnt;
}

void CheatEngine::rebuildActiveCache() {
  activeRamIndices_.clear();
  desiredRomPatches_.clear();
  if (!enabled_) {
    activeRamCheats_ = false;
    return;
  }
  for (size_t i = 0; i < entries_.size() && i < compiledEntries_.size(); ++i) {
    if (!entries_[i].enabled)
      continue;
    if (!compiledEntries_[i].ops.empty()) {
      activeRamIndices_.push_back(i);
    }
    for (const auto &rp : compiledEntries_[i].romPatches) {
      desiredRomPatches_.push_back(rp);
    }
  }
  activeRamCheats_ = !activeRamIndices_.empty();
}

void CheatEngine::applyFrame(Bus &bus) {
  if (!enabled_ || activeRamIndices_.empty())
    return;
  for (size_t idx : activeRamIndices_) {
    if (idx < compiledEntries_.size()) {
      executeCompiledOps(bus, compiledEntries_[idx].ops);
    }
  }
}

void CheatEngine::syncRomPatches(Bus &bus) {
  std::unordered_map<uint32_t, uint16_t> desiredMap;
  if (enabled_) {
    for (const auto &rp : desiredRomPatches_) {
      desiredMap[rp.addr & ~1u] = rp.value;
    }
  }

  // 1. 先恢复已失效/取消勾选的 ROM 补丁原值
  for (auto it = activeRomOriginals_.begin();
       it != activeRomOriginals_.end();) {
    if (desiredMap.find(it->first) == desiredMap.end()) {
      bus.restoreROM16(it->first, it->second);
      it = activeRomOriginals_.erase(it);
    } else {
      ++it;
    }
  }

  // 2. 应用新增或值已变更的 ROM 补丁
  for (const auto &kv : desiredMap) {
    auto it = activeRomOriginals_.find(kv.first);
    if (it == activeRomOriginals_.end()) {
      uint16_t orig = 0;
      if (bus.patchROM16(kv.first, kv.second, &orig)) {
        activeRomOriginals_.emplace(kv.first, orig);
      }
    } else {
      bus.patchROM16(kv.first, kv.second, nullptr);
    }
  }
}

void CheatEngine::clearRomPatches(Bus &bus) {
  for (const auto &kv : activeRomOriginals_) {
    bus.restoreROM16(kv.first, kv.second);
  }
  activeRomOriginals_.clear();
}

void CheatEngine::onRomUnloaded() { activeRomOriginals_.clear(); }

bool CheatEngine::compileCheatInternal(const std::string &code,
                                       CheatFormat hint, CompiledCheat &out,
                                       CheatParseResult &info) {
  out.ops.clear();
  out.romPatches.clear();
  info = CheatParseResult{};

  const std::string cleaned = stripComments(code);
  const std::vector<std::string> colonAware = splitTokens(cleaned, false);
  if (colonAware.empty()) {
    info.errorMessage = "金手指代码为空";
    return false;
  }

  // 1. Raw ADDR:VAL 路径
  bool hasColon = false;
  for (const auto &t : colonAware) {
    if (t.find(':') != std::string::npos) {
      hasColon = true;
      break;
    }
  }
  if (hint == CheatFormat::Raw ||
      (hint == CheatFormat::Auto && hasColon)) {
    if (compileRawFormat(colonAware, out.ops, out.romPatches,
                         info.errorMessage)) {
      info.ok = true;
      info.detectedFormat = CheatFormat::Raw;
      info.opCount = out.ops.size() + out.romPatches.size();
      out.detectedFormat = CheatFormat::Raw;
      return true;
    }
    return false;
  }

  // 2. 拆分为十六进制 Token，支持 12 位连写拆为 8+4、16 位连写拆为 8+8
  std::vector<std::string> rawTokens = splitTokens(cleaned, true);
  std::vector<std::string> tokens;
  tokens.reserve(rawTokens.size() * 2u);
  for (const auto &tok : rawTokens) {
    if (tok.find('?') != std::string::npos) {
      info.errorMessage = "代码包含未填写的问号占位符，请先替换为具体十六进制数字";
      return false;
    }
    if (!isAllHex(tok)) {
      info.errorMessage = "包含非十六进制字符: " + tok;
      return false;
    }
    if (tok.size() == 12) {
      tokens.push_back(tok.substr(0, 8));
      tokens.push_back(tok.substr(8, 4));
    } else if (tok.size() == 16) {
      tokens.push_back(tok.substr(0, 8));
      tokens.push_back(tok.substr(8, 8));
    } else {
      tokens.push_back(tok);
    }
  }

  if (tokens.empty() || (tokens.size() % 2u) != 0u) {
    info.errorMessage = "代码片段必须成对出现（如 XXXXXXXX YYYY 或 XXXXXXXX YYYYYYYY）";
    return false;
  }

  // 检查 token 长度构成
  bool allCbShape = true;
  bool all64Shape = true;
  for (size_t i = 0; i < tokens.size(); i += 2u) {
    const size_t l1 = tokens[i].size();
    const size_t l2 = tokens[i + 1u].size();
    if (!(l1 == 8u && l2 == 4u))
      allCbShape = false;
    if (!(l1 == 8u && l2 == 8u))
      all64Shape = false;
  }

  // 3. CodeBreaker (8+4) 编译路径
  if (hint == CheatFormat::CodeBreaker ||
      (hint == CheatFormat::Auto && allCbShape)) {
    if (!allCbShape) {
      info.errorMessage = "CodeBreaker 代码格式需为 8位地址 + 4位数值";
      return false;
    }
    std::vector<std::pair<uint32_t, uint16_t>> cbPairs;
    cbPairs.reserve(tokens.size() / 2u);
    for (size_t i = 0; i < tokens.size(); i += 2u) {
      cbPairs.emplace_back(parseHexU32(tokens[i]), parseHexU16(tokens[i + 1u]));
    }
    if (!compileCodeBreakerPairs(cbPairs, out.ops, info.errorMessage)) {
      return false;
    }
    info.ok = true;
    info.detectedFormat = CheatFormat::CodeBreaker;
    info.opCount = std::max<size_t>(1u, out.ops.size());
    out.detectedFormat = CheatFormat::CodeBreaker;
    return true;
  }

  // 4. 8+8 (Action Replay v3 / GameShark v1) 编译路径
  if (!all64Shape) {
    info.errorMessage = "未能识别的代码长度组合（支持 8+4 CodeBreaker 或 8+8 ARv3/GS）";
    return false;
  }

  std::vector<Pair64> pairs;
  pairs.reserve(tokens.size() / 2u);
  for (size_t i = 0; i < tokens.size(); i += 2u) {
    pairs.push_back({parseHexU32(tokens[i]), parseHexU32(tokens[i + 1u])});
  }

  // 判定指定或自动检测模式
  bool useGs1 = false;
  bool decryptTea = false;

  if (hint == CheatFormat::GameSharkV1) {
    useGs1 = true;
    int rawScore = 0, teaScore = 0;
    uint32_t s[4] = {kGsa1InitSeeds[0], kGsa1InitSeeds[1], kGsa1InitSeeds[2],
                     kGsa1InitSeeds[3]};
    for (const auto &p : pairs) {
      rawScore += scoreGs1Pair(p.op1, p.op2);
      uint32_t d1 = p.op1, d2 = p.op2;
      teaDecrypt(d1, d2, s);
      if (d1 == 0xDEADFACEu) {
        reseedDeadface(s, static_cast<uint16_t>(d2 & 0xFFFFu), kGsa1T1,
                       kGsa1T2);
        teaScore += 60;
      } else {
        teaScore += scoreGs1Pair(d1, d2);
      }
    }
    decryptTea = (teaScore > rawScore);
  } else if (hint == CheatFormat::ActionReplayV3) {
    useGs1 = false;
    int rawScore = 0, teaScore = 0;
    uint32_t s[4] = {kPar3InitSeeds[0], kPar3InitSeeds[1], kPar3InitSeeds[2],
                     kPar3InitSeeds[3]};
    for (const auto &p : pairs) {
      rawScore += scorePar3Pair(p.op1, p.op2);
      uint32_t d1 = p.op1, d2 = p.op2;
      teaDecrypt(d1, d2, s);
      if (d1 == 0xDEADFACEu) {
        reseedDeadface(s, static_cast<uint16_t>(d2 & 0xFFFFu), kPar3T1,
                       kPar3T2);
        teaScore += 60;
      } else {
        teaScore += scorePar3Pair(d1, d2);
      }
    }
    decryptTea = (teaScore > rawScore);
  } else {
    // Auto：评估 Raw PARv3、PARv3 TEA、GS1 TEA 与 Raw GS1 四种候选方案
    int scoreParRaw = 0;
    int scoreParTea = 0;
    int scoreGsTea = 0;
    int scoreGsRaw = 0;

    uint32_t sPar[4] = {kPar3InitSeeds[0], kPar3InitSeeds[1], kPar3InitSeeds[2],
                        kPar3InitSeeds[3]};
    uint32_t sGs[4] = {kGsa1InitSeeds[0], kGsa1InitSeeds[1], kGsa1InitSeeds[2],
                       kGsa1InitSeeds[3]};

    for (const auto &p : pairs) {
      scoreParRaw += scorePar3Pair(p.op1, p.op2);
      scoreGsRaw += scoreGs1Pair(p.op1, p.op2);

      uint32_t p1 = p.op1, p2 = p.op2;
      teaDecrypt(p1, p2, sPar);
      if (p1 == 0xDEADFACEu) {
        reseedDeadface(sPar, static_cast<uint16_t>(p2 & 0xFFFFu), kPar3T1,
                       kPar3T2);
        scoreParTea += 60;
      } else {
        scoreParTea += scorePar3Pair(p1, p2);
      }

      uint32_t g1 = p.op1, g2 = p.op2;
      teaDecrypt(g1, g2, sGs);
      if (g1 == 0xDEADFACEu) {
        reseedDeadface(sGs, static_cast<uint16_t>(g2 & 0xFFFFu), kGsa1T1,
                       kGsa1T2);
        scoreGsTea += 60;
      } else {
        scoreGsTea += scoreGs1Pair(g1, g2);
      }
    }

    int bestScore = scoreParRaw;
    useGs1 = false;
    decryptTea = false;
    if (scoreParTea > bestScore) {
      bestScore = scoreParTea;
      useGs1 = false;
      decryptTea = true;
    }
    if (scoreGsTea > bestScore) {
      bestScore = scoreGsTea;
      useGs1 = true;
      decryptTea = true;
    }
    if (scoreGsRaw > bestScore) {
      bestScore = scoreGsRaw;
      useGs1 = true;
      decryptTea = false;
    }
  }

  if (useGs1) {
    if (!compileGameSharkV1Pairs(pairs, decryptTea, out.ops, out.romPatches,
                                 info.errorMessage)) {
      return false;
    }
    info.detectedFormat = CheatFormat::GameSharkV1;
  } else {
    if (!compilePar3Pairs(pairs, decryptTea, out.ops, out.romPatches,
                          info.errorMessage)) {
      return false;
    }
    info.detectedFormat = CheatFormat::ActionReplayV3;
  }

  info.ok = true;
  info.opCount = std::max<size_t>(1u, out.ops.size() + out.romPatches.size());
  out.detectedFormat = info.detectedFormat;
  return true;
}

CheatParseResult CheatEngine::validateAndAnalyze(const std::string &code,
                                                 CheatFormat hint) {
  CompiledCheat dummy;
  CheatParseResult res;
  compileCheatInternal(code, hint, dummy, res);
  return res;
}

std::string CheatEngine::formatDisplayName(CheatFormat fmt) {
  switch (fmt) {
  case CheatFormat::CodeBreaker:
    return "CodeBreaker";
  case CheatFormat::ActionReplayV3:
    return "Action Replay v3";
  case CheatFormat::GameSharkV1:
    return "GameShark v1/v2";
  case CheatFormat::Raw:
    return "Raw";
  case CheatFormat::Auto:
  default:
    return "自动识别";
  }
}

std::vector<CheatEntry> CheatEngine::parseChtText(const std::string &text) {
  std::map<int, CheatEntry> byIdx;
  std::istringstream iss(text);
  std::string line;
  bool firstLine = true;

  while (std::getline(iss, line)) {
    if (firstLine) {
      firstLine = false;
      if (line.size() >= 3 &&
          static_cast<unsigned char>(line[0]) == 0xEFu &&
          static_cast<unsigned char>(line[1]) == 0xBBu &&
          static_cast<unsigned char>(line[2]) == 0xBFu) {
        line.erase(0, 3);
      }
    }
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    std::string trimmed = trimCopy(line);
    if (trimmed.empty() || trimmed[0] == '#')
      continue;

    if (trimmed.rfind("cheat", 0) != 0)
      continue;
    size_t pos = 5;
    if (pos >= trimmed.size() ||
        !std::isdigit(static_cast<unsigned char>(trimmed[pos]))) {
      continue;
    }
    int idx = 0;
    while (pos < trimmed.size() &&
           std::isdigit(static_cast<unsigned char>(trimmed[pos]))) {
      idx = idx * 10 + (trimmed[pos] - '0');
      ++pos;
    }
    if (pos >= trimmed.size() || trimmed[pos] != '_')
      continue;
    ++pos;

    size_t eqPos = trimmed.find('=', pos);
    if (eqPos == std::string::npos)
      continue;

    std::string field = trimCopy(trimmed.substr(pos, eqPos - pos));
    std::string val = trimCopy(trimmed.substr(eqPos + 1));
    if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
      val = unescapeChtValue(val.substr(1, val.size() - 2));
    }

    CheatEntry &entry = byIdx[idx];
    if (field == "desc") {
      entry.name = val;
    } else if (field == "code") {
      entry.code = val;
    } else if (field == "enable") {
      std::string lv = toLowerAscii(val);
      entry.enabled = (lv == "true" || lv == "1" || lv == "yes");
    } else if (field == "format") {
      std::string lv = toLowerAscii(val);
      if (lv == "codebreaker")
        entry.format = CheatFormat::CodeBreaker;
      else if (lv == "arv3" || lv == "parv3")
        entry.format = CheatFormat::ActionReplayV3;
      else if (lv == "gameshark" || lv == "gs1")
        entry.format = CheatFormat::GameSharkV1;
      else if (lv == "raw")
        entry.format = CheatFormat::Raw;
    }
  }

  std::vector<CheatEntry> out;
  out.reserve(byIdx.size());
  for (auto &kv : byIdx) {
    CheatEntry &e = kv.second;
    if (e.name.empty() && e.code.empty())
      continue;
    if (e.name.empty()) {
      e.name = "未命名金手指 #" + std::to_string(kv.first);
    }
    if (e.format == CheatFormat::Auto && !e.code.empty()) {
      CheatParseResult res = validateAndAnalyze(e.code, CheatFormat::Auto);
      if (res.ok) {
        e.format = res.detectedFormat;
      }
    }
    out.push_back(std::move(e));
  }
  return out;
}

std::string CheatEngine::serializeChtText(
    const std::vector<CheatEntry> &entries) {
  std::ostringstream oss;
  oss << "cheats = " << entries.size() << "\n\n";
  for (size_t i = 0; i < entries.size(); ++i) {
    const auto &e = entries[i];
    oss << "cheat" << i << "_desc = \"" << escapeChtValue(e.name) << "\"\n";
    oss << "cheat" << i << "_code = \"" << escapeChtValue(e.code) << "\"\n";
    oss << "cheat" << i << "_enable = " << (e.enabled ? "true" : "false")
        << "\n";
    if (e.format != CheatFormat::Auto) {
      const char *fmtTag = "auto";
      switch (e.format) {
      case CheatFormat::CodeBreaker:
        fmtTag = "codebreaker";
        break;
      case CheatFormat::ActionReplayV3:
        fmtTag = "parv3";
        break;
      case CheatFormat::GameSharkV1:
        fmtTag = "gameshark";
        break;
      case CheatFormat::Raw:
        fmtTag = "raw";
        break;
      default:
        break;
      }
      oss << "cheat" << i << "_format = \"" << fmtTag << "\"\n";
    }
    oss << "\n";
  }
  return oss.str();
}

std::string CheatEngine::normalizeGameName(const std::string &name) {
  std::string base = name;
  // 去掉目录路径
  size_t slash = base.find_last_of("/\\");
  if (slash != std::string::npos) {
    base = base.substr(slash + 1);
  }
  // 去掉扩展名
  size_t dot = base.find_last_of('.');
  if (dot != std::string::npos) {
    base = base.substr(0, dot);
  }

  // 去掉所有括号/方括号区域版本与设备标注
  std::string stripped;
  stripped.reserve(base.size());
  int depthParen = 0;
  int depthBracket = 0;
  for (char c : base) {
    if (c == '(') {
      ++depthParen;
    } else if (c == ')') {
      if (depthParen > 0)
        --depthParen;
    } else if (c == '[') {
      ++depthBracket;
    } else if (c == ']') {
      if (depthBracket > 0)
        --depthBracket;
    } else if (depthParen == 0 && depthBracket == 0) {
      stripped.push_back(c);
    }
  }

  // 去除尾部诸如 " Game Shark" / " CodeBreaker" 未带括号的常见后缀
  std::string low = toLowerAscii(stripped);
  for (const char *suffix :
       {" game shark", " gameshark", " code breaker", " codebreaker",
        " action replay"}) {
    size_t p = low.rfind(suffix);
    if (p != std::string::npos && p + std::strlen(suffix) == low.size()) {
      low.resize(p);
      break;
    }
  }

  std::string norm;
  bool prevSpace = true;
  for (char c : low) {
    if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
      norm.push_back(c);
      prevSpace = false;
    } else if (!prevSpace) {
      norm.push_back(' ');
      prevSpace = true;
    }
  }
  while (!norm.empty() && norm.back() == ' ') {
    norm.pop_back();
  }
  return norm;
}

int CheatEngine::scoreGameMatch(const std::string &romFileName,
                                const std::string &romHeaderTitle,
                                const std::string &chtFileName) {
  const std::string romNorm = normalizeGameName(romFileName);
  const std::string chtNorm = normalizeGameName(chtFileName);
  if (chtNorm.empty())
    return 0;

  int score = 0;
  if (!romNorm.empty()) {
    if (romNorm == chtNorm) {
      score += 1000;
    } else if (romNorm.find(chtNorm) != std::string::npos ||
               chtNorm.find(romNorm) != std::string::npos) {
      score += 500;
    }

    auto romWords = splitWords(romNorm);
    auto chtWords = splitWords(chtNorm);
    std::set<std::string> setA(romWords.begin(), romWords.end());
    std::set<std::string> setB(chtWords.begin(), chtWords.end());
    size_t inter = 0;
    for (const auto &w : setA) {
      if (setB.count(w))
        ++inter;
    }
    const size_t uni = setA.size() + setB.size() - inter;
    if (uni > 0) {
      score += static_cast<int>((inter * 400u) / uni);
    }

    // 地区/版本标签交集加分
    auto romTags = extractParenTags(romFileName);
    auto chtTags = extractParenTags(chtFileName);
    std::set<std::string> tagSetB(chtTags.begin(), chtTags.end());
    for (const auto &t : romTags) {
      if (t == "usa" || t == "europe" || t == "japan" || t == "world" ||
          t == "australia" || t == "china" || t == "france" ||
          t == "germany") {
        if (tagSetB.count(t)) {
          score += 60;
        }
      }
    }
  }

  // ROM 内部 12 字节卡带标题辅助加权（紧凑去空格/去尾部单字符版本）
  if (!romHeaderTitle.empty()) {
    std::string compactHdr;
    for (char c : romHeaderTitle) {
      if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
        compactHdr.push_back(
            static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
      }
    }
    std::string compactCht;
    for (char c : chtNorm) {
      if (c != ' ')
        compactCht.push_back(c);
    }
    if (compactHdr.size() >= 5 && !compactCht.empty()) {
      std::string hdrStem = compactHdr;
      while (hdrStem.size() > 5 &&
             std::isdigit(static_cast<unsigned char>(hdrStem.back()))) {
        hdrStem.pop_back();
      }
      if (compactCht.find(compactHdr) != std::string::npos) {
        score += 350;
      } else if (hdrStem.size() >= 5 &&
                 compactCht.find(hdrStem) != std::string::npos) {
        score += 220;
      }
    }
  }

  return score;
}

} // namespace Core
