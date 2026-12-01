#include "microphone_jitter_buffer.h"

#include <algorithm>

namespace crossdesk {
namespace {
constexpr size_t kPrebuffer = 1440;  // 30 ms at 48 kHz
constexpr size_t kTargetHigh = 2880;
constexpr size_t kOverflow = 4800;
constexpr size_t kTrimmed = (kPrebuffer + kTargetHigh) / 2;
}

void MicrophoneJitterBuffer::DiscardQueued() {
  oldest_.store(end_.load(std::memory_order_relaxed));
}

void MicrophoneJitterBuffer::ResetPlayback() {
  read_ = oldest_.load();
  consumed_.store(read_);
  playing_ = false;
  drift_countdown_ = 1000;
  drift_direction_ = 0;
  off_target_frames_ = 0;
  fade_remaining_ = 0;
  fade_start_ = last_ = 0;
}

size_t MicrophoneJitterBuffer::BufferedFrames() const {
  const auto first = std::max(oldest_.load(), consumed_.load());
  const auto end = end_.load();
  return end > first ? end - first : 0;
}

void MicrophoneJitterBuffer::Push(const int16_t* samples, size_t count) {
  if (!samples || !count) return;
  const auto start = end_.load(std::memory_order_relaxed);
  const auto end = start + count;
  const auto first = std::max(oldest_.load(std::memory_order_relaxed), consumed_.load());
  size_t skip = 0;
  if (end - first > kOverflow) {
    oldest_.store(end - kTrimmed);
    if (count > kTrimmed) skip = count - kTrimmed;
  }
  for (size_t i = skip; i < count; ++i) {
    const auto pos = start + i;
    slots_[pos % kCapacity].store((pos << 16) | uint16_t(samples[i]), std::memory_order_relaxed);
  }
  end_.store(end, std::memory_order_release);
}

bool MicrophoneJitterBuffer::Read(float& value) {
  const auto sample = slots_[read_ % kCapacity].load(std::memory_order_relaxed);
  if ((sample >> 16) != (read_ & (UINT64_MAX >> 16))) return false;
  ++read_;
  value = static_cast<int16_t>(sample & 0xffff) / 32768.f;
  return true;
}

void MicrophoneJitterBuffer::StartFade() {
  fade_start_ = last_;
  fade_remaining_ = kFade;
}

void MicrophoneJitterBuffer::Pull(float* out, size_t frames) {
  if (!frames) return;
  const auto end = end_.load(std::memory_order_acquire);
  const auto first = oldest_.load();
  if (read_ < first) {
    read_ = first;
    StartFade();
  }
  const auto level = end > read_ ? end - read_ : 0;
  if (!playing_ && level >= kPrebuffer) {
    playing_ = true;
    StartFade();
  }
  const int direction = level < kPrebuffer ? -1 : level > kTargetHigh ? 1 : 0;
  if (!playing_ || direction != drift_direction_ || direction == 0) off_target_frames_ = 0;
  drift_direction_ = direction;
  // Ignore short packet-arrival excursions; start steering after 100 ms
  // continuously outside the target band.
  constexpr size_t kDriftWindow = 4800;
  const bool steer = off_target_frames_ == kDriftWindow;
  if (playing_ && direction != 0)
    off_target_frames_ += std::min(frames, kDriftWindow - off_target_frames_);
  for (size_t i = 0; i < frames; ++i) {
    float value = 0;
    if (playing_) {
      // Space corrections by at least 1000 device frames (48 samples/sec).
      // Inside the target band the producer and device run independently.
      const bool correct = --drift_countdown_ == 0;
      if (correct) drift_countdown_ = 1000;
      if (correct && steer && direction < 0 && read_ < end) {
        value = last_;
      } else if (read_ >= end || !Read(value)) {
        playing_ = false;
        StartFade();
      } else if (correct && steer && direction > 0 && read_ < end) {
        float next;
        if (Read(next)) value = (value + next) * 0.5f;
      }
    }
    if (fade_remaining_ > 0) {
      const float fraction = float(--fade_remaining_) / kFade;
      value += fraction * (fade_start_ - value);
    }
    out[i] = last_ = value;
  }
  consumed_.store(read_, std::memory_order_release);
}
}  // namespace crossdesk
