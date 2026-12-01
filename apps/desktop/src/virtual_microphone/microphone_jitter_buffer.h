#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace crossdesk {

// One network producer, one audio consumer.
class MicrophoneJitterBuffer {
 public:
  void Push(const int16_t* samples, size_t count);
  void Pull(float* out, size_t frames);
  size_t BufferedFrames() const;
  // Producer marks the end of a lease. Consumer resets before pulling the next lease.
  void DiscardQueued();
  void ResetPlayback();

 private:
  static constexpr size_t kCapacity = 8192;
  static constexpr int kFade = 240;
  static_assert(std::atomic<uint64_t>::is_always_lock_free);
  // Each slot carries its absolute position and PCM in one atomic word. A
  // producer lapping an in-flight Pull cannot substitute a newer sample.
  std::array<std::atomic<uint64_t>, kCapacity> slots_{};
  std::atomic<uint64_t> end_{0}, oldest_{0}, consumed_{0};
  // Consumer only.
  uint64_t read_ = 0;
  bool playing_ = false;
  int drift_countdown_ = 1000;
  int drift_direction_ = 0;
  size_t off_target_frames_ = 0;
  int fade_remaining_ = 0;
  float fade_start_ = 0, last_ = 0;
  void StartFade();
  bool Read(float& value);
};
}  // namespace crossdesk
