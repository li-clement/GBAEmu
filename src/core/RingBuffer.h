#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace Core {

template <typename T> class RingBuffer {
  static_assert(std::is_trivially_copyable_v<T>,
                "RingBuffer requires trivially copyable elements");

public:
  explicit RingBuffer(size_t capacity)
      : capacity_(roundUpPow2(capacity)), mask_(capacity_ - 1u),
        buffer_(capacity_) {}

  // 尝试批量写入，返回实际写入的数据个数（仅生产者调用）
  size_t push(const T *data, size_t count) {
    size_t writePos = writeIndex_.load(std::memory_order_relaxed);
    size_t readPos = readIndex_.load(std::memory_order_acquire);

    size_t available = capacity_ - (writePos - readPos);
    if (available == 0)
      return 0;

    size_t toWrite = std::min(count, available);
    size_t writePosMasked = writePos & mask_;

    size_t firstPart = std::min(toWrite, capacity_ - writePosMasked);
    std::memcpy(&buffer_[writePosMasked], data, firstPart * sizeof(T));

    if (firstPart < toWrite) {
      std::memcpy(&buffer_[0], data + firstPart,
                  (toWrite - firstPart) * sizeof(T));
    }

    writeIndex_.store(writePos + toWrite, std::memory_order_release);
    return toWrite;
  }

  // 尝试批量读取，返回实际读取的数据个数（仅消费者调用）
  size_t pop(T *outData, size_t count) {
    const uint32_t req = clearReqGen_.load(std::memory_order_acquire);
    if (req != clearAckGen_.load(std::memory_order_relaxed)) {
      const size_t latestWrite = writeIndex_.load(std::memory_order_acquire);
      readIndex_.store(latestWrite, std::memory_order_release);
      clearAckGen_.store(req, std::memory_order_release);
      return 0;
    }

    size_t writePos = writeIndex_.load(std::memory_order_acquire);
    size_t readPos = readIndex_.load(std::memory_order_relaxed);

    size_t available = writePos - readPos;
    if (available == 0)
      return 0;

    size_t toRead = std::min(count, available);
    size_t readPosMasked = readPos & mask_;

    size_t firstPart = std::min(toRead, capacity_ - readPosMasked);
    std::memcpy(outData, &buffer_[readPosMasked], firstPart * sizeof(T));

    if (firstPart < toRead) {
      std::memcpy(outData + firstPart, &buffer_[0],
                  (toRead - firstPart) * sizeof(T));
    }

    readIndex_.store(readPos + toRead, std::memory_order_release);
    return toRead;
  }

  size_t size() const {
    if (clearReqGen_.load(std::memory_order_acquire) !=
        clearAckGen_.load(std::memory_order_acquire)) {
      return 0;
    }
    return writeIndex_.load(std::memory_order_acquire) -
           readIndex_.load(std::memory_order_acquire);
  }

  // 非消费者线程（如重置/读档）请求的完全无锁清空，交由下一次 pop() 安全同步丢弃
  void requestClear() {
    clearReqGen_.fetch_add(1, std::memory_order_release);
  }

  // 仅在独占访问且确定无并发 pop() 时调用
  void clear() {
    writeIndex_.store(0, std::memory_order_release);
    readIndex_.store(0, std::memory_order_release);
    clearAckGen_.store(clearReqGen_.load(std::memory_order_relaxed),
                       std::memory_order_release);
  }

  size_t capacity() const { return capacity_; }

private:
  static size_t roundUpPow2(size_t n) {
    if (n == 0)
      throw std::invalid_argument("RingBuffer capacity must be non-zero");
    if ((n & (n - 1u)) == 0)
      return n;
    size_t p = 1;
    while (p < n && p <= (SIZE_MAX >> 1)) {
      p <<= 1;
    }
    if (p < n)
      throw std::overflow_error("RingBuffer capacity overflow");
    return p;
  }

  size_t capacity_;
  size_t mask_;
  std::vector<T> buffer_;
  // alignas 避免伪共享 (False sharing)
  alignas(64) std::atomic<size_t> writeIndex_{0};
  alignas(64) std::atomic<size_t> readIndex_{0};
  alignas(64) std::atomic<uint32_t> clearReqGen_{0};
  alignas(64) std::atomic<uint32_t> clearAckGen_{0};
};

} // namespace Core
