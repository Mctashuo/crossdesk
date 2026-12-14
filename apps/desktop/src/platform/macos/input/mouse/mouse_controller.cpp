#include "mouse_controller.h"
#include "../mac_injected_event.h"
#include "../macos_modifier_keys.h"
#include "scroll_wheel_event.h"

#include <remote_action.h>

#include <ApplicationServices/ApplicationServices.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>

#include "rd_log.h"

namespace crossdesk {
namespace {

constexpr auto kDoubleClickInterval = std::chrono::milliseconds(500);
constexpr int kDoubleClickMaxDistance = 8;
constexpr int kMaxClickState = 3;

// CoreGraphics button numbers are the zero-based wire button indices.
// Middle and side buttons share event types but retain their own number.
struct ButtonEventTypes {
  CGEventType down, up, dragged;
};

constexpr ButtonEventTypes EventsForButton(CGMouseButton button) {
  if (button == kCGMouseButtonLeft)
    return {kCGEventLeftMouseDown, kCGEventLeftMouseUp, kCGEventLeftMouseDragged};
  if (button == kCGMouseButtonRight)
    return {kCGEventRightMouseDown, kCGEventRightMouseUp, kCGEventRightMouseDragged};
  return {kCGEventOtherMouseDown, kCGEventOtherMouseUp, kCGEventOtherMouseDragged};
}

bool IsWithinClickDistance(int x1, int y1, int x2, int y2) {
  return std::abs(x1 - x2) <= kDoubleClickMaxDistance &&
         std::abs(y1 - y2) <= kDoubleClickMaxDistance;
}

void SetClickState(CGEventRef event, int click_state) {
  if (!event) {
    return;
  }

  CGEventSetIntegerValueField(
      event, kCGMouseEventClickState,
      std::max(1, std::min(click_state, kMaxClickState)));
}

bool AbsoluteMouseLocation(const Mouse& mouse, const std::vector<DisplayInfo>& displays,
                           int display_index, CGPoint& point) {
  if (!std::isfinite(mouse.x) || !std::isfinite(mouse.y)) return false;
  if (display_index < 0 ||
      display_index >= static_cast<int>(displays.size())) {
    LOG_WARN("Mouse command skipped, invalid display_index={}, displays={}",
             display_index, displays.size());
    return false;
  }

  const DisplayInfo& display_info = displays[display_index];
  if (!display_info.handle || display_info.width <= 0 || display_info.height <= 0) return false;
  // A physical removal can precede both the capture callback and the UI tick.
  const auto id = static_cast<CGDirectDisplayID>(reinterpret_cast<uintptr_t>(display_info.handle));
  const CGRect bounds = CGDisplayBounds(id);
  if (CGRectIsEmpty(bounds)) return false;

  const double normalized_x =
      std::clamp(static_cast<double>(mouse.x), 0.0, 1.0);
  const double normalized_y =
      std::clamp(static_cast<double>(mouse.y), 0.0, 1.0);
  // CGEvent serialization can round the double immediately below max back
  // onto the adjacent display. Clamp only the last logical point so interior
  // positions retain their subpixel precision when the client zooms in.
  const double left = CGRectGetMinX(bounds), top = CGRectGetMinY(bounds);
  const double max_x = std::max(left, CGRectGetMaxX(bounds) - 1.0);
  const double max_y = std::max(top, CGRectGetMaxY(bounds) - 1.0);
  const double mouse_pos_x = std::clamp(left + normalized_x * bounds.size.width, left, max_x);
  const double mouse_pos_y = std::clamp(top + normalized_y * bounds.size.height, top, max_y);
  point = CGPointMake(mouse_pos_x, mouse_pos_y);
  return true;
}

}  // namespace

PlatformMouseController::PlatformMouseController() {}

PlatformMouseController::~PlatformMouseController() {
  {
    std::lock_guard lock(scroll_mutex_);
    stopping_ = true;
  }
  scroll_changed_.notify_all();
  if (scroll_watchdog_.joinable()) scroll_watchdog_.join();
}

void PlatformMouseController::PostScrolls(const std::vector<PointScroll>& scrolls) {
  if (scrolls.empty()) return;
  const auto source = CreateScrollSource();
  if (!source) return;
  for (const auto& scroll : scrolls) {
    const auto event = CreatePointScrollEvent(scroll, source);
    if (!event) continue;
    if (scroll_location_) CGEventSetLocation(event, *scroll_location_);
    PostInjectedPointerEvent(event, scroll_modifier_flags_);
    CFRelease(event);
  }
  CFRelease(source);
}

void PlatformMouseController::CloseScrollGesture() {
  std::lock_guard lock(scroll_mutex_);
  PostScrolls(scroll_gesture_.Close());
}

void PlatformMouseController::WatchScrollGesture() {
  // A controller can stop sending mid-gesture, for example when its pointer
  // moves onto local UI before the fingers lift. Close what it left open.
  constexpr auto kIdle = std::chrono::milliseconds(400);
  std::unique_lock lock(scroll_mutex_);
  while (!stopping_) {
    if (!scroll_gesture_.open()) {
      scroll_changed_.wait(lock);
      continue;
    }
    const auto due = last_scroll_ + kIdle;
    if (std::chrono::steady_clock::now() >= due) {
      PostScrolls(scroll_gesture_.Close());
      continue;
    }
    scroll_changed_.wait_until(lock, due);
  }
}

int PlatformMouseController::InjectPreciseScroll(const Mouse& mouse, uint64_t flags,
                                                 std::optional<CGPoint> location) {
  std::lock_guard lock(scroll_mutex_);
  scroll_modifier_flags_ = flags;
  scroll_location_ = location;
  if (mouse.scroll_phase == ScrollPhase::began ||
      mouse.scroll_phase == ScrollPhase::may_begin) {
    scroll_carry_x_ = {};
    scroll_carry_y_ = {};
  }
  // The fraction is retained for the next packet.
  const auto x = scroll_carry_x_.Take(mouse.scroll_x);
  const auto y = scroll_carry_y_.Take(mouse.scroll_y);
  PostScrolls(scroll_gesture_.Apply(mouse.scroll_phase, mouse.momentum_phase, x, y));
  last_scroll_ = std::chrono::steady_clock::now();
  if (scroll_gesture_.open()) {
    if (!scroll_watchdog_.joinable())
      scroll_watchdog_ = std::thread([this] { WatchScrollGesture(); });
    scroll_changed_.notify_all();
  }
  return 0;
}

int PlatformMouseController::Init(std::vector<DisplayInfo> display_info_list) {
  display_info_list_ = display_info_list;

  return 0;
}

int PlatformMouseController::Destroy() {
  return ReleasePressedButtons() == kAllMouseButtons ? 0 : -1;
}

unsigned PlatformMouseController::ReleasePressedButtons(unsigned mask) {
  CloseScrollGesture();
  mask &= kAllMouseButtons;
  const unsigned pressed = pressed_buttons_ & mask;
  if (!pressed) return mask;
  const auto cursor = CGEventCreate(nullptr);
  if (!cursor) return mask & ~pressed;
  const auto point = CGEventGetLocation(cursor);
  CFRelease(cursor);
  for (unsigned i = 0; i < kMouseButtonCount; ++i) {
    const unsigned bit = 1u << i;
    if (!(pressed & bit)) continue;
    const auto button = static_cast<CGMouseButton>(i);
    const auto event = CGEventCreateMouseEvent(
        nullptr, EventsForButton(button).up, point, button);
    if (!event) continue;
    PostInjectedPointerEvent(event, 0);
    CFRelease(event);
    pressed_buttons_ &= ~bit;
    click_trackers_[i] = {};
  }
  return mask & ~pressed_buttons_;
}

void PlatformMouseController::UpdateDisplayInfoList(
    const std::vector<DisplayInfo>& display_info_list) {
  if (!display_info_list.empty()) {
    display_info_list_ = display_info_list;
  }
}

int PlatformMouseController::BeginClick(ClickTracker& tracker, int x, int y) {
  const auto now = std::chrono::steady_clock::now();
  const bool continues_previous_click =
      tracker.has_last_down &&
      now - tracker.last_down_time <= kDoubleClickInterval &&
      IsWithinClickDistance(tracker.last_down_x, tracker.last_down_y, x, y);

  tracker.click_state = continues_previous_click
                            ? std::min(tracker.click_state + 1, kMaxClickState)
                            : 1;
  tracker.active_click_state = tracker.click_state;
  tracker.has_last_down = true;
  tracker.last_down_time = now;
  tracker.last_down_x = x;
  tracker.last_down_y = y;

  return tracker.active_click_state;
}

int PlatformMouseController::EndClick(ClickTracker& tracker, int x, int y) {
  const int click_state = tracker.active_click_state;
  if (!IsWithinClickDistance(tracker.last_down_x, tracker.last_down_y, x, y)) {
    tracker.has_last_down = false;
    tracker.click_state = 0;
    tracker.active_click_state = 1;
  }

  return click_state;
}

int PlatformMouseController::SendMouseCommand(RemoteAction remote_action,
                                             int display_index,
                                             uint64_t modifier_flags) {
  if (remote_action.type != ControlType::mouse) {
    return 0;
  }

  const Mouse& mouse = remote_action.m;
  CGPoint mouse_point{};
  long dx = 0, dy = 0;
  if (mouse.relative) {
    const auto cursor = CGEventCreate(nullptr);
    if (!cursor) return -1;
    mouse_point = CGEventGetLocation(cursor);
    CFRelease(cursor);
    if (mouse.flag == MouseFlag::move) {
      if (!std::isfinite(mouse.dx) || !std::isfinite(mouse.dy)) return -1;
      dx = std::lround(std::clamp(mouse.dx, -kMaxRelativeMouseDelta, kMaxRelativeMouseDelta));
      dy = std::lround(std::clamp(mouse.dy, -kMaxRelativeMouseDelta, kMaxRelativeMouseDelta));
      mouse_point.x += dx;
      mouse_point.y += dy;
    }
  } else if (!AbsoluteMouseLocation(mouse, display_info_list_, display_index, mouse_point)) {
    return -1;
  }

  const int x = static_cast<int>(std::lround(mouse_point.x));
  const int y = static_cast<int>(std::lround(mouse_point.y));
  CGEventRef mouse_event = nullptr;
  const int button_index = MouseButtonIndex(mouse.flag);
  if (button_index >= 0) {
    const auto button = static_cast<CGMouseButton>(button_index);
    const auto types = EventsForButton(button);
    const bool up = IsMouseButtonUp(mouse.flag);
    mouse_event = CGEventCreateMouseEvent(nullptr, up ? types.up : types.down,
                                         mouse_point, button);
    if (!mouse_event) return -1;
    auto& tracker = click_trackers_[button_index];
    SetClickState(mouse_event, up ? EndClick(tracker, x, y)
                                  : BeginClick(tracker, x, y));
  } else if (mouse.flag == MouseFlag::wheel_vertical ||
             mouse.flag == MouseFlag::wheel_horizontal) {
    const auto location = remote_action.mouse_display >= 0
        ? std::optional<CGPoint>(mouse_point) : std::nullopt;
    if (mouse.precise_scroll) return InjectPreciseScroll(mouse, modifier_flags, location);
    CloseScrollGesture();
    const auto source = CreateScrollSource();
    if (!source) return -1;
    const bool vertical = mouse.flag == MouseFlag::wheel_vertical;
    mouse_event = CreateWheelStepEvent(vertical ? ScrollWheelAxis::vertical
                                                : ScrollWheelAxis::horizontal,
                                       mouse.s, source);
    if (mouse_event && location) CGEventSetLocation(mouse_event, *location);
    CFRelease(source);
  } else if (mouse.flag == MouseFlag::move) {
    CGEventType type = kCGEventMouseMoved;
    CGMouseButton button = kCGMouseButtonLeft;
    // Preserve left/right/middle drag priority when several buttons are down.
    for (unsigned i = 0; i < kMouseButtonCount; ++i) {
      if (!(pressed_buttons_ & (1u << i))) continue;
      button = static_cast<CGMouseButton>(i);
      type = EventsForButton(button).dragged;
      break;
    }
    mouse_event = CGEventCreateMouseEvent(nullptr, type, mouse_point, button);
    // Gesture tools read deltas even when the pointer has an absolute target.
    // Use the previous posted point, as the system cursor can lag a fast drag.
    if (mouse_event && !mouse.relative && button > kCGMouseButtonCenter) {
      CGEventSetIntegerValueField(mouse_event, kCGMouseEventDeltaX, x - last_pointer_x_);
      CGEventSetIntegerValueField(mouse_event, kCGMouseEventDeltaY, y - last_pointer_y_);
    }
  }

  if (mouse_event) {
    if (mouse.relative && mouse.flag == MouseFlag::move) {
      // A game can pin the cursor while consuming the unbounded motion fields.
      CGEventSetIntegerValueField(mouse_event, kCGMouseEventDeltaX, dx);
      CGEventSetIntegerValueField(mouse_event, kCGMouseEventDeltaY, dy);
    }
    PostInjectedPointerEvent(mouse_event, modifier_flags);
    CFRelease(mouse_event);
    if (button_index >= 0 || mouse.flag == MouseFlag::move) {
      last_pointer_x_ = x;
      last_pointer_y_ = y;
    }
    if (button_index >= 0) {
      const unsigned bit = 1u << button_index;
      if (IsMouseButtonUp(mouse.flag)) {
        pressed_buttons_ &= ~bit;
      } else {
        pressed_buttons_ |= bit;
      }
    }
  } else {
    return -1;
  }

  return 0;
}
}  // namespace crossdesk
