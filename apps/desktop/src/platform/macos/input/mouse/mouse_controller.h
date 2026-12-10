/*
 * @Author: DI JUNKUN
 * @Date: 2023-12-14
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _MOUSE_CONTROLLER_H_
#define _MOUSE_CONTROLLER_H_

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <CoreGraphics/CoreGraphics.h>
#include <remote_action.h>

#include "device_controller.h"
#include "display_info.h"
#include "scroll_wheel_delta.h"

namespace crossdesk {

class PlatformMouseController final : public MouseController {
 public:
  PlatformMouseController();
  ~PlatformMouseController() override;

 public:
  int Init(std::vector<DisplayInfo> display_info_list) override;
  int Destroy() override;
  int SendMouseCommand(RemoteAction remote_action, int display_index,
                       uint64_t modifier_flags = 0) override;
  unsigned ReleasePressedButtons(unsigned mask = 7) override;
  void UpdateDisplayInfoList(
      const std::vector<DisplayInfo>& display_info_list) override;

 private:
  struct ClickTracker {
    bool has_last_down = false;
    std::chrono::steady_clock::time_point last_down_time{};
    int last_down_x = 0;
    int last_down_y = 0;
    int click_state = 0;
    int active_click_state = 1;
  };

  int BeginClick(ClickTracker& tracker, int x, int y);
  int EndClick(ClickTracker& tracker, int x, int y);
  int InjectPreciseScroll(const Mouse& mouse, uint64_t flags, std::optional<CGPoint> location);
  // Requires scroll_mutex_.
  void PostScrolls(const std::vector<PointScroll>& scrolls);
  void CloseScrollGesture();
  void WatchScrollGesture();

  std::vector<DisplayInfo> display_info_list_;
  bool left_dragging_ = false;
  bool right_dragging_ = false;
  unsigned pressed_buttons_ = 0;
  ClickTracker left_click_tracker_;
  ClickTracker right_click_tracker_;
  ClickTracker middle_click_tracker_;
  // Scroll state is shared with the gesture watchdog.
  std::mutex scroll_mutex_;
  std::condition_variable scroll_changed_;
  ScrollPointCarry scroll_carry_x_;
  ScrollPointCarry scroll_carry_y_;
  ScrollGesture scroll_gesture_;
  uint64_t scroll_modifier_flags_ = 0;
  std::optional<CGPoint> scroll_location_;
  std::chrono::steady_clock::time_point last_scroll_{};
  bool stopping_ = false;
  std::thread scroll_watchdog_;
};
}  // namespace crossdesk
#endif
