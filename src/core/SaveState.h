#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace Core {

// 即时存档魔数与格式版本（v3 新增 APU 扫频/双Bank Wave RAM 状态）
inline constexpr uint8_t kSaveStateMagic[8] = {'G', 'B', 'A', 'S',
                                               'T', 'A', 'T', '1'};
inline constexpr uint32_t kSaveStateVersion = 3;

// 24 字节即时存档文件头（小端存储）
struct SaveStateHeader {
  uint8_t magic[8];
  uint32_t version;
  uint32_t romFingerprint;
  uint32_t payloadSize;
  uint32_t payloadChecksum;
};

static_assert(sizeof(SaveStateHeader) == 24, "SaveStateHeader 大小必须为 24 字节");

// FNV-1a 32-bit 哈希，用于 ROM 指纹和净荷完整性校验
inline uint32_t fnv1a32(const uint8_t *data, size_t len) {
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < len; ++i) {
    hash ^= data[i];
    hash *= 16777619u;
  }
  return hash;
}

// 轻量二进制序列化写入器
class StateWriter {
public:
  explicit StateWriter(size_t reserveBytes = 512 * 1024) {
    buf_.reserve(reserveBytes);
  }

  template <typename T> void writePod(const T &val) {
    static_assert(std::is_trivially_copyable_v<T>,
                  "POD 类型必须满足 trivially copyable");
    const uint8_t *p = reinterpret_cast<const uint8_t *>(&val);
    buf_.insert(buf_.end(), p, p + sizeof(T));
  }

  void writeBool(bool v) {
    uint8_t b = v ? 1u : 0u;
    writePod(b);
  }

  void writeBytes(const uint8_t *data, size_t len) {
    if (len > 0 && data != nullptr) {
      buf_.insert(buf_.end(), data, data + len);
    }
  }

  const std::vector<uint8_t> &buffer() const { return buf_; }
  std::vector<uint8_t> &mutableBuffer() { return buf_; }

private:
  std::vector<uint8_t> buf_;
};

// 带越界检查的二进制反序列化读取器
class StateReader {
public:
  StateReader(const uint8_t *data, size_t size) : data_(data), size_(size) {}

  template <typename T> bool readPod(T &out) {
    static_assert(std::is_trivially_copyable_v<T>,
                  "POD 类型必须满足 trivially copyable");
    if (!ok_ || pos_ + sizeof(T) > size_) {
      ok_ = false;
      return false;
    }
    std::memcpy(&out, data_ + pos_, sizeof(T));
    pos_ += sizeof(T);
    return true;
  }

  bool readBool(bool &out) {
    uint8_t b = 0;
    if (!readPod(b))
      return false;
    out = (b != 0);
    return true;
  }

  bool readBytes(uint8_t *dst, size_t len) {
    if (!ok_ || pos_ + len > size_) {
      ok_ = false;
      return false;
    }
    if (len > 0 && dst != nullptr) {
      std::memcpy(dst, data_ + pos_, len);
    }
    pos_ += len;
    return true;
  }

  bool ok() const { return ok_; }
  size_t remaining() const { return ok_ ? (size_ - pos_) : 0; }

private:
  const uint8_t *data_;
  size_t size_;
  size_t pos_ = 0;
  bool ok_ = true;
};

} // namespace Core
