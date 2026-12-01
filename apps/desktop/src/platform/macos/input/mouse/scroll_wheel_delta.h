#pragma once

#include <remote_action.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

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

// One scroll event to post. Phases use Quartz's kCGScrollPhase* and
// kCGMomentumScrollPhase* values.
struct PointScroll {
  std::int32_t x = 0;
  std::int32_t y = 0;
  std::int64_t phase = 0;
  std::int64_t momentum = 0;
};

// Keeps injected trackpad gestures well formed. A page stretched past its
// edge stays stretched until its gesture ends, so a missing stage is
// supplied: a gesture or momentum resumed without its start, a new gesture
// over an open one, or an open one the controller stopped sending.
class ScrollGesture {
 public:
  // Quartz values from CGEventTypes.h.
  static constexpr std::int64_t kBegan = 1, kChanged = 2, kEnded = 4,
                                kCancelled = 8, kMayBegin = 128;
  static constexpr std::int64_t kMomentumBegin = 1, kMomentumContinue = 2,
                                kMomentumEnd = 3;

  // Events for one packet, in posting order. A stageless packet is posted
  // without stages after closing any open gesture.
  std::vector<PointScroll> Apply(ScrollPhase phase, MomentumPhase momentum,
                                 std::int32_t x, std::int32_t y) {
    std::vector<PointScroll> events;
    const bool stageless = phase == ScrollPhase::none && momentum == MomentumPhase::none;
    if (stageless || phase == ScrollPhase::may_begin || momentum == MomentumPhase::began) {
      Close(events);
    } else if (phase == ScrollPhase::began) {
      // A touch that may begin is followed by its start, not a cancel.
      CloseMomentum(events);
      if (gesture_ == Stage::active) CloseGesture(events);
    }
    if (phase == ScrollPhase::changed && gesture_ != Stage::active) {
      CloseMomentum(events);
      events.push_back({0, 0, kBegan, 0});
      gesture_ = Stage::active;
    }
    if (momentum == MomentumPhase::changed && !momentum_) {
      CloseGesture(events);
      events.push_back({0, 0, 0, kMomentumBegin});
      momentum_ = true;
    }
    // A stage whose gesture was already closed leaves only its distance.
    if ((phase == ScrollPhase::ended || phase == ScrollPhase::cancelled) &&
        gesture_ == Stage::idle)
      phase = ScrollPhase::none;
    if (momentum == MomentumPhase::ended && !momentum_) momentum = MomentumPhase::none;

    PointScroll event{x, y, 0, 0};
    switch (phase) {
      case ScrollPhase::began: event.phase = kBegan; gesture_ = Stage::active; break;
      case ScrollPhase::changed: event.phase = kChanged; break;
      case ScrollPhase::ended: event.phase = kEnded; gesture_ = Stage::idle; break;
      case ScrollPhase::cancelled: event.phase = kCancelled; gesture_ = Stage::idle; break;
      case ScrollPhase::may_begin: event.phase = kMayBegin; gesture_ = Stage::touched; break;
      case ScrollPhase::none: break;
    }
    switch (momentum) {
      case MomentumPhase::began: event.momentum = kMomentumBegin; momentum_ = true; break;
      case MomentumPhase::changed: event.momentum = kMomentumContinue; break;
      case MomentumPhase::ended: event.momentum = kMomentumEnd; momentum_ = false; break;
      case MomentumPhase::none: break;
    }
    // An empty stageless event moves nothing.
    if (event.x || event.y || event.phase || event.momentum) events.push_back(event);
    return events;
  }

  // Ends an open gesture or momentum, as when input stops or disconnects.
  std::vector<PointScroll> Close() {
    std::vector<PointScroll> events;
    Close(events);
    return events;
  }

  bool open() const { return gesture_ != Stage::idle || momentum_; }

 private:
  enum class Stage { idle, touched, active };

  void CloseGesture(std::vector<PointScroll>& events) {
    if (gesture_ == Stage::active) events.push_back({0, 0, kEnded, 0});
    if (gesture_ == Stage::touched) events.push_back({0, 0, kCancelled, 0});
    gesture_ = Stage::idle;
  }
  void CloseMomentum(std::vector<PointScroll>& events) {
    if (momentum_) events.push_back({0, 0, 0, kMomentumEnd});
    momentum_ = false;
  }
  void Close(std::vector<PointScroll>& events) {
    CloseGesture(events);
    CloseMomentum(events);
  }

  Stage gesture_ = Stage::idle;
  bool momentum_ = false;
};

}  // namespace crossdesk
