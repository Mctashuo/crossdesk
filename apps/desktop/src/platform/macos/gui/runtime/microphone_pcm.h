#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>

namespace crossdesk {

// 10 ms of 48 kHz, mono signed 16-bit PCM. Input chunks may split a sample.
class MicrophonePcmFramer {
 public:
  static constexpr size_t kFrameBytes = 480 * 2;
  template <typename Emit>
  void Push(const char* data, size_t bytes, Emit emit) {
    while (bytes) {
      const size_t count = std::min(bytes, frame_.size() - used_);
      std::memcpy(frame_.data() + used_, data, count);
      data += count;
      bytes -= count;
      used_ += count;
      if (used_ == frame_.size()) {
        emit(frame_.data(), frame_.size());
        used_ = 0;
      }
    }
  }

 private:
  std::array<char, kFrameBytes> frame_{};
  size_t used_ = 0;
};

}  // namespace crossdesk
