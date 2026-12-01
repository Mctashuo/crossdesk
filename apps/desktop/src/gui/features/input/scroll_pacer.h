#ifndef _SCROLL_PACER_H_
#define _SCROLL_PACER_H_

#include <chrono>
#include <cstdint>

namespace crossdesk {

// Replays one controller's trackpad scroll at the controller's own event
// spacing. The network delivers packets in bursts; injecting them on arrival
// makes a smooth swipe stutter. Each gesture is delayed by a small buffer, a
// late packet plays at once, and a backlog of buffer is trimmed.
class ScrollPacer {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr auto kDelay = std::chrono::milliseconds(25);
  static constexpr auto kMaxDelay = 2 * kDelay;
  // Controller time between packets that still belong to one stream.
  static constexpr auto kGap = std::chrono::milliseconds(250);

  // Returns when to inject a packet that arrived at |arrival| and was
  // created at |event_us| on the controller's clock. |starts| marks a new
  // gesture.
  Clock::time_point Schedule(Clock::time_point arrival, int64_t event_us,
                             bool starts) {
    const std::chrono::microseconds event(event_us);
    if (!anchored_ || starts || event < last_event_ || event - last_event_ > kGap)
      Anchor(arrival + kDelay, event);
    last_event_ = event;
    auto due = host_anchor_ + (event - event_anchor_);
    if (due < arrival) {
      // Later than the buffer allows. Play now and follow from here.
      Anchor(arrival, event);
      due = arrival;
    } else if (due > arrival + kMaxDelay) {
      // An earlier late packet left too much delay behind it.
      Anchor(arrival + kDelay, event);
      due = arrival + kDelay;
    }
    return due;
  }

 private:
  void Anchor(Clock::time_point host, std::chrono::microseconds event) {
    host_anchor_ = host;
    event_anchor_ = event;
    anchored_ = true;
  }

  bool anchored_ = false;
  Clock::time_point host_anchor_{};
  std::chrono::microseconds event_anchor_{};
  std::chrono::microseconds last_event_{};
};

}  // namespace crossdesk

#endif
