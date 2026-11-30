#include "scroll_wheel_delta.h"

#ifdef __APPLE__
#include "scroll_wheel_event.h"
#endif

#include <iostream>
#include <limits>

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
#endif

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
  std::cout << "macOS scroll wheel delta: PASS\n";
  return 0;
}
