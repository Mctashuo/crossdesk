#include "scroll_wheel_delta.h"

#ifdef __APPLE__
#include "scroll_wheel_event.h"
#endif

#include <algorithm>
#include <initializer_list>
#include <iostream>
#include <vector>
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
  const auto event = crossdesk::CreateWheelStepEvent(axis, test.steps, nullptr);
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

bool CheckPointEvent(std::int32_t x, std::int32_t y, std::int64_t phase = 0,
                     std::int64_t momentum = 0) {
  const auto event = crossdesk::CreatePointScrollEvent({x, y, phase, momentum}, nullptr);
  if (!event) return false;
  const bool ok =
      CGEventGetIntegerValueField(event, kCGScrollWheelEventIsContinuous) == 1 &&
      CGEventGetIntegerValueField(event, kCGScrollWheelEventScrollPhase) == phase &&
      CGEventGetIntegerValueField(event, kCGScrollWheelEventMomentumPhase) == momentum &&
      CGEventGetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis1) == y &&
      CGEventGetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis2) == x;
  CFRelease(event);
  return ok;
}
#endif

using G = crossdesk::ScrollGesture;
using P = crossdesk::ScrollPhase;
using M = crossdesk::MomentumPhase;

bool Same(const std::vector<crossdesk::PointScroll>& actual,
          std::initializer_list<crossdesk::PointScroll> expected, const char* name) {
  const bool ok = std::equal(actual.begin(), actual.end(), expected.begin(), expected.end(),
      [](const auto& a, const auto& b) {
        return a.x == b.x && a.y == b.y && a.phase == b.phase && a.momentum == b.momentum;
      });
  if (!ok) {
    std::cerr << name << ": got";
    for (const auto& e : actual)
      std::cerr << " {" << e.x << ',' << e.y << ',' << e.phase << ',' << e.momentum << '}';
    std::cerr << '\n';
  }
  return ok;
}

bool CheckGesture() {
  bool ok = true;
  G native;
  // A native swipe with momentum passes through unchanged.
  ok &= Same(native.Apply(P::may_begin, M::none, 0, 0), {{0, 0, G::kMayBegin, 0}}, "may begin");
  ok &= Same(native.Apply(P::began, M::none, 0, 3), {{0, 3, G::kBegan, 0}}, "began");
  ok &= Same(native.Apply(P::changed, M::none, 0, 8), {{0, 8, G::kChanged, 0}}, "changed");
  ok &= Same(native.Apply(P::ended, M::none, 0, 0), {{0, 0, G::kEnded, 0}}, "ended");
  ok &= Same(native.Apply(P::none, M::began, 0, 20), {{0, 20, 0, G::kMomentumBegin}}, "momentum");
  ok &= Same(native.Apply(P::none, M::changed, 0, 9), {{0, 9, 0, G::kMomentumContinue}}, "coast");
  ok &= Same(native.Apply(P::none, M::ended, 0, 0), {{0, 0, 0, G::kMomentumEnd}}, "stop");
  ok &= !native.open();

  G resumed;
  // Motion whose start was lost, or that resumed after a timeout, starts first.
  ok &= Same(resumed.Apply(P::changed, M::none, 0, 5),
             {{0, 0, G::kBegan, 0}, {0, 5, G::kChanged, 0}}, "missing began");
  ok &= Same(resumed.Close(), {{0, 0, G::kEnded, 0}}, "idle close");
  ok &= Same(resumed.Apply(P::ended, M::none, 0, 2), {{0, 2, 0, 0}}, "late end keeps distance");
  ok &= Same(resumed.Apply(P::ended, M::none, 0, 0), {}, "late empty end");
  ok &= Same(resumed.Apply(P::none, M::changed, 0, 4),
             {{0, 0, 0, G::kMomentumBegin}, {0, 4, 0, G::kMomentumContinue}}, "missing momentum");
  // A touch during momentum stops it before the new gesture.
  ok &= Same(resumed.Apply(P::may_begin, M::none, 0, 0),
             {{0, 0, 0, G::kMomentumEnd}, {0, 0, G::kMayBegin, 0}}, "touch stops momentum");
  ok &= Same(resumed.Apply(P::cancelled, M::none, 0, 0), {{0, 0, G::kCancelled, 0}}, "cancel");

  G overlapped;
  ok &= Same(overlapped.Apply(P::began, M::none, 0, 1), {{0, 1, G::kBegan, 0}}, "first");
  ok &= Same(overlapped.Apply(P::began, M::none, 0, 2),
             {{0, 0, G::kEnded, 0}, {0, 2, G::kBegan, 0}}, "began over open gesture");
  // Older controllers send no stages. Their scroll ends an open gesture.
  ok &= Same(overlapped.Apply(P::none, M::none, 0, 6),
             {{0, 0, G::kEnded, 0}, {0, 6, 0, 0}}, "stageless after gesture");
  ok &= Same(overlapped.Apply(P::none, M::none, 0, 0), {}, "empty stageless");
  ok &= !overlapped.open() && overlapped.Close().empty();
  return ok;
}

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
  if (!CheckGesture()) return 1;
  if (!CheckCarry()) {
    std::cerr << "Unexpected scroll point carry\n";
    return 1;
  }
#ifdef __APPLE__
  // Inspect an unposted event independently of a logged-in HID session.
  if (!CheckPointEvent(0, 4, G::kChanged) || !CheckPointEvent(0, 9, 0, G::kMomentumContinue) ||
      !CheckPointEvent(0, 0, G::kMayBegin)) {
    std::cerr << "Unexpected point scroll phases\n";
    return 1;
  }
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
