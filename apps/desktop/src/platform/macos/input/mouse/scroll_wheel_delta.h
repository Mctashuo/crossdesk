#pragma once

#include <algorithm>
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

}  // namespace crossdesk
