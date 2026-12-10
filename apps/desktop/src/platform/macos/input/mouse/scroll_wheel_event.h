#pragma once

#include <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cstdint>
#include <limits>

#include "../mac_injected_event.h"
#include "scroll_wheel_delta.h"

namespace crossdesk {

enum class ScrollWheelAxis { vertical, horizontal };

// Mos can retag copies when the marker is inherited from the source.
inline CGEventSourceRef CreateScrollSource() {
  const auto source = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
  if (source) CGEventSourceSetUserData(source, kCrossDeskInjectedEvent);
  return source;
}

// Every controller's wheel steps become pixels: line events are reversed by
// host-side mouse tools such as Mac Mouse Fix.
inline CGEventRef CreateWheelStepEvent(ScrollWheelAxis axis, int steps,
                                       CGEventSourceRef source) {
  const bool vertical = axis == ScrollWheelAxis::vertical;
  const auto pixels = ScrollStepsToPixels(steps);
  auto event = CGEventCreateScrollWheelEvent2(
      source, kCGScrollEventUnitPixel, 2, vertical ? pixels : 0,
      vertical ? 0 : pixels, 0);
  if (!event) return nullptr;

  // Quartz stores Delta in a signed 16-bit field and Fixed in signed 16.16.
  // Both must represent the same whole steps for line-based consumers.
  using LineRange = std::numeric_limits<std::int16_t>;
  const int lines = std::clamp<int>(steps, LineRange::min(), LineRange::max());
  CGEventSetIntegerValueField(
      event, vertical ? kCGScrollWheelEventDeltaAxis1 : kCGScrollWheelEventDeltaAxis2,
      lines);
  CGEventSetDoubleValueField(
      event, vertical ? kCGScrollWheelEventFixedPtDeltaAxis1
                      : kCGScrollWheelEventFixedPtDeltaAxis2,
      lines);
  // Setting Delta also changes Point. Restore the pixel distance last.
  CGEventSetIntegerValueField(
      event, vertical ? kCGScrollWheelEventPointDeltaAxis1 : kCGScrollWheelEventPointDeltaAxis2,
      pixels);
  return event;
}

// A trackpad scroll in points. Quartz derives the line fields itself, as it
// does for a native continuous scroll.
inline CGEventRef CreatePointScrollEvent(const PointScroll& scroll,
                                        CGEventSourceRef source) {
  auto event = CGEventCreateScrollWheelEvent2(source, kCGScrollEventUnitPixel,
                                              2, scroll.y, scroll.x, 0);
  if (!event) return nullptr;
  CGEventSetIntegerValueField(event, kCGScrollWheelEventScrollPhase, scroll.phase);
  CGEventSetIntegerValueField(event, kCGScrollWheelEventMomentumPhase, scroll.momentum);
  return event;
}

}  // namespace crossdesk
