#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace crossdesk {

constexpr std::int32_t ScrollStepsToPixels(int steps) {
  // Match UU Remote's ~120 pixels per wheel step by user choice. The old
  // line events moved browsers 40 CSS px, AppKit 10 pt, and Terminal 1 row.
  constexpr std::int64_t kPixelsPerStep = 120;
  // Quartz takes int32 wheel values and truncates PointDelta to int32 even
  // when written through CGEventSetIntegerValueField's int64 interface.
  using Delta = std::numeric_limits<std::int32_t>;
  return static_cast<std::int32_t>(std::clamp<std::int64_t>(
      steps * kPixelsPerStep, Delta::min(), Delta::max()));
}

// Quartz takes whole points. Carry the fraction so slow trackpad motion,
// often below one point per event, still adds up. A reversal starts fresh.
class ScrollPointCarry {
 public:
  std::int32_t Take(float delta) {
    if (!std::isfinite(delta)) return 0;
    if (remainder_ * delta < 0) remainder_ = 0;
    using Delta = std::numeric_limits<std::int32_t>;
    const double total = std::clamp<double>(remainder_ + delta, Delta::min(), Delta::max());
    const double whole = std::trunc(total);
    remainder_ = total - whole;
    return static_cast<std::int32_t>(whole);
  }

 private:
  double remainder_ = 0;
};

}  // namespace crossdesk
