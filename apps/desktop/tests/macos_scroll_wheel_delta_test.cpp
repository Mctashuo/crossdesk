#include "scroll_wheel_delta.h"

#ifdef __APPLE__
#include "scroll_wheel_event.h"
#endif

#include <iostream>
#include <limits>
#include <utility>

namespace {

struct WheelCase {
  int steps;
  std::int32_t pixels;
  int lines;
};

#ifdef __APPLE__
bool CheckEvent(crossdesk::ScrollWheelAxis axis, const WheelCase& test) {
  const auto event = crossdesk::CreatePixelScrollEvent(axis, test.steps);
  if (!event) return false;
  const bool vertical = axis == crossdesk::ScrollWheelAxis::vertical;
  auto integer = [event](CGEventField field) {
    return CGEventGetIntegerValueField(event, field);
  };
  auto fixed = [event](CGEventField field) {
    return CGEventGetDoubleValueField(event, field);
  };
  const bool ok =
      integer(kCGScrollWheelEventIsContinuous) == 1 &&
      integer(kCGScrollWheelEventScrollPhase) == 0 &&
      integer(kCGScrollWheelEventMomentumPhase) == 0 &&
      integer(kCGScrollWheelEventDeltaAxis1) == (vertical ? test.lines : 0) &&
      integer(kCGScrollWheelEventDeltaAxis2) == (vertical ? 0 : test.lines) &&
      fixed(kCGScrollWheelEventFixedPtDeltaAxis1) == (vertical ? test.lines : 0) &&
      fixed(kCGScrollWheelEventFixedPtDeltaAxis2) == (vertical ? 0 : test.lines) &&
      integer(kCGScrollWheelEventPointDeltaAxis1) == (vertical ? test.pixels : 0) &&
      integer(kCGScrollWheelEventPointDeltaAxis2) == (vertical ? 0 : test.pixels);
  CFRelease(event);
  return ok;
}

bool CheckPointEvent(std::int32_t x, std::int32_t y) {
  const auto event = crossdesk::CreatePointScrollEvent(x, y);
  if (!event) return false;
  const bool ok =
      CGEventGetIntegerValueField(event, kCGScrollWheelEventIsContinuous) == 1 &&
      CGEventGetIntegerValueField(event, kCGScrollWheelEventScrollPhase) == 0 &&
      CGEventGetIntegerValueField(event, kCGScrollWheelEventMomentumPhase) == 0 &&
      CGEventGetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis1) == y &&
      CGEventGetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis2) == x;
  CFRelease(event);
  return ok;
}
#endif

bool CheckCarry() {
  crossdesk::ScrollPointCarry carry;
  // Slow motion below one point per packet still moves.
  const float slow[] = {0.4f, 0.4f, 0.4f, 0.4f, 0.4f};
  const std::int32_t slow_out[] = {0, 0, 1, 0, 1};
  for (int i = 0; i < 5; ++i)
    if (carry.Take(slow[i]) != slow_out[i]) return false;
  // A reversal drops the opposite fraction instead of cancelling motion.
  if (carry.Take(-0.75f) != 0 || carry.Take(-0.5f) != -1) return false;
  crossdesk::ScrollPointCarry whole;
  if (whole.Take(12.0f) != 12 || whole.Take(-3.0f) != -3) return false;
  if (whole.Take(std::numeric_limits<float>::quiet_NaN()) != 0) return false;
  if (whole.Take(std::numeric_limits<float>::infinity()) != 0) return false;
  if (whole.Take(1e12f) != std::numeric_limits<std::int32_t>::max()) return false;
  return true;
}

}  // namespace

int main() {
  constexpr auto min = std::numeric_limits<std::int32_t>::min();
  constexpr auto max = std::numeric_limits<std::int32_t>::max();
  constexpr WheelCase cases[] = {
      {0, 0, 0}, {1, 120, 1}, {-1, -120, -1}, {3, 360, 3}, {-3, -360, -3},
      {32767, 3932040, 32767}, {32768, 3932160, 32767},
      {-32768, -3932160, -32768}, {-32769, -3932280, -32768},
      {max / 120, 2147483640, 32767}, {max / 120 + 1, max, 32767},
      {min / 120, -2147483640, -32768}, {min / 120 - 1, min, -32768},
      {max, max, 32767}, {min, min, -32768},
  };
  for (const auto& test : cases) {
    const auto actual = crossdesk::ScrollStepsToPixels(test.steps);
    if (actual != test.pixels) {
      std::cerr << test.steps << " steps: expected " << test.pixels
                << " pixels, got " << actual << '\n';
      return 1;
    }
#ifdef __APPLE__
    for (auto axis : {crossdesk::ScrollWheelAxis::vertical,
                      crossdesk::ScrollWheelAxis::horizontal}) {
      if (!CheckEvent(axis, test)) {
        std::cerr << "Unexpected scroll fields for " << test.steps << " steps on "
                  << (axis == crossdesk::ScrollWheelAxis::vertical ? "vertical" : "horizontal")
                  << " axis\n";
        return 1;
      }
    }
#endif
  }
  if (!CheckCarry()) {
    std::cerr << "Unexpected scroll point carry\n";
    return 1;
  }
#ifdef __APPLE__
  for (const auto [x, y] : {std::pair{0, 1}, std::pair{-3, 0}, std::pair{7, -42}}) {
    if (!CheckPointEvent(x, y)) {
      std::cerr << "Unexpected point scroll fields for " << x << ", " << y << '\n';
      return 1;
    }
  }
#endif
  std::cout << "macOS scroll wheel delta: PASS\n";
  return 0;
}
